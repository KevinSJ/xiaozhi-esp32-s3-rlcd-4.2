#ifndef NTFY_CONFIG_H
#define NTFY_CONFIG_H

#include <cstdint>
#include <string>

struct NtfyConfig {
    bool enabled = false;
    std::string server_url;
    std::string topic;
    std::string auth_token;
    int32_t min_priority = 1;

    static NtfyConfig Load();
    static void Save(const NtfyConfig& cfg);
    bool IsValid() const { return enabled && !server_url.empty() && !topic.empty(); }
};

#endif  // NTFY_CONFIG_H
