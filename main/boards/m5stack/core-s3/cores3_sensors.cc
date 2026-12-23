#include "cores3_sensors.h"

#include <algorithm>
#include <cmath>

#ifdef ESP_PLATFORM
#include "application.h"
#include "cores3_audio_codec.h"
#include "cores3_board.h"
#include "display/display.h"
#include "meeting_recorder.h"
#include "power_save_timer.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>

#include <cstring>
#include <string>
#include <utility>

extern "C" {
int8_t bmi270_circle_init(struct bmi2_dev* dev);
}
#endif

// ---- BMI270 pure decoders --------------------------------------------------

namespace cores3_bmi270 {

float RawAccel4gToG(int16_t raw) {
    return static_cast<float>(raw) * (4.0f / 32768.0f);
}

float RawGyro1000DpsToDps(int16_t raw) {
    return static_cast<float>(raw) * (1000.0f / 32768.0f);
}

bool IsDoubleTapStatus(uint16_t int_status, uint8_t tap_status_reg) {
    return (int_status & kCircleMultiTapMask) != 0 &&
           (tap_status_reg & kCircleDoubleTapMask) != 0;
}

}  // namespace cores3_bmi270

// ---- LTR-553 pure decoders -------------------------------------------------

namespace cores3_ltr553 {

bool ValidateIds(uint8_t part_id, uint8_t manufac_id) {
    return ((part_id >> 4) == 0x09) && (manufac_id == 0x05);
}

float DecodeAlsLux(uint16_t ch1, uint16_t ch0, float gain, float int_time_factor) {
    if (ch0 >= 65000 || ch1 >= 65000) {
        // High-gain saturation in bright sunlight is far above indoor dark thresholds.
        return 2000.0f;
    }
    const float denom_sum = static_cast<float>(ch0) + static_cast<float>(ch1);
    if (denom_sum <= 0.0f || gain <= 0.0f || int_time_factor <= 0.0f) {
        return 0.0f;
    }
    const float ratio = static_cast<float>(ch1) / denom_sum;
    const float scale = gain * int_time_factor;
    float lux = 0.0f;
    if (ratio < 0.45f) {
        lux = (1.7743f * static_cast<float>(ch0) + 1.1059f * static_cast<float>(ch1)) / scale;
    } else if (ratio < 0.64f) {
        lux = (4.2785f * static_cast<float>(ch0) - 1.9548f * static_cast<float>(ch1)) / scale;
    } else if (ratio < 0.85f) {
        lux = (0.5926f * static_cast<float>(ch0) + 0.1185f * static_cast<float>(ch1)) / scale;
    } else {
        lux = 0.0f;
    }
    return lux > 0.0f ? lux : 0.0f;
}

uint16_t DecodePsRaw(uint8_t ps_lo, uint8_t ps_hi, bool& out_saturated) {
    out_saturated = (ps_hi & 0x80) != 0;
    return static_cast<uint16_t>(((ps_hi & 0x07) << 8) | ps_lo);
}

}  // namespace cores3_ltr553

// ---- PetInteractionEngine (pure C++23 arbitration state machine) -----------

