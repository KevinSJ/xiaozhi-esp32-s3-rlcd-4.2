#include "openai_client.h"

#include <esp_audio_dec_default.h>
#include <esp_audio_simple_dec.h>
#include <esp_audio_simple_dec_default.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <array>
#include <cstring>
#include <memory>
#include <vector>

#include "board.h"
#include "http.h"
#include "ogg_demuxer.h"
#include "system_info.h"

namespace {
constexpr const char* TAG = "OpenAiClient";
constexpr int kOpenAiTtsPcmSampleRate = 24000;
constexpr size_t kStreamChunkBytes = 2048;
constexpr size_t kPcmPlaybackFrameSamples = 960;  // 40ms @ 24kHz
}  // namespace

OpenAiClient::OpenAiClient() { ReloadConfig(); }

void OpenAiClient::ReloadConfig() {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = OpenAiConfig::Load();
}

OpenAiConfig OpenAiClient::GetConfig() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

void OpenAiClient::UpdateConfig(const OpenAiConfig& cfg) {
    OpenAiConfig::Save(cfg);
    ReloadConfig();
}

void OpenAiClient::ClearHistory() {
    std::lock_guard<std::mutex> lock(mutex_);
    history_.clear();
}

void OpenAiClient::Cancel() { cancel_requested_.store(true); }

void OpenAiClient::ResetCancel() { cancel_requested_.store(false); }

bool OpenAiClient::TranscribePcm(const int16_t* pcm, size_t sample_count, int sample_rate,
                                 std::string& out_text, std::string& out_error) {
    out_text.clear();
    out_error.clear();

    if (pcm == nullptr || sample_count == 0) {
        out_error = "Empty audio buffer";
        return false;
    }

    OpenAiConfig cfg = GetConfig();
    if (cfg.base_url.empty()) {
        out_error = "OpenAI base URL is not configured";
        return false;
    }

    const std::string url = openai::BuildEndpointUrl(cfg.base_url, "/audio/transcriptions");
    const uint32_t pcm_bytes = static_cast<uint32_t>(sample_count * sizeof(int16_t));
    const auto wav_hdr = openai::BuildWavHeader(pcm_bytes, static_cast<uint32_t>(sample_rate), 1, 16);

    const std::string boundary = "----OpenAiVoiceBoundary7MA4YWxkTrZu0gW";
    std::string prefix;
    prefix.reserve(256);
    prefix += "--" + boundary + "\r\n";
    prefix += "Content-Disposition: form-data; name=\"model\"\r\n\r\n";
    prefix += cfg.stt_model + "\r\n";
    prefix += "--" + boundary + "\r\n";
    prefix += "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n";
    prefix += "Content-Type: audio/wav\r\n\r\n";

    const std::string suffix = "\r\n--" + boundary + "--\r\n";

    std::string body;
    body.reserve(prefix.size() + wav_hdr.size() + pcm_bytes + suffix.size());
    body.append(prefix);
    body.append(reinterpret_cast<const char*>(wav_hdr.data()), wav_hdr.size());
    body.append(reinterpret_cast<const char*>(pcm), pcm_bytes);
    body.append(suffix);

    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        out_error = "Network interface unavailable";
        return false;
    }

    auto http = network->CreateHttp(1);
    if (!http) {
        out_error = "Failed to allocate HTTP client";
        return false;
    }

    http->SetTimeout(cfg.http_timeout_ms);
    http->SetHeader("User-Agent", SystemInfo::GetUserAgent());
    if (!cfg.api_key.empty()) {
        http->SetHeader("Authorization", "Bearer " + cfg.api_key);
    }
    http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
    http->SetContent(std::move(body));

    ESP_LOGI(TAG, "STT POST %s (model=%s, %u pcm bytes)", url.c_str(), cfg.stt_model.c_str(),
             static_cast<unsigned>(pcm_bytes));

    auto opened = http->Open("POST", url);
    if (!opened) {
        out_error = "STT connection failed: " + opened.error().ToString();
        ESP_LOGE(TAG, "%s", out_error.c_str());
        return false;
    }

    auto status = http->GetStatusCode();
    std::string resp = http->ReadAll();
    http->Close();

    if (!status) {
        out_error = "STT status error: " + status.error().ToString();
        ESP_LOGE(TAG, "%s", out_error.c_str());
        return false;
    }
    if (*status < 200 || *status >= 300) {
        out_error = "STT HTTP " + std::to_string(*status);
        ESP_LOGE(TAG, "STT failed HTTP %d: %.256s", *status, resp.c_str());
        return false;
    }

    if (!openai::ParseTranscriptionResponse(resp, out_text, out_error)) {
        ESP_LOGE(TAG, "STT parse failed: %s", out_error.c_str());
        return false;
    }
    return true;
}

