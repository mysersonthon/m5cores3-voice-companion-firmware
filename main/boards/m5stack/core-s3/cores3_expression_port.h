#ifndef CORES3_EXPRESSION_PORT_H
#define CORES3_EXPRESSION_PORT_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>

#include "display/presentation_store.h"

// Pure C++23 expression & future body-motion abstraction seams.
// Zero ESP-IDF, LVGL, or concrete face-engine dependencies; zero heap allocation at 60fps.

struct FaceRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    bool IsEmpty() const { return w <= 0 || h <= 0; }
    bool operator==(const FaceRect&) const = default;
};

struct FaceControlInput {
    ActivityPhase activity_phase = ActivityPhase::kBooting;
    InteractionEvent interaction_event = InteractionEvent::kNone;
    uint32_t interaction_seq = 0;
    char emotion[32] = "neutral";
    bool mouth_rms_enabled = false;
    float speech_rms = 0.0f;
    bool look_active = false;
    float look_x = 0.0f;
    float look_y = 0.0f;
    bool face_paused = false;
    bool screen_off = false;
    bool dim_backlight = false;

    void SetEmotion(std::string_view sv) {
        std::memset(emotion, 0, sizeof(emotion));
        if (sv.empty()) {
            return;
        }
        const size_t n = std::min(sv.size(), sizeof(emotion) - 1);
        std::memcpy(emotion, sv.data(), n);
        emotion[n] = '\0';
    }

    std::string_view EmotionView() const {
        size_t len = 0;
        while (len < sizeof(emotion) && emotion[len] != '\0') {
            ++len;
        }
        return std::string_view(emotion, len);
    }
};

inline FaceControlInput MakeFaceControlInput(const RenderState& state, float speech_rms = 0.0f) {
    FaceControlInput out{};
    out.activity_phase = state.activity_phase;
    out.interaction_event = state.interaction_event;
    out.interaction_seq = state.interaction_seq;
    out.SetEmotion(state.emotion);
    out.mouth_rms_enabled = state.mouth_rms_enabled;
    const float safe_rms = std::isfinite(speech_rms) ? speech_rms : 0.0f;
    out.speech_rms = state.mouth_rms_enabled ? std::clamp(safe_rms, 0.0f, 1.0f) : 0.0f;
    const float safe_lx = std::isfinite(state.look_x) ? state.look_x : 0.0f;
    const float safe_ly = std::isfinite(state.look_y) ? state.look_y : 0.0f;
    out.look_x = std::clamp(safe_lx, -1.0f, 1.0f);
    out.look_y = std::clamp(safe_ly, -1.0f, 1.0f);
    out.look_active = (out.look_x != 0.0f || out.look_y != 0.0f);
    out.face_paused = state.face_paused;
    out.screen_off = state.screen_off;
    out.dim_backlight = state.dim_backlight;
    return out;
}

enum class BodyGesture : uint8_t {
    kFrozen = 0,
    kIdleBreathe,
    kListenTilt,
    kThinkTilt,
    kSpeakNod,
    kShyNuzzle,
    kHappyBounce,
    kDizzyWobble,
    kSurprisePop,
    kSleepDroop,
    kLookTrack,
};

struct BodyMotionDirective {
    static constexpr float kMaxYawDeg = 45.0f;
    static constexpr float kMaxPitchDeg = 30.0f;
    static constexpr float kMaxRollDeg = 25.0f;

    bool active = false;
    BodyGesture gesture = BodyGesture::kFrozen;
    float yaw_deg = 0.0f;
    float pitch_deg = 0.0f;
    float roll_deg = 0.0f;
    float speed_norm = 0.0f;

    void ClampAngles() {
        if (!active || gesture == BodyGesture::kFrozen) {
            active = false;
            gesture = BodyGesture::kFrozen;
            yaw_deg = 0.0f;
            pitch_deg = 0.0f;
            roll_deg = 0.0f;
            speed_norm = 0.0f;
            return;
        }
        const float y = std::isfinite(yaw_deg) ? yaw_deg : 0.0f;
        const float p = std::isfinite(pitch_deg) ? pitch_deg : 0.0f;
        const float r = std::isfinite(roll_deg) ? roll_deg : 0.0f;
        const float s = std::isfinite(speed_norm) ? speed_norm : 0.0f;
        yaw_deg = std::clamp(y, -kMaxYawDeg, kMaxYawDeg);
        pitch_deg = std::clamp(p, -kMaxPitchDeg, kMaxPitchDeg);
        roll_deg = std::clamp(r, -kMaxRollDeg, kMaxRollDeg);
        speed_norm = std::clamp(s, 0.0f, 1.0f);
    }

