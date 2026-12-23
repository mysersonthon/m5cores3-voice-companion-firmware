#include "display/presentation_store.h"

#include <utility>

RenderState ComposeRenderState(const PresentationInputs& in, int64_t now_ms) {
    RenderState out{};
    out.interaction_seq = in.interaction_seq;

    // P0: Hardware safety layer (face-down mute + screen off + face paused).
    if (in.face_down_muted) {
        out.activity_phase = ActivityPhase::kMuted;
        out.emotion = "neutral";
        out.screen_off = true;
        out.face_paused = true;
        out.mute_speaker = true;
        out.dim_backlight = false;
        out.mouth_rms_enabled = false;
        out.show_top_chrome = false;
        out.show_subtitle = false;
        out.show_alert_bar = false;
        out.show_meeting_overlay = false;
        out.show_offline_badge = false;
        out.look_x = 0.0f;
        out.look_y = 0.0f;
        return out;
    }

    // P1: Exclusive modes (MeetingRecording, Upgrading, WifiConfig, Booting) & System Alert.
    if (in.mode == DeviceMode::kMeetingRecording) {
        out.activity_phase = ActivityPhase::kMeeting;
        out.emotion = "neutral";
        out.show_meeting_overlay = true;
        out.face_paused = true;
        out.dim_backlight = true;
        out.show_top_chrome = false;
        out.show_subtitle = false;
        out.show_alert_bar = false;
        out.show_offline_badge = false;
        out.mouth_rms_enabled = false;
        return out;
    }

    if (in.mode == DeviceMode::kUpgrading || in.mode == DeviceMode::kWifiConfig) {
        out.activity_phase = ActivityPhase::kBooting;
        out.show_top_chrome = true;
        if (in.system_alert_active) {
            out.status_text = in.system_alert_status;
            out.subtitle = in.system_alert_message;
            out.emotion = in.system_alert_emotion.empty() ? "neutral" : in.system_alert_emotion;
        } else {
            out.status_text = in.status_text;
            out.subtitle = in.subtitle;
            out.emotion = in.conversation_emotion.empty() ? "neutral" : in.conversation_emotion;
        }
        out.show_subtitle = !out.subtitle.empty();
        out.show_alert_bar = false;
        out.mouth_rms_enabled = false;
        return out;
    }

    if (in.system_alert_active) {
        out.activity_phase = ActivityPhase::kBooting;
        out.show_top_chrome = true;
        out.status_text = in.system_alert_status;
        out.subtitle = in.system_alert_message;
        out.show_subtitle = !out.subtitle.empty();
        out.emotion = in.system_alert_emotion.empty() ? "neutral" : in.system_alert_emotion;
        out.show_alert_bar = false;
        out.mouth_rms_enabled = false;
        return out;
    }

    if (in.mode == DeviceMode::kBooting) {
        out.activity_phase = ActivityPhase::kBooting;
        out.show_top_chrome = true;
        out.status_text = in.status_text;
        out.subtitle = in.subtitle;
        out.show_subtitle = !out.subtitle.empty();
        out.emotion = in.conversation_emotion.empty() ? "neutral" : in.conversation_emotion;
        out.mouth_rms_enabled = false;
        return out;
    }

    // P2: Active conversation turn layer (Thinking / Speaking / Listening / Connecting).
    if (in.mode == DeviceMode::kConversation &&
        (in.device_state == kDeviceStateThinking || in.device_state == kDeviceStateSpeaking ||
         in.device_state == kDeviceStateListening || in.device_state == kDeviceStateConnecting)) {
        out.show_top_chrome = true;
        out.status_text = in.status_text;
        out.subtitle = in.subtitle;
        if (!in.top_toast_text.empty() && now_ms < in.top_toast_expires_at_ms) {
            out.top_toast_text = in.top_toast_text;
        }
        out.show_subtitle = !out.subtitle.empty();
        out.show_alert_bar = false;
        out.show_offline_badge = false;
        out.dim_backlight = false;

        if (in.device_state == kDeviceStateThinking) {
            out.activity_phase = ActivityPhase::kThinking;
            out.emotion = "thinking";
            out.mouth_rms_enabled = false;
        } else if (in.device_state == kDeviceStateSpeaking) {
            out.activity_phase = ActivityPhase::kSpeaking;
            out.emotion = in.conversation_emotion.empty() ? "neutral" : in.conversation_emotion;
            out.mouth_rms_enabled = true;
        } else if (in.device_state == kDeviceStateListening) {
            out.activity_phase = ActivityPhase::kListening;
            out.emotion = in.conversation_emotion.empty() ? "neutral" : in.conversation_emotion;
            out.mouth_rms_enabled = false;
        } else {
            out.activity_phase = ActivityPhase::kConnecting;
            out.emotion = in.conversation_emotion.empty() ? "neutral" : in.conversation_emotion;
            out.mouth_rms_enabled = false;
        }
        return out;
    }

    // P3: Offline notification layer.
    if (in.mode == DeviceMode::kNotification || in.device_state == kDeviceStateNotifying ||
        in.notification_active) {
        const bool audio_playing = (in.mode == DeviceMode::kNotification) ||
                                   (in.device_state == kDeviceStateNotifying) ||
                                   in.notification_audio_playing;
        out.activity_phase = ActivityPhase::kNotifying;
        out.emotion = "neutral";
        out.show_top_chrome = false;
        out.show_subtitle = false;
        out.show_alert_bar = !in.notification_title.empty();
        out.alert_title = in.notification_title;
        out.subtitle = in.notification_audio_subtitle;
        out.mouth_rms_enabled = audio_playing;
        out.dim_backlight = false;
        out.show_offline_badge = false;
        return out;
    }

    // P4: Pet sensor transient reaction layer (valid only in kConversation + kDeviceStateIdle).
    if (in.mode == DeviceMode::kConversation && in.device_state == kDeviceStateIdle &&
        (!in.sensor_reaction_emotion.empty() || in.interaction_event != InteractionEvent::kNone) &&
        now_ms < in.sensor_reaction_expires_at_ms) {
        out.activity_phase = ActivityPhase::kIdle;
        out.emotion = in.sensor_reaction_emotion.empty() ? "neutral" : in.sensor_reaction_emotion;
        out.interaction_event = in.interaction_event;
        out.interaction_seq = in.interaction_seq;
        out.show_top_chrome = false;
        out.show_subtitle = false;
        out.show_alert_bar = false;
        out.show_offline_badge = !in.wifi_connected;
        out.dim_backlight = false;
        out.mouth_rms_enabled = false;
        out.look_x = 0.0f;
        out.look_y = 0.0f;
        return out;
    }

    // P5: Sleep & standby layer (valid in kConversation + kDeviceStateIdle).
    out.show_top_chrome = false;
    out.show_subtitle = false;
    out.show_alert_bar = false;
    out.show_offline_badge = (in.mode == DeviceMode::kConversation &&
                              in.device_state == kDeviceStateIdle && !in.wifi_connected);
    out.mouth_rms_enabled = false;

    if (in.als_dark_sleep || in.power_save_sleep) {
        out.activity_phase = ActivityPhase::kSleepy;
        out.emotion = "sleepy";
        out.dim_backlight = true;
        out.look_x = 0.0f;
        out.look_y = 0.0f;
    } else {
        out.activity_phase = ActivityPhase::kIdle;
        out.emotion = "neutral";
        out.dim_backlight = false;
        if (in.look_active) {
            out.look_x = in.look_x;
            out.look_y = in.look_y;
        }
    }
    return out;
}

