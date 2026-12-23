#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "mcp_server.h"
#include "meeting_recorder.h"
#include "mqtt_protocol.h"
#include "network_route.h"
#include "settings.h"
#include "system_info.h"
#include "text_glyph_payload.h"
#include "websocket_protocol.h"

#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <algorithm>
#include <cstring>
#include <limits>

#define TAG "Application"

Application::Application() : notify_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {.callback =
                                                    [](void* arg) {
                                                        Application* app = (Application*)arg;
                                                        xEventGroupSetBits(app->event_group_,
                                                                           MAIN_EVENT_CLOCK_TICK);
                                                    },
                                                .arg = this,
                                                .dispatch_method = ESP_TIMER_TASK,
                                                .name = "clock_timer",
                                                .skip_unhandled_events = true};
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);

    esp_timer_create_args_t turn_sync_timer_args = {
        .callback =
            [](void* arg) {
                Application* app = (Application*)arg;
                app->Schedule([app]() { app->turn_sync_.Tick(app->NowMs()); });
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "turn_sync_timer",
        .skip_unhandled_events = true};
    esp_timer_create(&turn_sync_timer_args, &turn_sync_timer_handle_);
}

Application::~Application() {
    notify_player_.Stop();
    notify_mqtt_network_ready_ = false;
    if (notify_mqtt_reconnect_timer_ != nullptr) {
        esp_timer_stop(notify_mqtt_reconnect_timer_);
        esp_timer_delete(notify_mqtt_reconnect_timer_);
    }
    if (notify_timeout_timer_ != nullptr) {
        esp_timer_stop(notify_timeout_timer_);
        esp_timer_delete(notify_timeout_timer_);
    }
    if (notify_idle_delay_timer_ != nullptr) {
        esp_timer_stop(notify_idle_delay_timer_);
        esp_timer_delete(notify_idle_delay_timer_);
    }
    notify_mqtt_.reset();
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    if (startup_wake_word_hint_timer_ != nullptr) {
        esp_timer_stop(startup_wake_word_hint_timer_);
        esp_timer_delete(startup_wake_word_hint_timer_);
    }
    if (turn_sync_timer_handle_ != nullptr) {
        esp_timer_stop(turn_sync_timer_handle_);
        esp_timer_delete(turn_sync_timer_handle_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) { return state_machine_.TransitionTo(state); }

void Application::Initialize() {
    auto& board = Board::GetInstance();
    const esp_reset_reason_t reset_reason = esp_reset_reason();
    ESP_LOGI(TAG,
             "Boot reset_reason=%d (%s) sram_free=%u sram_min=%u psram_free=%u psram_min=%u",
             static_cast<int>(reset_reason), Board::ResetReasonName(reset_reason),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
             static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM)));
    InitializeSessionModes();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
    presentation_store_.SetObserver([this](const RenderState& state) {
        ApplyRenderStateToDisplay(state);
    });
    presentation_store_.Update(
        [](PresentationInputs& in) {
            in.mode = DeviceMode::kBooting;
            in.device_state = kDeviceStateStarting;
            in.subtitle = SystemInfo::GetUserAgent();
        },
        NowMs());

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();
    ESP_LOGI(TAG, "After board/audio init");
    SystemInfo::PrintHeapStats();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        const int64_t now_ms = esp_timer_get_time() / 1000;
        Schedule([this, now_ms]() {
            if (audio_service_.IsPlaybackIdle()) {
                turn_sync_.OnPlaybackDrained(now_ms);
            }
        });
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
    callbacks.on_first_audio_frame_played = [this](uint32_t turn_id, uint32_t cue_id) {
        const int64_t now_ms = esp_timer_get_time() / 1000;
        Schedule([this, turn_id, cue_id, now_ms]() {
            turn_sync_.OnFirstAudioFramePlayed(turn_id, cue_id, now_ms);
        });
    };
    callbacks.on_cue_activated = [this](uint32_t turn_id, uint32_t cue_id) {
        const int64_t now_ms = esp_timer_get_time() / 1000;
        Schedule([this, turn_id, cue_id, now_ms]() {
            turn_sync_.OnCueActivated(turn_id, cue_id, now_ms);
        });
    };
    audio_service_.SetCallbacks(callbacks);

    turn_sync_.SetCallbacks(TurnSyncCallbacks{
        .on_state_transition = [this](DeviceState target_state) { SetDeviceState(target_state); },
        .on_send_turn_ack =
            [this](uint32_t turn_id, const std::string& event, uint32_t played_ms,
                   uint32_t last_cue_id) {
                if (main_task_handle_ != nullptr &&
                    xTaskGetCurrentTaskHandle() == main_task_handle_) {
                    if (protocol_) {
                        protocol_->SendTurnAck(turn_id, event, played_ms, last_cue_id);
                    }
                } else {
                    Schedule([this, turn_id, event, played_ms, last_cue_id]() {
                        if (protocol_) {
                            protocol_->SendTurnAck(turn_id, event, played_ms, last_cue_id);
                        }
                    });
                }
            },
        .on_present_cue =
            [this, display](const TurnCueEntry& cue) {
                if (!cue.glyphs.empty()) {
                    display->AddTextGlyphs(cue.glyphs, cue.glyph_bpp);
                }
                presentation_store_.SetConversationCue(cue.emotion, cue.text, NowMs());
            },
        .on_stt_final =
            [this, display](const std::string& text, std::vector<TextGlyph> glyphs,
                            uint8_t glyph_bpp) {
                ESP_LOGI(TAG, ">> %s", text.c_str());
                Schedule([this, display, text, glyphs = std::move(glyphs), glyph_bpp]() {
                    if (!glyphs.empty()) {
                        display->AddTextGlyphs(glyphs, glyph_bpp);
                    }
                    presentation_store_.SetSubtitle(text, NowMs());
                });
            },
        .on_reset_decoder = [this]() { audio_service_.ResetDecoder(); },
        .is_playback_idle = [this]() { return audio_service_.IsPlaybackIdle(); },
        .on_log = {},
        .on_thinking_heartbeat = {},
        .on_start_listening =
            [this]() {
                if (main_task_handle_ != nullptr &&
                    xTaskGetCurrentTaskHandle() == main_task_handle_) {
                    StartListeningAudio();
                } else {
                    Schedule([this]() { StartListeningAudio(); });
                }
            },
        .on_play_popup = [this]() { play_popup_on_listening_ = true; },
        .on_send_abort =
            [this](uint32_t turn_id, uint32_t played_ms) {
                if (protocol_) {
                    protocol_->SendAbortTurn(turn_id, played_ms);
                }
            },
        .on_arm_timer = [this](uint32_t delay_ms) { ArmTurnSyncTimer(delay_ms); },
    });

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
                network_connected_.store(false, std::memory_order_release);
                xEventGroupClearBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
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
                network_connected_.store(true, std::memory_order_release);
                xEventGroupClearBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                network_connected_.store(false, std::memory_order_release);
                xEventGroupClearBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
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
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);
    main_task_handle_ = xTaskGetCurrentTaskHandle();

    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE | MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING | MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_STARTUP_HINT_TIMEOUT |
        MAIN_EVENT_PROTOCOL_PENDING | MAIN_EVENT_DISMISS_NOTIFICATION;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            if (session_arbiter_.current_mode() != DeviceMode::kMeetingRecording) {
                if (session_arbiter_.current_mode() == DeviceMode::kNotification) {
                    StopNotification();
                }
                SetDeviceState(kDeviceStateIdle);
                Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel",
                      Lang::Sounds::OGG_EXCLAMATION);
            } else {
                ESP_LOGW(TAG, "Ignoring protocol error during meeting recording: %s",
                         last_error_message_.c_str());
                last_error_message_.clear();
            }
        }

        if (bits & (MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED)) {
            if (network_connected_.load(std::memory_order_acquire)) {
                HandleNetworkConnectedEvent();
            } else {
                HandleNetworkDisconnectedEvent();
            }
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
                if (MeetingRecorder::GetInstance().IsPendingStart() &&
                    GetDeviceState() != kDeviceStateSpeaking &&
                    GetDeviceState() != kDeviceStateThinking) {
                    MeetingRecorder::GetInstance().OnPlaybackOrConversationIdle();
                }
            }
            // Deferred listening start (auto mode): the playback queue has
            // drained, so it is now safe to enable voice processing.
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdle()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
        }

        if (bits & MAIN_EVENT_DISMISS_NOTIFICATION) {
            if (session_arbiter_.current_mode() == DeviceMode::kNotification ||
                notify_visual_active_) {
                ESP_LOGI(TAG, "Notification dismissed by user interaction");
                StopNotification();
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

        if ((bits & MAIN_EVENT_PROTOCOL_PENDING) && protocol_) {
            protocol_->ProcessPending();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
                    // Drop the remaining packets. Leaving them in the queue would
                    // stall the Opus codec task (it waits for queue space), which in
                    // turn deadlocks the whole audio input pipeline, as no new
                    // MAIN_EVENT_SEND_AUDIO event would ever be triggered again.
                    while (audio_service_.PopPacketFromSendQueue())
                        ;
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            MeetingRecorder::GetInstance().OnClockTick();
            presentation_store_.Tick(NowMs());
            turn_sync_.Tick(NowMs());
            auto display = Board::GetInstance().GetDisplay();
            if (session_arbiter_.current_mode() != DeviceMode::kMeetingRecording) {
                display->UpdateStatusBar();
            }

            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
                // SystemInfo::PrintTaskList();
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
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
    {
        auto& board = Board::GetInstance();
        int bat_level = -1;
        bool charging = false;
        bool discharging = false;
        board.GetBatteryLevel(bat_level, charging, discharging);
        ESP_LOGI(TAG, "Power status: battery=%d%% vbus=%d charging=%d discharging=%d",
                 bat_level, board.IsVbusIn() ? 1 : 0, charging ? 1 : 0, discharging ? 1 : 0);
    }
    NetworkRoute::InvalidateOtaRefresh();
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate(
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                app->ActivationTask();
                app->activation_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "activation", 4096 * 2, this, 2, &activation_task_handle_);
    } else if (state != kDeviceStateActivating) {
        StartOtaRouteRefreshAsync();
    }

    // Update the status bar immediately to show the network state
    presentation_store_.SetWifiConnected(true, NowMs());
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);

    notify_mqtt_network_ready_ = true;
    StartNotifyMqttConnectAsync();
}

