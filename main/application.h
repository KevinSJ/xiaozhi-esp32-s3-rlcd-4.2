#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "audio_service.h"
#include "audio_types.h"
#include "device_state.h"
#include "device_state_machine.h"
#include "notify/notify_player.h"
#include "ntfy/ntfy_client.h"
#include "openai/config_web_server.h"
#include "openai/openai_client.h"
#include "ota.h"

// Main event bits
#define MAIN_EVENT_SCHEDULE             (1 << 0)
#define MAIN_EVENT_WAKE_WORD_DETECTED   (1 << 2)
#define MAIN_EVENT_VAD_CHANGE           (1 << 3)
#define MAIN_EVENT_ERROR                (1 << 4)
#define MAIN_EVENT_CLOCK_TICK           (1 << 6)
#define MAIN_EVENT_NETWORK_CONNECTED    (1 << 7)
#define MAIN_EVENT_NETWORK_DISCONNECTED (1 << 8)
#define MAIN_EVENT_TOGGLE_CHAT          (1 << 9)
#define MAIN_EVENT_START_LISTENING      (1 << 10)
#define MAIN_EVENT_STOP_LISTENING       (1 << 11)
#define MAIN_EVENT_STATE_CHANGED        (1 << 12)
#define MAIN_EVENT_PLAYBACK_DRAINED     (1 << 13)
#define MAIN_EVENT_STARTUP_HINT_TIMEOUT (1 << 14)
#define MAIN_EVENT_RECORD_TIMEOUT       (1 << 15)

enum AecMode {
    kAecOff,
    kAecOnDeviceSide,
};

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    void Initialize();
    void Run();

    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    bool IsVoiceDetected() const { return audio_service_.IsVoiceDetected(); }
    bool SetDeviceState(DeviceState state);

    void Schedule(std::function<void()>&& callback);

    void Alert(const char* status, const char* message, const char* emotion = "",
               const std::string_view& sound = "");
    void DismissAlert();
    void AbortSpeaking(AbortReason reason);

    void ToggleChatState();
    void StartListening();
    void StopListening();

    // OpenAI-compatible text prompt (LLM + TTS) and direct TTS notification playback
    void SendTextPrompt(const std::string& text);
    void SpeakText(const std::string& title, const std::string& text);
    OpenAiClient* GetOpenAiClient() { return openai_client_.get(); }

    void Reboot();
    void WakeWordInvoke(const std::string& wake_word);
    bool UpgradeFirmware(const std::string& url, const std::string& version = "");
    bool UpgradeFirmwareAsync(const std::string& url, const std::string& version = "");
    bool CanEnterSleepMode();
    void SendMcpMessage(const std::string& payload);
    void RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback);
    void SetAecMode(AecMode mode);
    AecMode GetAecMode() const { return aec_mode_; }
    void PlaySound(const std::string_view& sound);
    bool PlayMusicFromUrl(const std::string& url, const std::string& title,
                          const std::string& artist, const std::string& lyric,
                          const std::string& lyric_url = "", int duration_s = 0);
    bool StopMusicPlayback(bool clear_lyric = true);
    bool IsMusicPlaying() const { return music_playing_.load(); }
    bool IsMusicPlaylistMode() const { return music_playlist_mode_.load(); }
    uint32_t GetMusicProgressMs() const { return music_progress_ms_.load(); }
    uint32_t GetMusicTotalMs() const { return music_total_ms_.load(); }
    std::string GetCurrentMusicTitle() const {
        std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(music_playback_mutex_));
        return current_music_title_;
    }
    std::string GetCurrentMusicUrl() const {
        std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(music_playback_mutex_));
        return current_music_url_;
    }
    void UpdateMusicLyric(const std::string& lyric);
    AudioService& GetAudioService() { return audio_service_; }

    void ResetProtocol();

