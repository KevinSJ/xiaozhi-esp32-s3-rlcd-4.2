#ifndef OPENAI_HELPERS_H
#define OPENAI_HELPERS_H

#include <cJSON.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace openai {

struct ChatMessage {
    std::string role;
    std::string content;
};

inline std::string NormalizeBaseUrl(const std::string& raw_url) {
    std::string url = raw_url;
    while (!url.empty() && std::isspace(static_cast<unsigned char>(url.front()))) {
        url.erase(url.begin());
    }
    while (!url.empty() && (std::isspace(static_cast<unsigned char>(url.back())) || url.back() == '/')) {
        url.pop_back();
    }
    return url;
}

inline std::string BuildEndpointUrl(const std::string& base_url, const std::string& path) {
    std::string normalized = NormalizeBaseUrl(base_url);
    if (normalized.empty()) {
        return "";
    }
    if (path.empty()) {
        return normalized;
    }
    if (path.front() == '/') {
        return normalized + path;
    }
    return normalized + "/" + path;
}

inline std::vector<uint8_t> BuildWavHeader(uint32_t pcm_data_bytes, uint32_t sample_rate = 16000,
                                           uint16_t channels = 1, uint16_t bits_per_sample = 16) {
    std::vector<uint8_t> hdr(44, 0);
    const uint32_t byte_rate = sample_rate * channels * (bits_per_sample / 8);
    const uint16_t block_align = channels * (bits_per_sample / 8);
    const uint32_t chunk_size = 36 + pcm_data_bytes;

    auto write_u16 = [&hdr](size_t offset, uint16_t v) {
        hdr[offset] = static_cast<uint8_t>(v & 0xFF);
        hdr[offset + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    };
    auto write_u32 = [&hdr](size_t offset, uint32_t v) {
        hdr[offset] = static_cast<uint8_t>(v & 0xFF);
        hdr[offset + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        hdr[offset + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        hdr[offset + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    };

    std::memcpy(hdr.data() + 0, "RIFF", 4);
    write_u32(4, chunk_size);
    std::memcpy(hdr.data() + 8, "WAVE", 4);
    std::memcpy(hdr.data() + 12, "fmt ", 4);
    write_u32(16, 16);  // Subchunk1Size (PCM)
    write_u16(20, 1);   // AudioFormat (1 = PCM)
    write_u16(22, channels);
    write_u32(24, sample_rate);
    write_u32(28, byte_rate);
    write_u16(32, block_align);
    write_u16(34, bits_per_sample);
    std::memcpy(hdr.data() + 36, "data", 4);
    write_u32(40, pcm_data_bytes);
    return hdr;
}

inline std::string BuildChatRequestJson(const std::string& model, const std::string& system_prompt,
                                        const std::vector<ChatMessage>& history,
                                        const std::string& user_message) {
    cJSON* root = cJSON_CreateObject();
    if (!root) {
        return "";
    }
    cJSON_AddStringToObject(root, "model", model.c_str());
    cJSON_AddBoolToObject(root, "stream", false);

    cJSON* messages = cJSON_AddArrayToObject(root, "messages");
    if (!system_prompt.empty()) {
        cJSON* sys = cJSON_CreateObject();
        cJSON_AddStringToObject(sys, "role", "system");
        cJSON_AddStringToObject(sys, "content", system_prompt.c_str());
        cJSON_AddItemToArray(messages, sys);
    }
    for (const auto& msg : history) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "role", msg.role.c_str());
        cJSON_AddStringToObject(item, "content", msg.content.c_str());
        cJSON_AddItemToArray(messages, item);
    }
    cJSON* usr = cJSON_CreateObject();
    cJSON_AddStringToObject(usr, "role", "user");
    cJSON_AddStringToObject(usr, "content", user_message.c_str());
    cJSON_AddItemToArray(messages, usr);

    char* printed = cJSON_PrintUnformatted(root);
    std::string out = printed ? printed : "";
    if (printed) {
        cJSON_free(printed);
    }
    cJSON_Delete(root);
    return out;
}

inline std::string BuildTtsRequestJson(const std::string& model, const std::string& input,
                                       const std::string& voice,
                                       const std::string& response_format) {
    cJSON* root = cJSON_CreateObject();
    if (!root) {
        return "";
    }
    cJSON_AddStringToObject(root, "model", model.c_str());
    cJSON_AddStringToObject(root, "input", input.c_str());
    cJSON_AddStringToObject(root, "voice", voice.c_str());
    cJSON_AddStringToObject(root, "response_format", response_format.c_str());

    char* printed = cJSON_PrintUnformatted(root);
    std::string out = printed ? printed : "";
    if (printed) {
        cJSON_free(printed);
    }
    cJSON_Delete(root);
    return out;
}

inline bool ParseTranscriptionResponse(const std::string& json_body, std::string& out_text,
                                       std::string& out_error) {
    cJSON* root = cJSON_Parse(json_body.c_str());
    if (!root) {
        out_error = "Invalid JSON in STT response";
        return false;
    }
    cJSON* err = cJSON_GetObjectItem(root, "error");
    if (cJSON_IsObject(err)) {
        cJSON* msg = cJSON_GetObjectItem(err, "message");
        out_error = cJSON_IsString(msg) ? msg->valuestring : "OpenAI STT error";
        cJSON_Delete(root);
        return false;
    }
    cJSON* text = cJSON_GetObjectItem(root, "text");
    if (!cJSON_IsString(text)) {
        out_error = "Missing 'text' field in STT response";
        cJSON_Delete(root);
        return false;
    }
    out_text = text->valuestring;
    cJSON_Delete(root);
    return true;
}

inline bool ParseChatCompletionResponse(const std::string& json_body, std::string& out_reply,
                                        std::string& out_error) {
    cJSON* root = cJSON_Parse(json_body.c_str());
    if (!root) {
        out_error = "Invalid JSON in chat response";
        return false;
    }
    cJSON* err = cJSON_GetObjectItem(root, "error");
    if (cJSON_IsObject(err)) {
        cJSON* msg = cJSON_GetObjectItem(err, "message");
        out_error = cJSON_IsString(msg) ? msg->valuestring : "OpenAI chat error";
        cJSON_Delete(root);
        return false;
    }
    cJSON* choices = cJSON_GetObjectItem(root, "choices");
    if (!cJSON_IsArray(choices) || cJSON_GetArraySize(choices) == 0) {
        out_error = "No choices in chat response";
        cJSON_Delete(root);
        return false;
    }
    cJSON* first = cJSON_GetArrayItem(choices, 0);
    cJSON* message = first ? cJSON_GetObjectItem(first, "message") : nullptr;
    cJSON* content = message ? cJSON_GetObjectItem(message, "content") : nullptr;
    if (!cJSON_IsString(content)) {
        out_error = "Missing message.content in chat response";
        cJSON_Delete(root);
        return false;
    }
    out_reply = content->valuestring;
    cJSON_Delete(root);
    return true;
}

inline std::string SanitizeTtsFormat(const std::string& fmt) {
    std::string lower = fmt;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower == "pcm" || lower == "opus" || lower == "mp3") {
        return lower;
    }
    return "pcm";
}

}  // namespace openai

#endif  // OPENAI_HELPERS_H