void Application::HandleNetworkDisconnectedEvent() {
    notify_mqtt_network_ready_ = false;
    StopNotifyMqtt();
    NetworkRoute::InvalidateOtaRefresh();
    presentation_store_.SetWifiConnected(false, NowMs());

    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (session_arbiter_.current_mode() == DeviceMode::kNotification) {
        StopNotification();
    }
    if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
        state == kDeviceStateThinking || state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    session_arbiter_.SwitchTo(DeviceMode::kConversation);
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();

    // Protocol start may have already raised MAIN_EVENT_ERROR. Do not replace
    // that alert with the "ready" UI/sound — the main loop can process both
    // events back-to-back because the activation task is lower priority.
    const bool has_error = !last_error_message_.empty();
    if (!startup_completed_) {
        startup_completed_ = true;
        pending_startup_wake_word_hint_ = !has_error;
    }
    if (!has_error) {
        auto display = Board::GetInstance().GetDisplay();
        std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
        display->ShowNotification(message.c_str());
        presentation_store_.SetSubtitle("", NowMs());
    }

    // Release OTA object after activation is complete
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    if (!has_error) {
        Schedule([this]() {
            // Play the success sound to indicate the device is ready
            audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
        });
    }
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    CheckNewVersion();

    // Log resolved meeting upload base URL for the active Wi-Fi route
    (void)MeetingRecorder::GetInstance().ResolveBaseUrl();

    // Initialize the protocol
    InitializeProtocol();

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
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
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        session_arbiter_.ForceSwitchTo(DeviceMode::kUpgrading);
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        presentation_store_.SetSubtitle(Lang::Strings::PLEASE_WAIT, NowMs());

        bool success =
            assets.Download(download_url, [this](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([this, message = std::string(buffer)]() {
                    presentation_store_.SetSubtitle(message, NowMs());
                });
            });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            session_arbiter_.ForceSwitchTo(DeviceMode::kBooting);
            SetDeviceState(kDeviceStateActivating);
            return;
        }
        session_arbiter_.ForceSwitchTo(DeviceMode::kBooting);
    }

    // Apply assets
    assets.Apply();
    presentation_store_.SetSubtitle("", NowMs());
    if (!display->SupportsRenderState()) {
        if (!display->SetEmotion("robot_2")) {
            display->SetEmotion("neutral");
        }
    } else {
        presentation_store_.SetConversationEmotion("neutral", NowMs());
    }
}