private:
    Application();
    ~Application();

    std::mutex mutex_;
    std::deque<std::function<void()>> main_tasks_;
    std::unique_ptr<OpenAiClient> openai_client_;
    std::unique_ptr<NtfyClient> ntfy_client_;
    std::unique_ptr<ConfigWebServer> config_web_server_;

    EventGroupHandle_t event_group_ = nullptr;
    esp_timer_handle_t clock_timer_handle_ = nullptr;
    esp_timer_handle_t startup_wake_word_hint_timer_ = nullptr;
    esp_timer_handle_t vad_silence_timer_ = nullptr;
    std::atomic<bool> vad_voice_detected_{false};
    bool speech_detected_in_turn_ = false;

    // Bounded 16kHz mono PCM capture buffer for OpenAI STT
    std::mutex record_mutex_;
    std::vector<int16_t> record_pcm_;
    size_t record_max_samples_ = 16000 * 12;
    std::atomic<bool> recording_active_{false};

    // Background OpenAI STT/LLM/TTS pipeline worker guard
    std::atomic<bool> openai_busy_{false};

    DeviceStateMachine state_machine_;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    AecMode aec_mode_ = kAecOff;
    std::string last_error_message_;
    std::string startup_wake_word_hint_message_;
    AudioService audio_service_;
    NotifyPlayer notify_player_;
    uint32_t notification_playback_id_ = 0;

    std::function<void(const std::string&)> mcp_broadcast_callback_;

    bool startup_completed_ = false;
    bool pending_startup_wake_word_hint_ = false;
    bool aborted_ = false;
    bool assets_version_checked_ = false;
    bool play_popup_on_listening_ = false;
    std::atomic<bool> music_playing_{false};
    std::atomic<bool> stop_music_playback_{false};
    std::atomic<uint32_t> music_progress_ms_{0};
    std::atomic<uint32_t> music_total_ms_{0};
    std::atomic<bool> music_playlist_mode_{false};
    TaskHandle_t music_playback_task_handle_ = nullptr;
    std::string current_music_title_;
    std::string current_music_url_;
    std::string last_played_url_;
    int64_t last_play_finished_ms_ = 0;
    std::mutex music_playback_mutex_;

    bool pending_listening_start_ = false;
    int clock_ticks_ = 0;
    std::atomic<bool> firmware_upgrade_in_progress_{false};
    bool startup_muted_ = false;

    // Event handlers
    void HandleStateChangedEvent();
    void HandleToggleChatEvent();
    void HandleStartListeningEvent();
    void HandleStopListeningEvent();
    void HandleNetworkConnectedEvent();
    void HandleNetworkDisconnectedEvent();
    void HandleWakeWordDetectedEvent();
    void HandleRecordTimeoutEvent();

    // OpenAI voice/text/TTS pipelines (run on background worker tasks)
    void BeginListeningSession(ListeningMode mode, bool play_popup);
    void FinalizeRecordingAndRunPipeline();
    void OnCapturedPcm(const int16_t* samples, size_t count);
    void LaunchVoicePipelineTask(std::vector<int16_t>&& pcm);
    void LaunchTextPipelineTask(std::string text);
    void LaunchSpeakTask(std::string title, std::string text);
    void WaitForPlaybackDrain(uint32_t max_wait_ms);

    void UnmuteForVoice();
    void StartListeningAudio();
    void ConfigureWakeWordForListening();
    void ShowStartupWakeWordHint();
    void HideStartupWakeWordHint();
    void StopNotification();
    void HandleNotificationFinished(uint32_t playback_id, bool success);

    void CheckAssetsVersion();
    void SetListeningMode(ListeningMode mode);
    ListeningMode GetDefaultListeningMode() const;
    void MusicPlaybackTask(std::string url, std::string title, std::string artist,
                           std::string lyric_url = "");
    static void FirmwareUpgradeTaskEntry(void* arg);
    void FirmwareUpgradeTask(std::string url, std::string version_info);
};

class TaskPriorityReset {
public:
    TaskPriorityReset(BaseType_t priority) {
        original_priority_ = uxTaskPriorityGet(NULL);
        vTaskPrioritySet(NULL, priority);
    }
    ~TaskPriorityReset() { vTaskPrioritySet(NULL, original_priority_); }

private:
    BaseType_t original_priority_;
};

#endif  // _APPLICATION_H_