bool OpenAiClient::ChatCompletion(const std::string& user_text, std::string& out_reply,
                                  std::string& out_error) {
    out_reply.clear();
    out_error.clear();

    if (user_text.empty()) {
        out_error = "Empty prompt";
        return false;
    }

    OpenAiConfig cfg;
    std::vector<openai::ChatMessage> history_snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cfg = config_;
        history_snapshot.assign(history_.begin(), history_.end());
    }

    if (cfg.base_url.empty()) {
        out_error = "OpenAI base URL is not configured";
        return false;
    }

    const std::string url = openai::BuildEndpointUrl(cfg.base_url, "/chat/completions");
    std::string payload =
        openai::BuildChatRequestJson(cfg.llm_model, cfg.system_prompt, history_snapshot, user_text);
    if (payload.empty()) {
        out_error = "Failed to serialize chat request";
        return false;
    }

    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        out_error = "Network interface unavailable";
        return false;
    }

    auto http = network->CreateHttp(1);
    if (!http) {
        out_error = "Failed to allocate HTTP client";
        return false;
    }

    http->SetTimeout(cfg.http_timeout_ms);
    http->SetHeader("User-Agent", SystemInfo::GetUserAgent());
    http->SetHeader("Content-Type", "application/json");
    if (!cfg.api_key.empty()) {
        http->SetHeader("Authorization", "Bearer " + cfg.api_key);
    }
    http->SetContent(std::move(payload));

    ESP_LOGI(TAG, "LLM POST %s (model=%s)", url.c_str(), cfg.llm_model.c_str());

    auto opened = http->Open("POST", url);
    if (!opened) {
        out_error = "LLM connection failed: " + opened.error().ToString();
        ESP_LOGE(TAG, "%s", out_error.c_str());
        return false;
    }

    auto status = http->GetStatusCode();
    std::string resp = http->ReadAll();
    http->Close();

    if (!status) {
        out_error = "LLM status error: " + status.error().ToString();
        ESP_LOGE(TAG, "%s", out_error.c_str());
        return false;
    }
    if (*status < 200 || *status >= 300) {
        out_error = "LLM HTTP " + std::to_string(*status);
        ESP_LOGE(TAG, "LLM failed HTTP %d: %.256s", *status, resp.c_str());
        return false;
    }

    if (!openai::ParseChatCompletionResponse(resp, out_reply, out_error)) {
        ESP_LOGE(TAG, "LLM parse failed: %s", out_error.c_str());
        return false;
    }

    // Append turn to bounded conversation history.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (config_.max_history_turns > 0) {
            history_.push_back({"user", user_text});
            history_.push_back({"assistant", out_reply});
            const size_t max_messages = static_cast<size_t>(config_.max_history_turns) * 2;
            while (history_.size() > max_messages) {
                history_.pop_front();
            }
        }
    }
    return true;
}

