#include "voice/http_speech_client.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cstdint>
#include <fcntl.h>
#include <memory>
#include <netdb.h>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <utility>

namespace dot_station::voice {
namespace {

constexpr std::size_t max_body_size = 16 * 1024 * 1024;
constexpr std::size_t max_header_size = 64 * 1024;

class Socket {
public:
    explicit Socket(int fd) : fd_(fd) {}
    ~Socket() { if (fd_ >= 0) ::close(fd_); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    int get() const { return fd_; }
private:
    int fd_;
};

bool has_control(std::string_view value) {
    return std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

std::string lower(std::string_view value) {
    std::string result(value);
    for (auto& c : result) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return result;
}

std::string_view trim(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    return value;
}

std::optional<std::size_t> number(std::string_view value, int base = 10) {
    std::size_t result = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result, base);
    if (value.empty() || error != std::errc{} || end != value.data() + value.size()) return std::nullopt;
    return result;
}

bool connect_socket(int fd, const sockaddr* address, socklen_t size, int timeout_ms) {
    const auto flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    if (::connect(fd, address, size) < 0) {
        if (errno != EINPROGRESS && errno != EINTR) return false;
        pollfd pending{fd, POLLOUT, 0};
        int ready;
        do { ready = ::poll(&pending, 1, timeout_ms); } while (ready < 0 && errno == EINTR);
        int error = 0;
        socklen_t length = sizeof(error);
        if (ready <= 0 || ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0 || error != 0) return false;
    }
    return ::fcntl(fd, F_SETFL, flags) == 0;
}

bool send_all(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const auto sent = ::send(fd, bytes.data(), bytes.size(), flags);
        if (sent > 0) bytes.remove_prefix(static_cast<std::size_t>(sent));
        else if (sent < 0 && errno == EINTR) continue;
        else return false;
    }
    return true;
}

// Keep only a small receive buffer; framing and decoded-body limits are independent.
class Reader {
public:
    explicit Reader(int fd) : fd_(fd) {}

    bool line(std::string& result, std::size_t limit = max_header_size) {
        for (;;) {
            const auto end = buffered_.find("\r\n");
            if (end != std::string::npos) {
                if (end > limit) return false;
                result = buffered_.substr(0, end);
                buffered_.erase(0, end + 2);
                return true;
            }
            if (buffered_.size() > limit + 1 || receive() <= 0) return false;
        }
    }

    bool append(std::string& body, std::size_t count) {
        if (count > max_body_size - body.size()) return false;
        while (count > 0) {
            if (buffered_.empty() && receive() <= 0) return false;
            const auto take = std::min(count, buffered_.size());
            body.append(buffered_, 0, take);
            buffered_.erase(0, take);
            count -= take;
        }
        return true;
    }

