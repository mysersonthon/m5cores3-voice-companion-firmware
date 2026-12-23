#ifndef CORES3_SENSORS_H
#define CORES3_SENSORS_H

#include "device_state.h"
#include "display/presentation_store.h"

#include <cstdint>

#ifdef ESP_PLATFORM
#include <atomic>
#include <bmi270_api.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <functional>

class Backlight;
class CoreS3AudioCodec;
class CoreS3Ft6336;
class CoreS3I2cGuard;
class Display;
class PowerSaveTimer;
#endif

namespace cores3_bmi270 {

inline constexpr uint8_t kBmi270I2cAddr = 0x69;
inline constexpr uint8_t kCircleMultiTapMask = 0x08;
inline constexpr uint8_t kCircleDoubleTapMask = 0x02;

struct Bmi270Sample {
    bool valid = false;
    bool double_tap = false;
    float accel_x_g = 0.0f;
    float accel_y_g = 0.0f;
    float accel_z_g = 1.0f;
    float gyro_x_dps = 0.0f;
    float gyro_y_dps = 0.0f;
    float gyro_z_dps = 0.0f;
};

float RawAccel4gToG(int16_t raw);
float RawGyro1000DpsToDps(int16_t raw);
bool IsDoubleTapStatus(uint16_t int_status, uint8_t tap_status_reg);

}  // namespace cores3_bmi270

namespace cores3_ltr553 {

inline constexpr uint8_t kLtr553I2cAddr = 0x23;

inline constexpr uint8_t kRegAlsContr = 0x80;
inline constexpr uint8_t kRegPsContr = 0x81;
inline constexpr uint8_t kRegPsLed = 0x82;
inline constexpr uint8_t kRegPsNPulses = 0x83;
inline constexpr uint8_t kRegPsMeasRate = 0x84;
inline constexpr uint8_t kRegAlsMeasRate = 0x85;
inline constexpr uint8_t kRegPartId = 0x86;
inline constexpr uint8_t kRegManufacId = 0x87;
inline constexpr uint8_t kRegAlsDataCh1L = 0x88;
inline constexpr uint8_t kRegPsDataL = 0x8D;

inline constexpr uint8_t kValAlsContr1xActive = 0x01;
inline constexpr uint8_t kValAlsContr48xActive = 0x19;  // Gain 48X for CoreS3 smoked glass cover
inline constexpr float kAlsActiveGain = 48.0f;
inline constexpr uint8_t kValPsContrSat16xActive = 0x23;
inline constexpr uint8_t kValPsLed60k50Duty50mA = 0x6B;
inline constexpr uint8_t kValPsNPulses4 = 0x04;
inline constexpr uint8_t kValPsMeasRate100ms = 0x02;
inline constexpr uint8_t kValAlsMeasRate100ms = 0x01;

struct Ltr553Sample {
    bool valid = false;
    uint16_t als_ch1 = 0;
    uint16_t als_ch0 = 0;
    float als_lux = 0.0f;
    uint16_t ps_raw = 0;
    bool ps_saturated = false;
};

bool ValidateIds(uint8_t part_id, uint8_t manufac_id);
float DecodeAlsLux(uint16_t ch1, uint16_t ch0, float gain = 1.0f, float int_time_factor = 1.0f);
uint16_t DecodePsRaw(uint8_t ps_lo, uint8_t ps_hi, bool& out_saturated);

}  // namespace cores3_ltr553

namespace cores3_pet {

struct TouchConfig {
    int64_t touch_threshold_ms = 500;
    int64_t meeting_hold_hint_ms = 500;
    int64_t meeting_hold_trigger_ms = 3000;
    int64_t dismiss_debounce_ms = 300;
    int swipe_threshold_px = 24;
    int64_t swipe_cooldown_ms = 2000;
};

struct TouchInput {
    int64_t now_ms = 0;
    bool touched = false;
    int x = -1;
    int y = -1;
    DeviceState device_state = kDeviceStateIdle;
    bool notification_active = false;
    bool meeting_recording = false;
    bool meeting_draining = false;
    bool meeting_pending_start = false;
};

struct TouchActions {
    bool dismiss_notification = false;
    bool toggle_chat = false;
    bool enter_wifi_config = false;
    bool start_silent_meeting = false;
    bool stop_meeting_recording = false;
    bool trigger_swipe_embarrassed = false;
    bool wake_up = false;
    int meeting_start_hold_progress = -1;
    int meeting_stop_hold_progress = -1;
};

struct SensorArbitrationConfig {
    int64_t speaker_tail_inhibit_ms = 300;