namespace cores3_pet {
namespace {

void ResetHoldProgress(int& last_progress, int& out_progress) {
    if (last_progress > 0) {
        last_progress = 0;
        out_progress = 0;
    }
}

bool AdvanceHoldProgress(int64_t elapsed, const TouchConfig& cfg,
                         int& last_progress, int& out_progress) {
    if (elapsed >= cfg.meeting_hold_trigger_ms) {
        last_progress = 0;
        out_progress = 0;
        return true;
    }
    if (elapsed >= cfg.meeting_hold_hint_ms) {
        const int64_t span = cfg.meeting_hold_trigger_ms - cfg.meeting_hold_hint_ms;
        const int pct = (span > 0)
            ? static_cast<int>((elapsed - cfg.meeting_hold_hint_ms) * 100 / span)
            : 100;
        if (pct - last_progress >= 4 || pct == 100) {
            last_progress = pct;
            out_progress = pct;
        }
    }
    return false;
}

bool ConfirmDuration(bool cond, int64_t now_ms, int64_t threshold_ms, int64_t& since_ms) {
    if (!cond) {
        since_ms = -1;
        return false;
    }
    if (since_ms < 0) {
        since_ms = now_ms;
    }
    return (now_ms - since_ms) >= threshold_ms;
}

void ClearLookIfNeeded(bool& look_was_nonzero, SensorDecision& out) {
    if (look_was_nonzero) {
        look_was_nonzero = false;
        out.look_active = true;
    }
}

}  // namespace

PetInteractionEngine::PetInteractionEngine(TouchConfig touch_cfg,
                                           SensorArbitrationConfig sensor_cfg)
    : touch_cfg_(touch_cfg), sensor_cfg_(sensor_cfg) {}

const char* PetInteractionEngine::ReactionEmotion(TimedReaction r) {
    switch (r) {
        case TimedReaction::kEmbarrassed: return "embarrassed";
        case TimedReaction::kLoving: return "loving";
        case TimedReaction::kLaughing: return "laughing";
        case TimedReaction::kKissy: return "kissy";
        case TimedReaction::kHappy: return "happy";
        case TimedReaction::kWinking: return "winking";
        case TimedReaction::kCool: return "cool";
        case TimedReaction::kConfused: return "confused";
        case TimedReaction::kSurprised: return "surprised";
        case TimedReaction::kNone:
        default:
            return nullptr;
    }
}

InteractionEvent PetInteractionEngine::ReactionEvent(TimedReaction r) {
    switch (r) {
        case TimedReaction::kEmbarrassed:
        case TimedReaction::kLoving:
        case TimedReaction::kLaughing:
        case TimedReaction::kKissy:
            return InteractionEvent::kPetSwipe;
        case TimedReaction::kHappy:
        case TimedReaction::kWinking:
        case TimedReaction::kCool:
            return InteractionEvent::kDoubleTap;
        case TimedReaction::kConfused: return InteractionEvent::kShake;
        case TimedReaction::kSurprised: return InteractionEvent::kProximity;
        case TimedReaction::kNone:
        default:
            return InteractionEvent::kNone;
    }
}

float PetInteractionEngine::MapTiltAxis(float g_val, float deadzone_g, float full_scale_g) {
    const float abs_g = std::fabs(g_val);
    if (abs_g <= deadzone_g || full_scale_g <= deadzone_g) {
        return 0.0f;
    }
    const float mag = std::clamp((abs_g - deadzone_g) / (full_scale_g - deadzone_g), 0.0f, 1.0f);
    return (g_val < 0.0f) ? -mag : mag;
}

TouchActions PetInteractionEngine::StepTouch(const TouchInput& in) {
    TouchActions out{};
    const int64_t now_ms = in.now_ms;

    if (in.meeting_draining) {
        was_recording_ = false;
        was_touched_ = in.touched;
        if (!in.touched) {
            require_release_before_stop_ = false;
            swiping_ = false;
        }
        suppress_release_chat_ = true;
        long_press_triggered_ = true;
        ResetHoldProgress(last_start_progress_, out.meeting_start_hold_progress);
        ResetHoldProgress(last_stop_progress_, out.meeting_stop_hold_progress);
        return out;
    }

    if (in.meeting_recording && !was_recording_) {
        require_release_before_stop_ = (in.touched || was_touched_);
        long_press_triggered_ = false;
        swiping_ = false;
        last_stop_progress_ = 0;
        touch_start_ms_ = now_ms;
        ResetHoldProgress(last_start_progress_, out.meeting_start_hold_progress);
    }
    was_recording_ = in.meeting_recording;

    if (in.meeting_recording) {
        if (require_release_before_stop_) {
            if (!in.touched) {
                require_release_before_stop_ = false;
                was_touched_ = false;
                long_press_triggered_ = false;
                last_stop_progress_ = 0;
            } else {
                was_touched_ = true;
            }
            return out;
        }
        if (in.touched && !was_touched_) {
            was_touched_ = true;
            long_press_triggered_ = false;
            last_stop_progress_ = 0;
            touch_start_ms_ = now_ms;
            out.wake_up = true;
        } else if (in.touched && was_touched_) {
            if (!long_press_triggered_ &&
                AdvanceHoldProgress(now_ms - touch_start_ms_, touch_cfg_,
                                    last_stop_progress_, out.meeting_stop_hold_progress)) {
                long_press_triggered_ = true;
                out.stop_meeting_recording = true;
            }
        } else if (!in.touched && was_touched_) {
            was_touched_ = false;
            long_press_triggered_ = false;
            ResetHoldProgress(last_stop_progress_, out.meeting_stop_hold_progress);
        }
        return out;
    }
    require_release_before_stop_ = false;

    if (in.touched && !was_touched_) {
        was_touched_ = true;
        long_press_triggered_ = false;
        swiping_ = false;
        last_start_progress_ = 0;
        start_x_ = in.x;
        start_y_ = in.y;
        touch_start_ms_ = now_ms;
        out.wake_up = true;
        if (in.notification_active) {
            suppress_release_chat_ = true;
            dismiss_suppress_ = true;
            dismiss_cooldown_until_ms_ = now_ms + touch_cfg_.dismiss_debounce_ms;
            out.dismiss_notification = true;
        } else if (now_ms < dismiss_cooldown_until_ms_) {
            suppress_release_chat_ = true;
            dismiss_suppress_ = false;
        } else {
            suppress_release_chat_ = false;
            dismiss_suppress_ = false;
        }
    } else if (in.touched && was_touched_) {
        if (in.notification_active) {
            dismiss_suppress_ = true;
            dismiss_cooldown_until_ms_ = now_ms + touch_cfg_.dismiss_debounce_ms;
        }
        if (!dismiss_suppress_ && !suppress_release_chat_ && !long_press_triggered_ && !swiping_ &&
            start_x_ >= 0 && start_y_ >= 0 && in.x >= 0 && in.y >= 0) {
            const int64_t dx = static_cast<int64_t>(in.x - start_x_);
            const int64_t dy = static_cast<int64_t>(in.y - start_y_);
            const int64_t thresh = static_cast<int64_t>(touch_cfg_.swipe_threshold_px);
            if (dx * dx + dy * dy >= thresh * thresh) {
                swiping_ = true;
                suppress_release_chat_ = true;
                ResetHoldProgress(last_start_progress_, out.meeting_start_hold_progress);
                if (!has_swipe_trigger_ ||
                    (now_ms - last_swipe_ms_) >= touch_cfg_.swipe_cooldown_ms) {
                    has_swipe_trigger_ = true;
                    last_swipe_ms_ = now_ms;
                    out.trigger_swipe_embarrassed = true;
                }
            }
        }
        if (!swiping_ && !long_press_triggered_ && !suppress_release_chat_ &&
            in.device_state == kDeviceStateIdle && !in.notification_active &&
            !in.meeting_pending_start &&
            AdvanceHoldProgress(now_ms - touch_start_ms_, touch_cfg_,
                                last_start_progress_, out.meeting_start_hold_progress)) {
            long_press_triggered_ = true;
            suppress_release_chat_ = true;
            out.start_silent_meeting = true;
        }
    } else if (!in.touched && was_touched_) {
        was_touched_ = false;
        ResetHoldProgress(last_start_progress_, out.meeting_start_hold_progress);
        if (swiping_ || long_press_triggered_ || suppress_release_chat_ ||
            now_ms < dismiss_cooldown_until_ms_ || in.notification_active) {
            const bool notify_related = dismiss_suppress_ || in.notification_active;
            swiping_ = false;
            long_press_triggered_ = false;
            suppress_release_chat_ = false;
            dismiss_suppress_ = false;
            if (notify_related &&
                now_ms + touch_cfg_.dismiss_debounce_ms > dismiss_cooldown_until_ms_) {
                dismiss_cooldown_until_ms_ = now_ms + touch_cfg_.dismiss_debounce_ms;
            }
            if (in.notification_active) {
                out.dismiss_notification = true;
            }
            return out;
        }
        if ((now_ms - touch_start_ms_) < touch_cfg_.touch_threshold_ms) {
            if (in.device_state == kDeviceStateStarting) {
                out.enter_wifi_config = true;
            } else {
                out.toggle_chat = true;
            }
        }
    }
    return out;
}

bool PetInteractionEngine::IsImuInhibited(const SensorInput& in) {
    const bool speaker_busy = (in.device_state == kDeviceStateSpeaking) ||
                              in.notification_active || !in.playback_idle;
    if (speaker_busy) {
        has_speaker_busy_ = true;
        last_speaker_busy_ms_ = in.now_ms;
        return true;
    }
    return has_speaker_busy_ &&
           (in.now_ms - last_speaker_busy_ms_) < sensor_cfg_.speaker_tail_inhibit_ms;
}

void PetInteractionEngine::UpdateFaceDown(const SensorInput& in, SensorDecision& out) {
    if (in.imu_valid) {
        if (!face_down_muted_) {
            if (ConfirmDuration(in.accel_z_g <= sensor_cfg_.face_down_enter_z_g,
                                in.now_ms, sensor_cfg_.face_down_confirm_ms,
                                face_down_since_ms_)) {
                face_down_muted_ = true;
                out.face_down_entered = true;
                out.abort_speaking = (in.device_state == kDeviceStateSpeaking ||
                                      in.device_state == kDeviceStateThinking);
            }
        } else if (in.accel_z_g >= sensor_cfg_.face_down_exit_z_g) {
            face_down_muted_ = false;
            face_down_since_ms_ = -1;
            out.face_down_exited = true;
            out.wake_screen = true;
        }
    }
    out.face_down_muted = face_down_muted_;
    out.mute_speaker = face_down_muted_;
    out.screen_off = face_down_muted_;
}

void PetInteractionEngine::UpdateShake(const SensorInput& in, bool imu_inhibited,
                                       bool& shake_triggered) {
    shake_triggered = false;
    if (imu_inhibited || !in.imu_valid) {
        shake_hits_ = 0;
        return;
    }
    const float acc_mag = std::sqrt(in.accel_x_g * in.accel_x_g +
                                    in.accel_y_g * in.accel_y_g +
                                    in.accel_z_g * in.accel_z_g);
    const float lin_acc = std::fabs(acc_mag - 1.0f);
    const float gyro_mag = std::sqrt(in.gyro_x_dps * in.gyro_x_dps +
                                     in.gyro_y_dps * in.gyro_y_dps +
                                     in.gyro_z_dps * in.gyro_z_dps);
    const bool hit = (lin_acc >= sensor_cfg_.shake_lin_accel_g) ||
                     (gyro_mag >= sensor_cfg_.shake_gyro_dps);
    if (in.now_ms > shake_window_until_ms_) {
        shake_hits_ = 0;
    }
    if (!hit) {
        return;
    }
    if (shake_hits_ == 0) {
        shake_window_until_ms_ = in.now_ms + sensor_cfg_.shake_window_ms;
    }
    ++shake_hits_;
    if (shake_hits_ >= sensor_cfg_.shake_required_hits &&
        in.now_ms >= shake_cooldown_until_ms_) {
        shake_hits_ = 0;
        shake_cooldown_until_ms_ = in.now_ms + sensor_cfg_.shake_cooldown_ms;
        shake_triggered = true;
    }
}

void PetInteractionEngine::UpdateProximity(const SensorInput& in, bool& ps_rising) {
    ps_rising = false;
    if (!in.ltr_valid) {
        return;
    }
    const bool is_near = in.ps_saturated || (in.ps_raw >= sensor_cfg_.ps_near_enter);
    const bool is_far = !in.ps_saturated && (in.ps_raw <= sensor_cfg_.ps_near_exit);
    if (!ps_near_ && is_near) {
        ps_near_ = true;
        ps_rising = true;
    } else if (ps_near_ && is_far) {
        ps_near_ = false;
    }
}

void PetInteractionEngine::UpdateAlsSleep(const SensorInput& in, bool in_active_session,
                                          SensorDecision& out) {
    if (in_active_session) {
        dark_since_ms_ = -1;
        bright_since_ms_ = -1;
        last_sleepy_emitted_ = false;
        out.low_light_sleep = low_light_sleep_;
        out.dim_backlight = false;
        return;
    }
    if (in.ltr_valid) {
        if (!low_light_sleep_) {
            bright_since_ms_ = -1;
            if (ConfirmDuration(in.als_lux <= sensor_cfg_.als_dark_enter_lux,
                                in.now_ms, sensor_cfg_.als_dark_confirm_ms,
                                dark_since_ms_)) {
                low_light_sleep_ = true;
            }
        } else {
            dark_since_ms_ = -1;
            if (ConfirmDuration(in.als_lux >= sensor_cfg_.als_bright_exit_lux,
                                in.now_ms, sensor_cfg_.als_bright_confirm_ms,
                                bright_since_ms_)) {
                low_light_sleep_ = false;
                bright_since_ms_ = -1;
                last_sleepy_emitted_ = false;
                out.wake_screen = true;
                if (timed_reaction_ == TimedReaction::kNone) {
                    out.emotion_override = "neutral";
                }
            }
        }
    }
    out.low_light_sleep = low_light_sleep_;
    out.dim_backlight = low_light_sleep_ && (in.now_ms >= dark_wake_grace_until_ms_);
}

void PetInteractionEngine::UpdateTiltRestBaseline(const SensorInput& in, bool fast_init) {
    if (!in.imu_valid || in.accel_z_g <= sensor_cfg_.face_down_exit_z_g) {
        tilt_still_since_ms_ = -1;
        return;
    }
    const float yz_norm = std::sqrt(in.accel_y_g * in.accel_y_g + in.accel_z_g * in.accel_z_g);
    const float acc_mag = std::sqrt(in.accel_x_g * in.accel_x_g +
                                    in.accel_y_g * in.accel_y_g +
                                    in.accel_z_g * in.accel_z_g);
    const float gyro_mag = std::sqrt(in.gyro_x_dps * in.gyro_x_dps +
                                     in.gyro_y_dps * in.gyro_y_dps +
                                     in.gyro_z_dps * in.gyro_z_dps);
    const bool upright_or_still = (yz_norm > 0.65f) &&
                                  (std::fabs(acc_mag - 1.0f) < 0.08f) &&
                                  (gyro_mag < 8.0f);
    if (!upright_or_still) {
        tilt_still_since_ms_ = -1;
        return;
    }
    if (tilt_still_since_ms_ < 0) {
        tilt_still_since_ms_ = in.now_ms;
    }
    const int64_t required_ms = fast_init ? 500 : sensor_cfg_.tilt_rest_confirm_ms;
    if ((in.now_ms - tilt_still_since_ms_) >= required_ms) {
        const float ty = in.accel_y_g / yz_norm;
        const float tz = in.accel_z_g / yz_norm;
        const float alpha = fast_init ? 0.25f : 0.08f;
        float ny = rest_yz_y_ * (1.0f - alpha) + ty * alpha;
        float nz = rest_yz_z_ * (1.0f - alpha) + tz * alpha;
        const float n = std::sqrt(ny * ny + nz * nz);
        if (n > 0.1f) {
            rest_yz_y_ = ny / n;
            rest_yz_z_ = nz / n;
        }
    }
}

void PetInteractionEngine::ArmReaction(TimedReaction reaction, int64_t hold_ms,
                                       int64_t now_ms, SensorDecision& out) {
    timed_reaction_ = reaction;
    timed_reaction_until_ms_ = now_ms + hold_ms;
    last_sleepy_emitted_ = false;
    out.emotion_override = ReactionEmotion(reaction);
    out.interaction_event = ReactionEvent(reaction);
    out.reaction_expires_at_ms = timed_reaction_until_ms_;
    out.wake_screen = true;
    dark_wake_grace_until_ms_ = now_ms + std::max(hold_ms, sensor_cfg_.dark_wake_grace_ms);
}

SensorDecision PetInteractionEngine::StepSensors(const SensorInput& in) {
    SensorDecision out{};
    const bool imu_inhibited = IsImuInhibited(in);
    out.imu_inhibited = imu_inhibited;

    // Priority 1: Face-down mute + screen off (>= 400ms)
    UpdateFaceDown(in, out);
    if (face_down_muted_) {
        shake_hits_ = 0;
        timed_reaction_ = TimedReaction::kNone;
        swipe_combo_count_ = 0;
        double_tap_combo_count_ = 0;
        last_sleepy_emitted_ = false;
        ClearLookIfNeeded(look_was_nonzero_, out);
        return out;
    }

    // Expire timed reaction if its window elapsed
    bool reaction_just_expired = false;
    if (timed_reaction_ != TimedReaction::kNone && in.now_ms >= timed_reaction_until_ms_) {
        timed_reaction_ = TimedReaction::kNone;
        reaction_just_expired = true;
    }

    // Priority 2: Active conversation / startup / notification / meeting
    const bool in_active_session =
        (in.device_state == kDeviceStateStarting) ||
        (in.device_state == kDeviceStateActivating) ||
        (in.device_state == kDeviceStateWifiConfiguring) ||
        (in.device_state == kDeviceStateUpgrading) ||
        (in.device_state == kDeviceStateSpeaking) ||
        (in.device_state == kDeviceStateThinking) ||
        (in.device_state == kDeviceStateListening) ||
        (in.device_state == kDeviceStateConnecting) ||
        in.notification_active || in.meeting_active;
    if (in_active_session) {
        shake_hits_ = 0;
        timed_reaction_ = TimedReaction::kNone;
        swipe_combo_count_ = 0;
        double_tap_combo_count_ = 0;
        UpdateTiltRestBaseline(in, true);
        UpdateAlsSleep(in, true, out);
        ClearLookIfNeeded(look_was_nonzero_, out);
        return out;
    }

    if (in.device_state != kDeviceStateIdle) {
        swipe_combo_count_ = 0;
        double_tap_combo_count_ = 0;
    }

    UpdateTiltRestBaseline(in, false);

    // Priority 3: Touch swipe / touch hold (with 5s combo escalation when idle)
    if (in.swipe_triggered_this_tick) {
        TimedReaction swipe_reaction = TimedReaction::kEmbarrassed;
        if (in.device_state == kDeviceStateIdle) {
            if (swipe_combo_count_ > 0 &&
                (in.now_ms - last_swipe_combo_ms_) <= sensor_cfg_.swipe_combo_window_ms) {
                ++swipe_combo_count_;
            } else {
                swipe_combo_count_ = 1;
            }
            last_swipe_combo_ms_ = in.now_ms;
            if (swipe_combo_count_ == 2) {
                swipe_reaction = TimedReaction::kLoving;
            } else if (swipe_combo_count_ >= 3) {
                swipe_reaction = (swipe_combo_count_ % 2 == 1)
                                     ? TimedReaction::kLaughing
                                     : TimedReaction::kKissy;
            }
        }
        ArmReaction(swipe_reaction, sensor_cfg_.swipe_emotion_hold_ms, in.now_ms, out);
    }

    // Update shake & proximity detectors
    bool shake_triggered = false;
    UpdateShake(in, imu_inhibited, shake_triggered);
    bool ps_rising = false;
    UpdateProximity(in, ps_rising);

    // Priority 4: Double-tap combo / Shake confused / PS proximity surprised
    if (!in.touch_active && !in.swipe_triggered_this_tick) {
        if (in.imu_valid && !imu_inhibited && in.double_tap &&
            in.now_ms >= double_tap_cooldown_until_ms_) {
            double_tap_cooldown_until_ms_ = in.now_ms + sensor_cfg_.double_tap_cooldown_ms;
            TimedReaction tap_reaction = TimedReaction::kHappy;
            if (in.device_state == kDeviceStateIdle) {
                if (double_tap_combo_count_ > 0 &&
                    (in.now_ms - last_double_tap_combo_ms_) <=
                        sensor_cfg_.double_tap_combo_window_ms) {
                    ++double_tap_combo_count_;
                } else {
                    double_tap_combo_count_ = 1;
                }
                last_double_tap_combo_ms_ = in.now_ms;
                if (double_tap_combo_count_ >= 2) {
                    tap_reaction = (double_tap_combo_count_ % 2 == 0)
                                       ? TimedReaction::kWinking
                                       : TimedReaction::kCool;
                }
            }
            ArmReaction(tap_reaction, sensor_cfg_.double_tap_emotion_hold_ms, in.now_ms, out);
        } else if (shake_triggered) {
            ArmReaction(TimedReaction::kConfused, sensor_cfg_.shake_emotion_hold_ms,
                        in.now_ms, out);
        } else if (ps_rising) {
            out.wake_screen = true;
            dark_wake_grace_until_ms_ = in.now_ms + sensor_cfg_.dark_wake_grace_ms;
            if (in.now_ms >= ps_cooldown_until_ms_ &&
                timed_reaction_ == TimedReaction::kNone) {
                ps_cooldown_until_ms_ = in.now_ms + sensor_cfg_.ps_cooldown_ms;
                ArmReaction(TimedReaction::kSurprised, sensor_cfg_.proximity_emotion_hold_ms,
                            in.now_ms, out);
            }
        }
    } else if (ps_rising) {
        out.wake_screen = true;
        dark_wake_grace_until_ms_ = in.now_ms + sensor_cfg_.dark_wake_grace_ms;
    }

    // Priority 5: ALS low-light hysteresis sleep + dim backlight
    UpdateAlsSleep(in, false, out);
    if (timed_reaction_ == TimedReaction::kNone && !in.touch_active) {
        if (out.dim_backlight) {
            if (!last_sleepy_emitted_) {
                last_sleepy_emitted_ = true;
                out.emotion_override = "sleepy";
            }
        } else if (last_sleepy_emitted_) {
            last_sleepy_emitted_ = false;
            out.emotion_override = "neutral";
        } else if (reaction_just_expired && out.emotion_override == nullptr) {
            out.emotion_override = "neutral";
        }
    }

    // Priority 6: 6-axis tilt LookAt(x, y) relative to resting YZ posture when idle
    if (in.imu_valid && !out.dim_backlight && !in.touch_active &&
        timed_reaction_ == TimedReaction::kNone) {
        const float pitch_delta_g = in.accel_y_g * rest_yz_z_ - in.accel_z_g * rest_yz_y_;
        out.look_x = MapTiltAxis(in.accel_x_g, sensor_cfg_.tilt_deadzone_g,
                                 sensor_cfg_.tilt_full_scale_g);
        out.look_y = MapTiltAxis(pitch_delta_g, sensor_cfg_.tilt_deadzone_g,
                                 sensor_cfg_.tilt_full_scale_g);
        const bool nonzero = (out.look_x != 0.0f || out.look_y != 0.0f);
        if (nonzero || look_was_nonzero_) {
            out.look_active = true;
            look_was_nonzero_ = nonzero;
        }
    } else {
        ClearLookIfNeeded(look_was_nonzero_, out);
    }

    return out;
}

}  // namespace cores3_pet