void PresentationStore::SetObserver(Observer observer) {
    RenderState snapshot{};
    bool should_notify = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        observer_ = std::move(observer);
        if (observer_ && has_emitted_) {
            snapshot = current_state_;
            should_notify = true;
        }
    }
    if (should_notify) {
        observer_(snapshot);
    }
}

void PresentationStore::RecomputeAndNotify(
    const std::function<void(PresentationInputs&)>& mutator, int64_t now_ms) {
    Observer observer_copy;
    RenderState next_state{};
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (mutator) {
            mutator(inputs_);
        }
        if ((!inputs_.sensor_reaction_emotion.empty() ||
             inputs_.interaction_event != InteractionEvent::kNone) &&
            now_ms >= inputs_.sensor_reaction_expires_at_ms) {
            inputs_.sensor_reaction_emotion.clear();
            inputs_.interaction_event = InteractionEvent::kNone;
            inputs_.sensor_reaction_expires_at_ms = 0;
        }
        if (!inputs_.top_toast_text.empty() &&
            now_ms >= inputs_.top_toast_expires_at_ms) {
            inputs_.top_toast_text.clear();
            inputs_.top_toast_expires_at_ms = 0;
        }
        next_state = ComposeRenderState(inputs_, now_ms);
        if (!has_emitted_ || next_state != current_state_) {
            current_state_ = next_state;
            has_emitted_ = true;
            changed = true;
            observer_copy = observer_;
        }
    }
    if (changed && observer_copy) {
        observer_copy(next_state);
    }
}

void PresentationStore::Update(const std::function<void(PresentationInputs&)>& mutator,
                               int64_t now_ms) {
    RecomputeAndNotify(mutator, now_ms);
}

void PresentationStore::Tick(int64_t now_ms) {
    RecomputeAndNotify({}, now_ms);
}

void PresentationStore::SetModeAndState(DeviceMode mode, DeviceState state, int64_t now_ms) {
    RecomputeAndNotify(
        [mode, state](PresentationInputs& in) {
            in.mode = mode;
            in.device_state = state;
            if (mode != DeviceMode::kConversation || state != kDeviceStateIdle) {
                in.sensor_reaction_emotion.clear();
                in.interaction_event = InteractionEvent::kNone;
                in.sensor_reaction_expires_at_ms = 0;
            }
        },
        now_ms);
}