    float face_down_enter_z_g = -0.75f;
    float face_down_exit_z_g = -0.45f;
    int64_t face_down_confirm_ms = 400;

    float shake_lin_accel_g = 0.38f;
    float shake_gyro_dps = 200.0f;
    int shake_required_hits = 3;
    int64_t shake_window_ms = 600;
    int64_t shake_cooldown_ms = 2500;

    int64_t double_tap_cooldown_ms = 1500;
    int64_t swipe_emotion_hold_ms = 1500;
    int64_t double_tap_emotion_hold_ms = 2000;
    int64_t shake_emotion_hold_ms = 2200;
    int64_t proximity_emotion_hold_ms = 1800;

    uint16_t ps_near_enter = 180;
    uint16_t ps_near_exit = 100;
    int64_t ps_cooldown_ms = 3000;

    float als_dark_enter_lux = 0.6f;
    float als_bright_exit_lux = 1.5f;
    int64_t als_dark_confirm_ms = 2500;
    int64_t als_bright_confirm_ms = 600;
    int64_t dark_wake_grace_ms = 4000;

    float tilt_deadzone_g = 0.08f;
    float tilt_full_scale_g = 0.55f;
    int64_t tilt_rest_confirm_ms = 3500;

    int64_t swipe_combo_window_ms = 5000;
    int64_t double_tap_combo_window_ms = 4500;
};

struct SensorInput {
    int64_t now_ms = 0;
    DeviceState device_state = kDeviceStateIdle;
    bool notification_active = false;
    bool playback_idle = true;
    bool meeting_active = false;
    bool touch_active = false;
    bool swipe_triggered_this_tick = false;

    bool imu_valid = false;
    bool double_tap = false;
    float accel_x_g = 0.0f;
    float accel_y_g = 0.0f;
    float accel_z_g = 1.0f;
    float gyro_x_dps = 0.0f;
    float gyro_y_dps = 0.0f;
    float gyro_z_dps = 0.0f;

    bool ltr_valid = false;
    uint16_t ps_raw = 0;
    bool ps_saturated = false;
    float als_lux = 100.0f;
};

struct SensorDecision {
    bool face_down_muted = false;
    bool face_down_entered = false;
    bool face_down_exited = false;
    bool abort_speaking = false;
    bool mute_speaker = false;
    bool screen_off = false;
    bool wake_screen = false;
    bool low_light_sleep = false;
    bool dim_backlight = false;
    bool imu_inhibited = false;
    bool look_active = false;
    float look_x = 0.0f;
    float look_y = 0.0f;
    const char* emotion_override = nullptr;
    InteractionEvent interaction_event = InteractionEvent::kNone;
    int64_t reaction_expires_at_ms = 0;
};

struct UiWakeDispatchPlan {
    bool schedule_main_thread = false;
    bool call_power_save_wake = false;
    bool call_exit_power_save_mode = false;
    bool apply_backlight = false;
    bool dim_backlight = false;
    const char* emotion_after_wake = nullptr;
};

// Plans main-thread UI actions in strict order (WakeUp -> ExitPowerSaveMode -> Backlight -> Emotion)
// so LvglDisplay::SetPowerSaveMode(false) can never overwrite a wake emotion with "neutral".
inline UiWakeDispatchPlan PlanSensorUiDispatch(const SensorDecision& decision,
                                               bool meeting_active,
                                               bool& screen_off,
                                               bool& dimmed) {
    UiWakeDispatchPlan plan{};
    if (decision.face_down_entered || decision.face_down_muted) {
        return plan;
    }
    if (decision.face_down_exited) {
        screen_off = false;
        dimmed = decision.dim_backlight;
        plan.schedule_main_thread = true;
        plan.call_power_save_wake = true;
        plan.call_exit_power_save_mode = true;
        plan.apply_backlight = !meeting_active;
        plan.dim_backlight = dimmed;
        plan.emotion_after_wake = decision.emotion_override;
        return plan;
    }
    if (decision.wake_screen) {
        if (screen_off) {
            screen_off = false;
            plan.call_exit_power_save_mode = true;
        }
        if (!meeting_active && !decision.dim_backlight && dimmed) {
            dimmed = false;
            plan.call_exit_power_save_mode = true;
            plan.apply_backlight = true;
            plan.dim_backlight = false;
        }
        plan.schedule_main_thread = true;
        plan.call_power_save_wake = true;
    }
    if (!meeting_active && decision.dim_backlight != dimmed) {
        dimmed = decision.dim_backlight;
        plan.schedule_main_thread = true;
        plan.apply_backlight = true;
        plan.dim_backlight = dimmed;
    }
    if (decision.emotion_override != nullptr) {
        plan.schedule_main_thread = true;
        plan.emotion_after_wake = decision.emotion_override;
    }
    return plan;
}

class PetInteractionEngine {
public:
    PetInteractionEngine(TouchConfig touch_cfg = {}, SensorArbitrationConfig sensor_cfg = {});

