#include "router/http_route_classifier.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <netdb.h>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <utility>

namespace dot_station::router {
namespace {

constexpr std::size_t max_body_size = 64 * 1024;
constexpr std::size_t max_header_size = 16 * 1024;
using Clock = std::chrono::steady_clock;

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

class Deadline {
public:
    explicit Deadline(int timeout_ms) : end_(Clock::now() + std::chrono::milliseconds(timeout_ms)) {}
    int remaining_ms() const {
        return static_cast<int>(std::max<std::int64_t>(0,
            std::chrono::duration_cast<std::chrono::milliseconds>(end_ - Clock::now()).count()));
    }
    bool wait(int fd, short events) const {
        for (;;) {
            const auto remaining = remaining_ms();
            if (remaining == 0) return false;
            pollfd pending{fd, events, 0};
            const auto ready = ::poll(&pending, 1, remaining);
            if (ready < 0 && errno == EINTR) continue;
            return ready > 0 && !(pending.revents & POLLNVAL) && remaining_ms() > 0;
        }
    }
    bool bound_io(int fd) const {
        const auto remaining = remaining_ms();
        if (remaining == 0) return false;
        const timeval timeout{remaining / 1000, (remaining % 1000) * 1000};
        return ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
               ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0;
    }
private:
    Clock::time_point end_;
};

bool has_control(std::string_view value) {
    return std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

std::string lower(std::string_view text) {
    std::string result(text);
    for (auto& c : result) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return result;
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}

std::optional<std::size_t> number(std::string_view text, int base = 10) {
    std::size_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

bool connect_socket(int fd, const addrinfo& address, const Deadline& deadline) {
    if (!deadline.bound_io(fd)) return false;
    if (::connect(fd, address.ai_addr, address.ai_addrlen) == 0) return deadline.remaining_ms() > 0;
    if (errno != EINPROGRESS && errno != EINTR) return false;
    if (!deadline.wait(fd, POLLOUT)) return false;
    int error = 0;
    socklen_t size = sizeof(error);
    return ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0;
}

bool send_all(int fd, std::string_view bytes, const Deadline& deadline) {
    while (!bytes.empty()) {
        if (!deadline.wait(fd, POLLOUT) || !deadline.bound_io(fd)) return false;
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const auto sent = ::send(fd, bytes.data(), bytes.size(), flags);
        if (sent > 0) bytes.remove_prefix(static_cast<std::size_t>(sent));
        else if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        else return false;
    }
    return true;
}

class Reader {
public:
    Reader(int fd, const Deadline& deadline) : fd_(fd), deadline_(deadline) {}
    bool line(std::string& result, std::size_t limit = max_header_size) {
        for (;;) {
            if (deadline_.remaining_ms() == 0) return false;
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
            if (deadline_.remaining_ms() == 0 || (buffered_.empty() && receive() <= 0)) return false;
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
            const auto count = receive();
            if (count == 0) return true;
            if (count < 0) return false;
        }
    }
private:
    ssize_t receive() {
        for (;;) {
            if (!deadline_.wait(fd_, POLLIN) || !deadline_.bound_io(fd_)) return -1;
            std::array<char, 4096> bytes;
            const auto count = ::recv(fd_, bytes.data(), bytes.size(), 0);
            if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (count > 0) buffered_.append(bytes.data(), static_cast<std::size_t>(count));
            return count;
        }
    }
    int fd_;
    const Deadline& deadline_;
    std::string buffered_;
};

bool read_response(int fd, const Deadline& deadline, std::string& body) {
    Reader reader(fd, deadline);
    std::string line;
    if (!reader.line(line) || (!line.starts_with("HTTP/1.1 200") && !line.starts_with("HTTP/1.0 200")) ||
        (line.size() != 12 && (line.size() < 13 || line[12] != ' '))) return false;
    std::size_t header_bytes = line.size() + 2;
    std::optional<std::size_t> content_length;
    bool chunked = false;
    for (;;) {
        if (!reader.line(line)) return false;
        header_bytes += line.size() + 2;
        if (header_bytes > max_header_size) return false;
        if (line.empty()) break;
        const auto colon = line.find(':');
        if (colon == 0 || colon == std::string::npos) return false;
        const auto name = lower(std::string_view(line).substr(0, colon));
        const auto value = trim(std::string_view(line).substr(colon + 1));
        if (name == "content-length") {
            const auto length = number(value);
            if (!length || *length > max_body_size || content_length) return false;
            content_length = *length;
        } else if (name == "transfer-encoding") {
            if (chunked || lower(value) != "chunked") return false;
            chunked = true;
        }
    }
    if (chunked && content_length) return false;
    if (chunked) {
        for (;;) {
            if (!reader.line(line, 1024)) return false;
            const auto count = number(std::string_view(line).substr(0, line.find(';')), 16);
            if (!count || *count > max_body_size - body.size()) return false;
            if (*count == 0) {
                std::size_t trailer_bytes = 0;
                do {
                    if (!reader.line(line)) return false;
                    trailer_bytes += line.size() + 2;
                    if (trailer_bytes > max_header_size) return false;
                } while (!line.empty());
                return true;
            }
            if (!reader.append(body, *count) || !reader.line(line, 0)) return false;
        }
    }
    if (content_length) return reader.append(body, *content_length);
    return reader.until_close(body);
}

} // namespace

struct HttpRouteClassifier::Endpoint {
    std::string authority;
    std::string path;
    addrinfo* addresses = nullptr;
    ~Endpoint() { if (addresses) ::freeaddrinfo(addresses); }
};

HttpRouteClassifier::HttpRouteClassifier(std::string endpoint_url, core::Logger& logger) : logger_(logger) {
    if (!endpoint_url.starts_with("http://") || has_control(endpoint_url) ||
        endpoint_url.find_first_of(" \\#") != std::string::npos) return;
    const auto rest = std::string_view(endpoint_url).substr(7);
    const auto slash = rest.find('/');
    const auto authority = rest.substr(0, slash);
    if (authority.empty() || authority.find_first_of("@?") != std::string_view::npos) return;
    std::string_view host;
    std::string_view port = "80";
    if (authority.front() == '[') {
        const auto bracket = authority.find(']');
        if (bracket == std::string_view::npos) return;
        host = authority.substr(1, bracket - 1);
        in6_addr address{};
        if (::inet_pton(AF_INET6, std::string(host).c_str(), &address) != 1) return;
        const auto suffix = authority.substr(bracket + 1);
        if (!suffix.empty()) {
            if (suffix.front() != ':') return;
            port = suffix.substr(1);
        }
    } else {
        const auto colon = authority.find(':');
        host = authority.substr(0, colon);
        if (colon != std::string_view::npos) port = authority.substr(colon + 1);
        if (std::any_of(host.begin(), host.end(), [](unsigned char c) {
            return !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '-' || c == '.');
        })) return;
    }
    const auto port_number = number(port);
    if (host.empty() || !port_number || *port_number == 0 || *port_number > 65535) return;
    auto endpoint = std::make_unique<Endpoint>();
    endpoint->authority = authority;
    endpoint->path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    // Resolve once at construction: blocking libc DNS must never consume a classify deadline.
    if (::getaddrinfo(std::string(host).c_str(), std::string(port).c_str(), &hints, &endpoint->addresses) != 0) return;
    endpoint_ = std::move(endpoint);
}

HttpRouteClassifier::~HttpRouteClassifier() = default;

ClassifierResult HttpRouteClassifier::failure(std::string_view reason) {
    logger_.warn("router", reason);
    return {false, RouteTarget::Alice, std::string(reason)};
}

ClassifierResult HttpRouteClassifier::classify(std::string_view utterance, int timeout_ms) {
    const Deadline deadline(std::clamp(timeout_ms, 50, 800));
    if (!endpoint_) return failure("Invalid or unresolved classifier endpoint");
    if (utterance.size() > max_body_size) return failure("Classifier request too large");
    std::string body;
    try { body = nlohmann::json{{"text", utterance}}.dump(); }
    catch (const nlohmann::json::exception&) { return failure("Invalid classifier text encoding"); }
    if (body.size() > max_body_size) return failure("Classifier request too large");
    std::unique_ptr<Socket> socket;
    for (auto* address = endpoint_->addresses; address && deadline.remaining_ms() > 0; address = address->ai_next) {
        auto candidate = std::make_unique<Socket>(::socket(address->ai_family, address->ai_socktype, address->ai_protocol));
        const auto fd = candidate->get();
        if (fd < 0 || ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || ::fcntl(fd, F_SETFL, O_NONBLOCK) < 0) continue;
#ifdef SO_NOSIGPIPE
        const int enabled = 1;
        if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0) continue;
#endif
        if (connect_socket(fd, *address, deadline)) {
            socket = std::move(candidate);
            break;
        }
    }
    if (!socket) return failure("Classifier connection failed or timed out");
    const auto request = "POST " + endpoint_->path + " HTTP/1.1\r\nHost: " + endpoint_->authority +
        "\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body;
    if (!send_all(socket->get(), request, deadline)) return failure("Classifier send failed or timed out");
    body.clear();
    if (!read_response(socket->get(), deadline, body)) return failure("Invalid or timed out classifier HTTP response");
    const auto json = nlohmann::json::parse(body, nullptr, false);
    if (!json.is_object()) return failure("Invalid classifier JSON object");
    const auto route = json.find("route");
    const auto reason = json.find("reason");
    if (route == json.end() || !route->is_string() || (*route != "alice" && *route != "dot") ||
        (reason != json.end() && !reason->is_string())) return failure("Invalid classifier route or reason");
    if (deadline.remaining_ms() == 0) return failure("Classifier deadline exceeded");
    return {true, *route == "dot" ? RouteTarget::Dot : RouteTarget::Alice,
            reason == json.end() ? std::string{} : reason->get<std::string>()};
}

} // namespace dot_station::router