    static BodyMotionDirective Frozen() {
        return BodyMotionDirective{
            .active = false,
            .gesture = BodyGesture::kFrozen,
            .yaw_deg = 0.0f,
            .pitch_deg = 0.0f,
            .roll_deg = 0.0f,
            .speed_norm = 0.0f,
        };
    }

    bool operator==(const BodyMotionDirective&) const = default;
};

class IBodyMotionSink {
public:
    virtual ~IBodyMotionSink() = default;
    virtual void ApplyDirective(const BodyMotionDirective& directive) = 0;
    virtual void EmergencyStop() = 0;
    virtual const char* Name() const = 0;
};

class NullBodyMotionSink final : public IBodyMotionSink {
public:
    void ApplyDirective(const BodyMotionDirective& directive) override { (void)directive; }
    void EmergencyStop() override {}
    const char* Name() const override { return "null"; }
};

class IFaceRenderer {
public:
    virtual ~IFaceRenderer() = default;
    virtual const char* Name() const = 0;
    virtual bool ApplyControl(const FaceControlInput& input) = 0;
    virtual FaceRect StepAndRender(uint32_t dt_ms, uint16_t* fb, int width, int height,
                                   BodyMotionDirective* out_body = nullptr) = 0;
    virtual void InvalidateAll() {}
    virtual bool SetTheme(std::string_view theme_name) {
        (void)theme_name;
        return false;
    }
    virtual const char* GetTheme() const { return "default"; }
    virtual const char* SupportedThemesCsv() const { return "default"; }
    virtual uint32_t PreferredFrameIntervalMs() const { return IsSleepyMode() ? 40u : 16u; }
    virtual bool IsSleepyMode() const { return false; }
};

// Normalizes standard emotions, case/whitespace variants, and semantic aliases into one of
// the 21 canonical emotion literals. Unknown or empty inputs safely fall back to "neutral"
// with *out_recognized set to false.
const char* ResolveEmotionCanonical(std::string_view name, bool* out_recognized = nullptr);

namespace EmotionRegistry {

const char* Canonicalize(std::string_view raw, bool* out_recognized = nullptr);
const char* ResolveForRenderer(std::string_view raw,
                               const char* const* supported_list,
                               size_t supported_count,
                               bool* out_recognized = nullptr);

}  // namespace EmotionRegistry

// Factory seams: host layers depend only on IFaceRenderer + these declarations.
std::unique_ptr<IFaceRenderer> CreateV6FaceRenderer();
std::unique_ptr<IFaceRenderer> CreateDefaultFaceRenderer();

const char* ActivityPhaseName(ActivityPhase phase);
const char* InteractionEventName(InteractionEvent event);
const char* BodyGestureName(BodyGesture gesture);

struct IdleAutonomyOutput {
    bool autonomy_active = false;
    float gaze_x = 0.0f;
    float gaze_y = 0.0f;
    float blink_close = 0.0f;
    float breath_phase = 0.0f;
    const char* idle_show_emotion = nullptr;  // Non-null only for 6 safe idle-show literals
    BodyMotionDirective body{};
};

class IdleAutonomyController {
public:
    IdleAutonomyController() = default;

    void Reset();
    IdleAutonomyOutput Step(const FaceControlInput& input, uint32_t dt_ms);

private:
    static constexpr uint32_t kDefaultIdlePrngSeed = 0x2026A1D1u;

    uint32_t NextIdlePrng();
    void ClearIdleShow();

    float gaze_x_ = 0.0f;
    float gaze_y_ = 0.0f;
    float target_gaze_x_ = 0.0f;
    float target_gaze_y_ = 0.0f;
    float saccade_timer_sec_ = 0.0f;
    float next_saccade_sec_ = 1.2f;
    uint32_t saccade_step_ = 0;

    float blink_timer_sec_ = 0.0f;
    float next_blink_sec_ = 2.2f;
    float blink_close_ = 0.0f;
    bool blinking_ = false;
    float blink_elapsed_sec_ = 0.0f;

    float breath_phase_ = 0.0f;
    float speak_phase_ = 0.0f;
    float body_yaw_ = 0.0f;
    float body_pitch_ = 0.0f;
    float body_roll_ = 0.0f;

    uint32_t idle_prng_state_ = kDefaultIdlePrngSeed;
    uint32_t idle_wait_ms_ = 0;
    uint32_t next_idle_show_ms_ = 0;
    uint32_t idle_show_elapsed_ms_ = 0;
    uint32_t idle_show_duration_ms_ = 0;
    uint8_t last_idle_show_idx_ = 0xFF;
    bool idle_show_active_ = false;
    const char* idle_show_emotion_ = nullptr;
};

#endif  // CORES3_EXPRESSION_PORT_H