void Application::CheckNewVersion() {
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10;  // Initial retry delay in seconds

    auto& board = Board::GetInstance();
    while (true) {
        presentation_store_.SetStatusText(Lang::Strings::CHECKING_NEW_VERSION, NowMs());

        auto check = ota_->CheckVersion();
        if (!check) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            const auto& err = check.error();
            char error_message[160];
            int error_message_length =
                snprintf(error_message, sizeof(error_message), "%s", err.ToString().c_str());
            if (error_message_length < 0 ||
                error_message_length >= static_cast<int>(sizeof(error_message))) {
                snprintf(error_message, sizeof(error_message), "%s", err.Message());
            }

            char buffer[320];
            int alert_message_length =
                snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED,
                         retry_delay, error_message);
            if (alert_message_length < 0 ||
                alert_message_length >= static_cast<int>(sizeof(buffer))) {
                snprintf(buffer, sizeof(buffer), "%s", err.Message());
            }
            Alert(Lang::Strings::ERROR, buffer, "cloud_off", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay,
                     retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2;  // Double the retry delay
            continue;
        }
        retry_count = 0;
        retry_delay = 10;  // Reset retry delay

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return;  // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid
        ota_->MarkCurrentVersionValid();
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        presentation_store_.SetStatusText(Lang::Strings::ACTIVATION, NowMs());
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    presentation_store_.SetStatusText(Lang::Strings::LOADING_PROTOCOL, NowMs());

    if (ota_->HasMqttConfig()) {
        ESP_LOGI(TAG, "Protocol initialized: MqttProtocol");
        protocol_ = std::make_unique<MqttProtocol>();
    } else {
        if (!ota_->HasWebsocketConfig()) {
            Settings ws_settings("websocket", false);
            const std::string cached_ws_url = ws_settings.GetString("url");
            ESP_LOGW(TAG,
                     "No MQTT/WebSocket protocol in OTA config; defaulting to WebsocketProtocol "
                     "(cached_ws=%s) for NetworkRoute recovery",
                     cached_ws_url.empty() ? "<empty>" : cached_ws_url.c_str());
        } else {
            ESP_LOGI(TAG, "Protocol initialized: WebsocketProtocol");
        }
        protocol_ = std::make_unique<WebsocketProtocol>();
    }

    protocol_->OnConnected([this]() { DismissAlert(); });
    protocol_->OnTurnSyncV2Negotiated([this]() { turn_sync_.ActivateV2(); });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });

    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (session_arbiter_.current_mode() != DeviceMode::kConversation) {
            return;
        }
        if (turn_sync_.IsV2Active()) {
            uint32_t pkt_turn_id = 0;
            uint32_t pkt_cue_id = 0;
            if (!turn_sync_.PrepareIncomingAudioPacket(pkt_turn_id, pkt_cue_id)) {
                return;
            }
            turn_sync_.OnAudioFramePlayed(NowMs());
            packet->turn_id = pkt_turn_id;
            packet->cue_id = pkt_cue_id;
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
            return;
        }
        if ((GetDeviceState() == kDeviceStateSpeaking && !tts_aborted_.load()) ||
            tts_receiving_.load()) {
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
        }
    });

    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        turn_sync_.ResetSession();
        audio_service_.ResetTurnPlaybackTracking();
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG,
                     "Server sample rate %d does not match device output sample rate %d, "
                     "resampling may cause distortion",
                     protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });

    protocol_->OnAudioChannelClosed([this, &board]() {
        InvalidateTtsStream(true);
        turn_sync_.ResetSession();
        audio_service_.ResetTurnPlaybackTracking();
        if (session_arbiter_.current_mode() == DeviceMode::kMeetingRecording) {
            return;
        }
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        Schedule([this]() {
            if (session_arbiter_.current_mode() == DeviceMode::kMeetingRecording) {
                return;
            }
            presentation_store_.SetSubtitle("", NowMs());
            SetDeviceState(kDeviceStateIdle);
            if (MeetingRecorder::GetInstance().IsPendingStart() &&
                audio_service_.IsPlaybackIdle()) {
                MeetingRecorder::GetInstance().OnPlaybackOrConversationIdle();
            }
        });
    });

    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "Incoming JSON message has no type");
            return;
        }
        auto parse_positive_u32 = [](const cJSON* obj, const char* key, uint32_t& out) -> bool {
            const cJSON* item = cJSON_GetObjectItem(obj, key);
            if (!cJSON_IsNumber(item) || item->valuedouble < 1.0 ||
                item->valuedouble > static_cast<double>(std::numeric_limits<uint32_t>::max())) {
                return false;
            }
            out = static_cast<uint32_t>(item->valuedouble);
            return true;
        };
        if (strcmp(type->valuestring, "turn.state") == 0) {
            if (session_arbiter_.current_mode() != DeviceMode::kConversation) {
                return;
            }
            uint32_t turn_id = 0;
            auto state = cJSON_GetObjectItem(root, "state");
            if (!parse_positive_u32(root, "turn_id", turn_id) || !cJSON_IsString(state)) {
                ESP_LOGW(TAG, "Ignoring invalid turn.state message");
                return;
            }
            turn_sync_.OnTurnState(turn_id, state->valuestring, esp_timer_get_time() / 1000);
        } else if (strcmp(type->valuestring, "stt.final") == 0) {
            if (session_arbiter_.current_mode() != DeviceMode::kConversation) {
                return;
            }
            uint32_t turn_id = 0;
            auto text = cJSON_GetObjectItem(root, "text");
            if (!parse_positive_u32(root, "turn_id", turn_id) || !cJSON_IsString(text)) {
                ESP_LOGW(TAG, "Ignoring invalid stt.final message");
                return;
            }
            std::vector<TextGlyph> glyphs;
            uint8_t bpp = 0;
            if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                glyphs.clear();
            }
            turn_sync_.OnSttFinal(turn_id, text->valuestring, std::move(glyphs), bpp);
        } else if (strcmp(type->valuestring, "turn.cue") == 0) {
            if (session_arbiter_.current_mode() != DeviceMode::kConversation) {
                return;
            }
            uint32_t turn_id = 0;
            uint32_t cue_id = 0;
            auto text = cJSON_GetObjectItem(root, "text");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (!parse_positive_u32(root, "turn_id", turn_id) ||
                !parse_positive_u32(root, "cue_id", cue_id) || !cJSON_IsString(text) ||
                !cJSON_IsString(emotion)) {
                ESP_LOGW(TAG, "Ignoring invalid turn.cue message");
                return;
            }
            std::vector<TextGlyph> glyphs;
            uint8_t bpp = 0;
            if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                glyphs.clear();
            }
            TurnCueEntry entry;
            entry.turn_id = turn_id;
            entry.cue_id = cue_id;
            entry.text = text->valuestring;
            entry.emotion = emotion->valuestring;
            entry.glyphs = std::move(glyphs);
            entry.glyph_bpp = bpp;
            auto display_only = cJSON_GetObjectItem(root, "display_only");
            if (cJSON_IsTrue(display_only)) {
                entry.display_only = true;
            }
            auto hold_ms = cJSON_GetObjectItem(root, "hold_ms");
            if (cJSON_IsNumber(hold_ms) && hold_ms->valuedouble > 0.0 &&
                hold_ms->valuedouble <= 60000.0) {
                entry.hold_ms = static_cast<uint32_t>(hold_ms->valuedouble);
            }
            turn_sync_.OnTurnCue(std::move(entry));
        } else if (strcmp(type->valuestring, "turn.audio_end") == 0) {
            if (session_arbiter_.current_mode() != DeviceMode::kConversation) {
                return;
            }
            uint32_t turn_id = 0;
            auto next_state = cJSON_GetObjectItem(root, "next_state");
            if (!parse_positive_u32(root, "turn_id", turn_id) || !cJSON_IsString(next_state)) {
                ESP_LOGW(TAG, "Ignoring invalid turn.audio_end message");
                return;
            }
            const int64_t now_ms = esp_timer_get_time() / 1000;
            std::string next_state_str(next_state->valuestring);
            Schedule([this, turn_id, next_state_str = std::move(next_state_str), now_ms]() {
                if (session_arbiter_.current_mode() != DeviceMode::kConversation) {
                    return;
                }
                turn_sync_.OnTurnAudioEnd(turn_id, next_state_str, now_ms);
            });
        } else if (strcmp(type->valuestring, "notify") == 0) {
            auto audio_url = cJSON_GetObjectItem(root, "audio_url");
            if (!cJSON_IsString(audio_url) || audio_url->valuestring[0] == '\0') {
                ESP_LOGW(TAG, "Notify message requires audio_url");
                return;
            }

            std::vector<NotifySubtitle> subtitles;
            auto subtitles_json = cJSON_GetObjectItem(root, "subtitles");
            if (subtitles_json != nullptr && !cJSON_IsArray(subtitles_json)) {
                ESP_LOGW(TAG, "Notify subtitles must be an array");
                return;
            }
            if (cJSON_IsArray(subtitles_json)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach (item, subtitles_json) {
                    auto start_ms = cJSON_GetObjectItem(item, "start_ms");
                    auto text = cJSON_GetObjectItem(item, "text");
                    if (!cJSON_IsNumber(start_ms) || start_ms->valuedouble < 0 ||
                        start_ms->valuedouble > std::numeric_limits<uint32_t>::max() ||
                        !cJSON_IsString(text)) {
                        ESP_LOGW(TAG, "Ignoring invalid notify subtitle");
                        continue;
                    }
                    subtitles.push_back({.start_ms = static_cast<uint32_t>(start_ms->valuedouble),
                                         .text = text->valuestring});
                }
            }

            Schedule([this, url = std::string(audio_url->valuestring),
                      subtitles = std::move(subtitles)]() mutable {
                StartNotification(std::move(url), std::move(subtitles));
            });
        } else if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (!cJSON_IsString(state)) {
                return;
            }
            if (strcmp(state->valuestring, "start") == 0) {
                if (session_arbiter_.current_mode() != DeviceMode::kConversation) {
                    return;
                }
                uint32_t seq = 0;
                {
                    std::lock_guard<std::mutex> lock(tts_ctrl_mutex_);
                    seq = NextTtsStreamSeqLocked();
                    tts_receiving_.store(false);
                    tts_prepared_seq_.store(0);
                }
                audio_service_.ResetDecoder();
                {
                    std::lock_guard<std::mutex> lock(tts_ctrl_mutex_);
                    if (tts_stream_seq_.load() != seq) {
                        return;
                    }
                    tts_prepared_seq_.store(seq);
                    tts_aborted_.store(false);
                    tts_receiving_.store(true);
                }
                Schedule([this, seq]() {
                    if (tts_stream_seq_.load() != seq) {
                        return;
                    }
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        uint32_t expected = seq;
                        tts_prepared_seq_.compare_exchange_strong(expected, 0);
                        return;
                    }
                    if (!SetDeviceState(kDeviceStateSpeaking)) {
                        std::lock_guard<std::mutex> lock(tts_ctrl_mutex_);
                        uint32_t expected = seq;
                        tts_prepared_seq_.compare_exchange_strong(expected, 0);
                        if (tts_stream_seq_.load() == seq) {
                            tts_receiving_.store(false);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                uint32_t stop_seq = 0;
                {
                    std::lock_guard<std::mutex> lock(tts_ctrl_mutex_);
                    stop_seq = tts_stream_seq_.load();
                    tts_receiving_.store(false);
                }
                Schedule([this, stop_seq]() {
                    if (tts_stream_seq_.load() != stop_seq) {
                        return;
                    }
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        uint32_t expected = stop_seq;
                        tts_prepared_seq_.compare_exchange_strong(expected, 0);
                        if (MeetingRecorder::GetInstance().IsPendingStart()) {
                            SetDeviceState(kDeviceStateIdle);
                            if (audio_service_.IsPlaybackIdle()) {
                                MeetingRecorder::GetInstance().OnPlaybackOrConversationIdle();
                            }
                        } else if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    } else if (MeetingRecorder::GetInstance().IsPendingStart()) {
                        uint32_t expected = stop_seq;
                        tts_prepared_seq_.compare_exchange_strong(expected, 0);
                        SetDeviceState(kDeviceStateIdle);
                        if (audio_service_.IsPlaybackIdle()) {
                            MeetingRecorder::GetInstance().OnPlaybackOrConversationIdle();
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    std::vector<TextGlyph> glyphs;
                    uint8_t bpp = 0;
                    if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                        glyphs.clear();
                    }
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([this, display, message = std::string(text->valuestring),
                              glyphs = std::move(glyphs), bpp]() {
                        if (!glyphs.empty()) {
                            display->AddTextGlyphs(glyphs, bpp);
                        }
                        presentation_store_.SetSubtitle(message, NowMs());
                    });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                std::vector<TextGlyph> glyphs;
                uint8_t bpp = 0;
                if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                    glyphs.clear();
                }
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                Schedule([this, display, message = std::string(text->valuestring),
                          glyphs = std::move(glyphs), bpp]() {
                    if (!glyphs.empty()) {
                        display->AddTextGlyphs(glyphs, bpp);
                    }
                    presentation_store_.SetSubtitle(message, NowMs());
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([this, emotion_str = std::string(emotion->valuestring)]() {
                    presentation_store_.SetConversationEmotion(emotion_str, NowMs());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() { Reboot(); });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring,
                      Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            CJsonStringUniquePtr root_json(cJSON_PrintUnformatted(root));
            ESP_LOGI(TAG, "Received custom message: %s", root_json ? root_json.get() : "");
            if (cJSON_IsObject(payload)) {
                CJsonStringUniquePtr payload_json(cJSON_PrintUnformatted(payload));
                if (payload_json) {
                    Schedule([this, display, payload_str = std::string(payload_json.get())]() {
                        display->SetChatMessage("system", payload_str.c_str());
                    });
                }
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });

    protocol_->Start();
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{
        {digit_sound{'0', Lang::Sounds::OGG_0}, digit_sound{'1', Lang::Sounds::OGG_1},
         digit_sound{'2', Lang::Sounds::OGG_2}, digit_sound{'3', Lang::Sounds::OGG_3},
         digit_sound{'4', Lang::Sounds::OGG_4}, digit_sound{'5', Lang::Sounds::OGG_5},
         digit_sound{'6', Lang::Sounds::OGG_6}, digit_sound{'7', Lang::Sounds::OGG_7},
         digit_sound{'8', Lang::Sounds::OGG_8}, digit_sound{'9', Lang::Sounds::OGG_9}}};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
                               [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    presentation_store_.SetSystemAlert(
        true, status != nullptr ? status : "", message != nullptr ? message : "",
        emotion != nullptr ? emotion : "", NowMs());
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    last_error_message_.clear();
    presentation_store_.SetSystemAlert(false, "", "", "", NowMs());
    if (GetDeviceState() == kDeviceStateIdle) {
        presentation_store_.Update(
            [](PresentationInputs& in) {
                in.status_text = Lang::Strings::STANDBY;
                in.conversation_emotion = "neutral";
                in.subtitle.clear();
            },
            NowMs());
    }
}

void Application::DismissNotification() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_DISMISS_NOTIFICATION);
}

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::StartListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING); }

void Application::StopListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING); }

void Application::HandleToggleChatEvent() {
    const auto mode = session_arbiter_.current_mode();
    if (mode == DeviceMode::kMeetingRecording || mode == DeviceMode::kUpgrading) {
        return;
    }
    auto state = GetDeviceState();

    if (mode == DeviceMode::kNotification || notify_visual_active_) {
        StopNotification();
        return;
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

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateThinking) {
        if (turn_sync_.IsV2Active()) {
            InvalidateTtsStream(true);
            turn_sync_.OnUserInterrupt(NowMs(), state == kDeviceStateSpeaking);
        } else {
            AbortSpeaking(kAbortReasonNone);
        }
    } else if (state == kDeviceStateListening) {
        protocol_->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error)
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    const auto mode = session_arbiter_.current_mode();
    if (mode == DeviceMode::kMeetingRecording || mode == DeviceMode::kUpgrading) {
        return;
    }
    auto state = GetDeviceState();

    if (mode == DeviceMode::kNotification || notify_visual_active_) {
        StopNotification();
        state = GetDeviceState();
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() { ContinueOpenAudioChannel(kListeningModeManualStop); });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateThinking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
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
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    const auto mode = session_arbiter_.current_mode();
    if (!protocol_ || mode == DeviceMode::kMeetingRecording || mode == DeviceMode::kUpgrading) {
        return;
    }

    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    if (mode == DeviceMode::kNotification) {
        StopNotification();
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateIdle) {
        if (notify_visual_active_) {
            StopNotification();
        }
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateThinking ||
               state == kDeviceStateListening) {
        if (turn_sync_.IsV2Active() &&
            (state == kDeviceStateSpeaking || state == kDeviceStateThinking)) {
            ESP_LOGW(TAG, "Ignoring wake word during V2 %s state",
                     DeviceStateMachine::GetStateName(state));
            audio_service_.EnableWakeWordDetection(false);
            return;
        }
        AbortSpeaking(kAbortReasonWakeWordDetected);
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue())
            ;

        if (state == kDeviceStateListening) {
            if (!turn_sync_.IsV2Active()) {
                protocol_->SendStartListening(GetDefaultListeningMode());
            }
            audio_service_.ResetDecoder();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            ConfigureWakeWordForListening();
        } else {
            // Play popup sound and start listening again
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginWakeWordInvoke(const std::string& wake_word) {
    // Always pass through the connecting state, even if the audio channel is
    // already opened. ContinueWakeWordInvoke() rejects any other state, so
    // skipping this transition would silently drop the wake word invocation.
    if (!SetDeviceState(kDeviceStateConnecting)) {
        // Wake word detection was stopped by the detection itself; restore it
        // so the device does not become unresponsive to wake words.
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        // Schedule to let the state change be processed first (UI update),
        // then continue with OpenAudioChannel which may block for ~1 second
        Schedule([this, wake_word]() { ContinueWakeWordInvoke(wake_word); });
        return;
    }
    // Channel already opened, continue directly
    ContinueWakeWordInvoke(wake_word);
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error), and
            // wake word detection is re-enabled by the idle state handler.
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    if (turn_sync_.IsV2Active()) {
        // V2 fast wake: skip blocking 2s wake-word Opus encode/upload; send detect immediately.
        protocol_->SendWakeWordDetected(wake_word);
        listening_mode_ = GetDefaultListeningMode();
        turn_sync_.OnWakeDetectedSent(NowMs());
    } else {
        audio_service_.EncodeWakeWord();
        while (auto packet = audio_service_.PopWakeWordPacket()) {
            protocol_->SendAudio(std::move(packet));
        }
        protocol_->SendWakeWordDetected(wake_word);
        SetListeningMode(GetDefaultListeningMode());
    }
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#endif
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;
    // Any state change invalidates a pending deferred listening start;
    // the Listening case below re-arms it when needed.
    pending_listening_start_ = false;
    if (new_state != kDeviceStateConnecting) {
        turn_sync_.CancelWakeTimeout();
    }
    if (new_state != kDeviceStateListening) {
        turn_sync_.CancelEchoGuard();
    }

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle: {
            {
                std::lock_guard<std::mutex> lock(tts_ctrl_mutex_);
                if (!tts_receiving_.load() && tts_prepared_seq_.load() == 0) {
                    tts_aborted_.store(false);
                }
            }
            if (session_arbiter_.current_mode() == DeviceMode::kMeetingRecording) {
                break;
            }
            if (session_arbiter_.current_mode() == DeviceMode::kBooting ||
                session_arbiter_.current_mode() == DeviceMode::kWifiConfig) {
                session_arbiter_.SwitchTo(DeviceMode::kConversation);
            }
            presentation_store_.Update(
                [this, new_state](PresentationInputs& in) {
                    in.mode = session_arbiter_.current_mode();
                    in.device_state = new_state;
                    if (last_error_message_.empty()) {
                        in.status_text = Lang::Strings::STANDBY;
                        in.conversation_emotion = "neutral";
                        in.subtitle.clear();
                    }
                    in.sensor_reaction_emotion.clear();
                    in.sensor_reaction_expires_at_ms = 0;
                },
                NowMs());
            audio_service_.SetVoiceSendSuppressed(false);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            if (MeetingRecorder::GetInstance().IsPendingStart() &&
                audio_service_.IsPlaybackIdle()) {
                MeetingRecorder::GetInstance().OnPlaybackOrConversationIdle();
            }
            break;
        }
        case kDeviceStateConnecting:
            board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            presentation_store_.Update(
                [this, new_state](PresentationInputs& in) {
                    in.mode = session_arbiter_.current_mode();
                    in.device_state = new_state;
                    in.status_text = Lang::Strings::CONNECTING;
                    in.conversation_emotion = "neutral";
                    in.subtitle.clear();
                    in.sensor_reaction_emotion.clear();
                    in.sensor_reaction_expires_at_ms = 0;
                },
                NowMs());
            break;
        case kDeviceStateListening:
            board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            if (turn_sync_.IsV2Active() && turn_sync_.IsEchoGuardActive()) {
                // Warm up AFE and flush stale speaker-echo DMA during the 250ms echo guard
                // while suppressing outgoing audio frames until StartListeningAudio fires.
                audio_service_.SetVoiceSendSuppressed(true);
                audio_service_.EnableVoiceProcessing(true, false);
                ConfigureWakeWordForListening();
                presentation_store_.Update(
                    [this, new_state](PresentationInputs& in) {
                        in.mode = session_arbiter_.current_mode();
                        in.device_state = new_state;
                        in.status_text.clear();
                        in.conversation_emotion = "neutral";
                        in.sensor_reaction_emotion.clear();
                        in.sensor_reaction_expires_at_ms = 0;
                    },
                    NowMs());
                break;
            }
            audio_service_.SetVoiceSendSuppressed(false);
            // Make sure the audio processor is running
            if (play_popup_on_listening_ || !audio_service_.IsAudioProcessorRunning()) {
                // For auto mode, wait for the playback queue to drain before enabling
                // voice processing. This prevents audio truncation when STOP arrives
                // late due to network jitter. Instead of blocking the main loop here,
                // defer the start until MAIN_EVENT_PLAYBACK_DRAINED arrives.
                if (listening_mode_ == kListeningModeAutoStop && !audio_service_.IsPlaybackIdle()) {
                    pending_listening_start_ = true;
                    presentation_store_.SetModeAndState(session_arbiter_.current_mode(), new_state,
                                                        NowMs());
                } else {
                    StartListeningAudio();
                }
            } else {
                presentation_store_.Update(
                    [this, new_state](PresentationInputs& in) {
                        in.mode = session_arbiter_.current_mode();
                        in.device_state = new_state;
                        in.status_text = Lang::Strings::LISTENING;
                        in.conversation_emotion = "neutral";
                        in.sensor_reaction_emotion.clear();
                        in.sensor_reaction_expires_at_ms = 0;
                    },
                    NowMs());
                ConfigureWakeWordForListening();
            }
            break;
        case kDeviceStateThinking:
            board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            presentation_store_.Update(
                [this, new_state](PresentationInputs& in) {
                    in.mode = session_arbiter_.current_mode();
                    in.device_state = new_state;
                    in.status_text = Lang::Strings::PLEASE_WAIT;
                    in.conversation_emotion = "thinking";
                    in.sensor_reaction_emotion.clear();
                    in.sensor_reaction_expires_at_ms = 0;
                },
                NowMs());
            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.SetVoiceSendSuppressed(false);
                audio_service_.EnableVoiceProcessing(false);
                audio_service_.EnableWakeWordDetection(false);
            }
            break;
        case kDeviceStateSpeaking: {
            board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            presentation_store_.Update(
                [this, new_state](PresentationInputs& in) {
                    in.mode = session_arbiter_.current_mode();
                    in.device_state = new_state;
                    in.status_text = Lang::Strings::SPEAKING;
                    in.sensor_reaction_emotion.clear();
                    in.sensor_reaction_expires_at_ms = 0;
                },
                NowMs());

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.SetVoiceSendSuppressed(false);
                audio_service_.EnableVoiceProcessing(false);
                audio_service_.EnableWakeWordDetection(false);
            }
            if (!turn_sync_.IsV2Active()) {
                const uint32_t cur_seq = tts_stream_seq_.load();
                if (tts_prepared_seq_.exchange(0) != cur_seq) {
                    audio_service_.ResetDecoder();
                }
            }
            break;
        }
        case kDeviceStateNotifying:
            InvalidateTtsStream(true);
            if (turn_sync_.IsV2Active()) {
                turn_sync_.OnAbort(esp_timer_get_time() / 1000, kDeviceStateUnknown);
            }
            presentation_store_.Update(
                [this, new_state](PresentationInputs& in) {
                    in.mode = session_arbiter_.current_mode();
                    in.device_state = new_state;
                    if (!notify_visual_active_) {
                        in.status_text = Lang::Strings::SPEAKING;
                    }
                    in.sensor_reaction_emotion.clear();
                    in.sensor_reaction_expires_at_ms = 0;
                },
                NowMs());
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        case kDeviceStateWifiConfiguring:
            session_arbiter_.SwitchTo(DeviceMode::kWifiConfig);
            presentation_store_.SetModeAndState(session_arbiter_.current_mode(), new_state,
                                                NowMs());
            break;
        case kDeviceStateUpgrading:
            session_arbiter_.ForceSwitchTo(DeviceMode::kUpgrading);
            presentation_store_.SetModeAndState(session_arbiter_.current_mode(), new_state,
                                                NowMs());
            break;
        default:
            presentation_store_.SetModeAndState(session_arbiter_.current_mode(), new_state,
                                                NowMs());
            break;
    }
    display->UpdateStatusBar(true);
}

