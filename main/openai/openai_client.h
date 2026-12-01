#ifndef OPENAI_CLIENT_H
#define OPENAI_CLIENT_H

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

#include "audio_service.h"
#include "openai_config.h"
#include "openai_helpers.h"

class OpenAiClient {
public:
    OpenAiClient();
    ~OpenAiClient() = default;

    void ReloadConfig();
    OpenAiConfig GetConfig() const;
    void UpdateConfig(const OpenAiConfig& cfg);

    void ClearHistory();
    void Cancel();
    void ResetCancel();
    bool IsCancelled() const { return cancel_requested_.load(); }

    // POST <base_url>/audio/transcriptions (multipart/form-data WAV)
    bool TranscribePcm(const int16_t* pcm, size_t sample_count, int sample_rate,
                       std::string& out_text, std::string& out_error);

    // POST <base_url>/chat/completions
    bool ChatCompletion(const std::string& user_text, std::string& out_reply,
                        std::string& out_error);

    // POST <base_url>/audio/speech (supports pcm, opus, mp3)
    bool StreamSpeech(const std::string& text, AudioService& audio_service,
                      std::string& out_error);

private:
    mutable std::mutex mutex_;
    OpenAiConfig config_;
    std::deque<openai::ChatMessage> history_;
    std::atomic<bool> cancel_requested_{false};

    bool StreamPcmResponse(Http& http, AudioService& audio_service, std::string& out_error);
    bool StreamOpusResponse(Http& http, AudioService& audio_service, std::string& out_error);
    bool StreamMp3Response(Http& http, AudioService& audio_service, std::string& out_error);
};

#endif  // OPENAI_CLIENT_H
