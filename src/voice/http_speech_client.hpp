#pragma once

#include "core/logger.hpp"
#include "voice/speech_client.hpp"

namespace dot_station::voice {

class HttpSpeechClient : public ISpeechClient {
public:
    HttpSpeechClient(std::string base_url, core::Logger& logger, int timeout_ms = 30000);
    TtsResult synthesize(std::string_view text, std::string_view voice = "default",
                         int sample_rate = 24000) override;
    SttResult transcribe(std::string_view audio_bytes,
                         std::string_view content_type = "audio/wav") override;

private:
    struct Response {
        int status = 0;
        std::string body;
        std::string error;
    };
    Response post(std::string_view path, std::string_view body, std::string_view content_type);
    Response failure(std::string_view error);

    core::Logger& logger_;
    int timeout_ms_;
    std::string host_;
    std::string authority_;
    std::string port_ = "80";
    std::string config_error_;
};

} // namespace dot_station::voice