void Application::ShowStartupWakeWordHint() {
    // A coalesced activation/state event can queue another idle UI cleanup.
    // Wait for it before adding the hint, or ClearChatMessages() would erase it.
    if (!pending_startup_wake_word_hint_ ||
        (xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
        return;
    }
    pending_startup_wake_word_hint_ = false;
    const auto state = GetDeviceState();
    const bool wake_word_running = audio_service_.IsWakeWordRunning();
    if (state != kDeviceStateIdle || !last_error_message_.empty() || !wake_word_running) {
        ESP_LOGI(TAG, "Startup wake word hint skipped (state=%d, wake word running=%d, error=%d)",
                 static_cast<int>(state), wake_word_running, !last_error_message_.empty());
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
        ESP_LOGW(TAG, "Startup wake word hint skipped: no available wake words");
        return;
    }
    std::string message = Lang::Strings::WAKE_WORD_HINT;
    const auto placeholder = message.find("%s");
    if (placeholder == std::string::npos) {
        ESP_LOGE(TAG, "Startup wake word hint skipped: invalid message template");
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
    ESP_LOGI(TAG, "Startup wake word hint: %s", message.c_str());
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", message.c_str());
    startup_wake_word_hint_message_ = std::move(message);
    ESP_ERROR_CHECK(esp_timer_start_once(startup_wake_word_hint_timer_, 5000 * 1000));
}

void Application::HideStartupWakeWordHint() {
    if (startup_wake_word_hint_message_.empty()) {
        return;
    }
    // A conversation or alert may have replaced the hint while its timer was running.
    Board::GetInstance().GetDisplay()->RemoveChatMessage("assistant",
                                                         startup_wake_word_hint_message_.c_str());
    startup_wake_word_hint_message_.clear();
}

void Application::StartListeningAudio() {
    // Runs in the main loop, either directly from HandleStateChangedEvent or
    // deferred via MAIN_EVENT_PLAYBACK_DRAINED once the playback queue drains.
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }

    // Send the start listening command and enable voice processing before
    // acquiring the LVGL display lock so mic capture is never stalled by UI redraws.
    protocol_->SendStartListening(listening_mode_);
    if (!audio_service_.IsAudioProcessorRunning()) {
        audio_service_.EnableVoiceProcessing(true);
    } else if (!turn_sync_.IsV2Active()) {
        audio_service_.ResetDecoder();
    }
    audio_service_.SetVoiceSendSuppressed(false);

    ConfigureWakeWordForListening();

    presentation_store_.Update(
        [this](PresentationInputs& in) {
            in.mode = session_arbiter_.current_mode();
            in.device_state = kDeviceStateListening;
            in.status_text = Lang::Strings::LISTENING;
            in.conversation_emotion = "neutral";
            in.sensor_reaction_emotion.clear();
            in.sensor_reaction_expires_at_ms = 0;
        },
        NowMs());

    // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    // Enable wake word detection in listening mode (configured via Kconfig)
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    // Disable wake word detection in listening mode
    audio_service_.EnableWakeWordDetection(false);
#endif
}

void Application::StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles,
                                    std::string alert_title, std::string alert_subtitle) {
    if (!session_arbiter_.CanSwitchTo(DeviceMode::kNotification)) {
        ESP_LOGI(TAG, "Suppressing notification in mode=%s",
                 SessionArbiter::ModeName(session_arbiter_.current_mode()));
        return;
    }
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy()) {
        ESP_LOGW(TAG, "Ignoring notify message while device is busy");
        return;
    }

    const bool has_flash_card = !alert_title.empty() || !alert_subtitle.empty();
    notify_visual_active_ = has_flash_card;
    notify_alert_title_ = std::move(alert_title);
    notify_alert_subtitle_ = std::move(alert_subtitle);

    if (!session_arbiter_.SwitchTo(DeviceMode::kNotification)) {
        notify_visual_active_ = false;
        notify_alert_title_.clear();
        notify_alert_subtitle_.clear();
        return;
    }

    auto& board = Board::GetInstance();
    auto* display = board.GetDisplay();
    if (!SetDeviceState(kDeviceStateNotifying)) {
        notify_visual_active_ = false;
        notify_alert_title_.clear();
        notify_alert_subtitle_.clear();
        session_arbiter_.SwitchTo(DeviceMode::kConversation);
        return;
    }

    notify_started_at_ms_ = esp_timer_get_time() / 1000;
    if (has_flash_card) {
        display->SetPowerSaveMode(false);
        if (auto* backlight = board.GetBacklight()) {
            backlight->SetBrightness(100);
        }
    }
    presentation_store_.SetNotification(true, true, notify_alert_title_, notify_alert_subtitle_,
                                        NowMs());
    ArmNotificationTimeoutTimer(has_flash_card ? 60000 : 30000);

    audio_service_.ResetDecoder();
    uint32_t playback_id = ++notification_playback_id_;
    if (playback_id == 0) {
        playback_id = ++notification_playback_id_;
    }
    audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);

    bool started = false;
    if (!audio_url.empty()) {
        started = notify_player_.Start(
            std::move(audio_url), std::move(subtitles), playback_id,
            [this](uint32_t id, const std::string& text) {
                Schedule([this, id, text]() {
                    if (GetDeviceState() == kDeviceStateNotifying && notification_playback_id_ == id) {
                        presentation_store_.SetNotificationAudioSubtitle(text, NowMs());
                    }
                });
            },
            [this](uint32_t id, bool success) {
                Schedule([this, id, success]() { HandleNotificationFinished(id, success); });
            });
    }

    if (!started) {
        if (has_flash_card) {
            ESP_LOGW(TAG, "No playable notify audio URL; settling to idle while keeping 60s text alert");
            board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            presentation_store_.SetNotification(true, false, notify_alert_title_,
                                                notify_alert_subtitle_, NowMs());
            ArmNotificationIdleTransitionTimer(500);
            return;
        }
        ESP_LOGE(TAG, "Failed to start notification playback");
        StopNotification();
    }
}

