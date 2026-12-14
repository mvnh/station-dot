#include "router/uniproxy_proxy.hpp"
#include "router/uniproxy_protocol.hpp"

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
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace dot_station::router {
namespace {

using bridge::WsFrameOpcode;
using bridge::WsRecvResult;
using bridge::WsRecvStatus;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr auto io_timeout = 5s;
constexpr std::size_t max_headers = 64 * 1024;
constexpr std::size_t max_payload = 4 * 1024 * 1024;
constexpr std::size_t max_tts_pcm = 16 * 1024 * 1024;
constexpr std::size_t max_pending_tts = 32;
constexpr int read_timeout = -2;

bool safe_http_text(std::string_view text) {
    return std::none_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

std::string_view trim(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t");
    return begin == std::string_view::npos ? std::string_view{} :
        text.substr(begin, text.find_last_not_of(" \t") - begin + 1);
}

std::string lower(std::string_view text) {
    std::string result(text);
    for (char& c : result) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return result;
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

std::string base64(const unsigned char* bytes, std::size_t size) {
    std::array<unsigned char, 64> encoded{};
    std::size_t length = 0;
    if (mbedtls_base64_encode(encoded.data(), encoded.size(), &length, bytes, size) != 0) return {};
    return {reinterpret_cast<const char*>(encoded.data()), length};
}

std::string websocket_accept(std::string_view key) {
    const std::string challenge = std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::array<unsigned char, 20> digest{};
    if (mbedtls_sha1(reinterpret_cast<const unsigned char*>(challenge.data()), challenge.size(), digest.data()) != 0) return {};
    return base64(digest.data(), digest.size());
}

bool prepare_socket(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) return false;
#ifdef SO_NOSIGPIPE
    const int enabled = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0) return false;
#endif
    return true;
}

class SocketStream {
public:
    explicit SocketStream(int fd = -1, std::function<bool()> cancelled = {})
        : fd_(fd), cancelled_(std::move(cancelled)) {}
    virtual ~SocketStream() {
        close();
        if (fd_ >= 0) ::close(fd_);
    }
    SocketStream(const SocketStream&) = delete;
    SocketStream& operator=(const SocketStream&) = delete;

    virtual int read(char* bytes, std::size_t size) {
        const int ready = wait(POLLIN);
        if (ready <= 0) return ready == 0 ? read_timeout : -1;
        const auto count = ::recv(fd_, bytes, size, 0);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return read_timeout;
        return static_cast<int>(count);
    }

    virtual bool write_all(std::string_view bytes) {
        const auto deadline = Clock::now() + io_timeout;
        while (!bytes.empty() && !cancelled() && Clock::now() < deadline) {
#ifdef MSG_NOSIGNAL
            constexpr int flags = MSG_NOSIGNAL;
#else
            constexpr int flags = 0;
#endif
            const auto count = ::send(fd_, bytes.data(), bytes.size(), flags);
            if (count > 0) bytes.remove_prefix(static_cast<std::size_t>(count));
            else if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (wait(POLLOUT) < 0) return false;
            } else return false;
        }
        return bytes.empty();
    }

    virtual bool random_bytes(unsigned char*, std::size_t) { return false; }
    void close() {
        // Keep the descriptor allocated until both relay threads have joined.
        if (!closed_.exchange(true) && fd_ >= 0) ::shutdown(fd_, SHUT_RDWR);
    }

protected:
    bool cancelled() const { return closed_.load() || (cancelled_ && cancelled_()); }
    int wait(short events) const {
        if (cancelled()) return -1;
        pollfd descriptor{fd_, events, 0};
        const int result = ::poll(&descriptor, 1, 50);
        if (result < 0 && errno == EINTR) return 0;
        if (result < 0 || (descriptor.revents & POLLNVAL)) return -1;
        return result;
    }
    int fd_;

private:
    std::function<bool()> cancelled_;
    std::atomic<bool> closed_{false};
};

struct Url {
    std::string host;
    std::string authority;
    std::string port = "443";
    std::string path;
};

bool valid_path(std::string_view path) {
    return path.starts_with('/') && safe_http_text(path) && path.find_first_of(" #") == std::string_view::npos;
}

std::optional<Url> parse_wss_url(std::string_view text) {
    if (!text.starts_with("wss://") || !safe_http_text(text) || text.find_first_of(" #\\") != std::string_view::npos) {
        return std::nullopt;
    }
    text.remove_prefix(6);
    const auto end = text.find_first_of("/?");
    const auto authority = text.substr(0, end);
    if (authority.empty() || authority.find('@') != std::string_view::npos) return std::nullopt;
    Url url;
    url.authority = authority;
    url.path = end == std::string_view::npos ? "/" : (text[end] == '?' ? "/" : "") + std::string(text.substr(end));
    std::string_view suffix;
    if (authority.front() == '[') {
        const auto bracket = authority.find(']');
        if (bracket == std::string_view::npos) return std::nullopt;
        url.host = authority.substr(1, bracket - 1);
        suffix = authority.substr(bracket + 1);
    } else {
        const auto colon = authority.find(':');
        url.host = authority.substr(0, colon);
        if (url.host.find_first_of("[]") != std::string::npos) return std::nullopt;
        if (colon != std::string_view::npos) suffix = authority.substr(colon);
    }
    if (url.host.empty()) return std::nullopt;
    if (!suffix.empty()) {
        if (!suffix.starts_with(':')) return std::nullopt;
        suffix.remove_prefix(1);
        unsigned port = 0;
        const auto [last, error] = std::from_chars(suffix.data(), suffix.data() + suffix.size(), port);
        if (suffix.empty() || error != std::errc{} || last != suffix.data() + suffix.size() || port == 0 || port > 65535) {
            return std::nullopt;
        }
        url.port = suffix;
    }
    return url;
}

class TlsStream final : public SocketStream {
public:
    TlsStream() {
        mbedtls_ssl_init(&ssl_);
        mbedtls_ssl_config_init(&config_);
        mbedtls_x509_crt_init(&ca_);
        mbedtls_entropy_init(&entropy_);
        mbedtls_ctr_drbg_init(&random_);
    }
    ~TlsStream() override {
        close();
        mbedtls_ssl_free(&ssl_);
        mbedtls_ssl_config_free(&config_);
        mbedtls_x509_crt_free(&ca_);
        mbedtls_ctr_drbg_free(&random_);
        mbedtls_entropy_free(&entropy_);
    }

    bool connect(const Url& url, const std::string& ca_path) {
        // Read the existing bundle only; an absent, unreadable or malformed bundle fails closed.
        if (ca_path.empty() || mbedtls_x509_crt_parse_file(&ca_, ca_path.c_str()) != 0) return false;
        constexpr unsigned char personalization[] = "dot-station-uniproxy";
        if (mbedtls_ctr_drbg_seed(&random_, mbedtls_entropy_func, &entropy_, personalization,
                                 sizeof(personalization) - 1) != 0 ||
            mbedtls_ssl_config_defaults(&config_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                         MBEDTLS_SSL_PRESET_DEFAULT) != 0) return false;
        mbedtls_ssl_conf_authmode(&config_, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&config_, &ca_, nullptr);
        mbedtls_ssl_conf_rng(&config_, mbedtls_ctr_drbg_random, &random_);
        if (mbedtls_ssl_setup(&ssl_, &config_) != 0 || mbedtls_ssl_set_hostname(&ssl_, url.host.c_str()) != 0) return false;
        if (!connect_socket(url)) return false;
        mbedtls_ssl_set_bio(&ssl_, this, bio_send, bio_recv, nullptr);
        const auto deadline = Clock::now() + io_timeout;
        int result;
        do {
            result = mbedtls_ssl_handshake(&ssl_);
            if (result == 0) return mbedtls_ssl_get_verify_result(&ssl_) == 0;
            if (result != MBEDTLS_ERR_SSL_WANT_READ && result != MBEDTLS_ERR_SSL_WANT_WRITE) return false;
            if (wait(result == MBEDTLS_ERR_SSL_WANT_READ ? POLLIN : POLLOUT) < 0) return false;
        } while (Clock::now() < deadline);
        return false;
    }

    int read(char* bytes, std::size_t size) override {
        if (cancelled()) return -1;
        int count;
        {
            std::lock_guard lock(tls_mutex_);
            count = mbedtls_ssl_read(&ssl_, reinterpret_cast<unsigned char*>(bytes), size);
        }
        if (count == MBEDTLS_ERR_SSL_WANT_READ || count == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (wait(count == MBEDTLS_ERR_SSL_WANT_READ ? POLLIN : POLLOUT) < 0) return -1;
            return read_timeout;
        }
        return count == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY ? 0 : count;
    }

    bool write_all(std::string_view bytes) override {
        const auto deadline = Clock::now() + io_timeout;
        while (!bytes.empty() && !cancelled() && Clock::now() < deadline) {
            int count;
            {
                std::lock_guard lock(tls_mutex_);
                count = mbedtls_ssl_write(&ssl_, reinterpret_cast<const unsigned char*>(bytes.data()),
                                           std::min(bytes.size(), std::size_t{16384}));
            }
            if (count > 0) bytes.remove_prefix(static_cast<std::size_t>(count));
            else if (count == MBEDTLS_ERR_SSL_WANT_READ || count == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (wait(count == MBEDTLS_ERR_SSL_WANT_READ ? POLLIN : POLLOUT) < 0) return false;
            } else return false;
        }
        return bytes.empty();
    }

    bool random_bytes(unsigned char* bytes, std::size_t size) override {
        std::lock_guard lock(tls_mutex_);
        return mbedtls_ctr_drbg_random(&random_, bytes, size) == 0;
    }

private:
    static int bio_send(void* context, const unsigned char* bytes, std::size_t size) {
        const auto* self = static_cast<TlsStream*>(context);
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const auto count = ::send(self->fd_, bytes, size, flags);
        if (count >= 0) return static_cast<int>(count);
        return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
    }
    static int bio_recv(void* context, unsigned char* bytes, std::size_t size) {
        const auto count = ::recv(static_cast<TlsStream*>(context)->fd_, bytes, size, 0);
        if (count >= 0) return static_cast<int>(count);
        return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
    }
    bool connect_socket(const Url& url) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* addresses = nullptr;
        if (::getaddrinfo(url.host.c_str(), url.port.c_str(), &hints, &addresses) != 0) return false;
        const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> owner(addresses, freeaddrinfo);
        const auto deadline = Clock::now() + io_timeout;
        for (auto* address = addresses; address && Clock::now() < deadline; address = address->ai_next) {
            fd_ = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
            if (fd_ < 0) continue;
            bool connected = false;
            if (prepare_socket(fd_)) {
                connected = ::connect(fd_, address->ai_addr, address->ai_addrlen) == 0;
                if (!connected && errno == EINPROGRESS) {
                    int ready;
                    do { ready = wait(POLLOUT); } while (ready == 0 && Clock::now() < deadline);
                    int error = 0;
                    socklen_t size = sizeof(error);
                    connected = ready > 0 && ::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0;
                }
            }
            if (connected) return true;
            ::close(fd_);
            fd_ = -1;
        }
        return false;
    }

    // mbedTLS contexts are not safe for simultaneous read/write calls.
    std::mutex tls_mutex_;
    mbedtls_ssl_context ssl_;
    mbedtls_ssl_config config_;
    mbedtls_x509_crt ca_;
    mbedtls_entropy_context entropy_;
    mbedtls_ctr_drbg_context random_;
};