    TouchActions StepTouch(const TouchInput& in);
    SensorDecision StepSensors(const SensorInput& in);

    bool is_swiping() const { return swiping_; }
    bool is_face_down_muted() const { return face_down_muted_; }
    bool is_low_light_sleep() const { return low_light_sleep_; }

private:
    enum class TimedReaction : uint8_t {
        kNone = 0,
        kEmbarrassed,
        kLoving,
        kLaughing,
        kKissy,
        kHappy,
        kWinking,
        kCool,
        kConfused,
        kSurprised,
    };

    static const char* ReactionEmotion(TimedReaction r);
    static InteractionEvent ReactionEvent(TimedReaction r);
    static float MapTiltAxis(float g_val, float deadzone_g, float full_scale_g);
    bool IsImuInhibited(const SensorInput& in);
    void UpdateFaceDown(const SensorInput& in, SensorDecision& out);
    void UpdateShake(const SensorInput& in, bool imu_inhibited, bool& shake_triggered);
    void UpdateProximity(const SensorInput& in, bool& ps_rising);
    void UpdateAlsSleep(const SensorInput& in, bool in_active_session, SensorDecision& out);
    void UpdateTiltRestBaseline(const SensorInput& in, bool fast_init);
    void ArmReaction(TimedReaction reaction, int64_t hold_ms, int64_t now_ms, SensorDecision& out);

    TouchConfig touch_cfg_{};
    SensorArbitrationConfig sensor_cfg_{};

    // Touch state
    bool was_touched_ = false;
    bool was_recording_ = false;
    bool require_release_before_stop_ = false;
    bool suppress_release_chat_ = false;
    bool dismiss_suppress_ = false;
    bool long_press_triggered_ = false;
    bool swiping_ = false;
    int last_start_progress_ = -1;
    int last_stop_progress_ = -1;
    int start_x_ = -1;
    int start_y_ = -1;
    int64_t touch_start_ms_ = 0;
    int64_t dismiss_cooldown_until_ms_ = 0;
    int64_t last_swipe_ms_ = 0;
    bool has_swipe_trigger_ = false;

    // Sensor arbitration state
    bool has_speaker_busy_ = false;
    int64_t last_speaker_busy_ms_ = 0;

    int64_t face_down_since_ms_ = -1;
    bool face_down_muted_ = false;

    int shake_hits_ = 0;
    int64_t shake_window_until_ms_ = 0;
    int64_t shake_cooldown_until_ms_ = 0;
    int64_t double_tap_cooldown_until_ms_ = 0;

    bool ps_near_ = false;
    int64_t ps_cooldown_until_ms_ = 0;

    bool low_light_sleep_ = false;
    int64_t dark_since_ms_ = -1;
    int64_t bright_since_ms_ = -1;
    int64_t dark_wake_grace_until_ms_ = 0;
    bool last_sleepy_emitted_ = false;

    TimedReaction timed_reaction_ = TimedReaction::kNone;
    int64_t timed_reaction_until_ms_ = 0;
    int swipe_combo_count_ = 0;
    int64_t last_swipe_combo_ms_ = 0;
    int double_tap_combo_count_ = 0;
    int64_t last_double_tap_combo_ms_ = 0;
    bool look_was_nonzero_ = false;
    float rest_yz_y_ = 0.0f;
    float rest_yz_z_ = 1.0f;
    int64_t tilt_still_since_ms_ = -1;
};

}  // namespace cores3_pet

#ifdef ESP_PLATFORM

class CoreS3Bmi270 {
public:
    CoreS3Bmi270() = default;
    ~CoreS3Bmi270() = default;