void Application::CleanupNotificationAudioAndIdleTimer() {
    StopNotificationIdleTransitionTimer();
    notify_player_.Stop();
    audio_service_.ResetDecoder();
}

void Application::CleanupNotificationAudioAndTimers() {
    StopNotificationTimeoutTimer();
    CleanupNotificationAudioAndIdleTimer();
}

void Application::StopNotification() {
    StopNotificationTimeoutTimer();
    notify_visual_active_ = false;
    notify_alert_title_.clear();
    notify_alert_subtitle_.clear();
    presentation_store_.SetNotification(false, false, "", "", NowMs());
    if (session_arbiter_.current_mode() == DeviceMode::kNotification) {
        session_arbiter_.SwitchTo(DeviceMode::kConversation);
        return;
    }
    CleanupNotificationAudioAndTimers();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (auto* backlight = board.GetBacklight()) {
        backlight->RestoreBrightness();
    }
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
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    presentation_store_.SetNotification(notify_visual_active_, false, notify_alert_title_,
                                        notify_alert_subtitle_, NowMs());
    if (notify_visual_active_) {
        ESP_LOGI(TAG, "Notification audio finished; draining 500ms before idle while keeping 60s text alert");
        ArmNotificationIdleTransitionTimer(500);
        return;
    }
    if (!success) {
        int64_t elapsed_ms = (esp_timer_get_time() / 1000) - notify_started_at_ms_;
        if (elapsed_ms < 5000) {
            ArmNotificationTimeoutTimer(static_cast<uint64_t>(5500 - elapsed_ms));
            return;
        }
    }
    ArmNotificationIdleTransitionTimer(500);
}