struct Headers {
    std::string first_line;
    std::map<std::string, std::string> fields;
};

std::optional<Headers> read_headers(SocketStream& stream, std::string& pending) {
    const auto deadline = Clock::now() + io_timeout;
    std::size_t end;
    while ((end = pending.find("\r\n\r\n")) == std::string::npos) {
        if (pending.size() > max_headers || Clock::now() >= deadline) return std::nullopt;
        std::array<char, 4096> bytes{};
        const int count = stream.read(bytes.data(), bytes.size());
        if (count == read_timeout) continue;
        if (count <= 0) return std::nullopt;
        pending.append(bytes.data(), static_cast<std::size_t>(count));
    }
    if (end > max_headers) return std::nullopt;
    std::string_view remaining(pending.data(), end + 2);
    const auto first_end = remaining.find("\r\n");
    Headers result{std::string(remaining.substr(0, first_end)), {}};
    if (!safe_http_text(result.first_line)) return std::nullopt;
    remaining.remove_prefix(first_end + 2);
    while (!remaining.empty()) {
        const auto line_end = remaining.find("\r\n");
        const auto line = remaining.substr(0, line_end);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0 ||
            line.substr(0, colon).find_first_not_of("!#$%&'*+-.^_`|~0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") !=
                std::string_view::npos) return std::nullopt;
        const auto value = trim(line.substr(colon + 1));
        if (!safe_http_text(value) || !result.fields.emplace(lower(line.substr(0, colon)), value).second) return std::nullopt;
        remaining.remove_prefix(line_end + 2);
    }
    pending.erase(0, end + 4);
    return result;
}

