#pragma once

#include <string>
#include <string_view>

namespace dot_station::voice {

struct TtsResult {
    bool ok = false;
    std::string wav_bytes;
    std::string error;
};

struct SttResult {
    bool ok = false;
    std::string text;
    std::string lang;
    int latency_ms = 0;
    std::string error;
};

class ISpeechClient {
public:
    virtual ~ISpeechClient() = default;
    virtual TtsResult synthesize(std::string_view text, std::string_view voice = "default",
                                 int sample_rate = 24000) = 0;
    virtual SttResult transcribe(std::string_view audio_bytes,
                                 std::string_view content_type = "audio/wav") = 0;
};

} // namespace dot_station::voice
