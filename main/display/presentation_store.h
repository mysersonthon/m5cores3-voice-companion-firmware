#ifndef PRESENTATION_STORE_H
#define PRESENTATION_STORE_H

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "device_state.h"
#include "session_arbiter.h"

enum class ActivityPhase : uint8_t {
    kBooting = 0,
    kIdle,
    kConnecting,
    kListening,
    kThinking,
    kSpeaking,
    kNotifying,
    kSleepy,
    kMeeting,
    kMuted,
};

enum class InteractionEvent : uint8_t {
    kNone = 0,
    kPetSwipe,
    kDoubleTap,
    kShake,
    kProximity,
    kWakeBurst,
};

struct PresentationInputs {
    DeviceMode mode = DeviceMode::kBooting;
    DeviceState device_state = kDeviceStateUnknown;
    bool wifi_connected = false;

    // P0: Hardware safety layer
    bool face_down_muted = false;

    // P1: System alert / overlay layer
    bool system_alert_active = false;
    std::string system_alert_status;
    std::string system_alert_message;
    std::string system_alert_emotion;

    // P2: Conversation turn layer
    std::string conversation_emotion = "neutral";
    std::string status_text;
    std::string subtitle;

    // P3: Offline notification layer
    bool notification_active = false;
    bool notification_audio_playing = false;
    std::string notification_title;
    std::string notification_subtitle;
    std::string notification_audio_subtitle;

    // P2 transient top-bar toast (4s during active conversation)
    std::string top_toast_text;
    int64_t top_toast_expires_at_ms = 0;

    // P4: Pet sensor transient reaction layer (valid only in kConversation + kDeviceStateIdle)
    std::string sensor_reaction_emotion;
    InteractionEvent interaction_event = InteractionEvent::kNone;
    uint32_t interaction_seq = 0;
    int64_t sensor_reaction_expires_at_ms = 0;

    // P5: Sleep & standby layer (valid only in kConversation + kDeviceStateIdle)
    bool als_dark_sleep = false;
    bool power_save_sleep = false;
    bool look_active = false;
    float look_x = 0.0f;
    float look_y = 0.0f;
};

struct RenderState {
    ActivityPhase activity_phase = ActivityPhase::kBooting;
    std::string emotion = "neutral";
    std::string subtitle;
    std::string status_text;
    std::string top_toast_text;
    bool show_top_chrome = false;
    bool show_subtitle = false;
    bool show_alert_bar = false;
    std::string alert_title;
    bool show_meeting_overlay = false;
    bool show_offline_badge = false;
    bool face_paused = false;
    bool screen_off = false;
    bool dim_backlight = false;
    bool mute_speaker = false;
    bool mouth_rms_enabled = false;
    float look_x = 0.0f;
    float look_y = 0.0f;
    InteractionEvent interaction_event = InteractionEvent::kNone;
    uint32_t interaction_seq = 0;

    bool operator==(const RenderState&) const = default;
};

// Pure 6-level priority arbitration stack (P0 > P1 > P2 > P3 > P4 > P5).
RenderState ComposeRenderState(const PresentationInputs& in, int64_t now_ms);

class PresentationStore {
public:
    using Observer = std::function<void(const RenderState&)>;

    PresentationStore() = default;

    void SetObserver(Observer observer);

    void Update(const std::function<void(PresentationInputs&)>& mutator, int64_t now_ms);
    void Tick(int64_t now_ms);

    void SetModeAndState(DeviceMode mode, DeviceState state, int64_t now_ms);
    void SetWifiConnected(bool connected, int64_t now_ms);
    void SetFaceDownMuted(bool muted, int64_t now_ms);
    void SetSystemAlert(bool active, const std::string& status, const std::string& message,
                        const std::string& emotion, int64_t now_ms);
    void SetConversationCue(const std::string& emotion, const std::string& subtitle, int64_t now_ms);
    void SetConversationEmotion(const std::string& emotion, int64_t now_ms);
    void SetSubtitle(const std::string& subtitle, int64_t now_ms);
    void SetStatusText(const std::string& status_text, int64_t now_ms);
    void SetTopToast(const std::string& text, int64_t expires_at_ms, int64_t now_ms);
    void SetNotification(bool active, bool audio_playing, const std::string& title,
                         const std::string& subtitle, int64_t now_ms);
    void SetNotificationAudioSubtitle(const std::string& subtitle, int64_t now_ms);
    void SetSensorReaction(const std::string& emotion, int64_t expires_at_ms, int64_t now_ms);
    void SetSensorReaction(const std::string& emotion, InteractionEvent event,
                           int64_t expires_at_ms, int64_t now_ms);
    void ClearSensorReaction(int64_t now_ms);
    void SetAlsDarkSleep(bool sleepy, int64_t now_ms);
    void SetPowerSaveSleep(bool sleepy, int64_t now_ms);
    void SetTiltLook(bool active, float look_x, float look_y, int64_t now_ms);

    RenderState GetRenderState() const;
    RenderState ComposeAt(int64_t now_ms) const;
    PresentationInputs GetInputsSnapshot() const;

private:
    void RecomputeAndNotify(const std::function<void(PresentationInputs&)>& mutator,
                            int64_t now_ms);

    mutable std::mutex mutex_;
    PresentationInputs inputs_{};
    RenderState current_state_{};
    bool has_emitted_ = false;
    Observer observer_;
};

#endif  // PRESENTATION_STORE_H