    bool until_close(std::string& body) {
        for (;;) {
            if (!append(body, buffered_.size())) return false;
            const auto received = receive();
            if (received == 0) return true;
            if (received < 0) return false;
        }
    }

private:
    ssize_t receive() {
        std::array<char, 8192> bytes;
        ssize_t received;
        do { received = ::recv(fd_, bytes.data(), bytes.size(), 0); } while (received < 0 && errno == EINTR);
        if (received > 0) buffered_.append(bytes.data(), static_cast<std::size_t>(received));
        return received;
    }
    int fd_;
    std::string buffered_;
};

} // namespace

HttpSpeechClient::HttpSpeechClient(std::string base_url, core::Logger& logger, int timeout_ms)
    : logger_(logger), timeout_ms_(timeout_ms) {
    config_error_ = "Invalid speech server URL or timeout";
    if (timeout_ms <= 0 || has_control(base_url) || !base_url.starts_with("http://")) return;
    auto authority = std::string_view(base_url).substr(7);
    while (authority.ends_with('/')) authority.remove_suffix(1);
    if (authority.empty() || authority.find_first_of(" /?#@\\") != std::string_view::npos) return;
    std::string_view host;
    std::string_view port;
    if (authority.front() == '[') {
        const auto bracket = authority.find(']');
        if (bracket == std::string_view::npos) return;
        host = authority.substr(1, bracket - 1);
        const auto suffix = authority.substr(bracket + 1);
        if (!suffix.empty()) {
            if (suffix.front() != ':' || suffix.size() == 1) return;
            port = suffix.substr(1);
        }
        if (host.find(':') == std::string_view::npos) return;
    } else {
        const auto colon = authority.find(':');
        host = authority.substr(0, colon);
        if (colon != std::string_view::npos) {
            port = authority.substr(colon + 1);
            if (port.empty()) return;
        }
    }
    if (host.empty() || host.find_first_of("[]") != std::string_view::npos) return;
    if (!port.empty()) {
        const auto parsed = number(port);
        if (!parsed || *parsed == 0 || *parsed > 65535) return;
        port_ = port;
    }
    host_ = host;
    authority_ = authority;
    config_error_.clear();
}

HttpSpeechClient::Response HttpSpeechClient::failure(std::string_view error) {
    logger_.warn("speech", error);
    return {0, {}, std::string(error)};
}

HttpSpeechClient::Response HttpSpeechClient::post(std::string_view path, std::string_view body,
                                                std::string_view content_type) {
    if (!config_error_.empty()) return failure(config_error_);
    if (content_type.empty() || has_control(content_type)) return failure("Invalid speech content type");
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    if (::getaddrinfo(host_.c_str(), port_.c_str(), &hints, &addresses) != 0) {
        return failure("Speech server resolution failed");
    }
    std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> address_guard(addresses, ::freeaddrinfo);
    std::unique_ptr<Socket> socket;
    for (auto* address = addresses; address; address = address->ai_next) {
        auto candidate = std::make_unique<Socket>(::socket(address->ai_family, address->ai_socktype, address->ai_protocol));
        const auto fd = candidate->get();
        if (fd < 0 || ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) continue;
        const timeval timeout{timeout_ms_ / 1000, (timeout_ms_ % 1000) * 1000};
        if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
            ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0) continue;
#ifdef SO_NOSIGPIPE
        const int enabled = 1;
        if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0) continue;
#endif
        if (connect_socket(fd, address->ai_addr, address->ai_addrlen, timeout_ms_)) {
            socket = std::move(candidate);
            break;
        }
    }
    if (!socket) return failure("Speech server connection failed");
    const auto request = "POST " + std::string(path) + " HTTP/1.1\r\nHost: " + authority_ +
        "\r\nConnection: close\r\nContent-Type: " + std::string(content_type) +
        "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    if (!send_all(socket->get(), request) || !send_all(socket->get(), body)) return failure("Speech request send failed");

    Reader reader(socket->get());
    std::string line;
    if (!reader.line(line) || line.size() < 12 ||
        (!line.starts_with("HTTP/1.1 ") && !line.starts_with("HTTP/1.0 ")) ||
        (line.size() > 12 && line[12] != ' ')) return failure("Invalid speech HTTP status");
    const auto status = number(std::string_view(line).substr(9, 3));
    if (!status || *status < 100 || *status > 599) return failure("Invalid speech HTTP status");
    std::size_t header_bytes = line.size() + 2;
    std::optional<std::size_t> content_length;
    bool chunked = false;
    for (;;) {
        if (!reader.line(line)) return failure("Incomplete speech HTTP headers");
        header_bytes += line.size() + 2;
        if (header_bytes > max_header_size) return failure("Speech HTTP headers too large");
        if (line.empty()) break;
        const auto colon = line.find(':');
        if (colon == std::string::npos || colon == 0) return failure("Invalid speech HTTP header");
        const auto name = lower(std::string_view(line).substr(0, colon));
        const auto value = trim(std::string_view(line).substr(colon + 1));
        if (name == "content-length") {
            const auto length = number(value);
            if (!length || *length > max_body_size || content_length) return failure("Invalid speech Content-Length");
            content_length = *length;
        } else if (name == "transfer-encoding") {
            if (chunked || lower(value) != "chunked") return failure("Unsupported speech Transfer-Encoding");
            chunked = true;
        }
    }
    if (chunked && content_length) return failure("Ambiguous speech HTTP framing");
    Response response;
    response.status = static_cast<int>(*status);
    if (chunked) {
        for (;;) {
            if (!reader.line(line, 1024)) return failure("Invalid speech HTTP chunk");
            const auto count = number(std::string_view(line).substr(0, line.find(';')), 16);
            if (!count || *count > max_body_size - response.body.size()) return failure("Invalid speech HTTP chunk size");
            if (*count == 0) {
                std::size_t trailer_bytes = 0;
                do {
                    if (!reader.line(line)) return failure("Incomplete speech HTTP trailers");
                    trailer_bytes += line.size() + 2;
                    if (trailer_bytes > max_header_size) return failure("Speech HTTP trailers too large");
                } while (!line.empty());
                break;
            }
            if (!reader.append(response.body, *count) || !reader.line(line, 0) || !line.empty()) {
                return failure("Incomplete speech HTTP chunk");
            }
        }
    } else if (content_length) {
        if (!reader.append(response.body, *content_length)) return failure("Incomplete speech HTTP body");
    } else if (!reader.until_close(response.body)) {
        return failure("Speech HTTP body read failed or exceeded limit");
    }
    return response;
}

TtsResult HttpSpeechClient::synthesize(std::string_view text, std::string_view voice, int sample_rate) {
    const nlohmann::json payload{{"text", text}, {"voice", voice}, {"sample_rate", sample_rate}};
    // Invalid UTF-8 input is reported as an error, never sent or logged verbatim.
    std::string body;
    try { body = payload.dump(); }
    catch (const nlohmann::json::exception&) { return {false, {}, "Invalid TTS text encoding"}; }
    auto response = post("/v1/tts", body, "application/json");
    if (!response.error.empty()) return {false, {}, std::move(response.error)};
    if (response.status != 200) return {false, {}, "TTS HTTP status " + std::to_string(response.status)};
    if (response.body.size() < 44 || !response.body.starts_with("RIFF")) return {false, {}, "Invalid TTS WAV response"};
    return {true, std::move(response.body), {}};
}

SttResult HttpSpeechClient::transcribe(std::string_view audio_bytes, std::string_view content_type) {
    auto response = post("/v1/stt", audio_bytes, content_type);
    if (!response.error.empty()) return {false, {}, {}, 0, std::move(response.error)};
    if (response.status != 200) return {false, {}, {}, 0, "STT HTTP status " + std::to_string(response.status)};
    const auto json = nlohmann::json::parse(response.body, nullptr, false);
    if (!json.is_object() || !json.contains("text") || !json["text"].is_string() ||
        !json.contains("lang") || !json["lang"].is_string() || !json.contains("latency_ms") ||
        !json["latency_ms"].is_number_integer()) return {false, {}, {}, 0, "Invalid STT JSON response"};
    const auto& latency = json["latency_ms"];
    if ((latency.is_number_unsigned() && latency.get<std::uint64_t>() > INT_MAX) ||
        (!latency.is_number_unsigned() && (latency.get<std::int64_t>() < INT_MIN || latency.get<std::int64_t>() > INT_MAX))) {
        return {false, {}, {}, 0, "Invalid STT latency"};
    }
    return {true, json["text"].get<std::string>(), json["lang"].get<std::string>(), latency.get<int>(), {}};
}

} // namespace dot_station::voice