void Application::ArmNotificationTimeoutTimer(uint64_t timeout_ms) {
    if (notify_timeout_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto* app = static_cast<Application*>(arg);
                    app->Schedule([app]() {
                        if (app->GetDeviceState() == kDeviceStateNotifying ||
                            app->notify_visual_active_) {
                            ESP_LOGI(TAG, "Notification timeout reached, restoring idle");
                            app->StopNotification();
                        }
                    });
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "notify_timeout",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&timer_args, &notify_timeout_timer_) != ESP_OK) {
            notify_timeout_timer_ = nullptr;
            return;
        }
    }
    esp_timer_stop(notify_timeout_timer_);
    esp_timer_start_once(notify_timeout_timer_, timeout_ms * 1000ULL);
}

void Application::StopNotificationTimeoutTimer() {
    if (notify_timeout_timer_ != nullptr) {
        esp_timer_stop(notify_timeout_timer_);
    }
}

void Application::ArmNotificationIdleTransitionTimer(uint64_t delay_ms) {
    if (notify_idle_delay_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto* app = static_cast<Application*>(arg);
                    app->Schedule([app]() {
                        if (app->GetDeviceState() != kDeviceStateNotifying) {
                            return;
                        }
                        if (!app->audio_service_.IsPlaybackIdle()) {
                            app->ArmNotificationIdleTransitionTimer(100);
                            return;
                        }
                        if (app->notify_visual_active_) {
                            ESP_LOGI(TAG, "Echo tail guard done; returning to idle (keeping 60s text alert)");
                            app->session_arbiter_.SwitchTo(DeviceMode::kConversation);
                        } else {
                            app->StopNotification();
                        }
                    });
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "notify_idle_delay",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&timer_args, &notify_idle_delay_timer_) != ESP_OK) {
            notify_idle_delay_timer_ = nullptr;
            return;
        }
    }
    esp_timer_stop(notify_idle_delay_timer_);
    esp_timer_start_once(notify_idle_delay_timer_, delay_ms * 1000ULL);
}

void Application::ArmTurnSyncTimer(uint32_t delay_ms) {
    if (turn_sync_timer_handle_ == nullptr) {
        return;
    }
    esp_timer_stop(turn_sync_timer_handle_);
    if (delay_ms > 0) {
        esp_timer_start_once(turn_sync_timer_handle_, static_cast<uint64_t>(delay_ms) * 1000ULL);
    }
}

void Application::StopNotificationIdleTransitionTimer() {
    if (notify_idle_delay_timer_ != nullptr) {
        esp_timer_stop(notify_idle_delay_timer_);
    }
}

void Application::ScheduleNotifyMqttReconnect() {
    if (!notify_mqtt_network_ready_.load()) {
        return;
    }
    if (notify_mqtt_reconnect_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto* app = static_cast<Application*>(arg);
                    app->Schedule([app]() { app->StartNotifyMqttConnectAsync(); });
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "notify_mqtt_reconn",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&timer_args, &notify_mqtt_reconnect_timer_) != ESP_OK) {
            notify_mqtt_reconnect_timer_ = nullptr;
            return;
        }
    }
    esp_timer_stop(notify_mqtt_reconnect_timer_);
    esp_timer_start_once(notify_mqtt_reconnect_timer_, 5000000ULL);
}

void Application::StopNotifyMqtt() {
    if (notify_mqtt_reconnect_timer_ != nullptr) {
        esp_timer_stop(notify_mqtt_reconnect_timer_);
    }
    if (!notify_mqtt_connecting_.load() && notify_mqtt_) {
        notify_mqtt_->Disconnect();
    }
}