#ifdef ESP_PLATFORM

namespace {
constexpr const char* kBmiTag = "CoreS3Bmi270";
constexpr const char* kLtrTag = "CoreS3Ltr553";
constexpr const char* kHubTag = "CoreS3SensorHub";
}  // namespace

// ---- CoreS3Bmi270 ----------------------------------------------------------

BMI2_INTF_RETURN_TYPE CoreS3Bmi270::Bmi2Read(uint8_t reg_addr, uint8_t* reg_data,
                                             uint32_t len, void* intf_ptr) {
    auto* self = static_cast<CoreS3Bmi270*>(intf_ptr);
    if (self == nullptr || self->i2c_guard_ == nullptr || reg_data == nullptr || len == 0) {
        return BMI2_E_COM_FAIL;
    }
    const esp_err_t ret =
        self->i2c_guard_->ReadRegs(self->addr_, reg_addr, reg_data, len, 0, false);
    return (ret == ESP_OK) ? BMI2_INTF_RET_SUCCESS : BMI2_E_COM_FAIL;
}

BMI2_INTF_RETURN_TYPE CoreS3Bmi270::Bmi2Write(uint8_t reg_addr, const uint8_t* reg_data,
                                              uint32_t len, void* intf_ptr) {
    auto* self = static_cast<CoreS3Bmi270*>(intf_ptr);
    if (self == nullptr || self->i2c_guard_ == nullptr || (len > 0 && reg_data == nullptr)) {
        return BMI2_E_COM_FAIL;
    }
    const esp_err_t ret =
        self->i2c_guard_->WriteRegs(self->addr_, reg_addr, reg_data, len, 0);
    return (ret == ESP_OK) ? BMI2_INTF_RET_SUCCESS : BMI2_E_COM_FAIL;
}

