#include "hardware/double_tap_detector.hpp"
#include "hardware/fake_hardware.hpp"
#include "voice/http_speech_client.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <exception>
#include <fcntl.h>
#include <functional>
#include <iostream>
#include <limits>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using namespace dot_station;
using namespace std::string_view_literals;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class Fd {
public:
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }
private:
    int fd_;
};

struct Exchange {
    std::function<void(std::string_view, std::string_view)> check;
    std::string response;
    bool bytewise = false;
};

class LoopbackServer {
public:
    explicit LoopbackServer(std::vector<Exchange> exchanges)
        : listener_(::socket(AF_INET, SOCK_STREAM, 0)), exchanges_(std::move(exchanges)) {
        require(listener_.get() >= 0, "loopback socket must open");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(::bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
                "loopback bind must succeed");
        require(::listen(listener_.get(), 8) == 0, "loopback listen must succeed");
        require(::fcntl(listener_.get(), F_SETFL, O_NONBLOCK) == 0, "loopback listener must be nonblocking");
        socklen_t size = sizeof(address);
        require(::getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&address), &size) == 0,
                "loopback port must be available");
        url_ = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
        worker_ = std::thread([this] {
            try { serve(); }
            catch (...) { error_ = std::current_exception(); }
        });
    }
    ~LoopbackServer() {
        stopping_.store(true);
        if (worker_.joinable()) worker_.join();
    }
    const std::string& url() const { return url_; }
    void finish() {
        worker_.join();
        if (error_) std::rethrow_exception(error_);
    }