void Application::StartOtaRouteRefreshAsync() {
    ota_refresh_pending_.store(true);
    if (ota_refresh_in_progress_.exchange(true)) {
        return;
    }
    BaseType_t ok = xTaskCreate(
        [](void* arg) {
            auto* app = static_cast<Application*>(arg);
            while (app->ota_refresh_pending_.exchange(false)) {
                NetworkRouteInfo route;
                const bool ok_refresh = NetworkRoute::EnsureOtaConfigForCurrentRoute(&route);
                (void)MeetingRecorder::GetInstance().ResolveBaseUrl();
                ESP_LOGI(TAG, "Async route refresh complete (ok=%d, route=%s, ssid=%s)",
                         ok_refresh ? 1 : 0, route.mode_name(),
                         route.ssid.empty() ? "<empty>" : route.ssid.c_str());
            }
            app->ota_refresh_in_progress_.store(false);
            if (app->ota_refresh_pending_.load()) {
                app->Schedule([app]() { app->StartOtaRouteRefreshAsync(); });
            }
            vTaskDelete(nullptr);
        },
        "ota_route_refresh", 4096 * 2, this, 2, nullptr);
    if (ok != pdPASS) {
        ota_refresh_in_progress_.store(false);
        ESP_LOGW(TAG, "Failed to create ota_route_refresh task");
    }
}

void Application::StartNotifyMqttConnectAsync() {
#if defined(CONFIG_AGY_NOTIFY_MQTT_HOST)
    if (strlen(CONFIG_AGY_NOTIFY_MQTT_HOST) == 0) {
        return;
    }
    if (!NetworkRoute::Resolve().is_lan()) {
        ESP_LOGI(TAG, "Skipping LAN Notify MQTT on non-LAN route");
        return;
    }
    if (!notify_mqtt_network_ready_.load() || notify_mqtt_connecting_.load()) {
        return;
    }
    if (notify_mqtt_ && notify_mqtt_->IsConnected()) {
        return;
    }

    notify_mqtt_connecting_ = true;
    BaseType_t ok = xTaskCreate(
        [](void* arg) {
            auto* app = static_cast<Application*>(arg);
            if (!app->notify_mqtt_) {
                auto mqtt = Board::GetInstance().GetNetwork()->CreateMqtt(1);
                if (mqtt) {
                    mqtt->SetKeepAlive(60);
                    mqtt->OnConnected([app]() {
                        ESP_LOGI(TAG, "Notify MQTT connected to %s:%d",
                                 CONFIG_AGY_NOTIFY_MQTT_HOST, CONFIG_AGY_NOTIFY_MQTT_PORT);
                        bool sub_ok = app->notify_mqtt_ &&
                                      app->notify_mqtt_->Subscribe(CONFIG_AGY_NOTIFY_MQTT_TOPIC, 0);
                        ESP_LOGI(TAG, "Notify MQTT subscribe %s: %s",
                                 CONFIG_AGY_NOTIFY_MQTT_TOPIC, sub_ok ? "OK" : "FAILED");
                    });
                    mqtt->OnDisconnected([app]() {
                        ESP_LOGW(TAG, "Notify MQTT disconnected");
                        app->Schedule([app]() {
                            if (app->notify_mqtt_network_ready_.load()) {
                                app->ScheduleNotifyMqttReconnect();
                            }
                        });
                    });
                    mqtt->OnError([](const std::string& err) {
                        ESP_LOGW(TAG, "Notify MQTT error: %s", err.c_str());
                    });
                    mqtt->OnMessage([app](const std::string& topic, const std::string& payload) {
                        if (topic == CONFIG_AGY_NOTIFY_MQTT_TOPIC) {
                            app->Schedule([app, payload]() {
                                app->HandleNotifyMqttMessage(payload);
                            });
                        }
                    });
                    app->notify_mqtt_ = std::move(mqtt);
                }
            }

            if (app->notify_mqtt_ && app->notify_mqtt_network_ready_.load()) {
                std::string mac = SystemInfo::GetMacAddress();
                std::string client_id = "m5cores3-agy-";
                for (char ch : mac) {
                    if (ch != ':') {
                        client_id.push_back(ch);
                    }
                }
                auto res = app->notify_mqtt_->Connect(
                    CONFIG_AGY_NOTIFY_MQTT_HOST, CONFIG_AGY_NOTIFY_MQTT_PORT, client_id,
                    CONFIG_AGY_NOTIFY_MQTT_USERNAME, CONFIG_AGY_NOTIFY_MQTT_PASSWORD);
                if (!app->notify_mqtt_network_ready_.load()) {
                    app->notify_mqtt_->Disconnect();
                } else if (!res) {
                    ESP_LOGW(TAG, "Notify MQTT connect failed: %s",
                             res.error().ToString().c_str());
                    app->Schedule([app]() { app->ScheduleNotifyMqttReconnect(); });
                }
            } else if (app->notify_mqtt_ && !app->notify_mqtt_network_ready_.load()) {
                app->notify_mqtt_->Disconnect();
            }

            app->notify_mqtt_connecting_ = false;
            vTaskDelete(nullptr);
        },
        "notify_mqtt_conn", 4096, this, 2, nullptr);

    if (ok != pdPASS) {
        notify_mqtt_connecting_ = false;
        ESP_LOGE(TAG, "Failed to create notify MQTT connect task");
        ScheduleNotifyMqttReconnect();
    }
#endif
}

bool Application::IsDuplicateNotifyId(const std::string& event_id) {
    if (event_id.empty()) {
        return false;
    }
    for (const auto& existing : recent_notify_ids_) {
        if (existing == event_id) {
            return true;
        }
    }
    if (recent_notify_ids_.size() >= 16) {
        recent_notify_ids_.pop_front();
    }
    recent_notify_ids_.push_back(event_id);
    return false;
}

