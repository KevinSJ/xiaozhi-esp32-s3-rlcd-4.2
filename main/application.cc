#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "mcp_server.h"
#include "settings.h"
#include "system_info.h"

#include <arpa/inet.h>
#include <cJSON.h>
#include <driver/gpio.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/idf_additions.h>
#include "esp_ae_rate_cvt.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

#define TAG "Application"

namespace {
constexpr uint32_t kNoSpeechTimeoutMs = 6000;

struct MusicPlaybackTaskArgs {
    Application* app = nullptr;
    std::string url;
    std::string title;
    std::string artist;
    std::string lyric_url;
};

struct FirmwareUpgradeTaskArgs {
    Application* app = nullptr;
    std::string url;
    std::string version_info;
};

struct MusicLyricLine {
    uint32_t time_ms;
    std::string text;
};

// 后台歌词拉取任务与播放主任务共享的歌词状态。
struct MusicLyricShare {
    std::mutex mutex;
    std::vector<MusicLyricLine> lines;
    uint32_t total_ms = 0;
    bool ready = false;
};

struct MusicLyricTaskArgs {
    std::string lyric_url;
    std::shared_ptr<MusicLyricShare> share;
};

// LRCLIB 查询参数需要 percent-encoding（UTF-8 按字节转义）
std::string UrlEncode(const std::string& text) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size() * 3);
    for (unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0x0F]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

std::string BuildLrclibUrl(const std::string& title, const std::string& artist) {
    return "https://lrclib.net/api/get?artist_name=" + UrlEncode(artist) +
           "&track_name=" + UrlEncode(title);
}
}  // namespace

Application::Application() : notify_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {
        .callback =
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                xEventGroupSetBits(app->event_group_, MAIN_EVENT_CLOCK_TICK);
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_timer",
        .skip_unhandled_events = true};
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);

    esp_timer_create_args_t vad_silence_timer_args = {
        .callback =
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                xEventGroupSetBits(app->event_group_, MAIN_EVENT_RECORD_TIMEOUT);
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "vad_silence",
        .skip_unhandled_events = true};
    esp_timer_create(&vad_silence_timer_args, &vad_silence_timer_);
}

Application::~Application() {
    notify_player_.Stop();
    if (ntfy_client_) {
        ntfy_client_->Stop();
    }
    if (config_web_server_) {
        config_web_server_->Stop();
    }
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    if (startup_wake_word_hint_timer_ != nullptr) {
        esp_timer_stop(startup_wake_word_hint_timer_);
        esp_timer_delete(startup_wake_word_hint_timer_);
    }
    if (vad_silence_timer_ != nullptr) {
        esp_timer_stop(vad_silence_timer_);
        esp_timer_delete(vad_silence_timer_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) { return state_machine_.TransitionTo(state); }

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();

    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();
    // 开机默认静音：只关硬件输出，不覆盖用户音量设置；用户调音量或调用 MCP 工具即可解除
    if (codec != nullptr) {
        codec->SetMute(true);
        startup_muted_ = true;
    }
    ESP_LOGI(TAG, "After board/audio init (startup muted)");
    SystemInfo::PrintHeapStats();

    openai_client_ = std::make_unique<OpenAiClient>();

    AudioServiceCallbacks callbacks;
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        vad_voice_detected_.store(speaking);
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
    callbacks.on_pcm_input = [this](const int16_t* samples, size_t count) {
        OnCapturedPcm(samples, count);
    };
    audio_service_.SetCallbacks(callbacks);

    // Load local fonts, images and speech models before starting the network. A pending
    // update must finish first: these resources can reference the partition being rewritten.
    {
        Settings settings("assets", false);
        if (settings.GetString("download_url").empty()) {
            CheckAssetsVersion();
        }
    }

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();
    // Registration is complete here, so this is the only place the whole inventory exists.
    // It is logged because a server that accepts a bounded number of tools drops the rest
    // quietly: the only sign on this device was an alert at boot and a sad face, which is
    // easy to see and hard to connect to a tool list.
    mcp_server.LogToolInventory();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();

        switch (event) {
            case NetworkEvent::Scanning:
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                } else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "warning",
                      Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_WAKE_WORD_DETECTED | MAIN_EVENT_VAD_CHANGE |
        MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR | MAIN_EVENT_NETWORK_CONNECTED |
        MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT | MAIN_EVENT_START_LISTENING |
        MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED |
        MAIN_EVENT_STARTUP_HINT_TIMEOUT | MAIN_EVENT_RECORD_TIMEOUT;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
            }
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
            }
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdle()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if (bits & MAIN_EVENT_RECORD_TIMEOUT) {
            HandleRecordTimeoutEvent();
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
                if (listening_mode_ != kListeningModeManualStop && vad_silence_timer_ != nullptr) {
                    if (vad_voice_detected_.load()) {
                        speech_detected_in_turn_ = true;
                        esp_timer_stop(vad_silence_timer_);
                    } else if (speech_detected_in_turn_) {
                        auto cfg = openai_client_ ? openai_client_->GetConfig() : OpenAiConfig::Load();
                        esp_timer_stop(vad_silence_timer_);
                        esp_timer_start_once(vad_silence_timer_,
                                             static_cast<uint64_t>(cfg.vad_silence_ms) * 1000ULL);
                    }
                }
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();

            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
            }
        }

        if (bits & MAIN_EVENT_STARTUP_HINT_TIMEOUT) {
            HideStartupWakeWordHint();
        }
        ShowStartupWakeWordHint();
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    auto state = GetDeviceState();
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        CheckAssetsVersion();
        Ota::MarkCurrentVersionValid();

        if (!openai_client_) {
            openai_client_ = std::make_unique<OpenAiClient>();
        } else {
            openai_client_->ReloadConfig();
        }

        if (!ntfy_client_) {
            ntfy_client_ = std::make_unique<NtfyClient>();
            ntfy_client_->OnMessage([this](const ntfy::NtfyMessage& msg) {
                SpeakText(msg.title, msg.message);
            });
        }
        ntfy_client_->Start();

        if (!config_web_server_) {
            config_web_server_ = std::make_unique<ConfigWebServer>();
        }
        config_web_server_->Start(openai_client_.get(), ntfy_client_.get(),
                                  CONFIG_CONFIG_WEB_SERVER_PORT);

        SetDeviceState(kDeviceStateIdle);
        if (!startup_completed_) {
            startup_completed_ = true;
            pending_startup_wake_word_hint_ = true;
        }
        auto app_desc = esp_app_get_description();
        std::string message = std::string(Lang::Strings::VERSION) + app_desc->version;
        display->ShowNotification(message.c_str());
        display->SetChatMessage("system", "");
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
    }

    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    auto state = GetDeviceState();
    if (ntfy_client_) {
        ntfy_client_->Stop();
    }
    if (state == kDeviceStateNotifying) {
        StopNotification();
    }
    if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
        state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Cancelling active OpenAI session due to network disconnection");
        recording_active_.store(false);
        if (vad_silence_timer_ != nullptr) {
            esp_timer_stop(vad_silence_timer_);
        }
        if (openai_client_) {
            openai_client_->Cancel();
        }
        audio_service_.ResetDecoder();
        SetDeviceState(kDeviceStateIdle);
    }

    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::CheckAssetsVersion() {
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }

    Settings settings("assets", true);
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success =
            assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([display, message = std::string(buffer)]() {
                    display->SetChatMessage("system", message.c_str());
                });
            });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    assets.Apply();
    display->SetChatMessage("system", "");
    if (!display->SetEmotion("robot_2")) {
        display->SetEmotion("neutral");
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    last_error_message_.clear();
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::StartListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING); }

void Application::StopListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING); }

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (IsMusicPlaying()) {
        StopMusicPlayback();
    }

    if (state == kDeviceStateIdle) {
        BeginListeningSession(GetDefaultListeningMode(), true);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
        FinalizeRecordingAndRunPipeline();
    } else if (state == kDeviceStateConnecting) {
        AbortSpeaking(kAbortReasonNone);
    }
}

