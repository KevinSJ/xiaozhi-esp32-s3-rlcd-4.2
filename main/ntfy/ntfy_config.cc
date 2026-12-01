#include "ntfy_config.h"

#include <algorithm>
#include <sdkconfig.h>

#include "ntfy_helpers.h"
#include "settings.h"

namespace {
constexpr const char* kNvsNamespace = "ntfy";

std::string LoadOrDefault(Settings& s, const char* key, const char* fallback) {
    std::string val = s.GetString(key, "");
    if (val.empty() && fallback != nullptr) {
        return std::string(fallback);
    }
    return val;
}
}  // namespace

NtfyConfig NtfyConfig::Load() {
    Settings s(kNvsNamespace, false);
    NtfyConfig cfg;
#ifdef CONFIG_NTFY_ENABLED
    const bool default_enabled = true;
#else
    const bool default_enabled = false;
#endif
    cfg.enabled = s.GetBool("enabled", default_enabled);
    cfg.server_url = ntfy::Trim(LoadOrDefault(s, "server_url", CONFIG_NTFY_SERVER_URL));
    cfg.topic = ntfy::Trim(LoadOrDefault(s, "topic", CONFIG_NTFY_TOPIC));
    cfg.auth_token = LoadOrDefault(s, "auth_token", CONFIG_NTFY_AUTH_TOKEN);
    cfg.min_priority = std::clamp<int32_t>(s.GetInt("min_prio", CONFIG_NTFY_MIN_PRIORITY), 1, 5);
    return cfg;
}

void NtfyConfig::Save(const NtfyConfig& cfg) {
    Settings s(kNvsNamespace, true);
    s.SetBool("enabled", cfg.enabled);
    s.SetString("server_url", ntfy::Trim(cfg.server_url));
    s.SetString("topic", ntfy::Trim(cfg.topic));
    s.SetString("auth_token", cfg.auth_token);
    s.SetInt("min_prio", std::clamp<int32_t>(cfg.min_priority, 1, 5));
}