void PresentationStore::SetWifiConnected(bool connected, int64_t now_ms) {
    RecomputeAndNotify(
        [connected](PresentationInputs& in) { in.wifi_connected = connected; }, now_ms);
}

void PresentationStore::SetFaceDownMuted(bool muted, int64_t now_ms) {
    RecomputeAndNotify(
        [muted](PresentationInputs& in) { in.face_down_muted = muted; }, now_ms);
}

void PresentationStore::SetSystemAlert(bool active, const std::string& status,
                                       const std::string& message, const std::string& emotion,
                                       int64_t now_ms) {
    RecomputeAndNotify(
        [&](PresentationInputs& in) {
            in.system_alert_active = active;
            in.system_alert_status = status;
            in.system_alert_message = message;
            in.system_alert_emotion = emotion;
        },
        now_ms);
}

void PresentationStore::SetConversationCue(const std::string& emotion, const std::string& subtitle,
                                           int64_t now_ms) {
    RecomputeAndNotify(
        [&](PresentationInputs& in) {
            if (!emotion.empty()) {
                in.conversation_emotion = emotion;
            }
            in.subtitle = subtitle;
        },
        now_ms);
}

void PresentationStore::SetConversationEmotion(const std::string& emotion, int64_t now_ms) {
    RecomputeAndNotify(
        [&](PresentationInputs& in) {
            if (!emotion.empty()) {
                in.conversation_emotion = emotion;
            }
        },
        now_ms);
}

void PresentationStore::SetSubtitle(const std::string& subtitle, int64_t now_ms) {
    RecomputeAndNotify([&](PresentationInputs& in) { in.subtitle = subtitle; }, now_ms);
}

void PresentationStore::SetStatusText(const std::string& status_text, int64_t now_ms) {
    RecomputeAndNotify([&](PresentationInputs& in) { in.status_text = status_text; }, now_ms);
}

void PresentationStore::SetTopToast(const std::string& text, int64_t expires_at_ms,
                                    int64_t now_ms) {
    RecomputeAndNotify(
        [&](PresentationInputs& in) {
            in.top_toast_text = text;
            in.top_toast_expires_at_ms = text.empty() ? 0 : expires_at_ms;
        },
        now_ms);
}

void PresentationStore::SetNotification(bool active, bool audio_playing, const std::string& title,
                                        const std::string& subtitle, int64_t now_ms) {
    RecomputeAndNotify(
        [&](PresentationInputs& in) {
            in.notification_active = active;
            in.notification_audio_playing = audio_playing;
            in.notification_title = title;
            in.notification_subtitle = subtitle;
            if (!active) {
                in.notification_audio_subtitle.clear();
            }
        },
        now_ms);
}

void PresentationStore::SetNotificationAudioSubtitle(const std::string& subtitle, int64_t now_ms) {
    RecomputeAndNotify(
        [&](PresentationInputs& in) { in.notification_audio_subtitle = subtitle; }, now_ms);
}

void PresentationStore::SetSensorReaction(const std::string& emotion, int64_t expires_at_ms,
                                          int64_t now_ms) {
    SetSensorReaction(emotion, InteractionEvent::kNone, expires_at_ms, now_ms);
}

void PresentationStore::SetSensorReaction(const std::string& emotion, InteractionEvent event,
                                          int64_t expires_at_ms, int64_t now_ms) {
    RecomputeAndNotify(
        [&](PresentationInputs& in) {
            in.sensor_reaction_emotion = emotion;
            in.interaction_event = event;
            in.sensor_reaction_expires_at_ms = expires_at_ms;
            if (event != InteractionEvent::kNone || !emotion.empty()) {
                ++in.interaction_seq;
            }
        },
        now_ms);
}

void PresentationStore::ClearSensorReaction(int64_t now_ms) {
    RecomputeAndNotify(
        [](PresentationInputs& in) {
            in.sensor_reaction_emotion.clear();
            in.interaction_event = InteractionEvent::kNone;
            in.sensor_reaction_expires_at_ms = 0;
        },
        now_ms);
}

void PresentationStore::SetAlsDarkSleep(bool sleepy, int64_t now_ms) {
    RecomputeAndNotify([sleepy](PresentationInputs& in) { in.als_dark_sleep = sleepy; }, now_ms);
}

void PresentationStore::SetPowerSaveSleep(bool sleepy, int64_t now_ms) {
    RecomputeAndNotify([sleepy](PresentationInputs& in) { in.power_save_sleep = sleepy; }, now_ms);
}

void PresentationStore::SetTiltLook(bool active, float look_x, float look_y, int64_t now_ms) {
    RecomputeAndNotify(
        [active, look_x, look_y](PresentationInputs& in) {
            in.look_active = active;
            in.look_x = active ? look_x : 0.0f;
            in.look_y = active ? look_y : 0.0f;
        },
        now_ms);
}

RenderState PresentationStore::GetRenderState() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_state_;
}

RenderState PresentationStore::ComposeAt(int64_t now_ms) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ComposeRenderState(inputs_, now_ms);
}

PresentationInputs PresentationStore::GetInputsSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return inputs_;
}