void Application::HandleStartListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (IsMusicPlaying()) {
        StopMusicPlayback();
    }

    if (state == kDeviceStateIdle) {
        BeginListeningSession(kListeningModeManualStop, true);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        BeginListeningSession(kListeningModeManualStop, true);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        FinalizeRecordingAndRunPipeline();
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (IsMusicPlaying()) {
        StopMusicPlayback();
    }

    auto state = GetDeviceState();
    if (state == kDeviceStateIdle) {
        BeginListeningSession(GetDefaultListeningMode(), true);
    } else if (state == kDeviceStateNotifying) {
        StopNotification();
        BeginListeningSession(GetDefaultListeningMode(), true);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateConnecting) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        BeginListeningSession(GetDefaultListeningMode(), true);
    } else if (state == kDeviceStateListening) {
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
        audio_service_.EnableWakeWordDetection(true);
    } else if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleRecordTimeoutEvent() {
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }
    if (!speech_detected_in_turn_) {
        ESP_LOGI(TAG, "No speech detected before timeout, returning to idle");
        recording_active_.store(false);
        {
            std::lock_guard<std::mutex> lock(record_mutex_);
            record_pcm_.clear();
        }
        SetDeviceState(kDeviceStateIdle);
        return;
    }
    ESP_LOGI(TAG, "VAD silence timeout reached, finalizing recording");
    FinalizeRecordingAndRunPipeline();
}

void Application::BeginListeningSession(ListeningMode mode, bool play_popup) {
    if (openai_busy_.load()) {
        ESP_LOGW(TAG, "OpenAI pipeline already busy");
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    UnmuteForVoice();

    OpenAiConfig cfg = openai_client_ ? openai_client_->GetConfig() : OpenAiConfig::Load();
    {
        std::lock_guard<std::mutex> lock(record_mutex_);
        record_pcm_.clear();
        record_max_samples_ = static_cast<size_t>(cfg.max_record_ms) * 16;  // 16 samples/ms @ 16kHz
    }
    speech_detected_in_turn_ = false;
    recording_active_.store(true);
    play_popup_on_listening_ = play_popup;
    SetListeningMode(mode);

    if (mode != kListeningModeManualStop && vad_silence_timer_ != nullptr) {
        esp_timer_stop(vad_silence_timer_);
        esp_timer_start_once(vad_silence_timer_, static_cast<uint64_t>(kNoSpeechTimeoutMs) * 1000ULL);
    }
}

void Application::OnCapturedPcm(const int16_t* samples, size_t count) {
    if (!recording_active_.load() || samples == nullptr || count == 0) {
        return;
    }
    bool reached_limit = false;
    {
        std::lock_guard<std::mutex> lock(record_mutex_);
        if (!recording_active_.load()) {
            return;
        }
        const size_t remaining =
            record_pcm_.size() < record_max_samples_ ? (record_max_samples_ - record_pcm_.size()) : 0;
        const size_t to_copy = std::min(count, remaining);
        if (to_copy > 0) {
            record_pcm_.insert(record_pcm_.end(), samples, samples + to_copy);
        }
        if (record_pcm_.size() >= record_max_samples_) {
            reached_limit = true;
            recording_active_.store(false);
        }
    }
    if (reached_limit) {
        Schedule([this]() {
            if (GetDeviceState() == kDeviceStateListening) {
                ESP_LOGI(TAG, "Max recording duration reached, finalizing");
                FinalizeRecordingAndRunPipeline();
            }
        });
    }
}

void Application::FinalizeRecordingAndRunPipeline() {
    recording_active_.store(false);
    if (vad_silence_timer_ != nullptr) {
        esp_timer_stop(vad_silence_timer_);
    }
    audio_service_.EnableVoiceProcessing(false);

    std::vector<int16_t> captured;
    {
        std::lock_guard<std::mutex> lock(record_mutex_);
        captured = std::move(record_pcm_);
        record_pcm_.clear();
    }

    // Ignore very short accidental captures (< 250ms @ 16kHz = 4000 samples).
    if (captured.size() < 4000) {
        ESP_LOGW(TAG, "Captured audio too short (%u samples), ignoring",
                 static_cast<unsigned>(captured.size()));
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        SetDeviceState(kDeviceStateIdle);
        return;
    }

    if (!SetDeviceState(kDeviceStateConnecting)) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }
    LaunchVoicePipelineTask(std::move(captured));
}

void Application::WaitForPlaybackDrain(uint32_t max_wait_ms) {
    constexpr uint32_t kPollMs = 50;
    uint32_t waited = 0;
    while (waited < max_wait_ms) {
        if (openai_client_ && openai_client_->IsCancelled()) {
            break;
        }
        if (audio_service_.IsPlaybackIdle()) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(kPollMs));
        waited += kPollMs;
    }
}