void CoreS3Bmi270::Bmi2DelayUs(uint32_t period, void* intf_ptr) {
    (void)intf_ptr;
    if (period >= 1000) {
        vTaskDelay(pdMS_TO_TICKS(period / 1000));
        const uint32_t rem = period % 1000;
        if (rem > 0) {
            esp_rom_delay_us(rem);
        }
    } else if (period > 0) {
        esp_rom_delay_us(period);
    }
}

bool CoreS3Bmi270::Initialize(CoreS3I2cGuard* i2c_guard, uint8_t addr) {
    initialized_ = false;
    i2c_guard_ = i2c_guard;
    addr_ = addr;
    if (i2c_guard_ == nullptr) {
        ESP_LOGW(kBmiTag, "CoreS3I2cGuard is null; BMI270 disabled");
        return false;
    }
    if (i2c_guard_->Probe(addr_, 50) != ESP_OK) {
        ESP_LOGW(kBmiTag, "BMI270 not detected at 0x%02X (non-fatal)", addr_);
        return false;
    }

    std::memset(&dev_, 0, sizeof(dev_));
    dev_.intf = BMI2_I2C_INTF;
    dev_.intf_ptr = this;
    dev_.read = &CoreS3Bmi270::Bmi2Read;
    dev_.write = &CoreS3Bmi270::Bmi2Write;
    dev_.delay_us = &CoreS3Bmi270::Bmi2DelayUs;
    dev_.read_write_len = 32;
    dev_.config_file_ptr = bmi270_circle_config_file;

    int8_t rslt = bmi270_circle_init(&dev_);
    if (rslt != BMI2_OK) {
        ESP_LOGW(kBmiTag, "bmi270_circle_init(0x%02X) failed: %d", addr_, rslt);
        return false;
    }

    // Enable accel + gyro first (do NOT enable BMI2_AUX / BMM150).
    const uint8_t base_sens[2] = {BMI2_ACCEL, BMI2_GYRO};
    rslt = bmi270_circle_sensor_enable(base_sens, 2, &dev_);
    if (rslt != BMI2_OK) {
        ESP_LOGW(kBmiTag, "bmi270_circle_sensor_enable(ACCEL/GYRO) failed: %d", rslt);
        return false;
    }

    struct bmi2_sens_config cfg[3] = {};
    cfg[0].type = BMI2_ACCEL;
    cfg[1].type = BMI2_GYRO;
    cfg[2].type = BMI2_TAP;
    rslt = bmi270_circle_get_sensor_config(cfg, 3, &dev_);
    if (rslt == BMI2_OK) {
        cfg[0].cfg.acc.odr = BMI2_ACC_ODR_200HZ;
        cfg[0].cfg.acc.range = BMI2_ACC_RANGE_4G;
        cfg[1].cfg.gyr.odr = BMI2_GYR_ODR_100HZ;
        cfg[1].cfg.gyr.range = BMI2_GYR_RANGE_1000;
        rslt = bmi270_circle_set_sensor_config(cfg, 3, &dev_);
        if (rslt != BMI2_OK) {
            ESP_LOGW(kBmiTag, "bmi270_circle_set_sensor_config failed: %d", rslt);
        }
    } else {
        ESP_LOGW(kBmiTag, "bmi270_circle_get_sensor_config failed: %d", rslt);
    }

    const uint8_t all_sens[3] = {BMI2_ACCEL, BMI2_GYRO, BMI2_DOUBLE_TAP};
    rslt = bmi270_circle_sensor_enable(all_sens, 3, &dev_);
    if (rslt != BMI2_OK) {
        ESP_LOGW(kBmiTag, "bmi270_circle_sensor_enable(DOUBLE_TAP) failed: %d", rslt);
        return false;
    }

    struct bmi2_sens_int_config sens_int = {
        .type = BMI2_TAP,
        .hw_int_pin = BMI2_INT1,
    };
    rslt = bmi270_circle_map_feat_int(&sens_int, 1, &dev_);
    if (rslt != BMI2_OK) {
        ESP_LOGW(kBmiTag, "bmi270_circle_map_feat_int(TAP) failed: %d (non-fatal)", rslt);
    }

    initialized_ = true;
    ESP_LOGI(kBmiTag, "BMI270 circle firmware initialized at 0x%02X (ACCEL 200Hz/4G, GYRO 100Hz/1000dps, DOUBLE_TAP; AUX_MAG disabled)",
             addr_);
    return true;
}

