#include "cores3_expression_port.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>

namespace {

constexpr std::array<const char*, 21> kCanonicalEmotions = {{
    "neutral", "happy", "laughing", "funny", "sad", "angry", "crying",
    "loving", "embarrassed", "surprised", "shocked", "thinking", "winking", "cool",
    "relaxed", "delicious", "kissy", "confident", "sleepy", "silly", "confused",
}};

struct EmotionAlias {
    const char* alias;
    const char* canonical;
};

constexpr std::array<EmotionAlias, 66> kEmotionAliases = {{
    {"calm", "neutral"},
    {"idle", "neutral"},
    {"default", "neutral"},
    {"normal", "neutral"},
    {"joy", "happy"},
    {"joyful", "happy"},
    {"cheerful", "happy"},
    {"glad", "happy"},
    {"smile", "happy"},
    {"smiling", "happy"},
    {"excited", "happy"},
    {"laugh", "laughing"},
    {"haha", "laughing"},
    {"giggle", "laughing"},
    {"playful", "funny"},
    {"amused", "funny"},
    {"unhappy", "sad"},
    {"down", "sad"},
    {"sorrow", "sad"},
    {"depressed", "sad"},
    {"disappointed", "sad"},
    {"mad", "angry"},
    {"furious", "angry"},
    {"annoyed", "angry"},
    {"frustrated", "angry"},
    {"cry", "crying"},
    {"sobbing", "crying"},
    {"tears", "crying"},
    {"love", "loving"},
    {"affection", "loving"},
    {"adoring", "loving"},
    {"heart", "loving"},
    {"shy", "embarrassed"},
    {"blush", "embarrassed"},
    {"blushing", "embarrassed"},
    {"bashful", "embarrassed"},
    {"surprise", "surprised"},
    {"amazed", "surprised"},
    {"wow", "surprised"},
    {"shock", "shocked"},
    {"startled", "shocked"},
    {"astonished", "shocked"},
    {"think", "thinking"},
    {"ponder", "thinking"},
    {"pondering", "thinking"},
    {"curious", "thinking"},
    {"wink", "winking"},
    {"dizzy", "confused"},
    {"puzzled", "confused"},
    {"uncertain", "confused"},
    {"weird", "confused"},
    {"sunglasses", "cool"},
    {"awesome", "cool"},
    {"chill", "relaxed"},
    {"peaceful", "relaxed"},
    {"content", "relaxed"},
    {"yummy", "delicious"},
    {"tasty", "delicious"},
    {"kiss", "kissy"},
    {"smooch", "kissy"},
    {"proud", "confident"},
    {"smug", "confident"},
    {"sleep", "sleepy"},
    {"tired", "sleepy"},
    {"drowsy", "sleepy"},
    {"yawn", "sleepy"},
}};

std::string_view TrimAsciiWhitespace(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

struct EmotionFallbackChain {
    const char* canonical;
    std::array<const char*, 4> candidates;
};

constexpr std::array<EmotionFallbackChain, 21> kEmotionFallbacks = {{
    {"neutral", {{"neutral", "relaxed", nullptr, nullptr}}},
    {"happy", {{"happy", "laughing", "relaxed", "neutral"}}},
    {"laughing", {{"laughing", "happy", "funny", "neutral"}}},
    {"funny", {{"funny", "happy", "laughing", "neutral"}}},
    {"sad", {{"sad", "crying", "sleepy", "neutral"}}},
    {"angry", {{"angry", "sad", "shocked", "neutral"}}},
    {"crying", {{"crying", "sad", "neutral", nullptr}}},
    {"loving", {{"loving", "happy", "kissy", "neutral"}}},
    {"embarrassed", {{"embarrassed", "loving", "happy", "neutral"}}},
    {"surprised", {{"surprised", "shocked", "happy", "neutral"}}},
    {"shocked", {{"shocked", "surprised", "confused", "neutral"}}},
    {"thinking", {{"thinking", "confused", "neutral", nullptr}}},
    {"winking", {{"winking", "happy", "funny", "neutral"}}},
    {"cool", {{"cool", "confident", "happy", "neutral"}}},
    {"relaxed", {{"relaxed", "happy", "sleepy", "neutral"}}},
    {"delicious", {{"delicious", "happy", "loving", "neutral"}}},
    {"kissy", {{"kissy", "loving", "happy", "neutral"}}},
    {"confident", {{"confident", "cool", "happy", "neutral"}}},
    {"sleepy", {{"sleepy", "relaxed", "sad", "neutral"}}},
    {"silly", {{"silly", "funny", "happy", "neutral"}}},
    {"confused", {{"confused", "thinking", "surprised", "neutral"}}},
}};

const char* FindSupportedMatch(std::string_view candidate,
                               const char* const* supported_list,
                               size_t supported_count) {
    if (supported_list == nullptr || supported_count == 0) {
        return nullptr;
    }
    for (size_t i = 0; i < supported_count; ++i) {
        if (supported_list[i] != nullptr &&
            EqualsIgnoreCaseAscii(supported_list[i], candidate)) {
            return supported_list[i];
        }
    }
    return nullptr;
}

const char* FirstNonNullSupported(const char* const* supported_list,
                                  size_t supported_count) {
    if (supported_list != nullptr) {
        for (size_t i = 0; i < supported_count; ++i) {
            if (supported_list[i] != nullptr && supported_list[i][0] != '\0') {
                return supported_list[i];
            }
        }
    }
    return "neutral";
}

}  // namespace

const char* ResolveEmotionCanonical(std::string_view name, bool* out_recognized) {
    const std::string_view trimmed = TrimAsciiWhitespace(name);
    if (trimmed.empty()) {
        if (out_recognized != nullptr) {
            *out_recognized = false;
        }
        return "neutral";
    }

    for (const char* canonical : kCanonicalEmotions) {
        if (EqualsIgnoreCaseAscii(trimmed, canonical)) {
            if (out_recognized != nullptr) {
                *out_recognized = true;
            }
            return canonical;
        }
    }

    for (const auto& entry : kEmotionAliases) {
        if (EqualsIgnoreCaseAscii(trimmed, entry.alias)) {
            if (out_recognized != nullptr) {
                *out_recognized = true;
            }
            return entry.canonical;
        }
    }

    if (out_recognized != nullptr) {
        *out_recognized = false;
    }
    return "neutral";
}

namespace EmotionRegistry {

const char* Canonicalize(std::string_view raw, bool* out_recognized) {
    return ResolveEmotionCanonical(raw, out_recognized);
}

const char* ResolveForRenderer(std::string_view raw,
                               const char* const* supported_list,
                               size_t supported_count,
                               bool* out_recognized) {
    bool recognized = false;
    const char* canonical = Canonicalize(raw, &recognized);
    if (out_recognized != nullptr) {
        *out_recognized = recognized;
    }
    if (supported_list == nullptr || supported_count == 0) {
        return canonical;
    }
    if (recognized) {
        if (const char* direct = FindSupportedMatch(canonical, supported_list, supported_count)) {
            return direct;
        }
        for (const auto& chain : kEmotionFallbacks) {
            if (std::strcmp(chain.canonical, canonical) == 0) {
                for (const char* cand : chain.candidates) {
                    if (cand == nullptr) {
                        continue;
                    }
                    if (const char* match = FindSupportedMatch(cand, supported_list, supported_count)) {
                        return match;
                    }
                }
                break;
            }
        }
    }
    if (const char* neutral_match = FindSupportedMatch("neutral", supported_list, supported_count)) {
        return neutral_match;
    }
    return FirstNonNullSupported(supported_list, supported_count);
}

}  // namespace EmotionRegistry

const char* ActivityPhaseName(ActivityPhase phase) {
    switch (phase) {
        case ActivityPhase::kBooting: return "booting";
        case ActivityPhase::kIdle: return "idle";
        case ActivityPhase::kConnecting: return "connecting";
        case ActivityPhase::kListening: return "listening";
        case ActivityPhase::kThinking: return "thinking";
        case ActivityPhase::kSpeaking: return "speaking";
        case ActivityPhase::kNotifying: return "notifying";
        case ActivityPhase::kSleepy: return "sleepy";
        case ActivityPhase::kMeeting: return "meeting";
        case ActivityPhase::kMuted: return "muted";
        default: return "unknown";
    }
}

const char* InteractionEventName(InteractionEvent event) {
    switch (event) {
        case InteractionEvent::kNone: return "none";
        case InteractionEvent::kPetSwipe: return "pet_swipe";
        case InteractionEvent::kDoubleTap: return "double_tap";
        case InteractionEvent::kShake: return "shake";
        case InteractionEvent::kProximity: return "proximity";
        case InteractionEvent::kWakeBurst: return "wake_burst";
        default: return "unknown";
    }
}

const char* BodyGestureName(BodyGesture gesture) {
    switch (gesture) {
        case BodyGesture::kFrozen: return "frozen";
        case BodyGesture::kIdleBreathe: return "idle_breathe";
        case BodyGesture::kListenTilt: return "listen_tilt";
        case BodyGesture::kThinkTilt: return "think_tilt";
        case BodyGesture::kSpeakNod: return "speak_nod";
        case BodyGesture::kShyNuzzle: return "shy_nuzzle";
        case BodyGesture::kHappyBounce: return "happy_bounce";
        case BodyGesture::kDizzyWobble: return "dizzy_wobble";
        case BodyGesture::kSurprisePop: return "surprise_pop";
        case BodyGesture::kSleepDroop: return "sleep_droop";
        case BodyGesture::kLookTrack: return "look_track";
        default: return "unknown";
    }
}

uint32_t IdleAutonomyController::NextIdlePrng() {
    uint32_t x = idle_prng_state_;
    if (x == 0) {
        x = kDefaultIdlePrngSeed;
    }
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    idle_prng_state_ = x;
    return x;
}

void IdleAutonomyController::ClearIdleShow() {
    idle_show_active_ = false;
    idle_show_emotion_ = nullptr;
    idle_wait_ms_ = 0;
    next_idle_show_ms_ = 0;
    idle_show_elapsed_ms_ = 0;
    idle_show_duration_ms_ = 0;
}

void IdleAutonomyController::Reset() {
    gaze_x_ = 0.0f;
    gaze_y_ = 0.0f;
    target_gaze_x_ = 0.0f;
    target_gaze_y_ = 0.0f;
    saccade_timer_sec_ = 0.0f;
    next_saccade_sec_ = 1.2f;
    saccade_step_ = 0;
    blink_timer_sec_ = 0.0f;
    next_blink_sec_ = 2.2f;
    blink_close_ = 0.0f;
    blinking_ = false;
    blink_elapsed_sec_ = 0.0f;
    breath_phase_ = 0.0f;
    speak_phase_ = 0.0f;
    body_yaw_ = 0.0f;
    body_pitch_ = 0.0f;
    body_roll_ = 0.0f;
    idle_prng_state_ = kDefaultIdlePrngSeed;
    last_idle_show_idx_ = 0xFF;
    ClearIdleShow();
}

IdleAutonomyOutput IdleAutonomyController::Step(const FaceControlInput& input, uint32_t dt_ms) {
    constexpr float kTwoPi = 6.28318530717958647692f;
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kBlinkDurationSec = 0.18f;
    constexpr std::array<std::pair<float, float>, 8> kSaccadeTargets = {{
        {0.32f, -0.10f},
        {-0.28f, 0.08f},
        {0.0f, 0.0f},
        {0.38f, 0.12f},
        {-0.35f, -0.12f},
        {0.18f, -0.18f},
        {-0.22f, 0.15f},
        {0.0f, 0.0f},
    }};
    constexpr std::array<const char*, 6> kIdleShowPool = {{
        "cool", "winking", "thinking", "relaxed", "silly", "sleepy",
    }};

    IdleAutonomyOutput out{};
    const uint32_t clamped_dt_ms = std::min<uint32_t>(dt_ms, 100u);
    const float dt_sec = static_cast<float>(clamped_dt_ms) * 0.001f;

    // P0/P1 safety freeze: kMuted, kMeeting, face_paused, screen_off
    if (input.activity_phase == ActivityPhase::kMuted ||
        input.activity_phase == ActivityPhase::kMeeting ||
        input.face_paused || input.screen_off) {
        gaze_x_ = 0.0f;
        gaze_y_ = 0.0f;
        target_gaze_x_ = 0.0f;
        target_gaze_y_ = 0.0f;
        saccade_timer_sec_ = 0.0f;
        next_saccade_sec_ = 1.2f;
        blink_timer_sec_ = 0.0f;
        blink_close_ = 0.0f;
        blinking_ = false;
        blink_elapsed_sec_ = 0.0f;
        body_yaw_ = 0.0f;
        body_pitch_ = 0.0f;
        body_roll_ = 0.0f;
        ClearIdleShow();
        out.autonomy_active = false;
        out.gaze_x = 0.0f;
        out.gaze_y = 0.0f;
        out.blink_close = 0.0f;
        out.breath_phase = breath_phase_;
        out.idle_show_emotion = nullptr;
        out.body = BodyMotionDirective::Frozen();
        return out;
    }

    const char* canonical_emotion = ResolveEmotionCanonical(input.EmotionView());
    const bool is_neutral = (std::strcmp(canonical_emotion, "neutral") == 0);
    const bool enable_autonomy =
        (input.activity_phase == ActivityPhase::kIdle) &&
        !input.dim_backlight &&
        !input.look_active &&
        (input.interaction_event == InteractionEvent::kNone) &&
        is_neutral;

    if (dt_sec > 0.0f) {
        breath_phase_ = std::fmod(breath_phase_ + dt_sec * 0.25f, 1.0f);
        speak_phase_ = std::fmod(speak_phase_ + dt_sec * 4.5f, 1.0f);
    }

    if (enable_autonomy) {
        if (clamped_dt_ms > 0u) {
            if (!idle_show_active_) {
                if (next_idle_show_ms_ == 0u) {
                    next_idle_show_ms_ = 18000u + (NextIdlePrng() % 9901u);
                }
                idle_wait_ms_ += clamped_dt_ms;
                if (idle_wait_ms_ >= next_idle_show_ms_) {
                    uint8_t idx = 0;
                    if (last_idle_show_idx_ >= kIdleShowPool.size()) {
                        idx = static_cast<uint8_t>(NextIdlePrng() % kIdleShowPool.size());
                    } else {
                        const uint8_t offset = static_cast<uint8_t>(
                            1u + (NextIdlePrng() % (kIdleShowPool.size() - 1u)));
                        idx = static_cast<uint8_t>(
                            (last_idle_show_idx_ + offset) % kIdleShowPool.size());
                    }
                    last_idle_show_idx_ = idx;
                    idle_show_emotion_ = kIdleShowPool[idx];
                    idle_show_active_ = true;
                    idle_show_elapsed_ms_ = 0u;
                    idle_show_duration_ms_ = 3500u + (NextIdlePrng() % 901u);
                    idle_wait_ms_ = 0u;
                    next_idle_show_ms_ = 0u;
                }
            } else {
                idle_show_elapsed_ms_ += clamped_dt_ms;
                if (idle_show_elapsed_ms_ >= idle_show_duration_ms_) {
                    idle_show_active_ = false;
                    idle_show_emotion_ = nullptr;
                    idle_show_elapsed_ms_ = 0u;
                    idle_show_duration_ms_ = 0u;
                    idle_wait_ms_ = 0u;
                    next_idle_show_ms_ = 18000u + (NextIdlePrng() % 9901u);
                }
            }
        }

        if (dt_sec > 0.0f) {
            saccade_timer_sec_ += dt_sec;
            if (saccade_timer_sec_ >= next_saccade_sec_) {
                saccade_timer_sec_ = 0.0f;
                const auto& tgt = kSaccadeTargets[saccade_step_ % kSaccadeTargets.size()];
                target_gaze_x_ = tgt.first;
                target_gaze_y_ = tgt.second;
                ++saccade_step_;
                next_saccade_sec_ = (saccade_step_ % 2 == 0) ? 2.1f : 2.6f;
            }
            const float saccade_alpha = std::clamp(dt_sec * 10.0f, 0.0f, 1.0f);
            gaze_x_ += (target_gaze_x_ - gaze_x_) * saccade_alpha;
            gaze_y_ += (target_gaze_y_ - gaze_y_) * saccade_alpha;

            if (!blinking_) {
                blink_timer_sec_ += dt_sec;
                if (blink_timer_sec_ >= next_blink_sec_) {
                    blinking_ = true;
                    blink_timer_sec_ = 0.0f;
                    blink_elapsed_sec_ = 0.0f;
                    next_blink_sec_ = 3.1f;
                }
            }
            if (blinking_) {
                blink_elapsed_sec_ += dt_sec;
                if (blink_elapsed_sec_ >= kBlinkDurationSec) {
                    blinking_ = false;
                    blink_close_ = 0.0f;
                } else {
                    const float u = blink_elapsed_sec_ / kBlinkDurationSec;
                    blink_close_ = std::sin(u * kPi);
                }
            }
        }
    } else {
        ClearIdleShow();
        saccade_timer_sec_ = 0.0f;
        target_gaze_x_ = 0.0f;
        target_gaze_y_ = 0.0f;
        next_saccade_sec_ = 1.2f;
        blinking_ = false;
        if (dt_sec > 0.0f) {
            const float decay = std::exp(-dt_sec * 24.0f);
            gaze_x_ *= decay;
            gaze_y_ *= decay;
            if (std::fabs(gaze_x_) < 0.01f) {
                gaze_x_ = 0.0f;
            }
            if (std::fabs(gaze_y_) < 0.01f) {
                gaze_y_ = 0.0f;
            }
            blink_close_ = std::max(0.0f, blink_close_ - dt_sec * 15.0f);
        }
    }

    // Derive BodyMotionDirective target strictly per Truth Table 3.2
    BodyGesture target_gesture = BodyGesture::kIdleBreathe;
    float target_yaw = 0.0f;
    float target_pitch = 0.0f;
    float target_roll = 0.0f;
    float target_speed = 0.3f;
    float smooth_rate = 14.0f;

    const float clamped_rms =
        (input.mouth_rms_enabled && std::isfinite(input.speech_rms))
            ? std::clamp(input.speech_rms, 0.0f, 1.0f)
            : 0.0f;

    switch (input.activity_phase) {
        case ActivityPhase::kBooting:
            target_gesture = BodyGesture::kIdleBreathe;
            target_speed = 0.25f;
            break;
        case ActivityPhase::kThinking:
            target_gesture = BodyGesture::kThinkTilt;
            target_roll = 7.0f;
            target_speed = 0.4f;
            break;
        case ActivityPhase::kListening:
            target_gesture = BodyGesture::kListenTilt;
            target_pitch = -5.0f;
            target_roll = 7.0f;
            target_speed = 0.5f;
            break;
        case ActivityPhase::kConnecting:
            target_gesture = BodyGesture::kSurprisePop;
            target_pitch = -6.0f;
            target_speed = 0.6f;
            break;
        case ActivityPhase::kSpeaking: {
            if (std::strcmp(canonical_emotion, "happy") == 0 ||
                std::strcmp(canonical_emotion, "laughing") == 0 ||
                std::strcmp(canonical_emotion, "funny") == 0) {
                target_gesture = BodyGesture::kHappyBounce;
            } else if (std::strcmp(canonical_emotion, "surprised") == 0 ||
                       std::strcmp(canonical_emotion, "shocked") == 0) {
                target_gesture = BodyGesture::kSurprisePop;
            } else if (std::strcmp(canonical_emotion, "embarrassed") == 0) {
                target_gesture = BodyGesture::kShyNuzzle;
            } else if (std::strcmp(canonical_emotion, "confused") == 0) {
                target_gesture = BodyGesture::kDizzyWobble;
            } else if (std::strcmp(canonical_emotion, "thinking") == 0) {
                target_gesture = BodyGesture::kThinkTilt;
                target_roll = 7.0f;
            } else if (std::strcmp(canonical_emotion, "sleepy") == 0) {
                target_gesture = BodyGesture::kSleepDroop;
            } else {
                target_gesture = BodyGesture::kSpeakNod;
            }
            target_pitch = clamped_rms * (3.0f + 5.0f * std::sin(speak_phase_ * kTwoPi));
            target_speed = 0.5f + 0.4f * clamped_rms;
            smooth_rate = 24.0f;
            break;
        }
        case ActivityPhase::kNotifying:
            target_gesture = BodyGesture::kIdleBreathe;
            target_pitch = clamped_rms * (2.5f + 4.0f * std::sin(speak_phase_ * kTwoPi));
            target_speed = 0.35f;
            smooth_rate = 20.0f;
            break;
        case ActivityPhase::kSleepy:
            target_gesture = BodyGesture::kSleepDroop;
            target_pitch = 12.0f;
            target_speed = 0.2f;
            break;
        case ActivityPhase::kIdle:
        default: {
            if (input.interaction_event == InteractionEvent::kPetSwipe ||
                (input.interaction_event == InteractionEvent::kNone &&
                 std::strcmp(canonical_emotion, "embarrassed") == 0)) {
                target_gesture = BodyGesture::kShyNuzzle;
                target_yaw = 6.0f;
                target_pitch = 2.0f;
                target_roll = -8.0f;
                target_speed = 0.7f;
            } else if (input.interaction_event == InteractionEvent::kDoubleTap ||
                       (input.interaction_event == InteractionEvent::kNone &&
                        (std::strcmp(canonical_emotion, "happy") == 0 ||
                         std::strcmp(canonical_emotion, "laughing") == 0))) {
                target_gesture = BodyGesture::kHappyBounce;
                target_pitch = -5.0f;
                target_speed = 0.8f;
            } else if (input.interaction_event == InteractionEvent::kShake ||
                       (input.interaction_event == InteractionEvent::kNone &&
                        std::strcmp(canonical_emotion, "confused") == 0)) {
                target_gesture = BodyGesture::kDizzyWobble;
                target_roll = 10.0f;
                target_speed = 0.8f;
            } else if (input.interaction_event == InteractionEvent::kProximity ||
                       input.interaction_event == InteractionEvent::kWakeBurst ||
                       (input.interaction_event == InteractionEvent::kNone &&
                        (std::strcmp(canonical_emotion, "surprised") == 0 ||
                         std::strcmp(canonical_emotion, "shocked") == 0))) {
                target_gesture = BodyGesture::kSurprisePop;
                target_pitch = -6.0f;
                target_speed = 0.85f;
            } else if (input.look_active) {
                const float lx =
                    std::isfinite(input.look_x) ? std::clamp(input.look_x, -1.0f, 1.0f) : 0.0f;
                const float ly =
                    std::isfinite(input.look_y) ? std::clamp(input.look_y, -1.0f, 1.0f) : 0.0f;
                target_gesture = BodyGesture::kLookTrack;
                target_yaw = lx * 22.0f;
                target_pitch = ly * 15.0f;
                target_speed = 0.6f;
            } else {
                target_gesture = BodyGesture::kIdleBreathe;
                target_yaw = gaze_x_ * 12.0f;
                target_pitch = gaze_y_ * 8.0f + std::sin(breath_phase_ * kTwoPi) * 1.5f;
                target_speed = 0.25f;
            }
            break;
        }
    }

    if (dt_sec > 0.0f) {
        const float body_alpha = std::clamp(dt_sec * smooth_rate, 0.0f, 1.0f);
        body_yaw_ += (target_yaw - body_yaw_) * body_alpha;
        body_pitch_ += (target_pitch - body_pitch_) * body_alpha;
        body_roll_ += (target_roll - body_roll_) * body_alpha;
    }

    out.autonomy_active = enable_autonomy;
    out.gaze_x = std::clamp(gaze_x_, -1.0f, 1.0f);
    out.gaze_y = std::clamp(gaze_y_, -1.0f, 1.0f);
    out.blink_close = std::clamp(blink_close_, 0.0f, 1.0f);
    out.breath_phase = breath_phase_;
    out.idle_show_emotion = idle_show_active_ ? idle_show_emotion_ : nullptr;
    out.body.active = true;
    out.body.gesture = target_gesture;
    out.body.yaw_deg = body_yaw_;
    out.body.pitch_deg = body_pitch_;
    out.body.roll_deg = body_roll_;
    out.body.speed_norm = target_speed;
    out.body.ClampAngles();
    return out;
}
