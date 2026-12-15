#include "bridge/mbedtls_transport.hpp"

#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/sha1.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <map>
#include <netdb.h>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <utility>

namespace dot_station::bridge {
namespace {

constexpr std::size_t max_body_size = 4 * 1024 * 1024;
constexpr std::size_t max_header_size = 64 * 1024;
constexpr std::uint32_t http_timeout_ms = 15000;
constexpr std::uint32_t ws_timeout_ms = 5000;

struct Url {
    std::string host;
    std::string authority;
    std::string port = "443";
    std::string path;
};

bool has_control(std::string_view text) {
    return std::any_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

std::optional<Url> parse_url(std::string_view text, std::string_view scheme) {
    if (!text.starts_with(scheme) || has_control(text) || text.find(' ') != std::string_view::npos ||
        text.find('#') != std::string_view::npos) return std::nullopt;
    text.remove_prefix(scheme.size());
    const auto end = text.find_first_of("/?");
    const auto authority = text.substr(0, end);
    if (authority.empty() || authority.find('@') != std::string_view::npos) return std::nullopt;
    Url url;
    url.authority = authority;
    if (end == std::string_view::npos) url.path = "/";
    else url.path = (text[end] == '?' ? "/" : "") + std::string(text.substr(end));
    std::string_view port;
    if (authority.front() == '[') {
        const auto bracket = authority.find(']');
        if (bracket == std::string_view::npos) return std::nullopt;
        url.host = authority.substr(1, bracket - 1);
        const auto suffix = authority.substr(bracket + 1);
        if (!suffix.empty()) {
            if (!suffix.starts_with(':')) return std::nullopt;
            port = suffix.substr(1);
        }
    } else {
        const auto colon = authority.find(':');
        url.host = authority.substr(0, colon);
        if (colon != std::string_view::npos) port = authority.substr(colon + 1);
        if (url.host.find_first_of("[]\\") != std::string::npos) return std::nullopt;
    }
    if (url.host.empty()) return std::nullopt;
    if (authority.back() == ':' || (!port.empty() && port.find_first_not_of("0123456789") != std::string_view::npos)) {
        return std::nullopt;
    }
    if (!port.empty()) {
        unsigned number = 0;
        const auto [last, error] = std::from_chars(port.data(), port.data() + port.size(), number);
        if (error != std::errc{} || last != port.data() + port.size() || number == 0 || number > 65535) {
            return std::nullopt;
        }
        url.port = port;
    }
    return url;
}

int socket_send(void* context, const unsigned char* data, std::size_t length) {
    const auto* net = static_cast<mbedtls_net_context*>(context);
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    const auto sent = ::send(net->fd, data, length, flags);
    if (sent >= 0) return static_cast<int>(sent);
    if (errno == EINTR) return MBEDTLS_ERR_SSL_WANT_WRITE;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_TIMEOUT;
    return MBEDTLS_ERR_NET_SEND_FAILED;
}

class TlsConnection {
public:
    TlsConnection() {
        mbedtls_net_init(&net_);
        mbedtls_ssl_init(&ssl_);
        mbedtls_ssl_config_init(&conf_);
        mbedtls_x509_crt_init(&ca_);
        mbedtls_ctr_drbg_init(&random_);
        mbedtls_entropy_init(&entropy_);
    }

    ~TlsConnection() {
        mbedtls_ssl_free(&ssl_);
        mbedtls_ssl_config_free(&conf_);
        mbedtls_x509_crt_free(&ca_);
        mbedtls_ctr_drbg_free(&random_);
        mbedtls_entropy_free(&entropy_);
        mbedtls_net_free(&net_);
    }

    TlsConnection(const TlsConnection&) = delete;
    TlsConnection& operator=(const TlsConnection&) = delete;

    std::string connect(const Url& url, const std::string& ca_path) {
        if (ca_path.empty() || mbedtls_x509_crt_parse_file(&ca_, ca_path.c_str()) < 0) {
            return "Failed to load CA bundle";
        }
        constexpr unsigned char personalization[] = "dot-station-slack";
        if (mbedtls_ctr_drbg_seed(&random_, mbedtls_entropy_func, &entropy_,
                                 personalization, sizeof(personalization) - 1) != 0 ||
            mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                        MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
            return "Failed to initialize TLS";
        }
        mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&conf_, &ca_, nullptr);
        mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &random_);
        mbedtls_ssl_conf_read_timeout(&conf_, http_timeout_ms);
        if (mbedtls_ssl_setup(&ssl_, &conf_) != 0 ||
            mbedtls_ssl_set_hostname(&ssl_, url.host.c_str()) != 0) {
            return "Failed to configure TLS hostname";
        }
        if (!connect_socket(url)) return "Failed to connect TLS socket";
        mbedtls_ssl_set_bio(&ssl_, &net_, socket_send, mbedtls_net_recv, mbedtls_net_recv_timeout);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(http_timeout_ms);
        int result;
        do {
            result = mbedtls_ssl_handshake(&ssl_);
        } while ((result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE) &&
                 std::chrono::steady_clock::now() < deadline);
        if (result != 0 || mbedtls_ssl_get_verify_result(&ssl_) != 0) return "TLS verification or handshake failed";
        return {};
    }