unsigned opcode_value(WsFrameOpcode opcode) {
    switch (opcode) {
    case WsFrameOpcode::Text: return 1;
    case WsFrameOpcode::Binary: return 2;
    case WsFrameOpcode::Close: return 8;
    case WsFrameOpcode::Ping: return 9;
    case WsFrameOpcode::Pong: return 10;
    }
    return 0;
}

class WebSocketLink final : public IProxyWsLink {
public:
    WebSocketLink(std::unique_ptr<SocketStream> stream, bool client_side, std::string pending)
        : stream_(std::move(stream)), client_side_(client_side), pending_(std::move(pending)) {}

    bool send_frame(const ProxyFrame& frame) override {
        const unsigned opcode = opcode_value(frame.opcode);
        const auto size = static_cast<std::uint64_t>(frame.payload.size());
        if (opcode == 0 || size > max_payload || (opcode >= 8 && size > 125) || (opcode == 8 && size == 1)) return false;
        std::string wire(1, static_cast<char>(0x80 | opcode));
        const unsigned mask_bit = client_side_ ? 0x80 : 0;
        if (size < 126) wire += static_cast<char>(mask_bit | size);
        else {
            const unsigned bytes = size <= 65535 ? 2 : 8;
            wire += static_cast<char>(mask_bit | (bytes == 2 ? 126 : 127));
            for (unsigned i = bytes; i > 0; --i) wire += static_cast<char>(size >> ((i - 1) * 8));
        }
        std::array<unsigned char, 4> mask{};
        if (client_side_) {
            if (!stream_->random_bytes(mask.data(), mask.size())) return false;
            wire.append(reinterpret_cast<const char*>(mask.data()), mask.size());
        }
        const auto offset = wire.size();
        wire += frame.payload;
        if (client_side_) for (std::size_t i = 0; i < frame.payload.size(); ++i) wire[offset + i] ^= mask[i % mask.size()];
        return stream_->write_all(wire);
    }