bool OpenAiClient::StreamSpeech(const std::string& text, AudioService& audio_service,
                                std::string& out_error) {
    out_error.clear();
    if (text.empty()) {
        return true;
    }

    OpenAiConfig cfg = GetConfig();
    if (cfg.base_url.empty()) {
        out_error = "OpenAI base URL is not configured";
        return false;
    }

    const std::string format = openai::SanitizeTtsFormat(cfg.tts_format);
    const std::string url = openai::BuildEndpointUrl(cfg.base_url, "/audio/speech");
    std::string payload =
        openai::BuildTtsRequestJson(cfg.tts_model, text, cfg.tts_voice, format);
    if (payload.empty()) {
        out_error = "Failed to serialize TTS request";
        return false;
    }

    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        out_error = "Network interface unavailable";
        return false;
    }

    auto http = network->CreateHttp(2);
    if (!http) {
        out_error = "Failed to allocate HTTP client";
        return false;
    }

    http->SetTimeout(cfg.http_timeout_ms);
    http->SetHeader("User-Agent", SystemInfo::GetUserAgent());
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Accept-Encoding", "identity");
    if (!cfg.api_key.empty()) {
        http->SetHeader("Authorization", "Bearer " + cfg.api_key);
    }
    http->SetContent(std::move(payload));

    ESP_LOGI(TAG, "TTS POST %s (model=%s, voice=%s, format=%s)", url.c_str(), cfg.tts_model.c_str(),
             cfg.tts_voice.c_str(), format.c_str());

    auto opened = http->Open("POST", url);
    if (!opened) {
        out_error = "TTS connection failed: " + opened.error().ToString();
        ESP_LOGE(TAG, "%s", out_error.c_str());
        return false;
    }

    auto status = http->GetStatusCode();
    if (!status) {
        out_error = "TTS status error: " + status.error().ToString();
        ESP_LOGE(TAG, "%s", out_error.c_str());
        http->Close();
        return false;
    }
    if (*status < 200 || *status >= 300) {
        std::string err_body = http->ReadAll();
        out_error = "TTS HTTP " + std::to_string(*status);
        ESP_LOGE(TAG, "TTS failed HTTP %d: %.256s", *status, err_body.c_str());
        http->Close();
        return false;
    }

    bool ok = false;
    if (format == "opus") {
        ok = StreamOpusResponse(*http, audio_service, out_error);
    } else if (format == "mp3") {
        ok = StreamMp3Response(*http, audio_service, out_error);
    } else {
        ok = StreamPcmResponse(*http, audio_service, out_error);
    }

    http->Close();
    return ok;
}

bool OpenAiClient::StreamPcmResponse(Http& http, AudioService& audio_service,
                                     std::string& out_error) {
    std::vector<char> buf(kStreamChunkBytes);
    bool has_carry = false;
    uint8_t carry_byte = 0;
    std::vector<int16_t> accum;
    accum.reserve(kPcmPlaybackFrameSamples);

    while (!IsCancelled()) {
        auto n = http.Read(buf.data(), buf.size());
        if (!n) {
            out_error = "TTS PCM read error: " + n.error().ToString();
            ESP_LOGE(TAG, "%s", out_error.c_str());
            return false;
        }
        if (*n == 0) {
            break;
        }

        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(buf.data());
        size_t len = static_cast<size_t>(*n);
        size_t offset = 0;

        if (has_carry && len > 0) {
            int16_t sample = static_cast<int16_t>(static_cast<uint16_t>(carry_byte) |
                                                  (static_cast<uint16_t>(ptr[0]) << 8));
            accum.push_back(sample);
            has_carry = false;
            offset = 1;
        }

        while (offset + 1 < len) {
            int16_t sample = static_cast<int16_t>(static_cast<uint16_t>(ptr[offset]) |
                                                  (static_cast<uint16_t>(ptr[offset + 1]) << 8));
            accum.push_back(sample);
            offset += 2;

            if (accum.size() >= kPcmPlaybackFrameSamples) {
                if (IsCancelled()) {
                    return false;
                }
                if (!audio_service.PushPcmToPlaybackQueue(std::move(accum), kOpenAiTtsPcmSampleRate,
                                                          true)) {
                    return false;
                }
                accum.clear();
                accum.reserve(kPcmPlaybackFrameSamples);
            }
        }

        if (offset < len) {
            carry_byte = ptr[offset];
            has_carry = true;
        }
    }

    if (!accum.empty() && !IsCancelled()) {
        audio_service.PushPcmToPlaybackQueue(std::move(accum), kOpenAiTtsPcmSampleRate, true);
    }
    return !IsCancelled();
}

bool OpenAiClient::StreamOpusResponse(Http& http, AudioService& audio_service,
                                      std::string& out_error) {
    auto demuxer = std::make_unique<OggDemuxer>();
    bool packet_error = false;
    demuxer->OnPacket([this, &audio_service, &packet_error](const uint8_t* data, int sample_rate,
                                                            int frame_duration_ms, size_t size) {
        if (packet_error || IsCancelled()) {
            packet_error = true;
            return;
        }
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = sample_rate;
        packet->frame_duration = frame_duration_ms;
        packet->payload.assign(data, data + size);
        if (!audio_service.PushPacketToDecodeQueue(std::move(packet), true)) {
            packet_error = true;
        }
    });

    std::vector<char> buf(kStreamChunkBytes);
    while (!packet_error && !IsCancelled()) {
        auto n = http.Read(buf.data(), buf.size());
        if (!n) {
            out_error = "TTS Opus read error: " + n.error().ToString();
            ESP_LOGE(TAG, "%s", out_error.c_str());
            return false;
        }
        if (*n == 0) {
            return demuxer->Finish() && !IsCancelled();
        }
        demuxer->Process(reinterpret_cast<const uint8_t*>(buf.data()), static_cast<size_t>(*n));
        if (demuxer->HasError()) {
            out_error = "TTS Ogg/Opus demux error";
            return false;
        }
    }
    return false;
}