void Application::LaunchVoicePipelineTask(std::vector<int16_t>&& pcm) {
    if (openai_busy_.exchange(true)) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }
    if (openai_client_) {
        openai_client_->ResetCancel();
    }

    struct VoiceTaskArgs {
        Application* app;
        std::vector<int16_t> pcm;
    };
    auto* args = new VoiceTaskArgs{this, std::move(pcm)};
    BaseType_t ret = xTaskCreate(
        [](void* arg) {
            std::unique_ptr<VoiceTaskArgs> a(static_cast<VoiceTaskArgs*>(arg));
            auto* app = a->app;
            auto& board = Board::GetInstance();
            auto display = board.GetDisplay();

            std::string transcript;
            std::string reply;
            std::string error;

            bool ok = app->openai_client_ &&
                      app->openai_client_->TranscribePcm(a->pcm.data(), a->pcm.size(), 16000,
                                                         transcript, error);
            // Release recorded PCM memory as soon as STT finishes.
            std::vector<int16_t>().swap(a->pcm);

            if (ok && !transcript.empty() && !app->openai_client_->IsCancelled()) {
                ESP_LOGI(TAG, ">> %s", transcript.c_str());
                app->Schedule([display, msg = transcript]() {
                    display->SetChatMessage("user", msg.c_str());
                });
                ok = app->openai_client_->ChatCompletion(transcript, reply, error);
            } else if (ok && transcript.empty()) {
                ESP_LOGI(TAG, "Empty transcript from STT");
                ok = false;
            }

            if (ok && !reply.empty() && !app->openai_client_->IsCancelled()) {
                ESP_LOGI(TAG, "<< %s", reply.c_str());
                app->Schedule([app, display, msg = reply]() {
                    app->aborted_ = false;
                    app->UnmuteForVoice();
                    app->SetDeviceState(kDeviceStateSpeaking);
                    display->SetChatMessage("assistant", msg.c_str());
                });
                vTaskDelay(pdMS_TO_TICKS(50));
                if (!app->openai_client_->IsCancelled()) {
                    ok = app->openai_client_->StreamSpeech(reply, app->audio_service_, error);
                    if (ok) {
                        app->WaitForPlaybackDrain(15000);
                    }
                }
            }

            const bool cancelled = app->openai_client_ && app->openai_client_->IsCancelled();
            app->openai_busy_.store(false);
            app->Schedule([app, ok, cancelled, error]() {
                if (!app->music_playing_.load()) {
                    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
                }
                if (!ok && !cancelled && !error.empty()) {
                    app->last_error_message_ = error;
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_ERROR);
                } else if (app->GetDeviceState() == kDeviceStateSpeaking ||
                           app->GetDeviceState() == kDeviceStateConnecting) {
                    app->SetDeviceState(kDeviceStateIdle);
                }
            });
            vTaskDelete(nullptr);
        },
        "openai_voice", 10240, args, 4, nullptr);

    if (ret != pdPASS) {
        delete args;
        openai_busy_.store(false);
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::SendTextPrompt(const std::string& text) {
    if (text.empty()) {
        return;
    }
    Schedule([this, text]() {
        if (openai_busy_.load()) {
            ESP_LOGW(TAG, "OpenAI pipeline busy, ignoring text prompt");
            return;
        }
        if (IsMusicPlaying()) {
            StopMusicPlayback();
        }
        if (GetDeviceState() != kDeviceStateIdle) {
            AbortSpeaking(kAbortReasonNone);
            SetDeviceState(kDeviceStateIdle);
        }
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        Board::GetInstance().GetDisplay()->SetChatMessage("user", text.c_str());
        SetDeviceState(kDeviceStateConnecting);
        LaunchTextPipelineTask(text);
    });
}

void Application::LaunchTextPipelineTask(std::string text) {
    if (openai_busy_.exchange(true)) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }
    if (openai_client_) {
        openai_client_->ResetCancel();
    }

    struct TextTaskArgs {
        Application* app;
        std::string text;
    };
    auto* args = new TextTaskArgs{this, std::move(text)};
    BaseType_t ret = xTaskCreate(
        [](void* arg) {
            std::unique_ptr<TextTaskArgs> a(static_cast<TextTaskArgs*>(arg));
            auto* app = a->app;
            auto display = Board::GetInstance().GetDisplay();

            std::string reply;
            std::string error;
            bool ok = app->openai_client_ &&
                      app->openai_client_->ChatCompletion(a->text, reply, error);

            if (ok && !reply.empty() && !app->openai_client_->IsCancelled()) {
                ESP_LOGI(TAG, "<< %s", reply.c_str());
                app->Schedule([app, display, msg = reply]() {
                    app->aborted_ = false;
                    app->UnmuteForVoice();
                    app->SetDeviceState(kDeviceStateSpeaking);
                    display->SetChatMessage("assistant", msg.c_str());
                });
                vTaskDelay(pdMS_TO_TICKS(50));
                if (!app->openai_client_->IsCancelled()) {
                    ok = app->openai_client_->StreamSpeech(reply, app->audio_service_, error);
                    if (ok) {
                        app->WaitForPlaybackDrain(15000);
                    }
                }
            }

            const bool cancelled = app->openai_client_ && app->openai_client_->IsCancelled();
            app->openai_busy_.store(false);
            app->Schedule([app, ok, cancelled, error]() {
                if (!app->music_playing_.load()) {
                    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
                }
                if (!ok && !cancelled && !error.empty()) {
                    app->last_error_message_ = error;
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_ERROR);
                } else if (app->GetDeviceState() == kDeviceStateSpeaking ||
                           app->GetDeviceState() == kDeviceStateConnecting) {
                    app->SetDeviceState(kDeviceStateIdle);
                }
            });
            vTaskDelete(nullptr);
        },
        "openai_text", 10240, args, 4, nullptr);

    if (ret != pdPASS) {
        delete args;
        openai_busy_.store(false);
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::SpeakText(const std::string& title, const std::string& text) {
    if (text.empty()) {
        return;
    }
    Schedule([this, title, text]() {
        if (openai_busy_.load()) {
            ESP_LOGW(TAG, "OpenAI pipeline busy, dropping SpeakText");
            return;
        }
        if (IsMusicPlaying()) {
            StopMusicPlayback();
        }
        if (GetDeviceState() != kDeviceStateIdle) {
            return;
        }
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        UnmuteForVoice();

        std::string display_msg = title.empty() ? text : (title + ": " + text);
        display->ShowNotification(display_msg.c_str(), 10000);
        display->SetChatMessage("assistant", display_msg.c_str());
        SetDeviceState(kDeviceStateNotifying);
        LaunchSpeakTask(title, text);
    });
}

void Application::LaunchSpeakTask(std::string title, std::string text) {
    if (openai_busy_.exchange(true)) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }
    if (openai_client_) {
        openai_client_->ResetCancel();
    }

    struct SpeakTaskArgs {
        Application* app;
        std::string title;
        std::string text;
    };
    auto* args = new SpeakTaskArgs{this, std::move(title), std::move(text)};
    BaseType_t ret = xTaskCreate(
        [](void* arg) {
            std::unique_ptr<SpeakTaskArgs> a(static_cast<SpeakTaskArgs*>(arg));
            auto* app = a->app;
            std::string spoken = a->title.empty() ? a->text : (a->title + ". " + a->text);
            std::string error;
            bool ok = app->openai_client_ &&
                      app->openai_client_->StreamSpeech(spoken, app->audio_service_, error);
            if (ok) {
                app->WaitForPlaybackDrain(15000);
            }
            app->openai_busy_.store(false);
            app->Schedule([app]() {
                if (!app->music_playing_.load()) {
                    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
                }
                if (app->GetDeviceState() == kDeviceStateNotifying) {
                    app->SetDeviceState(kDeviceStateIdle);
                }
            });
            vTaskDelete(nullptr);
        },
        "openai_tts", 10240, args, 4, nullptr);

    if (ret != pdPASS) {
        delete args;
        openai_busy_.store(false);
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;
    pending_listening_start_ = false;

    if (new_state != kDeviceStateListening && vad_silence_timer_ != nullptr) {
        esp_timer_stop(vad_silence_timer_);
    }

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            recording_active_.store(false);
            if (IsMusicPlaying()) {
                display->SetStatus("music playing");
            } else if (last_error_message_.empty()) {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();
                display->SetEmotion("neutral");
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            audio_service_.EnableVoiceProcessing(false);
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");
            if (play_popup_on_listening_ || !audio_service_.IsAudioProcessorRunning()) {
                if (!audio_service_.IsPlaybackIdle()) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                ConfigureWakeWordForListening();
            }
            break;
        case kDeviceStateSpeaking:
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            audio_service_.ResetDecoder();
            break;
        case kDeviceStateNotifying:
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            break;
    }
}

void Application::ShowStartupWakeWordHint() {
    if (!pending_startup_wake_word_hint_ ||
        (xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
        return;
    }
    pending_startup_wake_word_hint_ = false;
    const auto state = GetDeviceState();
    const bool wake_word_running = audio_service_.IsWakeWordRunning();
    if (state != kDeviceStateIdle || !last_error_message_.empty() || !wake_word_running) {
        return;
    }

    const auto wake_words = audio_service_.GetWakeWords();
    std::string words;
    for (auto it = wake_words.begin(); it != wake_words.end(); ++it) {
        if (it->empty() || std::find(wake_words.begin(), it, *it) != it) {
            continue;
        }
        if (!words.empty()) {
            words += " / ";
        }
        words += *it;
    }
    if (words.empty()) {
        return;
    }
    std::string message = Lang::Strings::WAKE_WORD_HINT;
    const auto placeholder = message.find("%s");
    if (placeholder == std::string::npos) {
        return;
    }
    message.replace(placeholder, 2, words);
    if (startup_wake_word_hint_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto app = static_cast<Application*>(arg);
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_STARTUP_HINT_TIMEOUT);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "startup_hint",
            .skip_unhandled_events = false,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &startup_wake_word_hint_timer_));
    }
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", message.c_str());
    startup_wake_word_hint_message_ = std::move(message);
    ESP_ERROR_CHECK(esp_timer_start_once(startup_wake_word_hint_timer_, 5000 * 1000));
}

void Application::HideStartupWakeWordHint() {
    if (startup_wake_word_hint_message_.empty()) {
        return;
    }
    Board::GetInstance().GetDisplay()->RemoveChatMessage("assistant",
                                                         startup_wake_word_hint_message_.c_str());
    startup_wake_word_hint_message_.clear();
}

void Application::StartListeningAudio() {
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }
    audio_service_.EnableVoiceProcessing(true);
    ConfigureWakeWordForListening();

    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    audio_service_.EnableWakeWordDetection(false);
#endif
}

