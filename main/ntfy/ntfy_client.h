#ifndef NTFY_CLIENT_H
#define NTFY_CLIENT_H

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "ntfy_config.h"
#include "ntfy_helpers.h"
#include "web_socket.h"

class NtfyClient {
public:
    using MessageCallback = std::function<void(const ntfy::NtfyMessage& msg)>;

    NtfyClient();
    ~NtfyClient();

    void OnMessage(MessageCallback callback);
    void Start();
    void Stop();
    void ReloadConfig();
    NtfyConfig GetConfig() const;
    void UpdateConfig(const NtfyConfig& cfg);
    bool IsConnected() const { return connected_.load(); }

private:
    static constexpr EventBits_t kEventDisconnected = (1 << 0);
    static constexpr EventBits_t kEventStop = (1 << 1);
    static constexpr EventBits_t kEventReconnect = (1 << 2);

    mutable std::mutex mutex_;
    NtfyConfig config_;
    MessageCallback on_message_;
    std::string last_message_id_;

    std::unique_ptr<WebSocket> ws_;
    EventGroupHandle_t event_group_ = nullptr;
    TaskHandle_t task_handle_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> connected_{false};

    static void TaskEntry(void* arg);
    void WorkerLoop();
    void CloseSocket();
};

#endif  // NTFY_CLIENT_H