private:
    void serve() {
        for (const auto& exchange : exchanges_) {
            int accepted = -1;
            while (accepted < 0) {
                if (stopping_.load()) return;
                pollfd incoming{listener_.get(), POLLIN, 0};
                const auto ready = ::poll(&incoming, 1, 50);
                if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
                require(ready > 0, "loopback listener poll must succeed");
                accepted = ::accept(listener_.get(), nullptr, nullptr);
                if (accepted < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                require(accepted >= 0, "loopback accept must succeed");
            }
            const Fd peer(accepted);
            require(peer.get() >= 0, "loopback accept must succeed");
            require(::fcntl(peer.get(), F_SETFL, 0) == 0, "loopback peer must use blocking I/O");
            const timeval timeout{2, 0};
            require(::setsockopt(peer.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
                    ::setsockopt(peer.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0,
                    "loopback socket timeouts must set");
#ifdef SO_NOSIGPIPE
            const int enabled = 1;
            require(::setsockopt(peer.get(), SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) == 0,
                    "loopback SIGPIPE protection must set");
#endif
            std::string request;
            std::array<char, 4096> bytes;
            auto receive = [&] {
                ssize_t count;
                do { count = ::recv(peer.get(), bytes.data(), bytes.size(), 0); } while (count < 0 && errno == EINTR);
                require(count > 0, "loopback request must be complete");
                request.append(bytes.data(), static_cast<std::size_t>(count));
                require(request.size() <= 1024 * 1024, "loopback request must stay bounded");
            };
            while (request.find("\r\n\r\n") == std::string::npos) receive();
            const auto header_end = request.find("\r\n\r\n");
            const auto length_start = request.find("Content-Length: ");
            require(length_start != std::string::npos, "client must send Content-Length");
            const auto value_start = length_start + std::string_view("Content-Length: ").size();
            const auto value_end = request.find("\r\n", value_start);
            std::size_t length = 0;
            const auto [end, error] = std::from_chars(request.data() + value_start, request.data() + value_end, length);
            require(error == std::errc{} && end == request.data() + value_end && length < 1024 * 1024,
                    "request length must parse");
            while (request.size() < header_end + 4 + length) receive();
            const std::string_view view(request);
            require(view.substr(0, header_end).find("Connection: close\r\n") != std::string_view::npos,
                    "client must request connection close");
            exchange.check(view.substr(0, header_end), view.substr(header_end + 4, length));
            std::string_view response(exchange.response);
            while (!response.empty()) {
#ifdef MSG_NOSIGNAL
                constexpr int flags = MSG_NOSIGNAL;
#else
                constexpr int flags = 0;
#endif
                const auto sent = ::send(peer.get(), response.data(), exchange.bytewise ? 1 : response.size(), flags);
                if (sent < 0 && errno == EINTR) continue;
                // Rejection of a large advertised body can close the socket early.
                if (sent <= 0) break;
                response.remove_prefix(static_cast<std::size_t>(sent));
            }
        }
    }

    Fd listener_;
    std::vector<Exchange> exchanges_;
    std::string url_;
    std::thread worker_;
    std::exception_ptr error_;
    std::atomic<bool> stopping_{false};
};

std::string minimal_wav() {
    std::string wav(44, '\0');
    wav.replace(0, 4, "RIFF");
    wav[4] = 36;
    wav.replace(8, 8, "WAVEfmt ");
    wav[16] = 16;
    wav[20] = 1;
    wav[22] = 1;
    wav[24] = static_cast<char>(0xc0); // 24000 Hz, mono S16_LE.
    wav[25] = 0x5d;
    wav[28] = static_cast<char>(0x80);
    wav[29] = static_cast<char>(0xbb);
    wav[32] = 2;
    wav[34] = 16;
    wav.replace(36, 4, "data");
    return wav;
}

std::string http_response(std::string_view body, int status = 200) {
    return "HTTP/1.1 " + std::to_string(status) + " Test\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + std::string(body);
}

std::string chunked_response(std::string_view body) {
    const auto middle = body.size() / 2;
    std::ostringstream wire;
    wire << "HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\n\r\n" << std::hex
         << middle << ";extension=ok\r\n" << body.substr(0, middle) << "\r\n"
         << body.size() - middle << "\r\n" << body.substr(middle) << "\r\n0\r\nX-Test: done\r\n\r\n";
    return wire.str();
}

auto check_tts(std::string text) {
    return [text = std::move(text)](std::string_view headers, std::string_view body) {
        require(headers.starts_with("POST /v1/tts HTTP/1.1\r\n"), "TTS path must match");
        require(headers.find("Content-Type: application/json") != std::string_view::npos,
                "TTS content type must be JSON");
        require(body.find("\"text\":\"" + text + "\"") != std::string_view::npos &&
                body.find("\"voice\":\"default\"") != std::string_view::npos &&
                body.find("\"sample_rate\":24000") != std::string_view::npos,
                "TTS JSON must carry text, voice and sample rate");
    };
}

void synthesizes_wav_and_transcribes_over_loopback() {
    const auto wav = minimal_wav();
    LoopbackServer server({
        {check_tts("Привет"), http_response(wav)},
        {check_tts("corrupt"), http_response("NOT_WAV")},
        {[&](std::string_view headers, std::string_view body) {
            require(headers.starts_with("POST /v1/stt HTTP/1.1\r\n"), "STT path must match");
            require(headers.find("Content-Type: audio/wav") != std::string_view::npos,
                    "STT content type must match");
            require(body == wav, "STT must send raw binary audio unchanged");
        }, http_response(R"({"text":"привет дот","lang":"ru","latency_ms":15})")}
    });
    std::ostringstream logs;
    core::Logger logger(logs);
    voice::HttpSpeechClient client(server.url() + "/", logger, 2000);
    const auto tts = client.synthesize("Привет");
    require(tts.ok && tts.error.empty() && tts.wav_bytes == wav && tts.wav_bytes.starts_with("RIFF"),
            "valid RIFF WAV must synthesize unchanged");
    const auto corrupt = client.synthesize("corrupt");
    require(!corrupt.ok && !corrupt.error.empty(), "NOT_WAV response must fail TTS validation");
    const auto stt = client.transcribe(wav);
    require(stt.ok && stt.error.empty() && stt.text == "привет дот" && stt.lang == "ru" && stt.latency_ms == 15,
            "STT must preserve text, language and latency");
    server.finish();
}

void handles_chunking_and_rejects_invalid_responses() {
    std::vector<Exchange> exchanges;
    const auto wav = minimal_wav();
    exchanges.push_back({check_tts("chunked"), chunked_response(wav), true});
    for (const auto& body : {std::string(44, 'X'), std::string("RIFF")}) {
        exchanges.push_back({check_tts("invalid"), http_response(body)});
    }
    exchanges.push_back({check_tts("status"), http_response(wav, 503)});
    const auto check_stt = [](std::string_view headers, std::string_view body) {
        require(headers.starts_with("POST /v1/stt HTTP/1.1\r\n") && body == "raw\0audio"sv,
                "custom STT must preserve binary body");
        require(headers.find("Content-Type: audio/pcm") != std::string_view::npos,
                "custom content type must reach STT");
    };
    exchanges.push_back({check_stt, chunked_response(R"({"text":"привет дот","lang":"ru","latency_ms":15})"), true});
    const std::vector<std::string> invalid_json{
        "not json", "[]", R"({"text":"ok","lang":"ru"})",
        R"({"text":12,"lang":"ru","latency_ms":15})",
        R"({"text":"ok","lang":[],"latency_ms":15})",
        R"({"text":"ok","lang":"ru","latency_ms":1.5})",
        R"({"text":"ok","lang":"ru","latency_ms":2147483648})",
        R"({"text":"ok","lang":"ru","latency_ms":-2147483649})"
    };
    for (const auto& json : invalid_json) exchanges.push_back({check_stt, http_response(json)});
    const std::vector<std::string> invalid_http{
        "HTTP/1.1 200 OK\r\nContent-Length: 16777217\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 44\r\n\r\nRIFF",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1000001\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\ngarbage\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nx",
        "HTTP/1.1 200 OK\r\nContent-Length: 44\r\nContent-Length: 44\r\n\r\n",
        "not HTTP\r\n\r\n"
    };
    for (const auto& wire : invalid_http) exchanges.push_back({check_tts("framing"), wire});
    exchanges.push_back({check_tts("closed"), "HTTP/1.0 200 OK\r\n\r\n" + wav});
    LoopbackServer server(std::move(exchanges));
    std::ostringstream logs;
    core::Logger logger(logs);
    voice::HttpSpeechClient client(server.url(), logger, 2000);
    require(client.synthesize("chunked").wav_bytes == wav, "chunked WAV must decode including extensions and trailers");
    for (int i = 0; i < 2; ++i) require(!client.synthesize("invalid").ok, "invalid WAV header or size must fail");
    require(!client.synthesize("status").ok, "non-200 WAV must fail");
    const auto stt = client.transcribe("raw\0audio"sv, "audio/pcm");
    require(stt.ok && stt.text == "привет дот" && stt.lang == "ru" && stt.latency_ms == 15,
            "chunked UTF-8 STT JSON must decode");
    for (std::size_t i = 0; i < invalid_json.size(); ++i) {
        const auto result = client.transcribe("raw\0audio"sv, "audio/pcm");
        require(!result.ok && !result.error.empty(), "malformed or wrongly typed STT JSON must fail without throwing");
    }
    for (std::size_t i = 0; i < invalid_http.size(); ++i) {
        const auto result = client.synthesize("framing");
        require(!result.ok && !result.error.empty(), "invalid, incomplete or oversized HTTP framing must fail");
    }
    require(client.synthesize("closed").wav_bytes == wav, "connection-close framing must decode");
    server.finish();

    for (const auto& url : {"http://", "https://127.0.0.1", "http://host:0", "http://host:65536",
                            "http://host:abc", "http://host/path", "http://user@host", "http://host\r\nX: x"}) {
        voice::HttpSpeechClient invalid(url, logger, 50);
        require(!invalid.synthesize("text").ok, "invalid URLs must fail before connecting");
    }
    require(!client.transcribe("audio", "audio/wav\r\nX: injected").ok, "content type header injection must fail");
}

void detects_within_window_and_resets_after_match() {
    hardware::DoubleTapDetector taps(400);
    require(!taps.on_tap(1000), "first tap must start a pair");
    require(taps.on_tap(1350), "second tap within window must match");
    require(!taps.on_tap(1500), "third quick tap must start a fresh pair after reset");
    require(!taps.on_tap(2500), "expired tap must start a fresh window");
    require(taps.on_tap(2900), "inclusive 400ms boundary must match");
    hardware::DoubleTapDetector quick_triple(400);
    require(!quick_triple.on_tap(1000) && quick_triple.on_tap(1100) && !quick_triple.on_tap(1200),
            "three taps within one window must emit exactly one double tap");
    require(!taps.on_tap(3000) && !taps.on_tap(2999) && taps.on_tap(3000),
            "backward timestamp must not match and must start a fresh pair");
    hardware::DoubleTapDetector extremes(400);
    require(!extremes.on_tap(std::numeric_limits<std::int64_t>::min()) &&
            !extremes.on_tap(std::numeric_limits<std::int64_t>::max()),
            "timestamp subtraction must not overflow into a match");
}

void tracks_led_mute_and_playback() {
    hardware::FakeHardware fake;
    hardware::IHardware& boundary = fake;
    require(!boundary.is_muted(), "fake must start unmuted");
    fake.muted = true;
    require(boundary.is_muted(), "mute flag must be readable through boundary");
    require(boundary.set_led(hardware::LedState::Listening) && boundary.set_led(hardware::LedState::Speaking),
            "fake LED operations must succeed");
    require(fake.led_history == std::vector{hardware::LedState::Listening, hardware::LedState::Speaking},
            "fake must preserve LED history order");
    const auto wav = minimal_wav();
    require(boundary.play_wav(wav) && boundary.play_wav("second"), "fake playback must succeed");
    require(fake.played_wavs == std::vector<std::string>{wav, "second"}, "fake must preserve binary WAV history");
    boundary.stop_playback();
    boundary.stop_playback();
    require(fake.stop_count == 2, "fake must count every stop");
}

void trigger_listening_respects_mute() {
    hardware::FakeHardware fake;
    hardware::IHardware& boundary = fake;
    require(fake.trigger_listening_count == 0, "fake must start without listening triggers");
    require(boundary.trigger_listening() && fake.trigger_listening_count == 1,
            "unmuted listening trigger must succeed and increment the count");
    fake.muted = true;
    require(!boundary.trigger_listening(), "muted listening trigger must fail");
    require(fake.trigger_listening_count == 1, "muted listening trigger must not increment the count");
    fake.muted = false;
    require(boundary.trigger_listening() && fake.trigger_listening_count == 2,
            "listening must resume and increment the count after unmuting");
}

} // namespace

int main() {
    const std::vector<std::pair<const char*, std::function<void()>>> tests{
        {"HttpSpeechClient.SynthesizesWavAndTranscribesOverLoopback", synthesizes_wav_and_transcribes_over_loopback},
        {"HttpSpeechClient.HandlesChunkingAndRejectsInvalidResponses", handles_chunking_and_rejects_invalid_responses},
        {"DoubleTapDetector.DetectsWithinWindowAndResetsAfterMatch", detects_within_window_and_resets_after_match},
        {"FakeHardware.TracksLedMuteAndPlayback", tracks_led_mute_and_playback},
        {"FakeHardware.TriggerListeningRespectsMute", trigger_listening_respects_mute},
    };
    int failures = 0;
    for (const auto& [name, run] : tests) {
        try {
            run();
            std::cout << "[PASS] " << name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[FAIL] " << name << ": " << error.what() << '\n';
        }
    }
    return failures == 0 ? 0 : 1;
}
