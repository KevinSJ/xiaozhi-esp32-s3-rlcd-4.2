#include "ntfy_client.h"

#include <esp_log.h>

#include <algorithm>

#include "board.h"
#include "system_info.h"

namespace {
constexpr const char* TAG = "NtfyClient";
constexpr uint32_t kTaskStackSize = 6144;
constexpr UBaseType_t kTaskPriority = 2;
constexpr int kInitialBackoffMs = 3000;
constexpr int kMaxBackoffMs = 30000;
constexpr int kWsConnectId = 5;
}  // namespace

NtfyClient::NtfyClient() {
    event_group_ = xEventGroupCreate();
    config_ = NtfyConfig::Load();
}

NtfyClient::~NtfyClient() {
    Stop();
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
}

void NtfyClient::OnMessage(MessageCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    on_message_ = std::move(callback);
}

NtfyConfig NtfyClient::GetConfig() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

void NtfyClient::UpdateConfig(const NtfyConfig& cfg) {
    NtfyConfig::Save(cfg);
    ReloadConfig();
}

void NtfyClient::ReloadConfig() {
    NtfyConfig cfg = NtfyConfig::Load();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = cfg;
    }
    if (running_.load()) {
        CloseSocket();
        xEventGroupSetBits(event_group_, kEventReconnect);
    } else if (cfg.IsValid()) {
        Start();
    }
}

void NtfyClient::Start() {
    NtfyConfig cfg = GetConfig();
    if (!cfg.IsValid()) {
        ESP_LOGI(TAG, "ntfy disabled or topic not configured; subscriber idle");
        return;
    }
    if (running_.exchange(true)) {
        xEventGroupSetBits(event_group_, kEventReconnect);
        return;
    }
    xEventGroupClearBits(event_group_, kEventStop | kEventDisconnected | kEventReconnect);

    BaseType_t ret =
        xTaskCreate(TaskEntry, "ntfy_ws", kTaskStackSize, this, kTaskPriority, &task_handle_);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create ntfy_ws task");
        running_.store(false);
        task_handle_ = nullptr;
    }
}

void NtfyClient::Stop() {
    if (!running_.exchange(false)) {
        return;
    }
    CloseSocket();
    xEventGroupSetBits(event_group_, kEventStop);

    // Wait briefly for worker task to exit cleanly.
    for (int i = 0; i < 50 && task_handle_ != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void NtfyClient::CloseSocket() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ws_) {
        ws_->Close();
        ws_.reset();
    }
    connected_.store(false);
}

void NtfyClient::TaskEntry(void* arg) {
    auto* self = static_cast<NtfyClient*>(arg);
    self->WorkerLoop();
    self->task_handle_ = nullptr;
    vTaskDelete(nullptr);
}

void NtfyClient::WorkerLoop() {
    int backoff_ms = kInitialBackoffMs;

    while (running_.load()) {
        NtfyConfig cfg = GetConfig();
        if (!cfg.IsValid()) {
            xEventGroupWaitBits(event_group_, kEventStop | kEventReconnect, pdTRUE, pdFALSE,
                                pdMS_TO_TICKS(5000));
            continue;
        }

        const std::string ws_url = ntfy::BuildWebSocketUrl(cfg.server_url, cfg.topic);
        if (ws_url.empty()) {
            ESP_LOGW(TAG, "Invalid ntfy server_url or topic");
            xEventGroupWaitBits(event_group_, kEventStop | kEventReconnect, pdTRUE, pdFALSE,
                                pdMS_TO_TICKS(5000));
            continue;
        }

        auto* network = Board::GetInstance().GetNetwork();
        if (network == nullptr) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        auto ws = network->CreateWebSocket(kWsConnectId);
        if (!ws) {
            ESP_LOGE(TAG, "Failed to create WebSocket for ntfy");
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            backoff_ms = std::min(backoff_ms * 2, kMaxBackoffMs);
            continue;
        }

        ws->SetHeader("User-Agent", SystemInfo::GetUserAgent().c_str());
        if (!cfg.auth_token.empty()) {
            std::string auth = "Bearer " + cfg.auth_token;
            ws->SetHeader("Authorization", auth.c_str());
        }

        ws->OnConnected([this]() {
            connected_.store(true);
            ESP_LOGI(TAG, "Connected to ntfy WebSocket");
        });

        ws->OnDisconnected([this]() {
            connected_.store(false);
            ESP_LOGW(TAG, "Disconnected from ntfy WebSocket");
            xEventGroupSetBits(event_group_, kEventDisconnected);
        });

        ws->OnError([this](const NetworkError& err) {
            ESP_LOGW(TAG, "ntfy WebSocket error: %s", err.ToString().c_str());
            xEventGroupSetBits(event_group_, kEventDisconnected);
        });

        ws->OnData([this](const char* data, size_t len, bool binary) {
            if (binary || data == nullptr || len == 0) {
                return;
            }
            ntfy::NtfyMessage msg;
            if (!ntfy::ParseNtfyEventJson(std::string(data, len), msg)) {
                return;
            }
            if (msg.event != "message" || msg.message.empty()) {
                return;
            }

            MessageCallback cb;
            int32_t min_prio = 1;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                min_prio = config_.min_priority;
                if (!msg.id.empty() && msg.id == last_message_id_) {
                    return;
                }
                if (msg.priority < min_prio) {
                    return;
                }
                last_message_id_ = msg.id;
                cb = on_message_;
            }

            ESP_LOGI(TAG, "ntfy message [%s] (prio=%d): %s", msg.title.c_str(), msg.priority,
                     msg.message.c_str());
            if (cb) {
                cb(msg);
            }
        });

        xEventGroupClearBits(event_group_, kEventDisconnected | kEventReconnect);
        ESP_LOGI(TAG, "Subscribing to ntfy: %s", ws_url.c_str());
        auto res = ws->Connect(ws_url.c_str());
        if (!res) {
            ESP_LOGW(TAG, "ntfy connect failed: %s (retry in %d ms)", res.error().ToString().c_str(),
                     backoff_ms);
            ws->Close();
            ws.reset();
            xEventGroupWaitBits(event_group_, kEventStop | kEventReconnect, pdTRUE, pdFALSE,
                                pdMS_TO_TICKS(backoff_ms));
            backoff_ms = std::min(backoff_ms * 2, kMaxBackoffMs);
            continue;
        }

        backoff_ms = kInitialBackoffMs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ws_ = std::move(ws);
        }

        // Block until disconnected, reconfigured, or stopped.
        EventBits_t bits = xEventGroupWaitBits(
            event_group_, kEventDisconnected | kEventStop | kEventReconnect, pdTRUE, pdFALSE,
            portMAX_DELAY);

        CloseSocket();

        if (bits & kEventStop) {
            break;
        }
        if (bits & kEventReconnect) {
            backoff_ms = kInitialBackoffMs;
            continue;
        }

        // Backoff before reconnecting on unexpected disconnect.
        xEventGroupWaitBits(event_group_, kEventStop | kEventReconnect, pdTRUE, pdFALSE,
                            pdMS_TO_TICKS(backoff_ms));
        backoff_ms = std::min(backoff_ms * 2, kMaxBackoffMs);
    }

    CloseSocket();
}