bool OpenAiClient::StreamMp3Response(Http& http, AudioService& audio_service,
                                     std::string& out_error) {
    esp_audio_dec_register_default();
    esp_audio_simple_dec_register_default();

    esp_audio_simple_dec_cfg_t dec_cfg = {};
    dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    esp_audio_simple_dec_handle_t decoder = nullptr;
    if (esp_audio_simple_dec_open(&dec_cfg, &decoder) != ESP_AUDIO_ERR_OK || decoder == nullptr) {
        esp_audio_simple_dec_unregister_default();
        esp_audio_dec_unregister_default();
        out_error = "Failed to open MP3 decoder";
        return false;
    }

    constexpr size_t kInBufSize = 4096;
    constexpr size_t kOutBufSize = 8192;
    uint8_t* in_buf = static_cast<uint8_t*>(heap_caps_malloc(kInBufSize, MALLOC_CAP_8BIT));
    uint8_t* out_buf = static_cast<uint8_t*>(heap_caps_malloc(kOutBufSize, MALLOC_CAP_8BIT));
    bool ok = (in_buf != nullptr && out_buf != nullptr);
    if (!ok) {
        out_error = "Out of memory for MP3 decoder buffers";
    }

    int mp3_sample_rate = 24000;
    int mp3_channels = 1;
    bool got_info = false;
    size_t buffered = 0;

    while (ok && !IsCancelled()) {
        auto n = http.Read(reinterpret_cast<char*>(in_buf + buffered), kInBufSize - buffered);
        if (!n) {
            out_error = "TTS MP3 read error: " + n.error().ToString();
            ok = false;
            break;
        }
        bool eof = (*n == 0);
        buffered += static_cast<size_t>(*n);
        if (buffered == 0 && eof) {
            break;
        }

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = in_buf;
        raw.len = static_cast<uint32_t>(buffered);
        raw.eos = eof;

        while (raw.len > 0 && !IsCancelled()) {
            esp_audio_simple_dec_out_t out = {};
            out.buffer = out_buf;
            out.len = kOutBufSize;
            auto ret = esp_audio_simple_dec_process(decoder, &raw, &out);
            if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                break;
            }
            if (ret != ESP_AUDIO_ERR_OK) {
                if (raw.consumed == 0) {
                    raw.buffer++;
                    raw.len--;
                    continue;
                }
            }
            if (!got_info) {
                esp_audio_simple_dec_info_t info = {};
                if (esp_audio_simple_dec_get_info(decoder, &info) == ESP_AUDIO_ERR_OK &&
                    info.sample_rate > 0) {
                    mp3_sample_rate = info.sample_rate;
                    mp3_channels = info.channel > 0 ? info.channel : 1;
                    got_info = true;
                }
            }
            if (out.decoded_size > 0) {
                const int16_t* samples = reinterpret_cast<const int16_t*>(out_buf);
                size_t total_samples = out.decoded_size / sizeof(int16_t);
                std::vector<int16_t> mono;
                if (mp3_channels == 2) {
                    mono.resize(total_samples / 2);
                    for (size_t i = 0; i < mono.size(); ++i) {
                        mono[i] = static_cast<int16_t>(
                            (static_cast<int32_t>(samples[2 * i]) + samples[2 * i + 1]) / 2);
                    }
                } else {
                    mono.assign(samples, samples + total_samples);
                }
                if (!audio_service.PushPcmToPlaybackQueue(std::move(mono), mp3_sample_rate, true)) {
                    ok = false;
                    break;
                }
            }
            if (raw.consumed == 0) {
                break;
            }
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
        }

        if (raw.len > 0 && raw.buffer != in_buf) {
            std::memmove(in_buf, raw.buffer, raw.len);
        }
        buffered = raw.len;
        if (eof) {
            break;
        }
    }

    if (in_buf) {
        heap_caps_free(in_buf);
    }
    if (out_buf) {
        heap_caps_free(out_buf);
    }
    esp_audio_simple_dec_close(decoder);
    esp_audio_simple_dec_unregister_default();
    esp_audio_dec_unregister_default();
    return ok && !IsCancelled();
}