void Application::HandleNotifyMqttMessage(const std::string& payload) {
    if (session_arbiter_.current_mode() == DeviceMode::kMeetingRecording ||
        (!session_arbiter_.CanSwitchTo(DeviceMode::kNotification) &&
         session_arbiter_.current_mode() != DeviceMode::kNotification)) {
        ESP_LOGI(TAG, "Silently skipping MQTT notify in mode=%s",
                 SessionArbiter::ModeName(session_arbiter_.current_mode()));
        return;
    }
    CJsonUniquePtr root(cJSON_ParseWithLength(payload.data(), payload.size()));
    if (root == nullptr || !cJSON_IsObject(root.get())) {
        ESP_LOGW(TAG, "Ignoring invalid notify MQTT JSON");
        return;
    }

    auto read_str = [&](const char* key) -> std::string {
        cJSON* item = cJSON_GetObjectItem(root.get(), key);
        return (cJSON_IsString(item) && item->valuestring != nullptr) ? item->valuestring : "";
    };

    std::string event_id = read_str("id");
    std::string title = read_str("title");
    std::string text = read_str("text");
    std::string summary = read_str("summary");
    std::string audio_url = read_str("audio_url");
    cJSON* ts_item = cJSON_GetObjectItem(root.get(), "ts");
    long long ts_val = cJSON_IsNumber(ts_item) ? static_cast<long long>(ts_item->valuedouble) : 0;

    if (event_id.empty() && (!title.empty() || ts_val != 0)) {
        event_id = title + "#" + std::to_string(ts_val);
    }
    if (IsDuplicateNotifyId(event_id)) {
        ESP_LOGI(TAG, "Ignoring duplicate notify MQTT event id=%s", event_id.c_str());
        return;
    }

    if (title.empty()) {
        title = "反重力任务完成了";
    }
    std::string subtitle = !text.empty() ? text : summary;
    ESP_LOGI(TAG, "Notify MQTT received id=%s title=%s has_audio=%d state=%d",
             event_id.c_str(), title.c_str(), audio_url.empty() ? 0 : 1,
             static_cast<int>(GetDeviceState()));

    const auto state = GetDeviceState();
    if (notify_player_.IsBusy() ||
        (state != kDeviceStateIdle && !(state == kDeviceStateNotifying && notify_visual_active_))) {
        std::string toast = "通知: " + title;
        const int64_t now_ms = NowMs();
        presentation_store_.SetTopToast(toast, now_ms + 4000, now_ms);
        return;
    }
    if (state == kDeviceStateNotifying) {
        StopNotification();
    }

    StartNotification(std::move(audio_url), {}, std::move(title), std::move(subtitle));
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

uint32_t Application::NextTtsStreamSeqLocked() {
    uint32_t seq = tts_stream_seq_.fetch_add(1) + 1;
    if (seq == 0) {
        seq = tts_stream_seq_.fetch_add(1) + 1;
    }
    return seq;
}

void Application::InvalidateTtsStream(bool aborted) {
    std::lock_guard<std::mutex> lock(tts_ctrl_mutex_);
    NextTtsStreamSeqLocked();
    tts_aborted_.store(aborted);
    tts_receiving_.store(false);
    tts_prepared_seq_.store(0);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    InvalidateTtsStream(true);
    if (turn_sync_.IsV2Active()) {
        turn_sync_.OnAbort(esp_timer_get_time() / 1000, kDeviceStateIdle);
    }
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (session_arbiter_.current_mode() == DeviceMode::kNotification || notify_visual_active_) {
        StopNotification();
    }

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    session_arbiter_.ForceSwitchTo(DeviceMode::kUpgrading);
    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    presentation_store_.SetSubtitle(message, NowMs());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([this, message = std::string(buffer)]() {
            presentation_store_.SetSubtitle(message, NowMs());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG,
                 "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start();                              // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);  // Restore power save level
        session_arbiter_.ForceSwitchTo(DeviceMode::kConversation);
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        presentation_store_.SetSubtitle("Upgrade successful, rebooting...", NowMs());
        vTaskDelay(pdMS_TO_TICKS(1000));  // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    const auto mode = session_arbiter_.current_mode();
    if (!protocol_ || mode == DeviceMode::kMeetingRecording || mode == DeviceMode::kUpgrading) {
        return;
    }

    auto state = GetDeviceState();

    if (mode == DeviceMode::kNotification) {
        Schedule([this, wake_word]() {
            if (session_arbiter_.current_mode() == DeviceMode::kNotification) {
                StopNotification();
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateIdle) {
        // May be called from outside the main task (e.g. board button
        // callbacks), so schedule the invocation instead of running it here
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateIdle) {
                if (notify_visual_active_) {
                    StopNotification();
                }
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateThinking) {
        Schedule([this]() { AbortSpeaking(kAbortReasonNone); });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (session_arbiter_.current_mode() != DeviceMode::kConversation) {
        return false;
    }
    if (MeetingRecorder::GetInstance().IsPendingStart()) {
        return false;
    }
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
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
            case kAecOnServerSide:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) { audio_service_.PlaySound(sound); }

void Application::CloseAudioChannelForMeeting() {
    InvalidateTtsStream(true);
    if (turn_sync_.IsV2Active()) {
        turn_sync_.OnAbort(esp_timer_get_time() / 1000, kDeviceStateUnknown);
    }
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing regular audio channel before entering meeting recording");
        protocol_->CloseAudioChannel();
    }
    SetDeviceState(kDeviceStateIdle);
}

void Application::ResetProtocol() {
    Schedule([this]() {
        if (session_arbiter_.current_mode() == DeviceMode::kNotification || notify_visual_active_) {
            StopNotification();
        }
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}

void Application::InitializeSessionModes() {
    session_arbiter_.RegisterMode(std::make_unique<CallbackSessionMode>(
        DeviceMode::kBooting,
        [this]() {
            presentation_store_.SetModeAndState(DeviceMode::kBooting, GetDeviceState(), NowMs());
        },
        []() {}));

    session_arbiter_.RegisterMode(std::make_unique<CallbackSessionMode>(
        DeviceMode::kWifiConfig,
        [this]() {
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            presentation_store_.SetModeAndState(DeviceMode::kWifiConfig, GetDeviceState(), NowMs());
        },
        [this]() { presentation_store_.SetSystemAlert(false, "", "", "", NowMs()); }));

    session_arbiter_.RegisterMode(std::make_unique<CallbackSessionMode>(
        DeviceMode::kUpgrading,
        [this]() {
            CleanupNotificationAudioAndTimers();
            notify_visual_active_ = false;
            notify_alert_title_.clear();
            notify_alert_subtitle_.clear();
            presentation_store_.SetNotification(false, false, "", "", NowMs());
            if (protocol_ && protocol_->IsAudioChannelOpened()) {
                protocol_->CloseAudioChannel();
            }
            presentation_store_.SetModeAndState(DeviceMode::kUpgrading, kDeviceStateUpgrading,
                                                NowMs());
        },
        [this]() { presentation_store_.SetSystemAlert(false, "", "", "", NowMs()); }));

    session_arbiter_.RegisterMode(std::make_unique<CallbackSessionMode>(
        DeviceMode::kMeetingRecording,
        [this]() {
            CleanupNotificationAudioAndTimers();
            notify_visual_active_ = false;
            notify_alert_title_.clear();
            notify_alert_subtitle_.clear();
            presentation_store_.Update(
                [this](PresentationInputs& in) {
                    in.mode = DeviceMode::kMeetingRecording;
                    in.device_state = GetDeviceState();
                    in.notification_active = false;
                    in.notification_audio_playing = false;
                    in.notification_title.clear();
                    in.notification_subtitle.clear();
                    in.notification_audio_subtitle.clear();
                },
                NowMs());
        },
        [this]() { SetDeviceState(kDeviceStateIdle); }));

    session_arbiter_.RegisterMode(std::make_unique<CallbackSessionMode>(
        DeviceMode::kNotification,
        [this]() {
            StopNotificationIdleTransitionTimer();
            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            audio_service_.ReleaseWakeWordResources();
            while (audio_service_.PopPacketFromSendQueue()) {
            }
            presentation_store_.SetModeAndState(DeviceMode::kNotification, GetDeviceState(),
                                                NowMs());
        },
        [this]() {
            CleanupNotificationAudioAndIdleTimer();
            if (!notify_visual_active_) {
                StopNotificationTimeoutTimer();
            }
            auto& board = Board::GetInstance();
            board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            if (auto* backlight = board.GetBacklight()) {
                backlight->RestoreBrightness();
            }
            if (GetDeviceState() == kDeviceStateNotifying) {
                SetDeviceState(kDeviceStateIdle);
            }
            if (!notify_visual_active_) {
                notify_alert_title_.clear();
                notify_alert_subtitle_.clear();
                presentation_store_.SetNotification(false, false, "", "", NowMs());
            }
        }));

    session_arbiter_.RegisterMode(std::make_unique<CallbackSessionMode>(
        DeviceMode::kConversation,
        [this]() {
            if (GetDeviceState() == kDeviceStateIdle || GetDeviceState() == kDeviceStateUnknown ||
                GetDeviceState() == kDeviceStateNotifying) {
                SetDeviceState(kDeviceStateIdle);
                audio_service_.EnableVoiceProcessing(false);
                audio_service_.EnableWakeWordDetection(true);
            }
            presentation_store_.SetModeAndState(DeviceMode::kConversation, GetDeviceState(),
                                                NowMs());
        },
        [this]() {
            CloseAudioChannelForMeeting();
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            while (audio_service_.PopPacketFromSendQueue()) {
            }
        }));
}

void Application::ApplyRenderStateToDisplay(const RenderState& state) {
    if (main_task_handle_ != nullptr && xTaskGetCurrentTaskHandle() != main_task_handle_) {
        Schedule([this, state]() { ApplyRenderStateToDisplay(state); });
        return;
    }

    auto* display = Board::GetInstance().GetDisplay();
    if (display == nullptr) {
        return;
    }

    if (display->SupportsRenderState()) {
        display->ApplyRenderState(state);
        return;
    }

    // Legacy projection path for non-CoreS3 boards that do not implement ApplyRenderState().
    if (!has_legacy_render_state_ || state.top_toast_text != last_legacy_render_state_.top_toast_text) {
        if (!state.top_toast_text.empty()) {
            display->ShowNotification(state.top_toast_text.c_str(), 4000);
        } else if (!state.status_text.empty()) {
            display->SetStatus(state.status_text.c_str());
        }
    } else if (!has_legacy_render_state_ || state.status_text != last_legacy_render_state_.status_text) {
        if (!state.status_text.empty()) {
            display->SetStatus(state.status_text.c_str());
        }
    }
    if (!has_legacy_render_state_ || state.emotion != last_legacy_render_state_.emotion) {
        if (!state.emotion.empty()) {
            display->SetEmotion(state.emotion.c_str());
        }
    }
    if (!has_legacy_render_state_ || state.subtitle != last_legacy_render_state_.subtitle) {
        display->SetChatMessage("assistant", state.subtitle.c_str());
    }
    last_legacy_render_state_ = state;
    has_legacy_render_state_ = true;
}