    bool random_bytes(unsigned char* bytes, std::size_t length) {
        return mbedtls_ctr_drbg_random(&random_, bytes, length) == 0;
    }

    bool write_all(std::string_view text) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(http_timeout_ms);
        while (!text.empty()) {
            const int written = mbedtls_ssl_write(&ssl_, reinterpret_cast<const unsigned char*>(text.data()),
                                                  std::min(text.size(), std::size_t{16384}));
            if (written > 0) text.remove_prefix(static_cast<std::size_t>(written));
            else if (written != MBEDTLS_ERR_SSL_WANT_READ && written != MBEDTLS_ERR_SSL_WANT_WRITE) return false;
            if (std::chrono::steady_clock::now() >= deadline) return false;
        }
        return true;
    }

    int read(char* bytes, std::size_t length) {
        int result;
        do {
            result = mbedtls_ssl_read(&ssl_, reinterpret_cast<unsigned char*>(bytes), length);
        } while (result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE);
        return result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY ? 0 : result;
    }

    void websocket_timeout() {
        mbedtls_ssl_conf_read_timeout(&conf_, ws_timeout_ms);
        int keepalive = 1;
        ::setsockopt(net_.fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
    }
    void close() { mbedtls_ssl_close_notify(&ssl_); }

private:
    bool connect_socket(const Url& url) {
        addrinfo hints{};
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_family = AF_UNSPEC;
        addrinfo* addresses = nullptr;
        if (getaddrinfo(url.host.c_str(), url.port.c_str(), &hints, &addresses) != 0) return false;
        const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> owner(addresses, freeaddrinfo);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(http_timeout_ms);
        for (auto* address = addresses; address; address = address->ai_next) {
            net_.fd = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
            if (net_.fd < 0) continue;
            const int flags = fcntl(net_.fd, F_GETFL, 0);
            if (flags < 0 || fcntl(net_.fd, F_SETFL, flags | O_NONBLOCK) < 0) {
                mbedtls_net_free(&net_);
                continue;
            }
            bool connected = ::connect(net_.fd, address->ai_addr, address->ai_addrlen) == 0;
            if (!connected && errno == EINPROGRESS) {
                pollfd descriptor{net_.fd, POLLOUT, 0};
                int ready = -1;
                do {
                    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - std::chrono::steady_clock::now()).count();
                    if (remaining <= 0) break;
                    ready = ::poll(&descriptor, 1, static_cast<int>(remaining));
                } while (ready < 0 && errno == EINTR);
                int error = 0;
                socklen_t size = sizeof(error);
                connected = ready > 0 && getsockopt(net_.fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0;
            }
            timeval timeout{http_timeout_ms / 1000, 0};
            if (connected && fcntl(net_.fd, F_SETFL, flags) == 0 &&
                setsockopt(net_.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0) {
#ifdef SO_NOSIGPIPE
                const int enabled = 1;
                if (setsockopt(net_.fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0) {
                    mbedtls_net_free(&net_);
                    continue;
                }
#endif
                return true;
            }
            mbedtls_net_free(&net_);
            if (std::chrono::steady_clock::now() >= deadline) break;
        }
        return false;
    }

    mbedtls_net_context net_;
    mbedtls_ssl_context ssl_;
    mbedtls_ssl_config conf_;
    mbedtls_x509_crt ca_;
    mbedtls_ctr_drbg_context random_;
    mbedtls_entropy_context entropy_;
};

std::string lower(std::string_view text) {
    std::string result(text);
    for (char& c : result) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return result;
}

std::string_view trim(std::string_view text) {
    const auto start = text.find_first_not_of(" \t");
    if (start == std::string_view::npos) return {};
    return text.substr(start, text.find_last_not_of(" \t") - start + 1);
}

struct HttpHeaders {
    int status = 0;
    std::map<std::string, std::string> fields;
};

bool read_more(TlsConnection& tls, std::string& pending) {
    std::array<char, 4096> bytes{};
    const int count = tls.read(bytes.data(), bytes.size());
    if (count <= 0) return false;
    pending.append(bytes.data(), static_cast<std::size_t>(count));
    return true;
}

std::optional<HttpHeaders> read_headers(TlsConnection& tls, std::string& pending) {
    std::size_t end;
    while ((end = pending.find("\r\n\r\n")) == std::string::npos) {
        if (pending.size() > max_header_size || !read_more(tls, pending)) return std::nullopt;
    }
    if (end > max_header_size) return std::nullopt;
    std::string_view headers(pending.data(), end + 2);
    const auto first_end = headers.find("\r\n");
    const auto status_line = headers.substr(0, first_end);
    if ((!status_line.starts_with("HTTP/1.1 ") && !status_line.starts_with("HTTP/1.0 ")) ||
        status_line.size() < 12 || (status_line.size() > 12 && status_line[12] != ' ')) return std::nullopt;
    HttpHeaders result;
    const auto [last, error] = std::from_chars(status_line.data() + 9, status_line.data() + 12, result.status);
    if (error != std::errc{} || last != status_line.data() + 12 || result.status < 100 || result.status > 599) {
        return std::nullopt;
    }
    headers.remove_prefix(first_end + 2);
    while (!headers.empty()) {
        const auto line_end = headers.find("\r\n");
        const auto line = headers.substr(0, line_end);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0 ||
            line.substr(0, colon).find_first_not_of("!#$%&'*+-.^_`|~0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") !=
                std::string_view::npos) return std::nullopt;
        const auto name = lower(line.substr(0, colon));
        const auto value = trim(line.substr(colon + 1));
        if (has_control(value)) return std::nullopt;
        auto [field, inserted] = result.fields.emplace(name, value);
        if (!inserted) {
            if (name == "content-length") {
                if (field->second != value) return std::nullopt;
            } else field->second += "," + std::string(value);
        }
        headers.remove_prefix(line_end + 2);
    }
    pending.erase(0, end + 4);
    return result;
}

bool take_bytes(TlsConnection& tls, std::string& pending, std::size_t count, std::string& destination) {
    while (count > 0) {
        if (pending.empty() && !read_more(tls, pending)) return false;
        const auto taken = std::min(count, pending.size());
        destination.append(pending, 0, taken);
        pending.erase(0, taken);
        count -= taken;
    }
    return true;
}

bool read_line(TlsConnection& tls, std::string& pending, std::string& line) {
    std::size_t end;
    while ((end = pending.find("\r\n")) == std::string::npos) {
        if (pending.size() > max_header_size || !read_more(tls, pending)) return false;
    }
    if (end > max_header_size) return false;
    line = pending.substr(0, end);
    pending.erase(0, end + 2);
    return true;
}

bool read_body(TlsConnection& tls, const HttpHeaders& headers, std::string& pending, std::string& body) {
    const auto transfer = headers.fields.find("transfer-encoding");
    const auto length = headers.fields.find("content-length");
    if (transfer != headers.fields.end()) {
        if (length != headers.fields.end() || lower(transfer->second) != "chunked") return false;
        for (;;) {
            std::string line;
            if (!read_line(tls, pending, line)) return false;
            const auto size_text = std::string_view(line).substr(0, line.find(';'));
            std::uint64_t size = 0;
            const auto [last, error] = std::from_chars(size_text.data(), size_text.data() + size_text.size(), size, 16);
            if (size_text.empty() || error != std::errc{} || last != size_text.data() + size_text.size() ||
                size > max_body_size - body.size()) return false;
            if (size == 0) {
                std::size_t trailers = 0;
                do {
                    if (!read_line(tls, pending, line)) return false;
                    trailers += line.size() + 2;
                    if (trailers > max_header_size) return false;
                } while (!line.empty());
                return true;
            }
            if (!take_bytes(tls, pending, static_cast<std::size_t>(size), body)) return false;
            std::string terminator;
            if (!take_bytes(tls, pending, 2, terminator) || terminator != "\r\n") return false;
        }
    }
    if (length != headers.fields.end()) {
        std::size_t size = 0;
        const auto& text = length->second;
        const auto [last, error] = std::from_chars(text.data(), text.data() + text.size(), size);
        if (error != std::errc{} || last != text.data() + text.size() || size > max_body_size) return false;
        return take_bytes(tls, pending, size, body);
    }
    body = std::move(pending);
    for (;;) {
        std::array<char, 4096> bytes{};
        const int count = tls.read(bytes.data(), bytes.size());
        if (count == 0) return true;
        if (count < 0 || static_cast<std::size_t>(count) > max_body_size - body.size()) return false;
        body.append(bytes.data(), static_cast<std::size_t>(count));
    }
}

std::string base64(const unsigned char* bytes, std::size_t length) {
    std::array<unsigned char, 64> encoded{};
    std::size_t written = 0;
    if (mbedtls_base64_encode(encoded.data(), encoded.size(), &written, bytes, length) != 0) return {};
    return {reinterpret_cast<const char*>(encoded.data()), written};
}

bool contains_token(std::string_view value, std::string_view token) {
    while (!value.empty()) {
        const auto comma = value.find(',');
        if (lower(trim(value.substr(0, comma))) == token) return true;
        if (comma == std::string_view::npos) break;
        value.remove_prefix(comma + 1);
    }
    return false;
}

class WebSocketSession : public IWebSocketSession {
public:
    WebSocketSession(std::unique_ptr<TlsConnection> tls, std::string pending)
        : tls_(std::move(tls)), pending_(std::move(pending)) {
        tls_->websocket_timeout();
    }

    ~WebSocketSession() override { close(); }

    bool send_text(std::string_view payload) override { return send_frame(0x1, payload); }
    bool send_ping(std::string_view payload) override { return payload.size() <= 125 && send_frame(0x9, payload); }
    bool send_pong(std::string_view payload) override { return payload.size() <= 125 && send_frame(0xa, payload); }

    WsRecvResult recv_frame() override {
        if (!tls_ || failed_) return {};
        for (;;) {
            if (pending_.size() >= 2) {
                const auto first = static_cast<unsigned char>(pending_[0]);
                const auto second = static_cast<unsigned char>(pending_[1]);
                const unsigned opcode = first & 0x0f;
                const bool fin = (first & 0x80) != 0;
                const bool control = (opcode & 0x08) != 0;
                if ((first & 0x70) != 0 || (second & 0x80) != 0 ||
                    (opcode != 0 && opcode != 1 && opcode != 2 && opcode != 8 && opcode != 9 && opcode != 10) ||
                    (control && (!fin || (second & 0x7f) > 125))) return fail();
                const unsigned short_length = second & 0x7f;
                const std::size_t header_size = short_length == 127 ? 10 : short_length == 126 ? 4 : 2;
                if (pending_.size() >= header_size) {
                    std::uint64_t length = short_length;
                    if (short_length >= 126) {
                        length = 0;
                        for (std::size_t i = 2; i < header_size; ++i) {
                            length = (length << 8) | static_cast<unsigned char>(pending_[i]);
                        }
                        if ((short_length == 126 && length < 126) || (short_length == 127 && length < 65536)) return fail();
                    }
                    if (length > max_body_size || (!control && length > max_body_size - fragmented_.size()) ||
                        (opcode == 0 && !fragment_opcode_) || ((opcode == 1 || opcode == 2) && fragment_opcode_)) return fail();
                    if (pending_.size() >= header_size + length) {
                        std::string payload = pending_.substr(header_size, static_cast<std::size_t>(length));
                        pending_.erase(0, header_size + static_cast<std::size_t>(length));
                        if (opcode == 8) {
                            if (payload.size() == 1) return fail();
                            close_payload_ = payload;
                            return {WsRecvStatus::Frame, {WsFrameOpcode::Close, std::move(payload)}};
                        }
                        if (opcode == 9) return {WsRecvStatus::Frame, {WsFrameOpcode::Ping, std::move(payload)}};
                        if (opcode == 10) return {WsRecvStatus::Frame, {WsFrameOpcode::Pong, std::move(payload)}};
                        if (opcode == 0) {
                            fragmented_ += payload;
                            if (!fin) continue;
                            payload = std::move(fragmented_);
                            fragmented_.clear();
                            const auto type = *fragment_opcode_;
                            fragment_opcode_.reset();
                            return {WsRecvStatus::Frame, {type, std::move(payload)}};
                        }
                        const auto type = opcode == 1 ? WsFrameOpcode::Text : WsFrameOpcode::Binary;
                        if (fin) return {WsRecvStatus::Frame, {type, std::move(payload)}};
                        fragment_opcode_ = type;
                        fragmented_ = std::move(payload);
                        continue;
                    }
                }
            }
            std::array<char, 4096> bytes{};
            const auto available = max_body_size + 10 - pending_.size();
            if (available == 0) return fail();
            const int count = tls_->read(bytes.data(), std::min(available, bytes.size()));
            if (count == MBEDTLS_ERR_SSL_TIMEOUT) return {WsRecvStatus::Timeout, {}};
            if (count <= 0) return fail();
            // Preserve partial headers/payloads across idle read timeouts.
            pending_.append(bytes.data(), static_cast<std::size_t>(count));
        }
    }

    void close() override {
        if (!tls_) return;
        if (!failed_) send_frame(0x8, close_payload_);
        tls_->close();
        tls_.reset();
    }

private:
    WsRecvResult fail() { failed_ = true; return {}; }

    bool send_frame(unsigned char opcode, std::string_view payload) {
        if (!tls_ || failed_ || payload.size() > max_body_size) return false;
        std::string header(1, static_cast<char>(0x80 | opcode));
        if (payload.size() < 126) header.push_back(static_cast<char>(0x80 | payload.size()));
        else {
            const unsigned bytes = payload.size() <= 65535 ? 2 : 8;
            header.push_back(static_cast<char>(0x80 | (bytes == 2 ? 126 : 127)));
            const auto size = static_cast<std::uint64_t>(payload.size());
            for (unsigned i = bytes; i > 0; --i) header.push_back(static_cast<char>(size >> ((i - 1) * 8)));
        }
        std::array<unsigned char, 4> mask{};
        if (!tls_->random_bytes(mask.data(), mask.size())) { failed_ = true; return false; }
        header.append(reinterpret_cast<const char*>(mask.data()), mask.size());
        std::string masked(payload);
        for (std::size_t i = 0; i < masked.size(); ++i) masked[i] ^= mask[i % mask.size()];
        if (!tls_->write_all(header) || !tls_->write_all(masked)) { failed_ = true; return false; }
        return true;
    }

    std::unique_ptr<TlsConnection> tls_;
    std::string pending_;
    std::optional<WsFrameOpcode> fragment_opcode_;
    std::string fragmented_;
    std::string close_payload_;
    bool failed_ = false;
};

} // namespace

MbedTlsTransport::MbedTlsTransport(std::string ca_bundle_path, core::Logger& logger)
    : ca_bundle_path_(std::move(ca_bundle_path)), logger_(logger) {}

HttpResponse MbedTlsTransport::post_json(std::string_view url, const core::Secret& bearer_token,
                                        std::string_view json_body) {
    const auto parsed = parse_url(url, "https://");
    if (!parsed) return {0, {}, "HTTPS URL required"};
    if (has_control(bearer_token.value())) return {0, {}, "Invalid bearer token"};
    TlsConnection tls;
    if (auto error = tls.connect(*parsed, ca_bundle_path_); !error.empty()) return {0, {}, std::move(error)};
    const auto request = "POST " + parsed->path + " HTTP/1.1\r\nHost: " + parsed->authority +
        "\r\nAuthorization: Bearer " + std::string(bearer_token.value()) +
        "\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: " + std::to_string(json_body.size()) +
        "\r\nConnection: close\r\n\r\n";
    if (!tls.write_all(request) || !tls.write_all(json_body)) return {0, {}, "Failed to send HTTPS request"};
    std::string pending;
    auto headers = read_headers(tls, pending);
    // Informational responses may precede the final HTTP response.
    for (int interim = 0; headers && headers->status >= 100 && headers->status < 200 && interim < 8; ++interim) {
        headers = read_headers(tls, pending);
    }
    if (!headers || headers->status < 200) return {0, {}, "Invalid HTTP response headers"};
    std::string body;
    if (!read_body(tls, *headers, pending, body)) return {headers->status, {}, "Invalid or incomplete HTTP response body"};
    return {headers->status, std::move(body), {}};
}

std::unique_ptr<IWebSocketSession> MbedTlsTransport::connect_websocket(std::string_view wss_url) {
    const auto url = parse_url(wss_url, "wss://");
    if (!url) return nullptr;
    auto tls = std::make_unique<TlsConnection>();
    if (const auto error = tls->connect(*url, ca_bundle_path_); !error.empty()) {
        logger_.warn("tls", error);
        return nullptr;
    }
    std::array<unsigned char, 16> nonce{};
    if (!tls->random_bytes(nonce.data(), nonce.size())) return nullptr;
    const auto key = base64(nonce.data(), nonce.size());
    if (key.empty()) return nullptr;
    const auto request = "GET " + url->path + " HTTP/1.1\r\nHost: " + url->authority +
        "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
        "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    if (!tls->write_all(request)) return nullptr;
    std::string pending;
    const auto headers = read_headers(*tls, pending);
    if (!headers || headers->status != 101) return nullptr;
    const auto upgrade = headers->fields.find("upgrade");
    const auto connection = headers->fields.find("connection");
    const auto accept = headers->fields.find("sec-websocket-accept");
    const auto challenge = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::array<unsigned char, 20> digest{};
    if (mbedtls_sha1(reinterpret_cast<const unsigned char*>(challenge.data()), challenge.size(), digest.data()) != 0 ||
        upgrade == headers->fields.end() || lower(upgrade->second) != "websocket" ||
        connection == headers->fields.end() || !contains_token(connection->second, "upgrade") ||
        accept == headers->fields.end() || accept->second != base64(digest.data(), digest.size()) ||
        headers->fields.contains("sec-websocket-extensions") || headers->fields.contains("sec-websocket-protocol")) {
        return nullptr;
    }
    return std::make_unique<WebSocketSession>(std::move(tls), std::move(pending));
}

} // namespace dot_station::bridge
