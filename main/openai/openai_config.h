#ifndef OPENAI_CONFIG_H
#define OPENAI_CONFIG_H

#include <cstdint>
#include <string>

struct OpenAiConfig {
    std::string base_url;
    std::string api_key;
    std::string llm_model;
    std::string stt_model;
    std::string tts_model;
    std::string tts_voice;
    std::string tts_format;
    std::string system_prompt;
    int32_t max_history_turns = 6;
    int32_t vad_silence_ms = 1200;
    int32_t max_record_ms = 12000;
    int32_t http_timeout_ms = 30000;

    static OpenAiConfig Load();
    static void Save(const OpenAiConfig& cfg);
    bool IsConfigured() const { return !base_url.empty(); }
};

#endif  // OPENAI_CONFIG_H