bool CoreS3Bmi270::Poll(cores3_bmi270::Bmi270Sample& out) {
    out = {};
    if (!initialized_) {
        return false;
    }

    uint16_t int_status = 0;
    const int8_t int_rslt = bmi2_get_int_status(&int_status, &dev_);
    if (int_rslt == BMI2_OK && (int_status & BMI270_CIRCLE_MULTI_TAP_MASK)) {
        uint8_t tap_out = 0;
        if (bmi2_get_regs(BMI270_CIRCLE_TAP_STATUS_REG, &tap_out, 1, &dev_) == BMI2_OK) {
            out.double_tap = cores3_bmi270::IsDoubleTapStatus(int_status, tap_out);
        }
    }

    struct bmi2_sens_data sens_data = {};
    const int8_t data_rslt = bmi2_get_sensor_data(&sens_data, &dev_);
    if (data_rslt != BMI2_OK) {
        return false;
    }

    out.valid = true;
    out.accel_x_g = cores3_bmi270::RawAccel4gToG(sens_data.acc.x);
    out.accel_y_g = cores3_bmi270::RawAccel4gToG(sens_data.acc.y);
    out.accel_z_g = cores3_bmi270::RawAccel4gToG(sens_data.acc.z);
    out.gyro_x_dps = cores3_bmi270::RawGyro1000DpsToDps(sens_data.gyr.x);
    out.gyro_y_dps = cores3_bmi270::RawGyro1000DpsToDps(sens_data.gyr.y);
    out.gyro_z_dps = cores3_bmi270::RawGyro1000DpsToDps(sens_data.gyr.z);
    return true;
}