    CoreS3Bmi270(const CoreS3Bmi270&) = delete;
    CoreS3Bmi270& operator=(const CoreS3Bmi270&) = delete;

    bool Initialize(CoreS3I2cGuard* i2c_guard, uint8_t addr = cores3_bmi270::kBmi270I2cAddr);
    bool Poll(cores3_bmi270::Bmi270Sample& out);
    bool is_initialized() const { return initialized_; }

private:
    static BMI2_INTF_RETURN_TYPE Bmi2Read(uint8_t reg_addr, uint8_t* reg_data,
                                          uint32_t len, void* intf_ptr);
    static BMI2_INTF_RETURN_TYPE Bmi2Write(uint8_t reg_addr, const uint8_t* reg_data,
                                           uint32_t len, void* intf_ptr);
    static void Bmi2DelayUs(uint32_t period, void* intf_ptr);

    CoreS3I2cGuard* i2c_guard_ = nullptr;
    uint8_t addr_ = cores3_bmi270::kBmi270I2cAddr;
    struct bmi2_dev dev_{};
    bool initialized_ = false;
};

class CoreS3Ltr553 {
public:
    CoreS3Ltr553() = default;
    ~CoreS3Ltr553() = default;

    CoreS3Ltr553(const CoreS3Ltr553&) = delete;
    CoreS3Ltr553& operator=(const CoreS3Ltr553&) = delete;

    bool Initialize(CoreS3I2cGuard* i2c_guard, uint8_t addr = cores3_ltr553::kLtr553I2cAddr);
    bool Poll(cores3_ltr553::Ltr553Sample& out);
    bool is_initialized() const { return initialized_; }

private:
    CoreS3I2cGuard* i2c_guard_ = nullptr;
    uint8_t addr_ = cores3_ltr553::kLtr553I2cAddr;
    bool initialized_ = false;
};

// Coordinates FT6336U touch (20ms), BMI270 0x69 IMU (50ms), LTR-553ALS-WA 0x23 (100ms),
// and periodic power/audio telemetry (5s) in a dedicated lightweight task (PSRAM stack).
class CoreS3SensorHub {
public:
    struct Dependencies {
        CoreS3I2cGuard* i2c_guard = nullptr;
        Display* display = nullptr;
        Backlight* backlight = nullptr;
        PowerSaveTimer* power_save_timer = nullptr;
        std::function<CoreS3AudioCodec*()> get_audio_codec;
        std::function<void()> on_enter_wifi_config;
    };

    CoreS3SensorHub() = default;
    ~CoreS3SensorHub();

    CoreS3SensorHub(const CoreS3SensorHub&) = delete;
    CoreS3SensorHub& operator=(const CoreS3SensorHub&) = delete;

    void Start(Dependencies deps);
    void Stop();

private:
    static void TaskEntry(void* arg);
    void TaskLoop();

    void DispatchTouchActions(const cores3_pet::TouchActions& actions);
    void DispatchSensorDecision(const cores3_pet::SensorDecision& decision,
                                bool meeting_active);
    void PollTelemetry(int64_t now_ms);

    static constexpr size_t kTaskStackBytes = 4096;
    static constexpr size_t kFallbackStackBytes = 3072;

    Dependencies deps_{};
    CoreS3Ft6336* ft6336_ = nullptr;
    CoreS3Bmi270 bmi270_;
    CoreS3Ltr553 ltr553_;
    cores3_pet::PetInteractionEngine interaction_;

    cores3_bmi270::Bmi270Sample last_imu_{};
    cores3_ltr553::Ltr553Sample last_ltr_{};
    int64_t last_imu_poll_ms_ = 0;
    int64_t last_ltr_poll_ms_ = 0;
    int64_t last_telem_poll_ms_ = 0;

    bool screen_off_ = false;
    bool dimmed_ = false;
    bool last_sent_als_dimmed_ = false;
    bool last_sent_look_active_ = false;
    float last_sent_look_x_ = 0.0f;
    float last_sent_look_y_ = 0.0f;
    bool psram_stack_used_ = false;
    bool logged_initial_sensors_ = false;

    TaskHandle_t task_handle_ = nullptr;
    StackType_t* task_stack_ = nullptr;
    StaticTask_t* task_buffer_ = nullptr;
    std::atomic<bool> running_{false};
};

#endif  // ESP_PLATFORM

#endif  // CORES3_SENSORS_H