void Application::StopNotification() {
    if (openai_client_) {
        openai_client_->Cancel();
    }
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (GetDeviceState() == kDeviceStateNotifying) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleNotificationFinished(uint32_t playback_id, bool success) {
    if (GetDeviceState() != kDeviceStateNotifying || notification_playback_id_ != playback_id) {
        return;
    }
    ESP_LOGI(TAG, "Notification playback %lu %s", static_cast<unsigned long>(playback_id),
             success ? "completed" : "failed");
    StopNotification();
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    (void)reason;
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    recording_active_.store(false);
    if (vad_silence_timer_ != nullptr) {
        esp_timer_stop(vad_silence_timer_);
    }
    if (openai_client_) {
        openai_client_->Cancel();
    }
    audio_service_.ResetDecoder();
    if (GetDeviceState() == kDeviceStateSpeaking || GetDeviceState() == kDeviceStateConnecting) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const { return kListeningModeAutoStop; }

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    StopMusicPlayback();

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    if (openai_client_) {
        openai_client_->Cancel();
    }
    if (ntfy_client_) {
        ntfy_client_->Stop();
    }
    if (config_web_server_) {
        config_web_server_->Stop();
    }
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    if (openai_client_) {
        openai_client_->Cancel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        ESP_LOGE(TAG,
                 "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start();
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));
        Reboot();
        return true;
    }
}

bool Application::UpgradeFirmwareAsync(const std::string& url, const std::string& version) {
    if (url.empty()) {
        ESP_LOGE(TAG, "Firmware upgrade URL is empty");
        return false;
    }
    if (firmware_upgrade_in_progress_.exchange(true)) {
        ESP_LOGW(TAG, "Firmware upgrade already in progress");
        return false;
    }

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    if (openai_client_) {
        openai_client_->Cancel();
    }
    ESP_LOGI(TAG, "Starting async firmware upgrade from URL: %s", url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    auto* args = new FirmwareUpgradeTaskArgs{this, url, version_info};
    BaseType_t ret = xTaskCreate(FirmwareUpgradeTaskEntry, "fw_upgrade", 8192, args, 5, nullptr);
    if (ret != pdPASS) {
        delete args;
        firmware_upgrade_in_progress_.store(false);
        ESP_LOGE(TAG, "Failed to create firmware upgrade task");
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        SetDeviceState(kDeviceStateIdle);
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        return false;
    }
    return true;
}

void Application::FirmwareUpgradeTaskEntry(void* arg) {
    auto* args = static_cast<FirmwareUpgradeTaskArgs*>(arg);
    args->app->FirmwareUpgradeTask(args->url, args->version_info);
    delete args;
    vTaskDelete(nullptr);
}

void Application::FirmwareUpgradeTask(std::string url, std::string version_info) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    ESP_LOGI(TAG, "Firmware upgrade task started, version: %s", version_info.c_str());
    vTaskDelay(pdMS_TO_TICKS(3000));
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        ESP_LOGE(TAG, "Firmware upgrade failed, restoring audio service and idle state");
        Schedule([this, display]() {
            audio_service_.Start();
            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            firmware_upgrade_in_progress_.store(false);
            SetDeviceState(kDeviceStateIdle);
        });
        vTaskDelay(pdMS_TO_TICKS(3000));
        return;
    }

    ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
    Schedule([display]() {
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
    });
    vTaskDelay(pdMS_TO_TICKS(1000));
    Schedule([this]() { Reboot(); });
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    (void)wake_word;
    Schedule([this]() { HandleWakeWordDetectedEvent(); });
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }
    if (openai_busy_.load()) {
        return false;
    }
    if (!audio_service_.IsIdle()) {
        return false;
    }
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    Schedule([this, payload]() {
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
            case kAecOff:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }
    });
}

void Application::UnmuteForVoice() {
    if (!startup_muted_) {
        return;
    }
    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec != nullptr) {
        codec->SetMute(false);
        ESP_LOGI(TAG, "首次语音/音乐输出，解除开机静音");
    }
    startup_muted_ = false;
}

void Application::PlaySound(const std::string_view& sound) {
    UnmuteForVoice();
    audio_service_.PlaySound(sound);
}

bool Application::PlayMusicFromUrl(const std::string& url, const std::string& title, const std::string& artist,
                                   const std::string& lyric, const std::string& lyric_url, int duration_s) {
    if (url.empty()) {
        return false;
    }
    const uint32_t requested_total_ms =
        duration_s > 0 ? static_cast<uint32_t>(duration_s) * 1000u : 0u;

    UnmuteForVoice();

    // 防重播保护：同一 URL 在播放结束后 15 秒内不允许重复启动
    // 防止大模型"播放结束 -> 回答用户 -> 又调一次 play_url"的死循环
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        if (!last_played_url_.empty() && last_played_url_ == url && last_play_finished_ms_ > 0) {
            int64_t now_ms = esp_timer_get_time() / 1000;
            int64_t elapsed = now_ms - last_play_finished_ms_;
            if (elapsed < 15000) {
                ESP_LOGW(TAG, "防重播：同一 URL 在 %lld ms 前刚播完，跳过", elapsed);
                return false;
            }
        }
    }

    // 先停止旧播放，避免多个任务同时争用音频输出。
    if (!StopMusicPlayback(false)) {
        ESP_LOGE(TAG, "上一首音乐播放任务未能在超时内退出，拒绝启动新播放");
        return false;
    }

    // 音乐播放前先退出当前语音会话，避免服务端音频与本地音乐混播。
    if (GetDeviceState() == kDeviceStateSpeaking || GetDeviceState() == kDeviceStateConnecting) {
        AbortSpeaking(kAbortReasonNone);
    }
    SetDeviceState(kDeviceStateIdle);
    audio_service_.ResetDecoder();
    audio_service_.SetExternalPlaybackActive(true);

    // 音乐播放走 HTTP 流，不经过 AudioChannel，WiFi 不会自动切高性能
    // 这里手动关闭省电，避免 MAX_MODEM 休眠导致下载卡顿
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        stop_music_playback_.store(false);
        music_playing_.store(true);
        music_progress_ms_.store(0);
        music_total_ms_.store(requested_total_ms);
        music_playlist_mode_.store(url.find("/playlist/") != std::string::npos);
        current_music_title_ = title;
        current_music_url_ = url;
    }

    auto display_title = title.empty() ? "未知歌曲" : title;
    auto display_artist = artist.empty() ? "未知歌手" : artist;
    Schedule([display_title, display_artist, requested_total_ms]() {
        auto display = Board::GetInstance().GetDisplay();
        // 触发音乐播放时，优先切到音乐页，避免歌词继续显示在首页 AI 卡片
        display->SwitchToMusicPage();
        display->SetStatus("音乐播放");
        display->SetChatMessage("system", "音乐播放中~");
        display->SetMusicInfo(display_title.c_str(), display_artist.c_str());
        display->SetMusicProgress(0, requested_total_ms > 0 ? requested_total_ms : 1);
        display->SetMusicLyric("");
    });
    if (!lyric.empty()) {
        UpdateMusicLyric(lyric);
    }

    // 未提供歌词时，用歌名/歌手查 LRCLIB（飞牛 MCP 只给歌名/歌手/直链，不含歌词）
    std::string effective_lyric_url = lyric_url;
    // 连续流总时长/歌词会随曲目变化，不能按第一首查 LRCLIB 固定下来；
    // 由设备每 10 秒调用 music_status 回填当前曲目歌词。
    if (lyric.empty() && effective_lyric_url.empty() && !title.empty() && title != "unknown" &&
        !artist.empty() && artist != "unknown" && !IsMusicPlaylistMode()) {
        effective_lyric_url = BuildLrclibUrl(title, artist);
        ESP_LOGI(TAG, "未提供歌词，尝试 LRCLIB: %s", effective_lyric_url.c_str());
    }

    auto* args = new MusicPlaybackTaskArgs();
    args->app = this;
    args->url = url;
    args->title = display_title;
    args->artist = display_artist;
    // 优先使用直接歌词文本；如果为空则把 lyric_url（或 LRCLIB 查询地址）传给播放任务
    args->lyric_url = lyric.empty() ? effective_lyric_url : "";

    // 播放任务栈同样放 PSRAM：12KB 内部栈长期占用会压缩显示 DMA 的余量。
    // 句柄必须在 music_playback_mutex_ 内发布：播放任务结束时也会拿同一把锁
    // 把 handle 置空，若先创建后加锁，短任务可能先清空、主任务再写回 stale handle。
    BaseType_t created = pdFAIL;
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        created = xTaskCreateWithCaps([](void* arg) {
            std::unique_ptr<MusicPlaybackTaskArgs> task_args(static_cast<MusicPlaybackTaskArgs*>(arg));
            task_args->app->MusicPlaybackTask(std::move(task_args->url), std::move(task_args->title),
                                              std::move(task_args->artist), std::move(task_args->lyric_url));
            vTaskDeleteWithCaps(nullptr);
        }, "music_playback", 12288, args, 3, &music_playback_task_handle_, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (created != pdPASS) {
            music_playback_task_handle_ = nullptr;
        }
    }

    if (created != pdPASS) {
        delete args;
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        music_playing_.store(false);
        current_music_title_.clear();
        return false;
    }

    return true;
}