// ---- CoreS3Ltr553 ----------------------------------------------------------

bool CoreS3Ltr553::Initialize(CoreS3I2cGuard* i2c_guard, uint8_t addr) {
    using namespace cores3_ltr553;
    initialized_ = false;
    i2c_guard_ = i2c_guard;
    addr_ = addr;
    if (i2c_guard_ == nullptr) {
        ESP_LOGW(kLtrTag, "CoreS3I2cGuard is null; LTR-553 disabled");
        return false;
    }

    uint8_t part_id = 0;
    uint8_t manufac_id = 0;
    if (i2c_guard_->ReadReg(addr_, kRegPartId, &part_id) != ESP_OK ||
        i2c_guard_->ReadReg(addr_, kRegManufacId, &manufac_id) != ESP_OK) {
        ESP_LOGW(kLtrTag, "LTR-553 ID read failed at 0x%02X (non-fatal)", addr_);
        return false;
    }
    if (!ValidateIds(part_id, manufac_id)) {
        ESP_LOGW(kLtrTag, "LTR-553 ID mismatch part=0x%02X manufac=0x%02X", part_id, manufac_id);
        return false;
    }

    bool ok = true;
    ok &= (i2c_guard_->WriteReg(addr_, kRegPsLed, kValPsLed60k50Duty50mA) == ESP_OK);
    ok &= (i2c_guard_->WriteReg(addr_, kRegPsNPulses, kValPsNPulses4) == ESP_OK);
    ok &= (i2c_guard_->WriteReg(addr_, kRegPsMeasRate, kValPsMeasRate100ms) == ESP_OK);
    ok &= (i2c_guard_->WriteReg(addr_, kRegAlsMeasRate, kValAlsMeasRate100ms) == ESP_OK);
    ok &= (i2c_guard_->WriteReg(addr_, kRegAlsContr, kValAlsContr48xActive) == ESP_OK);
    ok &= (i2c_guard_->WriteReg(addr_, kRegPsContr, kValPsContrSat16xActive) == ESP_OK);
    if (!ok) {
        ESP_LOGW(kLtrTag, "LTR-553 config write failed at 0x%02X (non-fatal)", addr_);
        return false;
    }

    initialized_ = true;
    ESP_LOGI(kLtrTag, "LTR-553 initialized at 0x%02X (part=0x%02X, manufac=0x%02X)",
             addr_, part_id, manufac_id);
    return true;
}

bool CoreS3Ltr553::Poll(cores3_ltr553::Ltr553Sample& out) {
    using namespace cores3_ltr553;
    out = {};
    if (!initialized_ || i2c_guard_ == nullptr) {
        return false;
    }

    // Datasheet order: read ALS CH1 (0x88..0x89) -> CH0 (0x8A..0x8B) first, then PS (0x8D..0x8E).
    uint8_t als_buf[4] = {};
    if (i2c_guard_->ReadRegs(addr_, kRegAlsDataCh1L, als_buf, sizeof(als_buf), 0, true) != ESP_OK) {
        return false;
    }
    uint8_t ps_buf[2] = {};
    if (i2c_guard_->ReadRegs(addr_, kRegPsDataL, ps_buf, sizeof(ps_buf), 0, true) != ESP_OK) {
        return false;
    }

    out.als_ch1 = static_cast<uint16_t>(als_buf[0] | (als_buf[1] << 8));
    out.als_ch0 = static_cast<uint16_t>(als_buf[2] | (als_buf[3] << 8));
    out.als_lux = DecodeAlsLux(out.als_ch1, out.als_ch0, kAlsActiveGain);
    out.ps_raw = DecodePsRaw(ps_buf[0], ps_buf[1], out.ps_saturated);
    out.valid = true;
    return true;
}

// ---- CoreS3SensorHub -------------------------------------------------------

CoreS3SensorHub::~CoreS3SensorHub() {
    Stop();
    delete ft6336_;
    ft6336_ = nullptr;
}

void CoreS3SensorHub::Start(Dependencies deps) {
    if (task_handle_ != nullptr) {
        return;
    }
    deps_ = std::move(deps);
    if (ft6336_ == nullptr) {
        ft6336_ = new CoreS3Ft6336(deps_.i2c_guard, 0x38);
    }

    running_.store(true, std::memory_order_release);
    task_stack_ = static_cast<StackType_t*>(
        heap_caps_malloc(kTaskStackBytes, MALLOC_CAP_SPIRAM));
    task_buffer_ = static_cast<StaticTask_t*>(
        heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));

    if (task_stack_ != nullptr && task_buffer_ != nullptr) {
        task_handle_ = xTaskCreateStatic(
            TaskEntry, "cores3_sensors", kTaskStackBytes, this, 3,
            task_stack_, task_buffer_);
        if (task_handle_ != nullptr) {
            psram_stack_used_ = true;
            ESP_LOGI(kHubTag, "SensorHub task started (PSRAM stack %uB)",
                     static_cast<unsigned>(kTaskStackBytes));
            return;
        }
    }

    if (task_stack_ != nullptr) {
        heap_caps_free(task_stack_);
        task_stack_ = nullptr;
    }
    if (task_buffer_ != nullptr) {
        heap_caps_free(task_buffer_);
        task_buffer_ = nullptr;
    }
    psram_stack_used_ = false;
    if (xTaskCreate(TaskEntry, "cores3_sensors", kFallbackStackBytes,
                    this, 3, &task_handle_) != pdPASS) {
        ESP_LOGE(kHubTag, "Failed to create SensorHub task");
        task_handle_ = nullptr;
        running_.store(false, std::memory_order_release);
    } else {
        ESP_LOGI(kHubTag, "SensorHub task started (SRAM stack %uB)",
                 static_cast<unsigned>(kFallbackStackBytes));
    }
}