    WsRecvResult recv_frame() override {
        for (;;) {
            if (pending_.size() >= 2) {
                const auto first = static_cast<unsigned char>(pending_[0]);
                const auto second = static_cast<unsigned char>(pending_[1]);
                const unsigned opcode = first & 0x0f;
                const bool fin = (first & 0x80) != 0;
                const bool control = opcode >= 8;
                const bool masked = (second & 0x80) != 0;
                const unsigned short_length = second & 0x7f;
                if ((first & 0x70) != 0 || masked == client_side_ ||
                    (opcode != 0 && opcode != 1 && opcode != 2 && opcode != 8 && opcode != 9 && opcode != 10) ||
                    (control && (!fin || short_length > 125))) return {};
                const std::size_t length_end = short_length == 127 ? 10 : short_length == 126 ? 4 : 2;
                const std::size_t header_size = length_end + (masked ? 4 : 0);
                if (pending_.size() >= header_size) {
                    std::uint64_t length = short_length;
                    if (short_length >= 126) {
                        length = 0;
                        for (std::size_t i = 2; i < length_end; ++i) length = (length << 8) | static_cast<unsigned char>(pending_[i]);
                        if ((short_length == 126 && length < 126) || (short_length == 127 && length < 65536)) return {};
                    }
                    if (length > max_payload || (!control && length > max_payload - fragmented_.size()) ||
                        (opcode == 0 && !fragment_opcode_) || ((opcode == 1 || opcode == 2) && fragment_opcode_)) return {};
                    if (pending_.size() >= header_size + length) {
                        std::string payload = pending_.substr(header_size, static_cast<std::size_t>(length));
                        if (masked) for (std::size_t i = 0; i < payload.size(); ++i) {
                            payload[i] ^= static_cast<unsigned char>(pending_[length_end + i % 4]);
                        }
                        pending_.erase(0, header_size + static_cast<std::size_t>(length));
                        if (opcode == 8) {
                            if (payload.size() == 1) return {};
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
            if (pending_.size() >= max_payload + 14) return {};
            std::array<char, 4096> bytes{};
            const int count = stream_->read(bytes.data(), std::min(bytes.size(), max_payload + 14 - pending_.size()));
            if (count == read_timeout) return {WsRecvStatus::Timeout, {}};
            if (count <= 0) return {};
            pending_.append(bytes.data(), static_cast<std::size_t>(count));
        }
    }

    void close() override { stream_->close(); }

private:
    std::unique_ptr<SocketStream> stream_;
    bool client_side_;
    std::string pending_;
    std::optional<WsFrameOpcode> fragment_opcode_;
    std::string fragmented_;
};

std::optional<std::string> client_request_path(const Headers& headers) {
    const std::string_view line(headers.first_line);
    if (!line.starts_with("GET ") || !line.ends_with(" HTTP/1.1")) return std::nullopt;
    const auto path = line.substr(4, line.size() - 4 - 9);
    if (!valid_path(path)) return std::nullopt;
    const auto& fields = headers.fields;
    if (!fields.contains("host") || !fields.contains("upgrade") || lower(fields.at("upgrade")) != "websocket" ||
        !fields.contains("connection") || !contains_token(fields.at("connection"), "upgrade") ||
        !fields.contains("sec-websocket-version") || fields.at("sec-websocket-version") != "13" ||
        !fields.contains("sec-websocket-key")) return std::nullopt;
    const auto& key = fields.at("sec-websocket-key");
    std::array<unsigned char, 32> nonce{};
    std::size_t size = 0;
    if (key.size() != 24 || mbedtls_base64_decode(nonce.data(), nonce.size(), &size,
        reinterpret_cast<const unsigned char*>(key.data()), key.size()) != 0 || size != 16) return std::nullopt;
    return std::string(path);
}

} // namespace

struct UniproxyProxy::Impl {
    std::uint16_t listen_port;
    std::atomic<std::uint16_t> port{0};
    IntentRouter& router;
    core::Logger& logger;
    UpstreamDialer dialer;
    UtteranceCallback on_utterance;
    bool suppress_dot_responses;
    BusyCheck is_busy;
    FollowUpCheck is_in_follow_up;
    AwaitingDotCheck is_awaiting_dot;
    HasUnreadCheck has_unread;
    AliceActivityCallback on_alice_activity;
    std::atomic<bool> stopped{false};
    std::mutex listener_mutex;
    int listener = -1;
    // The session owner clears this pointer under the same lock before destroying it.
    std::mutex upstream_send_mutex_;
    IProxyWsLink* active_upstream_ = nullptr;
    struct PendingTts {
        std::optional<std::uint32_t> stream_id;
        std::string pcm_bytes;
        Clock::time_point last_activity;
        bool has_audio = false;
        bool done = false;
        std::string error;
    };
    std::mutex tts_mutex_;
    std::condition_variable tts_cv_;
    std::map<std::string, std::shared_ptr<PendingTts>> pending_tts_;

    Impl(std::uint16_t listen_port, IntentRouter& router, core::Logger& logger,
         UpstreamDialer dialer, UtteranceCallback on_utterance, bool suppress_dot_responses, BusyCheck is_busy,
         FollowUpCheck is_in_follow_up, AwaitingDotCheck is_awaiting_dot, HasUnreadCheck has_unread,
         AliceActivityCallback on_alice_activity)
        : listen_port(listen_port), router(router), logger(logger), dialer(std::move(dialer)),
          on_utterance(std::move(on_utterance)), suppress_dot_responses(suppress_dot_responses),
          is_busy(std::move(is_busy)), is_in_follow_up(std::move(is_in_follow_up)),
          is_awaiting_dot(std::move(is_awaiting_dot)), has_unread(std::move(has_unread)),
          on_alice_activity(std::move(on_alice_activity)) {}

    ~Impl() { if (listener >= 0) ::close(listener); }

    void notify_alice_activity() {
        try {
            if (on_alice_activity) on_alice_activity();
        } catch (...) {
            logger.warn("proxy", "Alice activity observer failed; continuing relay");
        }
    }

    bool send_upstream(const ProxyFrame& frame) {
        std::lock_guard lock(upstream_send_mutex_);
        return active_upstream_ && !stopped.load() && active_upstream_->send_frame(frame);
    }

    void close_upstream() {
        std::lock_guard send_lock(upstream_send_mutex_);
        auto* upstream = std::exchange(active_upstream_, nullptr);
        {
            std::lock_guard lock(tts_mutex_);
            for (auto& [id, pending] : pending_tts_) {
                if (!pending->done) {
                    pending->error = "Uniproxy session closed";
                    pending->done = true;
                }
                std::string{}.swap(pending->pcm_bytes);
            }
        }
        tts_cv_.notify_all();
        if (upstream) upstream->close();
    }

    voice::TtsResult synthesize_tts(std::string_view text, std::string_view voice, int timeout_ms, int chunk_idle_ms) {
        if (timeout_ms <= 0) return {false, {}, "Uniproxy TTS timeout must be positive"};
        auto pending = std::make_shared<PendingTts>();
        const auto message_id = generate_uuid_v4();
        {
            std::lock_guard send_lock(upstream_send_mutex_);
            if (!active_upstream_ || stopped.load()) return {false, {}, "No active Uniproxy session"};
            const ProxyFrame request{WsFrameOpcode::Text, build_tts_generate_event(message_id, text, voice, 48000)};
            {
                std::lock_guard lock(tts_mutex_);
                if (pending_tts_.size() >= max_pending_tts) return {false, {}, "Too many pending Uniproxy TTS requests"};
                pending_tts_.emplace(message_id, pending);
            }
            bool sent = false;
            try { sent = active_upstream_->send_frame(request); }
            catch (...) { /* Report a failed send through the normal TTS fallback path. */ }
            if (!sent) {
                std::lock_guard lock(tts_mutex_);
                pending->error = "Unable to send Uniproxy TTS request";
                pending->done = true;
            } else {
                logger.info("tts", "Sent TTS.Generate messageId=" + message_id + " voice=" + std::string(voice) +
                            " bytes=" + std::to_string(request.payload.size()));
            }
        }
        std::unique_lock lock(tts_mutex_);
        const auto total_deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!pending->done) {
            if (pending->has_audio) {
                const auto idle_deadline = pending->last_activity + std::chrono::milliseconds(std::max(50, chunk_idle_ms));
                if (Clock::now() >= idle_deadline) {
                    pending->done = true;
                    break;
                }
                if (Clock::now() >= total_deadline) break;
                tts_cv_.wait_until(lock, std::min(total_deadline, idle_deadline));
            } else {
                if (Clock::now() >= total_deadline) break;
                tts_cv_.wait_until(lock, total_deadline);
            }
        }
        if (!pending->done) {
            pending->error = "Uniproxy TTS timed out";
            pending->done = true;
            std::string{}.swap(pending->pcm_bytes);
        }
        // Failed requests remain tracked until streamcontrol/disconnect, so late audio cannot leak to maind.
        if (!pending->error.empty()) return {false, {}, pending->error};
        if (pending->pcm_bytes.empty()) return {false, {}, "Uniproxy TTS returned no audio"};
        logger.info("tts", "Completed messageId=" + message_id + " pcm_bytes=" + std::to_string(pending->pcm_bytes.size()));
        auto pcm_bytes = std::move(pending->pcm_bytes);
        lock.unlock();
        return {true, wrap_pcm16_as_wav(pcm_bytes, 48000, 1), {}};
    }

    bool intercept_tts(const bridge::WsFrame& frame, const UniproxyDirectiveInfo* info = nullptr) {
        std::lock_guard lock(tts_mutex_);
        if (frame.opcode == WsFrameOpcode::Text && info) {
            if (!info->ref_message_id.empty()) {
                const auto found = pending_tts_.find(info->ref_message_id);
                if (found != pending_tts_.end()) {
                    const auto& pending = found->second;
                    if (info->has_stream_id) {
                        pending->stream_id = info->stream_id;
                        logger.info("tts", "Bound streamId=" + std::to_string(info->stream_id) +
                                    " for messageId=" + found->first);
                    } else if (info->ns == "System") {
                        logger.warn("tts", "Uniproxy error directive ns=" + info->ns + " name=" + info->name +
                                    " payload=" + frame.payload.substr(0, 256));
                        pending->error = info->ns + "." + info->name;
                        pending->done = true;
                        tts_cv_.notify_all();
                    } else {
                        logger.debug("tts", "Directive ns=" + info->ns + " name=" + info->name + " for synthetic TTS");
                    }
                    if (info->ns == "TTS" && pending->has_audio && !pending->done) {
                        pending->last_activity = Clock::now();
                        tts_cv_.notify_all();
                    }
                    return true;
                }
            }
            if (info->ns == "TTS" && info->has_stream_id) {
                for (auto& [id, pending] : pending_tts_) {
                    if (pending->stream_id != info->stream_id) continue;
                    if (pending->has_audio && !pending->done) {
                        pending->last_activity = Clock::now();
                        tts_cv_.notify_all();
                    }
                    return true;
                }
            }
            if (info->is_stream_control && info->has_stream_id) {
                for (auto it = pending_tts_.begin(); it != pending_tts_.end(); ++it) {
                    if (it->second->stream_id == info->stream_id) {
                        it->second->done = true;
                        pending_tts_.erase(it);
                        tts_cv_.notify_all();
                        return true;
                    }
                }
            }
            if (!pending_tts_.empty()) {
                logger.debug("proxy", "upstream directive ns=" + info->ns + " name=" + info->name +
                             " ref=" + info->ref_message_id);
            }
        } else if (frame.opcode == WsFrameOpcode::Binary && frame.payload.size() >= 4) {
            std::uint32_t stream_id = 0;
            for (std::size_t i = 0; i < 4; ++i) {
                stream_id = (stream_id << 8) | static_cast<unsigned char>(frame.payload[i]);
            }
            for (auto& [id, pending] : pending_tts_) {
                if (pending->stream_id != stream_id) continue;
                if (!pending->done) {
                    const auto pcm = std::string_view(frame.payload).substr(4);
                    if (pcm.size() > max_tts_pcm - pending->pcm_bytes.size()) {
                        pending->error = "Uniproxy TTS audio exceeds 16 MiB";
                        pending->done = true;
                        std::string{}.swap(pending->pcm_bytes);
                        tts_cv_.notify_all();
                    } else {
                        pending->pcm_bytes += pcm;
                        pending->has_audio = true;
                        pending->last_activity = Clock::now();
                        tts_cv_.notify_all();
                    }
                }
                return true;
            }
        }
        return false;
    }

    bool should_suppress(const bridge::WsFrame& frame, SuppressionTracker& tracker) {
        try {
            if (frame.opcode == WsFrameOpcode::Binary) {
                if (intercept_tts(frame)) return true;
                if (suppress_dot_responses && tracker.should_suppress_binary(frame.payload)) {
                    logger.debug("proxy", "suppressed binary TTS bytes=" + std::to_string(frame.payload.size()));
                    return true;
                }
                logger.debug("proxy", "binary frame bytes=" + std::to_string(frame.payload.size()));
                notify_alice_activity();
            } else if (frame.opcode == WsFrameOpcode::Text) {
                const auto info = parse_uniproxy_directive(frame.payload);
                if (intercept_tts(frame, info ? &*info : nullptr)) return true;
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now().time_since_epoch()).count();
                if (info && info->final_asr_utterance) {
                    if (suppress_dot_responses && is_busy && is_busy()) {
                        logger.info("proxy", "Busy with Dot; suppressing wake-word utterance=" + *info->final_asr_utterance);
                        tracker.suppress_ref(info->ref_message_id, now_ms, 5000);
                        return false; // maind still needs ASR.Result to leave listening cleanly.
                    }
                    const bool in_follow_up = is_in_follow_up && is_in_follow_up();
                    const bool awaiting_dot = is_awaiting_dot && is_awaiting_dot();
                    const bool unread = has_unread && has_unread();
                    const auto decision = router.route(*info->final_asr_utterance, in_follow_up, awaiting_dot, unread);
                    logger.info("proxy", std::string("route=") + (decision.target == RouteTarget::Dot ? "Dot" : "Alice") +
                                " utterance=" + *info->final_asr_utterance + " forwarded_text=" + decision.forwarded_text +
                                " reason=" + decision.reason);
                    if (suppress_dot_responses && (decision.target == RouteTarget::Dot || decision.silent_close)) {
                        tracker.suppress_ref(info->ref_message_id, now_ms, 5000);
                    }
                    try {
                        if (on_utterance) on_utterance(decision);
                    } catch (...) {
                        logger.warn("proxy", "utterance observer failed; continuing relay");
                    }
                }
                if (suppress_dot_responses && info && tracker.should_suppress_text(*info, now_ms)) {
                    logger.debug("proxy", "suppressed directive ns=" + info->ns + " name=" + info->name);
                    return true;
                }
                if (info && ((info->ns == "System" && info->name == "InputStartAck") ||
                             (info->ns == "TTS" && info->name == "Speak"))) {
                    notify_alice_activity();
                }
            }
        } catch (...) {
            logger.warn("proxy", "directive inspection failed; continuing relay");
        }
        return false;
    }

    void serve(int fd, const std::atomic<bool>& stop_requested) {
        const auto cancelled = [&] { return stopped.load() || stop_requested.load(); };
        auto stream = std::make_unique<SocketStream>(fd, cancelled);
        if (!prepare_socket(fd)) return;
        std::string pending;
        const auto headers = read_headers(*stream, pending);
        const auto path = headers ? client_request_path(*headers) : std::nullopt;
        if (!path || cancelled()) return;
        auto upstream = dialer(*path);
        if (!upstream) {
            stream->write_all("HTTP/1.1 502 Bad Gateway\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
            logger.warn("proxy", "upstream connection failed");
            return;
        }
        std::string response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
            websocket_accept(headers->fields.at("sec-websocket-key")) + "\r\n";
        if (const auto protocol = headers->fields.find("sec-websocket-protocol"); protocol != headers->fields.end()) {
            const auto selected = trim(std::string_view(protocol->second).substr(0, protocol->second.find(',')));
            if (selected.empty() || selected.find_first_not_of("!#$%&'*+-.^_`|~0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") !=
                std::string_view::npos) { upstream->close(); return; }
            response += "Sec-WebSocket-Protocol: " + std::string(selected) + "\r\n";
        }
        {
            std::lock_guard lock(upstream_send_mutex_);
            if (cancelled() || !stream->write_all(response + "\r\n")) { upstream->close(); return; }
            active_upstream_ = upstream.get();
        }
        struct SessionGuard {
            Impl& owner;
            ~SessionGuard() {
                owner.close_upstream();
                // Keep failed refs/streams interceptable until both relay threads have stopped.
                std::lock_guard lock(owner.tts_mutex_);
                owner.pending_tts_.clear();
            }
        } session_guard{*this};
        WebSocketLink client(std::move(stream), false, std::move(pending));
        std::atomic<bool> finished{false};
        SuppressionTracker tracker;
        auto relay = [&](IProxyWsLink& source, IProxyWsLink& destination, bool from_upstream) {
            try {
                while (!finished.load() && !cancelled()) {
                    auto result = source.recv_frame();
                    if (result.status == WsRecvStatus::Timeout) continue;
                    if (result.status != WsRecvStatus::Frame) break;
                    const auto& frame = result.frame;
                    if (from_upstream && should_suppress(frame, tracker)) continue;
                    if (!from_upstream && frame.opcode == WsFrameOpcode::Text &&
                        (frame.payload.find("\"VoiceInput\"") != std::string::npos ||
                         frame.payload.find("\"Recognize\"") != std::string::npos)) {
                        notify_alice_activity();
                    }
                    const ProxyFrame outgoing_frame{frame.opcode, frame.payload};
                    if (from_upstream ? !destination.send_frame(outgoing_frame) : !send_upstream(outgoing_frame)) break;
                    if (frame.opcode == WsFrameOpcode::Close) break;
                }
            } catch (...) {
                logger.warn("proxy", "WebSocket relay failed");
            }
            finished.store(true);
        };
        std::thread outgoing;
        std::thread incoming;
        try {
            outgoing = std::thread([&] { relay(client, *upstream, false); });
            incoming = std::thread([&] { relay(*upstream, client, true); });
            while (!finished.load() && !cancelled()) std::this_thread::sleep_for(10ms);
        } catch (...) {
            finished.store(true);
        }
        finished.store(true);
        client.close();
        close_upstream();
        if (outgoing.joinable()) outgoing.join();
        if (incoming.joinable()) incoming.join();
    }
};

UniproxyProxy::UniproxyProxy(std::uint16_t listen_port, IntentRouter& router, core::Logger& logger,
                             UpstreamDialer upstream_dialer, UtteranceCallback on_utterance,
                             bool suppress_dot_responses, BusyCheck is_busy, FollowUpCheck is_in_follow_up,
                             AwaitingDotCheck is_awaiting_dot, HasUnreadCheck has_unread,
                             AliceActivityCallback on_alice_activity)
    : impl_(std::make_unique<Impl>(listen_port, router, logger, std::move(upstream_dialer),
                                   std::move(on_utterance), suppress_dot_responses, std::move(is_busy),
                                   std::move(is_in_follow_up), std::move(is_awaiting_dot), std::move(has_unread),
                                   std::move(on_alice_activity))) {}

UniproxyProxy::~UniproxyProxy() { stop(); }

bool UniproxyProxy::start() {
    std::lock_guard lock(impl_->listener_mutex);
    if (impl_->listener >= 0) return !impl_->stopped.load();
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(impl_->listen_port);
    socklen_t size = sizeof(address);
    const int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (!prepare_socket(fd) || ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(fd, 8) != 0 || ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) != 0) {
        const int error = errno;
        ::close(fd);
        impl_->logger.error("proxy", std::string("unable to bind loopback WebSocket listener: ") + std::strerror(error));
        return false;
    }
    impl_->listener = fd;
    impl_->port.store(ntohs(address.sin_port));
    impl_->stopped.store(false);
    impl_->logger.info("proxy", "listening on 127.0.0.1:" + std::to_string(bound_port()));
    return true;
}

std::uint16_t UniproxyProxy::bound_port() const noexcept { return impl_->port.load(); }

voice::TtsResult UniproxyProxy::synthesize_tts(std::string_view text, std::string_view voice, int timeout_ms, int chunk_idle_ms) {
    return impl_->synthesize_tts(text, voice, timeout_ms, chunk_idle_ms);
}

void UniproxyProxy::run(const std::atomic<bool>& stop_requested) {
    int listener;
    {
        std::lock_guard lock(impl_->listener_mutex);
        listener = impl_->listener;
    }
    if (listener < 0) return;
    while (!impl_->stopped.load() && !stop_requested.load()) {
        pollfd descriptor{listener, POLLIN, 0};
        const int ready = ::poll(&descriptor, 1, 50);
        if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
        if (ready < 0 || !(descriptor.revents & POLLIN)) break;
        const int fd = ::accept(listener, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        try { impl_->serve(fd, stop_requested); }
        catch (...) { impl_->logger.warn("proxy", "client session failed"); }
    }
    std::lock_guard lock(impl_->listener_mutex);
    ::close(impl_->listener);
    impl_->listener = -1;
}

void UniproxyProxy::stop() {
    impl_->stopped.store(true);
    impl_->close_upstream();
    std::lock_guard lock(impl_->listener_mutex);
    if (impl_->listener >= 0) ::shutdown(impl_->listener, SHUT_RDWR);
}

UpstreamDialer make_mbedtls_upstream_dialer(std::string upstream_wss_url, std::string ca_bundle_path,
                                           core::Logger& logger) {
    return [url = parse_wss_url(upstream_wss_url), ca_path = std::move(ca_bundle_path), &logger]
        (std::string_view request_path) -> std::unique_ptr<IProxyWsLink> {
        if (!url || (!request_path.empty() && !valid_path(request_path))) {
            logger.warn("proxy", "invalid upstream WSS URL or request path");
            return nullptr;
        }
        auto tls = std::make_unique<TlsStream>();
        if (!tls->connect(*url, ca_path)) {
            logger.warn("proxy", "verified upstream TLS connection failed");
            return nullptr;
        }
        std::array<unsigned char, 16> nonce{};
        if (!tls->random_bytes(nonce.data(), nonce.size())) return nullptr;
        const auto key = base64(nonce.data(), nonce.size());
        const auto path = request_path.empty() ? std::string_view(url->path) : request_path;
        const auto request = "GET " + std::string(path) + " HTTP/1.1\r\nHost: " + url->authority +
            "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
            "\r\nSec-WebSocket-Version: 13\r\n\r\n";
        if (key.empty() || !tls->write_all(request)) return nullptr;
        std::string pending;
        const auto headers = read_headers(*tls, pending);
        if (!headers || (headers->first_line != "HTTP/1.1 101" && !headers->first_line.starts_with("HTTP/1.1 101 "))) return nullptr;
        const auto& fields = headers->fields;
        if (!fields.contains("upgrade") || lower(fields.at("upgrade")) != "websocket" ||
            !fields.contains("connection") || !contains_token(fields.at("connection"), "upgrade") ||
            !fields.contains("sec-websocket-accept") || fields.at("sec-websocket-accept") != websocket_accept(key) ||
            fields.contains("sec-websocket-extensions") || fields.contains("sec-websocket-protocol")) return nullptr;
        return std::make_unique<WebSocketLink>(std::move(tls), true, std::move(pending));
    };
}

} // namespace dot_station::router