void Application::MusicPlaybackTask(std::string url, std::string title, std::string artist, std::string lyric_url) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();
    auto network = board.GetNetwork();
    ESP_LOGI(TAG, "开始播放音乐: %s - %s", title.c_str(), artist.c_str());

    std::vector<MusicLyricLine> lyrics;
    size_t current_lyric_idx = 0;
    size_t last_displayed_idx = SIZE_MAX;  // 避免重复刷新
    uint32_t lyric_total_ms = 0;
    bool lyrics_loaded = false;
    std::shared_ptr<MusicLyricShare> lyric_share;

    // 歌词改为后台任务拉取：先启动音频，避免 LRCLIB/TLS 握手阻塞起播。
    // 任务栈放 PSRAM，避免 10KB 内部 SRAM 占用在显示 DMA 时加剧碎片。
    // 封装为 lambda，等音乐 HTTP 响应头到达后再决定用显式 lyric_url 还是 X-Lyric-Url。
    auto start_lyric_task = [&](const std::string& fetch_url) {
        lyric_share = std::make_shared<MusicLyricShare>();
        auto* lyric_args = new MusicLyricTaskArgs();
        lyric_args->lyric_url = fetch_url;
        lyric_args->share = lyric_share;
        BaseType_t lyric_created = xTaskCreateWithCaps([](void* arg) {
            std::unique_ptr<MusicLyricTaskArgs> args(static_cast<MusicLyricTaskArgs*>(arg));
            auto share = args->share;
            std::vector<MusicLyricLine> lyrics;
            uint32_t lyric_total_ms = 0;
            auto* network = Board::GetInstance().GetNetwork();
            const std::string& lyric_url = args->lyric_url;
            ESP_LOGI(TAG, "正在拉取歌词: %s", lyric_url.c_str());
            // 网关首次请求歌词时会同步抓取上游，容易超过默认 30s；
            // 这里用“短超时 + 退避重试”，首轮超时后等网关预热完成再取缓存。
            constexpr int kLyricAttempts = 3;
            constexpr int kLyricTimeoutsMs[kLyricAttempts] = {8000, 12000, 20000};
            constexpr int kLyricRetryDelayMs = 4000;
            std::string lyric_text;
            bool lyric_fetched = false;
            for (int attempt = 0; attempt < kLyricAttempts && !lyric_fetched; ++attempt) {
                auto lyric_http = network->CreateHttp(4);  // 用不同的 connect_id，避免和音乐流(3)的 TLS 连接冲突
                lyric_http->SetTimeout(kLyricTimeoutsMs[attempt]);
                lyric_http->SetHeader("User-Agent", SystemInfo::GetUserAgent());
                auto opened = lyric_http->Open("GET", lyric_url);
                if (!opened) {
                    ESP_LOGW(TAG, "歌词拉取失败（第 %d/%d 次）：无法连接: %s", attempt + 1,
                             kLyricAttempts, opened.error().ToString().c_str());
                } else {
                    auto status = lyric_http->GetStatusCode();
                    if (!status) {
                        ESP_LOGW(TAG, "歌词拉取失败（第 %d/%d 次）：%s", attempt + 1,
                                 kLyricAttempts, status.error().ToString().c_str());
                    } else if (*status != 200) {
                        ESP_LOGW(TAG, "歌词拉取失败（第 %d/%d 次），HTTP 状态码: %d", attempt + 1,
                                 kLyricAttempts, *status);
                    } else {
                        lyric_text = lyric_http->ReadAll();
                        lyric_fetched = true;
                    }
                }
                lyric_http->Close();
                if (!lyric_fetched && attempt + 1 < kLyricAttempts) {
                    vTaskDelay(pdMS_TO_TICKS(kLyricRetryDelayMs));
                }
            }
            if (lyric_fetched) {
                    // LRCLIB 返回 JSON：取 syncedLyrics；没有时间轴时用 plainLyrics 生成伪 LRC
                    if (lyric_url.find("lrclib.net") != std::string::npos && !lyric_text.empty()) {
                        cJSON* lrc_root = cJSON_Parse(lyric_text.c_str());
                        if (lrc_root != nullptr) {
                            cJSON* synced = cJSON_GetObjectItem(lrc_root, "syncedLyrics");
                            cJSON* plain = cJSON_GetObjectItem(lrc_root, "plainLyrics");
                            cJSON* duration = cJSON_GetObjectItem(lrc_root, "duration");
                            if (cJSON_IsNumber(duration) && duration->valuedouble > 0) {
                                lyric_total_ms = static_cast<uint32_t>(duration->valuedouble * 1000);
                            }
                            bool got_lyrics = false;
                            if (cJSON_IsString(synced) && synced->valuestring != nullptr &&
                                synced->valuestring[0] != 0) {
                                lyric_text = synced->valuestring;
                                got_lyrics = true;
                            } else if (cJSON_IsString(plain) && plain->valuestring != nullptr &&
                                       plain->valuestring[0] != 0) {
                                std::string plain_text = plain->valuestring;
                                lyric_text.clear();
                                size_t plain_pos = 0;
                                int fake_sec = 0;
                                while (plain_pos < plain_text.size()) {
                                    size_t line_end2 = plain_text.find('\n', plain_pos);
                                    if (line_end2 == std::string::npos) line_end2 = plain_text.size();
                                    std::string plain_line = plain_text.substr(plain_pos, line_end2 - plain_pos);
                                    plain_pos = line_end2 + 1;
                                    if (!plain_line.empty() && plain_line.back() == '\r') plain_line.pop_back();
                                    if (plain_line.empty()) continue;
                                    char fake_ts[32];
                                    snprintf(fake_ts, sizeof(fake_ts), "[%02d:%02d.00]", fake_sec / 60, fake_sec % 60);
                                    lyric_text += fake_ts;
                                    lyric_text += plain_line;
                                    lyric_text += "\n";
                                    fake_sec += 4;
                                }
                                got_lyrics = !lyric_text.empty();
                            }
                            if (!got_lyrics) {
                                lyric_text.clear();
                                ESP_LOGW(TAG, "LRCLIB 未返回可用歌词");
                            }
                            cJSON_Delete(lrc_root);
                        } else {
                            lyric_text.clear();
                            ESP_LOGW(TAG, "LRCLIB 响应解析失败");
                        }
                    }
                    if (!lyric_text.empty()) {
                        ESP_LOGI(TAG, "歌词拉取成功，长度=%d bytes", (int)lyric_text.size());

                        // 解析 LRC 歌词：逐行提取 [mm:ss.xx] 时间戳和纯文本
                        size_t pos = 0;
                        while (pos < lyric_text.size()) {
                            // 找到行尾
                            size_t line_end = lyric_text.find('\n', pos);
                            if (line_end == std::string::npos) line_end = lyric_text.size();
                            std::string line = lyric_text.substr(pos, line_end - pos);
                            pos = line_end + 1;

                            // 去掉行尾 \r
                            if (!line.empty() && line.back() == '\r') line.pop_back();
                            if (line.empty()) continue;

                            // 提取所有时间标签 [mm:ss.xx] 或 [mm:ss.xxx]
                            std::string pure_text;
                            std::vector<uint32_t> timestamps;
                            size_t i = 0;
                            while (i < line.size() && line[i] == '[') {
                                size_t close = line.find(']', i);
                                if (close == std::string::npos) break;
                                std::string tag = line.substr(i + 1, close - i - 1);
                                i = close + 1;

                                // 尝试解析时间 mm:ss.xx
                                int mm = 0, ss = 0, ms = 0;
                                if (sscanf(tag.c_str(), "%d:%d.%d", &mm, &ss, &ms) >= 2) {
                                    // 处理毫秒位数：.27 → 270ms, .270 → 270ms, .5 → 500ms
                                    if (ms < 10 && tag.find('.') != std::string::npos) {
                                        size_t dot = tag.find('.');
                                        size_t ms_digits = tag.size() - dot - 1;
                                        if (ms_digits == 1) ms *= 100;
                                        else if (ms_digits == 2) ms *= 10;
                                    }
                                    timestamps.push_back(mm * 60000 + ss * 1000 + ms);
                                }
                                // 非时间标签（如 [ti:标题]）直接跳过
                            }
                            pure_text = line.substr(i);

                            // 跳过空歌词和元信息行
                            if (pure_text.empty()) continue;

                            // 每个时间戳对应同一句歌词
                            for (uint32_t ts : timestamps) {
                                lyrics.push_back({ts, pure_text});
                            }
                        }

                        // 按时间排序
                        std::sort(lyrics.begin(), lyrics.end(),
                                  [](const MusicLyricLine& a, const MusicLyricLine& b) { return a.time_ms < b.time_ms; });
                        if (!lyrics.empty() && lyric_total_ms == 0) {
                            lyric_total_ms = std::max<uint32_t>(lyrics.back().time_ms, 1);
                        }

                        ESP_LOGI(TAG, "LRC 歌词解析完成，共 %d 行有效歌词", (int)lyrics.size());
                    } else {
                        ESP_LOGW(TAG, "歌词内容为空");
                    }
                } else {
                    ESP_LOGW(TAG, "歌词拉取失败：重试 %d 次后仍无法获取", kLyricAttempts);
                }

            {
                std::lock_guard<std::mutex> lock(share->mutex);
                share->lines = std::move(lyrics);
                share->total_ms = lyric_total_ms;
                share->ready = true;
            }
            vTaskDeleteWithCaps(nullptr);
        }, "music_lyric", 10240, lyric_args, 2, nullptr, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (lyric_created != pdPASS) {
            delete lyric_args;
            lyric_share.reset();
            ESP_LOGW(TAG, "创建歌词拉取任务失败，跳过歌词");
        }
    };

    constexpr int kReadBufSize = 2048;
    int out_buf_size = 8192;
    bool decoder_registered = false;
    bool playback_finished = false;
    bool playback_failed = false;
    bool notify_failed = false;
    esp_audio_err_t ret = ESP_AUDIO_ERR_OK;
    esp_audio_simple_dec_handle_t decoder = nullptr;
    esp_ae_rate_cvt_handle_t music_resampler = nullptr;
    uint8_t* in_buf = nullptr;
    uint8_t* out_buf = nullptr;
    bool info_ready = false;
    int stream_sample_rate = codec->output_sample_rate();
    int stream_channels = codec->output_channels();
    int zero_read_count = 0;
    constexpr int kMaxZeroReads = 30;  // 约 3 秒，避免网络抖动导致误判 EOF。
    size_t total_read_bytes = 0;
    size_t total_output_samples = 0;

    auto http = network->CreateHttp(3);
    do {
        http->SetHeader("User-Agent", SystemInfo::GetUserAgent());

        if (!http->Open("GET", url)) {
            ESP_LOGE(TAG, "播放音乐失败：无法打开 URL: %s", url.c_str());
            playback_failed = true;
            Schedule([display]() {
                // 音乐页可见时，必须把失败信息写到歌词区，避免用户看不到弹窗。
                display->SetMusicLyric("播放失败：链接无效或网络异常");
                display->SetMusicProgress(0, 1);
                display->SetChatMessage("system", "AI 待命");
                display->ShowNotification("音乐播放失败：网络连接异常");
                display->SwitchToHomePage();
            });
            notify_failed = true;
            break;
        }
        if (http->GetStatusCode() != 200) {
            ESP_LOGE(TAG, "播放音乐失败：HTTP 状态码 %d", http->GetStatusCode());
            playback_failed = true;
            Schedule([display]() {
                // 资源不可用时，同步更新音乐页提示，避免只在通知区显示。
                display->SetMusicLyric("播放失败：资源不可用");
                display->SetMusicProgress(0, 1);
                display->SetChatMessage("system", "AI 待命");
                display->ShowNotification("音乐播放失败：资源不可用");
                display->SwitchToHomePage();
            });
            notify_failed = true;
            break;
        }

        // 网关 /play 响应会带音乐总时长和歌词直链，优先用响应头，避免依赖模型参数。
        auto dur_header = http->GetResponseHeader("X-Audio-Duration-Ms");
        if (!dur_header.empty()) {
            long dur_ms = strtol(dur_header.c_str(), nullptr, 10);
            if (dur_ms > 0) {
                music_total_ms_.store(static_cast<uint32_t>(dur_ms));
                // LVGL 只能在主任务访问，音乐任务里必须 Schedule
                Schedule([display, dur_ms]() {
                    if (display != nullptr) {
                        display->SetMusicProgress(0, static_cast<uint32_t>(dur_ms));
                    }
                });
                ESP_LOGI(TAG, "音乐总时长（响应头）: %ld ms", dur_ms);
            }
        }
        std::string lyric_from_header = http->GetResponseHeader("X-Lyric-Url");
        const std::string& effective_lyric_url =
            !lyric_from_header.empty() ? lyric_from_header : lyric_url;
        if (!effective_lyric_url.empty() && !music_playlist_mode_.load()) {
            start_lyric_task(effective_lyric_url);
        }

        // 音乐流缓冲放在 PSRAM，避免挤占内部 SRAM（内部 SRAM 在音乐解码+重采样时最紧张）。
        in_buf = static_cast<uint8_t*>(heap_caps_malloc(kReadBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        out_buf = static_cast<uint8_t*>(heap_caps_malloc(out_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (in_buf == nullptr || out_buf == nullptr) {
            ESP_LOGE(TAG, "内存不足，无法播放音乐");
            playback_failed = true;
            break;
        }

        // 先读首个数据块，按容器魔数选择解码器。此前固定按 MP3 解码，
        // 遇到 WAV/RIFF 会被 MP3 解析器当成畸形帧，导致解码输出尺寸异常并破坏堆。
        auto first_read = http->Read(reinterpret_cast<char*>(in_buf), kReadBufSize);
        if (!first_read.has_value()) {
            ESP_LOGE(TAG, "读取音乐流失败");
            playback_failed = true;
            break;
        }
        int first_read_bytes = first_read.value();
        if (first_read_bytes <= 0) {
            ESP_LOGE(TAG, "音乐流为空");
            playback_failed = true;
            break;
        }
        const bool is_wav = first_read_bytes >= 12 &&
                            memcmp(in_buf, "RIFF", 4) == 0 &&
                            memcmp(in_buf + 8, "WAVE", 4) == 0;
        ESP_LOGI(TAG, "音乐流格式: %s", is_wav ? "WAV" : "MP3");

        ret = esp_audio_dec_register_default();
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(TAG, "注册默认解码器失败: %d", ret);
            playback_failed = true;
            break;
        }
        ret = esp_audio_simple_dec_register_default();
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(TAG, "注册简单解码器失败: %d", ret);
            playback_failed = true;
            break;
        }
        decoder_registered = true;

        esp_audio_simple_dec_cfg_t dec_cfg = {
            .dec_type = is_wav ? ESP_AUDIO_SIMPLE_DEC_TYPE_WAV : ESP_AUDIO_SIMPLE_DEC_TYPE_MP3,
            .dec_cfg = nullptr,
            .cfg_size = 0,
            .use_frame_dec = false,
        };
        ret = esp_audio_simple_dec_open(&dec_cfg, &decoder);
        if (ret != ESP_AUDIO_ERR_OK || decoder == nullptr) {
            ESP_LOGE(TAG, "打开音频解码器失败: %d", ret);
            playback_failed = true;
            break;
        }

        if (!codec->output_enabled()) {
            codec->EnableOutput(true);
        }

        bool first_chunk = true;
        while (!stop_music_playback_.load()) {
            int read_bytes = 0;
            if (first_chunk) {
                read_bytes = first_read_bytes;
                first_chunk = false;
            } else {
                auto read_result = http->Read(reinterpret_cast<char*>(in_buf), kReadBufSize);
                if (!read_result.has_value()) {
                    ESP_LOGE(TAG, "读取音乐流失败");
                    playback_failed = true;
                    break;
                }
                read_bytes = read_result.value();
            }
            if (read_bytes == 0) {
                // Content-Length 已知且已读完时立即结束，避免 EOF 后固定 30 次空读延迟。
                size_t body_length = http->GetBodyLength();
                if (body_length > 0 && total_read_bytes >= body_length) {
                    ESP_LOGI(TAG, "音乐流读取完成（Content-Length=%u）", (unsigned)body_length);
                    playback_finished = true;
                    break;
                }
                zero_read_count++;
                if (zero_read_count >= kMaxZeroReads) {
                    ESP_LOGI(TAG, "音乐流读取结束（连续空读 %d 次）", zero_read_count);
                    playback_finished = true;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            zero_read_count = 0;
            total_read_bytes += static_cast<size_t>(read_bytes);

            esp_audio_simple_dec_raw_t raw = {
                .buffer = in_buf,
                .len = static_cast<uint32_t>(read_bytes),
                .eos = read_bytes < kReadBufSize,
                .consumed = 0,
                .frame_recover = ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE,
            };

            while (raw.len > 0 && !stop_music_playback_.load()) {
                esp_audio_simple_dec_out_t out = {
                    .buffer = out_buf,
                    .len = static_cast<uint32_t>(out_buf_size),
                    .needed_size = 0,
                    .decoded_size = 0,
                };
                ret = esp_audio_simple_dec_process(decoder, &raw, &out);
                if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                    auto* new_buf = static_cast<uint8_t*>(heap_caps_realloc(out_buf, out.needed_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                    if (new_buf == nullptr) {
                        ESP_LOGE(TAG, "扩容解码输出缓冲区失败");
                        playback_failed = true;
                        break;
                    }
                    out_buf = new_buf;
                    out_buf_size = static_cast<int>(out.needed_size);
                    continue;
                }
                if (ret != ESP_AUDIO_ERR_OK) {
                    ESP_LOGW(TAG, "音频解码失败，ret=%d", ret);
                    playback_failed = true;
                    break;
                }
                // 解码器输入畸形时可能报告超过输出缓冲的尺寸；直接判失败，
                // 避免后续 vector 按错误尺寸分配并破坏堆。
                if (out.decoded_size > out.len || (out.decoded_size % sizeof(int16_t)) != 0) {
                    ESP_LOGE(TAG, "音频解码输出尺寸异常: decoded=%u len=%u", out.decoded_size, out.len);
                    playback_failed = true;
                    break;
                }

                if (!info_ready && out.decoded_size > 0) {
                    esp_audio_simple_dec_info_t dec_info = {};
                    if (esp_audio_simple_dec_get_info(decoder, &dec_info) == ESP_AUDIO_ERR_OK) {
                        stream_sample_rate = static_cast<int>(dec_info.sample_rate);
                        stream_channels = std::max(1, static_cast<int>(dec_info.channel));
                        info_ready = true;
                        ESP_LOGI(TAG, "MP3 解码信息: sample_rate=%d channel=%d", stream_sample_rate, stream_channels);
                    }
                }

                if (out.decoded_size > 0) {
                    std::vector<int16_t> pcm(out.decoded_size / sizeof(int16_t));
                    memcpy(pcm.data(), out.buffer, out.decoded_size);

                    // 先做声道转换，统一到 codec 输出声道数。
                    if (stream_channels == 2 && codec->output_channels() == 1) {
                        std::vector<int16_t> mono(pcm.size() / 2);
                        for (size_t i = 0, j = 0; i < mono.size(); ++i, j += 2) {
                            mono[i] = static_cast<int16_t>((static_cast<int32_t>(pcm[j]) + static_cast<int32_t>(pcm[j + 1])) / 2);
                        }
                        pcm = std::move(mono);
                    } else if (stream_channels == 1 && codec->output_channels() == 2) {
                        std::vector<int16_t> stereo(pcm.size() * 2);
                        for (size_t i = 0; i < pcm.size(); ++i) {
                            stereo[i * 2] = pcm[i];
                            stereo[i * 2 + 1] = pcm[i];
                        }
                        pcm = std::move(stereo);
                    }

                    // 采样率不一致时重采样，避免“变速/变调”问题。
                    if (stream_sample_rate != codec->output_sample_rate()) {
                        if (music_resampler == nullptr) {
                            esp_ae_rate_cvt_cfg_t cfg = {
                                .src_rate = static_cast<uint32_t>(stream_sample_rate),
                                .dest_rate = static_cast<uint32_t>(codec->output_sample_rate()),
                                .channel = static_cast<uint8_t>(codec->output_channels()),
                                .bits_per_sample = ESP_AUDIO_BIT16,
                                .complexity = 2,
                                .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,
                            };
                            auto cvt_ret = esp_ae_rate_cvt_open(&cfg, &music_resampler);
                            if (music_resampler == nullptr) {
                                ESP_LOGE(TAG, "创建重采样器失败: %d", cvt_ret);
                                playback_failed = true;
                                break;
                            }
                        }
                        uint32_t in_samples = static_cast<uint32_t>(pcm.size() / codec->output_channels());
                        uint32_t out_samples = 0;
                        esp_ae_rate_cvt_get_max_out_sample_num(music_resampler, in_samples, &out_samples);
                        // 上限保护：单帧 PCM 不可能超过 1M 样本，异常尺寸说明解码流已损坏。
                        if (in_samples == 0 || in_samples > (1u << 20) || out_samples == 0 || out_samples > (1u << 20)) {
                            ESP_LOGE(TAG, "重采样尺寸异常: in=%u out=%u", in_samples, out_samples);
                            playback_failed = true;
                            break;
                        }
                        std::vector<int16_t> resampled(out_samples * codec->output_channels());
                        uint32_t actual_out = out_samples;
                        esp_ae_rate_cvt_process(
                            music_resampler,
                            reinterpret_cast<esp_ae_sample_t>(pcm.data()),
                            in_samples,
                            reinterpret_cast<esp_ae_sample_t>(resampled.data()),
                            &actual_out);
                        if (actual_out > out_samples) {
                            actual_out = out_samples;
                        }
                        resampled.resize(actual_out * codec->output_channels());
                        pcm = std::move(resampled);
                    }

                    if (!pcm.empty()) {
                        total_output_samples += pcm.size();
                        // 音乐播放绕过了 AudioService，需要手动保持功放开启。
                        if (!codec->output_enabled()) {
                            codec->EnableOutput(true);
                        }
                        codec->OutputData(pcm);

                        if (!lyrics_loaded && lyric_share) {
                            std::lock_guard<std::mutex> lock(lyric_share->mutex);
                            if (lyric_share->ready) {
                                lyrics = std::move(lyric_share->lines);
                                lyric_total_ms = lyric_share->total_ms;
                                lyrics_loaded = true;
                                ESP_LOGI(TAG, "异步歌词就绪，共 %d 行", (int)lyrics.size());
                            }
                        }

                        // 计算当前播放位置（无论有没有歌词都需要）
                        uint32_t current_ms = static_cast<uint32_t>(
                            static_cast<uint64_t>(total_output_samples) * 1000
                            / (codec->output_sample_rate() * codec->output_channels()));

                        // 同步更新原子变量，供 MCP 工具查询当前进度
                        music_progress_ms_.store(current_ms);
                        uint32_t total_ms = music_total_ms_.load();
                        if (total_ms == 0 && lyric_total_ms > 0) {
                            total_ms = lyric_total_ms;
                            music_total_ms_.store(total_ms);
                        }

                        // 连续流的进度按“当前单曲”由 music_status 驱动，不能拿整条流累计位置去套单曲总时长。
                        if (!music_playlist_mode_.load()) {
                            // LVGL 只能在主任务访问；限流到约 1 秒一次，避免每个解码块都投递任务。
                            static uint32_t last_ui_progress_ms = 0;
                            if (current_ms < last_ui_progress_ms ||
                                current_ms - last_ui_progress_ms >= 1000) {
                                last_ui_progress_ms = current_ms;
                                // 总时长未知时传 0，让 SetMusicProgress 只显示播放时间
                                Schedule([display, current_ms, total_ms]() {
                                    if (display != nullptr) {
                                        display->SetMusicProgress(current_ms, total_ms);
                                    }
                                });
                            }
                        }

                        // 有歌词时同步歌词显示
                        if (!lyrics.empty()) {
                            // 向前搜索到当前时间对应的歌词行
                            while (current_lyric_idx + 1 < lyrics.size()
                                   && lyrics[current_lyric_idx + 1].time_ms <= current_ms) {
                                current_lyric_idx++;
                            }
                            // 歌词行变化时更新屏幕显示（传三行：上一句\n当前句\n下一句）
                            if (current_lyric_idx != last_displayed_idx) {
                                last_displayed_idx = current_lyric_idx;
                                std::string prev_line = (current_lyric_idx > 0) ? lyrics[current_lyric_idx - 1].text : "";
                                std::string curr_line = lyrics[current_lyric_idx].text;
                                std::string next_line = (current_lyric_idx + 1 < lyrics.size()) ? lyrics[current_lyric_idx + 1].text : "";
                                UpdateMusicLyric(prev_line + "\n" + curr_line + "\n" + next_line);
                            }
                        }

                    }
                }

                raw.len -= raw.consumed;
                raw.buffer += raw.consumed;
            }

            if (playback_failed) {
                break;
            }
        }
    } while (false);

    if (music_resampler != nullptr) {
        esp_ae_rate_cvt_close(music_resampler);
    }
    if (in_buf != nullptr) {
        heap_caps_free(in_buf);
    }
    if (out_buf != nullptr) {
        heap_caps_free(out_buf);
    }
    if (decoder != nullptr) {
        esp_audio_simple_dec_close(decoder);
    }
    if (decoder_registered) {
        esp_audio_simple_dec_unregister_default();
        esp_audio_dec_unregister_default();
    }
    if (http) {
        http->Close();
    }
    audio_service_.SetExternalPlaybackActive(false);

    bool stopped_by_user = stop_music_playback_.load();
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        music_playing_.store(false);
        stop_music_playback_.store(false);
        music_playback_task_handle_ = nullptr;
        // 记录刚播完的 URL 和时间戳，用于防重播保护
        last_played_url_ = url;
        last_play_finished_ms_ = esp_timer_get_time() / 1000;

        current_music_title_.clear();
    }

    // 播放结束，恢复 WiFi 省电模式
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    if (stopped_by_user) {
        ESP_LOGI(TAG, "音乐播放已被用户中断，累计读取=%u bytes, 输出=%u samples",
                 static_cast<unsigned>(total_read_bytes),
                 static_cast<unsigned>(total_output_samples));
        return;
    }
    if (playback_failed && !notify_failed) {
        ESP_LOGW(TAG, "音乐播放失败，累计读取=%u bytes, 输出=%u samples",
                 static_cast<unsigned>(total_read_bytes),
                 static_cast<unsigned>(total_output_samples));
        Schedule([display]() {
            display->SetMusicLyric("播放失败：请稍后重试");
            display->SetMusicProgress(0, 1);
            display->SetChatMessage("system", "AI 待命");
            display->ShowNotification("音乐播放失败");
            display->SwitchToHomePage();
            if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                display->SetStatus(Lang::Strings::STANDBY);
            }
        });
        return;
    }
    if (playback_finished) {
        ESP_LOGI(TAG, "音乐播放结束，累计读取=%u bytes, 输出=%u samples",
                 static_cast<unsigned>(total_read_bytes),
                 static_cast<unsigned>(total_output_samples));
        Schedule([display]() {
            // 清除歌词/聊天消息区域，恢复待命状态
            display->SetMusicLyric("");
            display->SetMusicProgress(0, 1);
            // 播放结束后主动重置 AI 文案，避免停留在上一条工具/提示文本
            display->SetChatMessage("system", "AI 待命");
            display->ShowNotification("音乐播放结束");
            // 自动返回天气主页，避免停留在空白音乐页
            display->SwitchToHomePage();
            if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                display->SetStatus(Lang::Strings::STANDBY);
            }
        });
    }
}

bool Application::StopMusicPlayback(bool clear_lyric) {
    TaskHandle_t handle = nullptr;
    {
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        handle = music_playback_task_handle_;
        if (handle == nullptr) {
            music_playing_.store(false);
            music_playlist_mode_.store(false);
            current_music_title_.clear();
        } else {
            stop_music_playback_.store(true);
        }
    }

    // 等待播放任务主动退出，避免直接删任务导致解码器/HTTP 资源泄漏。
    // HTTP 读取可能长时间阻塞，这里设置上限，避免主事件循环被永久挂住。
    constexpr TickType_t kStopWaitTicks = pdMS_TO_TICKS(3000);
    const TickType_t wait_start = xTaskGetTickCount();
    while (handle != nullptr) {
        if ((xTaskGetTickCount() - wait_start) >= kStopWaitTicks) {
            ESP_LOGE(TAG, "音乐播放任务在 %d ms 内未退出，停止等待", 3000);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
        std::lock_guard<std::mutex> lock(music_playback_mutex_);
        handle = music_playback_task_handle_;
    }

    if (clear_lyric) {
        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            display->SetMusicLyric("");
            display->SetMusicProgress(0, 1);
            display->SetChatMessage("system", "AI 待命");
            // 播放停止后强制回到天气主页（而非详情页）
            display->SwitchToHomePage();
            if (GetDeviceState() == kDeviceStateIdle) {
                display->SetStatus(Lang::Strings::STANDBY);
            }
        });
    }
    return true;
}

void Application::UpdateMusicLyric(const std::string& lyric) {
    if (!IsMusicPlaying()) {
        return;
    }
    Schedule([lyric]() {
        auto display = Board::GetInstance().GetDisplay();
        // 歌词刷新时确保音乐页可见，避免内容落在首页 AI 区域
        display->SwitchToMusicPage();
        display->SetMusicLyric(lyric.c_str());
    });
}

void Application::ResetProtocol() {
    StopMusicPlayback();

    Schedule([this]() {
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
        recording_active_.store(false);
        if (vad_silence_timer_ != nullptr) {
            esp_timer_stop(vad_silence_timer_);
        }
        if (openai_client_) {
            openai_client_->Cancel();
        }
        if (ntfy_client_) {
            ntfy_client_->Stop();
        }
        if (config_web_server_) {
            config_web_server_->Stop();
        }
        audio_service_.ResetDecoder();
    });
}