void CoreS3SensorHub::Stop() {
    if (task_handle_ == nullptr) {
        return;
    }
    running_.store(false, std::memory_order_release);
    for (int i = 0; i < 40 && task_handle_ != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (task_stack_ != nullptr) {
        heap_caps_free(task_stack_);
        task_stack_ = nullptr;
    }
    if (task_buffer_ != nullptr) {
        heap_caps_free(task_buffer_);
        task_buffer_ = nullptr;
    }
}

void CoreS3SensorHub::TaskEntry(void* arg) {
    auto* self = static_cast<CoreS3SensorHub*>(arg);
    self->TaskLoop();
    self->task_handle_ = nullptr;
    vTaskDelete(nullptr);
}

void CoreS3SensorHub::TaskLoop() {
    bmi270_.Initialize(deps_.i2c_guard, cores3_bmi270::kBmi270I2cAddr);
    ltr553_.Initialize(deps_.i2c_guard, cores3_ltr553::kLtr553I2cAddr);

    TickType_t last_wake = xTaskGetTickCount();
    const TickType_t period_ticks = pdMS_TO_TICKS(20);

    while (running_.load(std::memory_order_acquire)) {
        const int64_t now_ms = esp_timer_get_time() / 1000;
        auto& app = Application::GetInstance();
        auto& recorder = MeetingRecorder::GetInstance();
        const DeviceState state = app.GetDeviceState();
        const bool notify_active = app.IsNotificationActive();
        const bool rec_active = recorder.IsActive();

        // 1. FT6336U touch (20ms)
        ft6336_->UpdateTouchPoint();
        const auto& tp = ft6336_->GetTouchPoint();
        cores3_pet::TouchInput tin{};
        tin.now_ms = now_ms;
        tin.touched = (tp.num > 0);
        tin.x = tp.x;
        tin.y = tp.y;
        tin.device_state = state;
        tin.notification_active = notify_active;
        tin.meeting_recording = recorder.IsRecording();
        tin.meeting_draining = recorder.IsDraining();
        tin.meeting_pending_start = recorder.IsPendingStart();
        const auto t_actions = interaction_.StepTouch(tin);
        DispatchTouchActions(t_actions);

        // 2. BMI270 0x69 IMU (50ms)
        bool imu_polled = false;
        if (bmi270_.is_initialized() && (now_ms - last_imu_poll_ms_) >= 50) {
            last_imu_poll_ms_ = now_ms;
            cores3_bmi270::Bmi270Sample sample{};
            if (bmi270_.Poll(sample)) {
                last_imu_ = sample;
                imu_polled = true;
            } else {
                last_imu_.valid = false;
                last_imu_.double_tap = false;
            }
        }

        // 3. LTR-553ALS-WA 0x23 (100ms)
        if (ltr553_.is_initialized() && (now_ms - last_ltr_poll_ms_) >= 100) {
            last_ltr_poll_ms_ = now_ms;
            cores3_ltr553::Ltr553Sample ltr{};
            if (ltr553_.Poll(ltr)) {
                last_ltr_ = ltr;
            } else {
                last_ltr_.valid = false;
            }
        }

        // 4. Sensor arbitration + speaker anti-vibration interlock
        cores3_pet::SensorInput sin{};
        sin.now_ms = now_ms;
        sin.device_state = state;
        sin.notification_active = notify_active;
        sin.playback_idle = app.GetAudioService().IsPlaybackIdle();
        sin.meeting_active = rec_active;
        sin.touch_active = (tp.num > 0) || interaction_.is_swiping();
        sin.swipe_triggered_this_tick = t_actions.trigger_swipe_embarrassed;

        sin.imu_valid = last_imu_.valid;
        sin.double_tap = imu_polled ? last_imu_.double_tap : false;
        sin.accel_x_g = last_imu_.accel_x_g;
        sin.accel_y_g = last_imu_.accel_y_g;
        sin.accel_z_g = last_imu_.accel_z_g;
        sin.gyro_x_dps = last_imu_.gyro_x_dps;
        sin.gyro_y_dps = last_imu_.gyro_y_dps;
        sin.gyro_z_dps = last_imu_.gyro_z_dps;

        sin.ltr_valid = last_ltr_.valid;
        sin.ps_raw = last_ltr_.ps_raw;
        sin.ps_saturated = last_ltr_.ps_saturated;
        sin.als_lux = last_ltr_.als_lux;

        if (!logged_initial_sensors_ && last_imu_.valid && last_ltr_.valid) {
            logged_initial_sensors_ = true;
            ESP_LOGI(kHubTag,
                     "Sensors ready: accel=(%.2f,%.2f,%.2f)g als=(ch0=%u,ch1=%u,%.1flux) ps=%u",
                     last_imu_.accel_x_g, last_imu_.accel_y_g, last_imu_.accel_z_g,
                     last_ltr_.als_ch0, last_ltr_.als_ch1, last_ltr_.als_lux,
                     last_ltr_.ps_raw);
        }

        const auto decision = interaction_.StepSensors(sin);
        DispatchSensorDecision(decision, rec_active);

        // 5. Lightweight power & PA telemetry check (5s)
        if ((now_ms - last_telem_poll_ms_) >= 5000) {
            PollTelemetry(now_ms);
        }

        vTaskDelayUntil(&last_wake, period_ticks);
    }
}

void CoreS3SensorHub::DispatchTouchActions(const cores3_pet::TouchActions& actions) {
    auto& app = Application::GetInstance();
    if (actions.wake_up && !interaction_.is_face_down_muted()) {
        auto* pst = deps_.power_save_timer;
        app.Schedule([pst]() {
            if (pst != nullptr) {
                pst->WakeUp();
            }
        });
    }
    if (actions.dismiss_notification) {
        app.DismissNotification();
    }
    if (actions.meeting_stop_hold_progress >= 0) {
        const int pct = actions.meeting_stop_hold_progress;
        app.Schedule([pct]() { MeetingRecorder::GetInstance().SetStopHoldProgress(pct); });
    }
    if (actions.stop_meeting_recording) {
        app.Schedule([]() {
            MeetingRecorder::GetInstance().SetStopHoldProgress(0);
            MeetingRecorder::GetInstance().RequestStop("user_long_press");
        });
    }
    if (actions.meeting_start_hold_progress >= 0) {
        const int pct = actions.meeting_start_hold_progress;
        auto* display = deps_.display;
        app.Schedule([display, pct]() {
            if (display != nullptr) {
                display->SetMeetingStartHoldProgress(pct);
            }
        });
    }
    if (actions.start_silent_meeting) {
        auto* display = deps_.display;
        app.Schedule([display]() {
            if (display != nullptr) {
                display->SetMeetingStartHoldProgress(0);
            }
            MeetingRecorder::GetInstance().StartSilent();
        });
    }
    if (actions.enter_wifi_config && deps_.on_enter_wifi_config) {
        auto cb = deps_.on_enter_wifi_config;
        app.Schedule([cb]() { cb(); });
    }
    if (actions.toggle_chat) {
        app.ToggleChatState();
    }
}

void CoreS3SensorHub::DispatchSensorDecision(const cores3_pet::SensorDecision& decision,
                                             bool meeting_active) {
    auto& app = Application::GetInstance();
    auto* backlight = deps_.backlight;
    auto* pst = deps_.power_save_timer;
    CoreS3AudioCodec* codec = deps_.get_audio_codec ? deps_.get_audio_codec() : nullptr;
    const int64_t now_ms = esp_timer_get_time() / 1000;

    if (decision.face_down_entered) {
        ESP_LOGI(kHubTag, "Face-down confirmed (>=400ms): muting speaker and turning screen off");
        if (codec != nullptr) {
            codec->SetTransientMute(true);
        }
        screen_off_ = true;
        dimmed_ = false;
        last_sent_als_dimmed_ = false;
        last_sent_look_active_ = false;
        last_sent_look_x_ = 0.0f;
        last_sent_look_y_ = 0.0f;
        const bool abort_spk = decision.abort_speaking;
        app.Schedule([backlight, abort_spk, now_ms]() {
            auto& app_ref = Application::GetInstance();
            if (abort_spk &&
                (app_ref.GetDeviceState() == kDeviceStateSpeaking ||
                 app_ref.GetDeviceState() == kDeviceStateThinking)) {
                app_ref.AbortSpeaking(kAbortReasonNone);
            }
            app_ref.GetPresentationStore().SetFaceDownMuted(true, now_ms);
            if (backlight != nullptr) {
                backlight->SetBrightness(0);
            }
        });
        return;
    }

    if (decision.face_down_exited) {
        ESP_LOGI(kHubTag, "Flipped upright: restoring speaker and screen");
        if (codec != nullptr) {
            codec->SetTransientMute(false);
        }
    }

    if (decision.face_down_muted) {
        return;
    }

    const auto ui_plan = cores3_pet::PlanSensorUiDispatch(
        decision, meeting_active, screen_off_, dimmed_);
    if (ui_plan.apply_backlight) {
        ESP_LOGI(kHubTag, "Backlight state -> %s (als=%.1flux, ch0=%u, ch1=%u, ps=%u)",
                 ui_plan.dim_backlight ? "dim(10)" : "restore",
                 last_ltr_.als_lux, last_ltr_.als_ch0, last_ltr_.als_ch1, last_ltr_.ps_raw);
    }
    if (ui_plan.emotion_after_wake != nullptr) {
        ESP_LOGI(kHubTag, "Sensor emotion -> %s (ps=%u, als=%.1flux, accel=%.2f,%.2f,%.2f)",
                 ui_plan.emotion_after_wake, last_ltr_.ps_raw, last_ltr_.als_lux,
                 last_imu_.accel_x_g, last_imu_.accel_y_g, last_imu_.accel_z_g);
    }

    const bool reaction_triggered =
        (decision.reaction_expires_at_ms > 0 && decision.emotion_override != nullptr);
    const bool reaction_cleared =
        (!reaction_triggered && decision.emotion_override != nullptr &&
         std::strcmp(decision.emotion_override, "neutral") == 0);
    const bool als_changed = (decision.dim_backlight != last_sent_als_dimmed_);
    const bool next_look_active = (decision.look_x != 0.0f || decision.look_y != 0.0f);
    const bool look_changed =
        decision.look_active &&
        (next_look_active != last_sent_look_active_ ||
         std::fabs(decision.look_x - last_sent_look_x_) > 0.01f ||
         std::fabs(decision.look_y - last_sent_look_y_) > 0.01f);

    if (als_changed) {
        last_sent_als_dimmed_ = decision.dim_backlight;
    }
    if (look_changed) {
        last_sent_look_active_ = next_look_active;
        last_sent_look_x_ = decision.look_x;
        last_sent_look_y_ = decision.look_y;
    }

    if (ui_plan.schedule_main_thread || decision.face_down_exited ||
        als_changed || reaction_triggered || reaction_cleared || look_changed) {
        const bool face_down_exited = decision.face_down_exited;
        const bool als_dark = decision.dim_backlight;
        std::string reaction_emotion =
            reaction_triggered ? std::string(decision.emotion_override) : std::string();
        const InteractionEvent reaction_event =
            reaction_triggered ? decision.interaction_event : InteractionEvent::kNone;
        const int64_t reaction_expires_at_ms = decision.reaction_expires_at_ms;
        const float look_x = decision.look_x;
        const float look_y = decision.look_y;

        app.Schedule([backlight, pst, ui_plan, face_down_exited, als_dark,
                      reaction_emotion = std::move(reaction_emotion), reaction_event,
                      reaction_expires_at_ms, reaction_cleared, look_changed,
                      next_look_active, look_x, look_y, now_ms]() {
            auto& app_ref = Application::GetInstance();
            if (ui_plan.call_power_save_wake && pst != nullptr) {
                pst->WakeUp();
            }
            if (ui_plan.apply_backlight &&
                app_ref.GetDeviceMode() != DeviceMode::kMeetingRecording &&
                backlight != nullptr) {
                if (ui_plan.dim_backlight) {
                    backlight->SetBrightness(10);
                } else {
                    backlight->RestoreBrightness();
                }
            }
            app_ref.GetPresentationStore().Update(
                [&](PresentationInputs& in) {
                    if (face_down_exited) {
                        in.face_down_muted = false;
                    }
                    in.als_dark_sleep = als_dark;
                    if (!reaction_emotion.empty()) {
                        in.sensor_reaction_emotion = reaction_emotion;
                        in.interaction_event = reaction_event;
                        in.sensor_reaction_expires_at_ms = reaction_expires_at_ms;
                        if (reaction_event != InteractionEvent::kNone) {
                            ++in.interaction_seq;
                        }
                    } else if (reaction_cleared) {
                        in.sensor_reaction_emotion.clear();
                        in.interaction_event = InteractionEvent::kNone;
                        in.sensor_reaction_expires_at_ms = 0;
                    }
                    if (look_changed) {
                        in.look_active = next_look_active;
                        in.look_x = next_look_active ? look_x : 0.0f;
                        in.look_y = next_look_active ? look_y : 0.0f;
                    }
                },
                now_ms);
        });
    }
}

void CoreS3SensorHub::PollTelemetry(int64_t now_ms) {
    last_telem_poll_ms_ = now_ms;
    cores3_power::PowerSnapshot power{};
    if (CoreS3PowerMonitor::ReadSnapshot(deps_.i2c_guard, power)) {
        if (power.vsys_mv > 0 && power.vsys_mv < 3600) {
            ESP_LOGW(kHubTag, "Low VSYS=%dmV VBAT=%dmV VBUS=%dmV",
                     power.vsys_mv, power.vbat_mv, power.vbus_mv);
        }
    }
    CoreS3AudioCodec* codec = deps_.get_audio_codec ? deps_.get_audio_codec() : nullptr;
    if (codec != nullptr && codec->output_enabled()) {
        cores3_audio_policy::Aw88298Telemetry pa{};
        if (codec->ReadPowerTelemetry(pa) && (pa.uvlo || pa.over_temp || pa.clipping)) {
            ESP_LOGW(kHubTag, "AW88298 alert uvlo=%d otp=%d clip=%d vdd=%.2fV temp=%dC",
                     pa.uvlo ? 1 : 0, pa.over_temp ? 1 : 0, pa.clipping ? 1 : 0,
                     pa.vdd_volts, pa.temp_c);
        }
    }
}

#endif  // ESP_PLATFORM
