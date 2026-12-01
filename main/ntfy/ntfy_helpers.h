#ifndef NTFY_HELPERS_H
#define NTFY_HELPERS_H

#include <cJSON.h>

#include <cctype>
#include <string>

namespace ntfy {

struct NtfyMessage {
    std::string id;
    std::string event;
    std::string topic;
    std::string title;
    std::string message;
    int priority = 3;  // ntfy default priority is 3 (default)
};

inline std::string Trim(const std::string& input) {
    size_t start = 0;
    while (start < input.size() && std::isspace(static_cast<unsigned char>(input[start]))) {
        ++start;
    }
    size_t end = input.size();
    while (end > start && std::isspace(static_cast<unsigned char>(input[end - 1]))) {
        --end;
    }
    return input.substr(start, end - start);
}

inline std::string BuildWebSocketUrl(const std::string& raw_server, const std::string& raw_topic) {
    std::string server = Trim(raw_server);
    std::string topic = Trim(raw_topic);
    while (!server.empty() && server.back() == '/') {
        server.pop_back();
    }
    while (!topic.empty() && topic.front() == '/') {
        topic.erase(topic.begin());
    }
    while (!topic.empty() && topic.back() == '/') {
        topic.pop_back();
    }
    if (server.empty() || topic.empty()) {
        return "";
    }

    if (server.compare(0, 8, "https://") == 0) {
        server.replace(0, 8, "wss://");
    } else if (server.compare(0, 7, "http://") == 0) {
        server.replace(0, 7, "ws://");
    } else if (server.compare(0, 6, "wss://") != 0 && server.compare(0, 5, "ws://") != 0) {
        server = "wss://" + server;
    }

    return server + "/" + topic + "/ws";
}

inline bool ParseNtfyEventJson(const std::string& json_text, NtfyMessage& out) {
    out = NtfyMessage{};
    cJSON* root = cJSON_Parse(json_text.c_str());
    if (!root || !cJSON_IsObject(root)) {
        if (root) {
            cJSON_Delete(root);
        }
        return false;
    }

    auto read_str = [root](const char* key, std::string& dst) {
        cJSON* item = cJSON_GetObjectItem(root, key);
        if (cJSON_IsString(item) && item->valuestring != nullptr) {
            dst = item->valuestring;
        }
    };

    read_str("id", out.id);
    read_str("event", out.event);
    read_str("topic", out.topic);
    read_str("title", out.title);
    read_str("message", out.message);

    cJSON* prio = cJSON_GetObjectItem(root, "priority");
    if (cJSON_IsNumber(prio)) {
        out.priority = prio->valueint;
    }

    cJSON_Delete(root);
    return !out.event.empty();
}

}  // namespace ntfy

#endif  // NTFY_HELPERS_H
