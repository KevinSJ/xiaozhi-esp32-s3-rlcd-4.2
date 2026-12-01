#include "openai_config.h"

#include <algorithm>
#include <sdkconfig.h>

#include "openai_helpers.h"
#include "settings.h"

namespace {
constexpr const char* kNvsNamespace = "openai";

std::string LoadOrDefault(Settings& s, const char* key, const char* fallback) {
    std::string val = s.GetString(key, "");
    if (val.empty() && fallback != nullptr) {
        return std::string(fallback);
    }
    return val;
}
}  // namespace

OpenAiConfig OpenAiConfig::Load() {
    Settings s(kNvsNamespace, false);
    OpenAiConfig cfg;
    cfg.base_url = openai::NormalizeBaseUrl(LoadOrDefault(s, "base_url", CONFIG_OPENAI_BASE_URL));
    cfg.api_key = LoadOrDefault(s, "api_key", CONFIG_OPENAI_API_KEY);
    cfg.llm_model = LoadOrDefault(s, "llm_model", CONFIG_OPENAI_LLM_MODEL);
    cfg.stt_model = LoadOrDefault(s, "stt_model", CONFIG_OPENAI_STT_MODEL);
    cfg.tts_model = LoadOrDefault(s, "tts_model", CONFIG_OPENAI_TTS_MODEL);
    cfg.tts_voice = LoadOrDefault(s, "tts_voice", CONFIG_OPENAI_TTS_VOICE);
    cfg.tts_format =
        openai::SanitizeTtsFormat(LoadOrDefault(s, "tts_format", CONFIG_OPENAI_TTS_FORMAT));
    cfg.system_prompt = LoadOrDefault(s, "sys_prompt", CONFIG_OPENAI_SYSTEM_PROMPT);
    cfg.max_history_turns =
        std::clamp<int32_t>(s.GetInt("max_hist", CONFIG_OPENAI_MAX_HISTORY_TURNS), 0, 20);
    cfg.vad_silence_ms =
        std::clamp<int32_t>(s.GetInt("vad_sil_ms", CONFIG_OPENAI_VAD_SILENCE_MS), 300, 5000);
    cfg.max_record_ms =
        std::clamp<int32_t>(s.GetInt("max_rec_ms", CONFIG_OPENAI_MAX_RECORD_MS), 2000, 30000);
    cfg.http_timeout_ms =
        std::clamp<int32_t>(s.GetInt("timeout_ms", CONFIG_OPENAI_HTTP_TIMEOUT_MS), 5000, 120000);
    return cfg;
}

void OpenAiConfig::Save(const OpenAiConfig& cfg) {
    Settings s(kNvsNamespace, true);
    s.SetString("base_url", openai::NormalizeBaseUrl(cfg.base_url));
    s.SetString("api_key", cfg.api_key);
    s.SetString("llm_model", cfg.llm_model);
    s.SetString("stt_model", cfg.stt_model);
    s.SetString("tts_model", cfg.tts_model);
    s.SetString("tts_voice", cfg.tts_voice);
    s.SetString("tts_format", openai::SanitizeTtsFormat(cfg.tts_format));
    s.SetString("sys_prompt", cfg.system_prompt);
    s.SetInt("max_hist", std::clamp<int32_t>(cfg.max_history_turns, 0, 20));
    s.SetInt("vad_sil_ms", std::clamp<int32_t>(cfg.vad_silence_ms, 300, 5000));
    s.SetInt("max_rec_ms", std::clamp<int32_t>(cfg.max_record_ms, 2000, 30000));
    s.SetInt("timeout_ms", std::clamp<int32_t>(cfg.http_timeout_ms, 5000, 120000));
}
