#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

#include "cores3_sensors.h"

namespace {

bool ApproxEqual(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

void TestTouchZeroConflictStateMachine() {
    using namespace cores3_pet;

    // 1. Short tap toggles chat in idle and interrupts in speaking
    {
        PetInteractionEngine eng;
        auto a1 = eng.StepTouch({.now_ms = 100, .touched = true, .x = 160, .y = 120,
                                 .device_state = kDeviceStateIdle});
        assert(a1.wake_up);
        assert(!a1.toggle_chat);
        auto a2 = eng.StepTouch({.now_ms = 220, .touched = false, .x = 160, .y = 120,
                                 .device_state = kDeviceStateIdle});
        assert(a2.toggle_chat);
        assert(!a2.start_silent_meeting);

        eng.StepTouch({.now_ms = 500, .touched = true, .x = 150, .y = 110,
                       .device_state = kDeviceStateSpeaking});
        auto a3 = eng.StepTouch({.now_ms = 600, .touched = false, .x = 152, .y = 112,
                                 .device_state = kDeviceStateSpeaking});
        assert(a3.toggle_chat);

        // Starting state -> wifi config
        eng.StepTouch({.now_ms = 1000, .touched = true, .x = 100, .y = 100,
                       .device_state = kDeviceStateStarting});
        auto a4 = eng.StepTouch({.now_ms = 1100, .touched = false, .x = 100, .y = 100,
                                 .device_state = kDeviceStateStarting});
        assert(a4.enter_wifi_config);
        assert(!a4.toggle_chat);
    }

    // 2. Notification active: priority dismiss + 300ms debounce prevents accidental chat
    {
        PetInteractionEngine eng;
        auto a1 = eng.StepTouch({.now_ms = 100, .touched = true, .x = 160, .y = 120,
                                 .device_state = kDeviceStateNotifying,
                                 .notification_active = true});
        assert(a1.dismiss_notification);
        auto a2 = eng.StepTouch({.now_ms = 180, .touched = false, .x = 160, .y = 120,
                                 .device_state = kDeviceStateIdle,
                                 .notification_active = false});
        assert(!a2.toggle_chat);

        // Tap within 300ms cooldown after dismiss must still be suppressed
        eng.StepTouch({.now_ms = 300, .touched = true, .x = 160, .y = 120,
                       .device_state = kDeviceStateIdle});
        auto a3 = eng.StepTouch({.now_ms = 350, .touched = false, .x = 160, .y = 120,
                                 .device_state = kDeviceStateIdle});
        assert(!a3.toggle_chat);

        // Tap after cooldown works normally
        eng.StepTouch({.now_ms = 600, .touched = true, .x = 160, .y = 120,
                       .device_state = kDeviceStateIdle});
        auto a4 = eng.StepTouch({.now_ms = 680, .touched = false, .x = 160, .y = 120,
                                 .device_state = kDeviceStateIdle});
        assert(a4.toggle_chat);
    }

    // 3. Swipe (>= 24px) cancels 3s meeting hold & short tap, triggers embarrassed with 2s cooldown
    {
        PetInteractionEngine eng;
        eng.StepTouch({.now_ms = 1000, .touched = true, .x = 100, .y = 120,
                       .device_state = kDeviceStateIdle});
        // Hold past 500ms so meeting start hint progress begins
        auto h1 = eng.StepTouch({.now_ms = 1800, .touched = true, .x = 105, .y = 122,
                                 .device_state = kDeviceStateIdle});
        assert(h1.meeting_start_hold_progress > 0);
        assert(!eng.is_swiping());

        // Move >= 24px -> enters SWIPING, clears hold progress, triggers embarrassed
        auto s1 = eng.StepTouch({.now_ms = 1850, .touched = true, .x = 130, .y = 122,
                                 .device_state = kDeviceStateIdle});
        assert(eng.is_swiping());
        assert(s1.trigger_swipe_embarrassed);
        assert(s1.meeting_start_hold_progress == 0);

        // Even holding past 3000ms does NOT start meeting
        auto s2 = eng.StepTouch({.now_ms = 4500, .touched = true, .x = 150, .y = 122,
                                 .device_state = kDeviceStateIdle});
        assert(!s2.start_silent_meeting);

        // Release does NOT trigger chat
        auto r1 = eng.StepTouch({.now_ms = 4520, .touched = false, .x = 150, .y = 122,
                                 .device_state = kDeviceStateIdle});
        assert(!r1.toggle_chat);

        // Fresh swipe A starts cooldown window at t=6000
        eng.StepTouch({.now_ms = 6000, .touched = true, .x = 100, .y = 100,
                       .device_state = kDeviceStateIdle});
        auto sa = eng.StepTouch({.now_ms = 6020, .touched = true, .x = 130, .y = 100,
                                 .device_state = kDeviceStateIdle});
        assert(sa.trigger_swipe_embarrassed);
        eng.StepTouch({.now_ms = 6050, .touched = false, .x = 130, .y = 100,
                       .device_state = kDeviceStateIdle});

        // Second swipe within 2s cooldown (t=6500) suppresses repeated embarrassed, but still blocks tap
        eng.StepTouch({.now_ms = 6480, .touched = true, .x = 100, .y = 100,
                       .device_state = kDeviceStateIdle});
        auto s3 = eng.StepTouch({.now_ms = 6500, .touched = true, .x = 100, .y = 130,
                                 .device_state = kDeviceStateIdle});
        assert(eng.is_swiping());
        assert(!s3.trigger_swipe_embarrassed);
        auto r2 = eng.StepTouch({.now_ms = 6540, .touched = false, .x = 100, .y = 130,
                                 .device_state = kDeviceStateIdle});
        assert(!r2.toggle_chat);

        // Swipe after 2s cooldown (t=8200) triggers embarrassed again
        eng.StepTouch({.now_ms = 8180, .touched = true, .x = 100, .y = 100,
                       .device_state = kDeviceStateIdle});
        auto s4 = eng.StepTouch({.now_ms = 8200, .touched = true, .x = 130, .y = 100,
                                 .device_state = kDeviceStateIdle});
        assert(s4.trigger_swipe_embarrassed);
        eng.StepTouch({.now_ms = 8240, .touched = false});
    }

    // 4. In-place 3s hold starts silent meeting; recording mode 3s hold stops recording
    {
        PetInteractionEngine eng;
        eng.StepTouch({.now_ms = 100, .touched = true, .x = 160, .y = 120,
                       .device_state = kDeviceStateIdle});
        bool saw_progress = false;
        bool started = false;
        for (int64_t t = 200; t <= 3200; t += 100) {
            auto a = eng.StepTouch({.now_ms = t, .touched = true, .x = 162, .y = 121,
                                    .device_state = kDeviceStateIdle});
            if (a.meeting_start_hold_progress > 0) saw_progress = true;
            if (a.start_silent_meeting) started = true;
        }
        assert(saw_progress && started);

        // Transition into recording while finger is still down -> must release first
        auto r_still = eng.StepTouch({.now_ms = 6500, .touched = true, .x = 162, .y = 121,
                                      .device_state = kDeviceStateIdle,
                                      .meeting_recording = true});
        assert(!r_still.stop_meeting_recording);
        eng.StepTouch({.now_ms = 6600, .touched = false, .meeting_recording = true});

        // Short tap during recording does nothing
        eng.StepTouch({.now_ms = 7000, .touched = true, .x = 100, .y = 100,
                       .meeting_recording = true});
        auto r_tap = eng.StepTouch({.now_ms = 7100, .touched = false, .x = 100, .y = 100,
                                    .meeting_recording = true});
        assert(!r_tap.toggle_chat && !r_tap.stop_meeting_recording);

        // 3s hold stops recording
        eng.StepTouch({.now_ms = 8000, .touched = true, .x = 100, .y = 100,
                       .meeting_recording = true});
        bool stopped = false;
        for (int64_t t = 8100; t <= 11100; t += 100) {
            auto a = eng.StepTouch({.now_ms = t, .touched = true, .x = 100, .y = 100,
                                    .meeting_recording = true});
            if (a.stop_meeting_recording) stopped = true;
        }
        assert(stopped);
    }
}

void TestSpeakerAntiVibrationInterlock() {
    using namespace cores3_pet;
    PetInteractionEngine eng;

    // 1. Speaking blocks double-tap and shake
    auto d1 = eng.StepSensors({.now_ms = 1000, .device_state = kDeviceStateSpeaking,
                               .playback_idle = false, .imu_valid = true,
                               .double_tap = true, .accel_x_g = 2.0f, .gyro_z_dps = 300.0f});
    assert(d1.imu_inhibited);
    assert(d1.emotion_override == nullptr);

    // 2. Notification active blocks double-tap and shake
    auto d2 = eng.StepSensors({.now_ms = 1100, .device_state = kDeviceStateIdle,
                               .notification_active = true, .playback_idle = true,
                               .imu_valid = true, .double_tap = true});
    assert(d2.imu_inhibited);
    assert(d2.emotion_override == nullptr);

    // 3. Playback not idle blocks double-tap
    auto d3 = eng.StepSensors({.now_ms = 1200, .device_state = kDeviceStateIdle,
                               .playback_idle = false, .imu_valid = true,
                               .double_tap = true});
    assert(d3.imu_inhibited);
    assert(d3.emotion_override == nullptr);

    // 4. Within 300ms tail window after playback becomes idle -> still inhibited!
    auto d4 = eng.StepSensors({.now_ms = 1450, .device_state = kDeviceStateIdle,
                               .playback_idle = true, .imu_valid = true,
                               .double_tap = true, .accel_x_g = 2.0f, .gyro_z_dps = 300.0f});
    assert(d4.imu_inhibited);
    assert(d4.emotion_override == nullptr);

    // 5. At >= 300ms after last speaker busy (1200 + 300 = 1500) -> allowed!
    auto d5 = eng.StepSensors({.now_ms = 1500, .device_state = kDeviceStateIdle,
                               .playback_idle = true, .imu_valid = true,
                               .double_tap = true});
    assert(!d5.imu_inhibited);
    assert(d5.emotion_override != nullptr && std::string(d5.emotion_override) == "happy");
    assert(d5.wake_screen);
}

void TestFaceDownMuteAndPriorityArbitration() {
    using namespace cores3_pet;
    PetInteractionEngine eng;

    // Face-down < 400ms does not trigger yet
    auto f1 = eng.StepSensors({.now_ms = 1000, .device_state = kDeviceStateSpeaking,
                               .imu_valid = true, .accel_z_g = -0.92f});
    assert(!f1.face_down_muted);
    auto f2 = eng.StepSensors({.now_ms = 1350, .device_state = kDeviceStateSpeaking,
                               .imu_valid = true, .accel_z_g = -0.92f});
    assert(!f2.face_down_muted);

    // >= 400ms confirms face-down mute + screen off + abort speaking
    auto f3 = eng.StepSensors({.now_ms = 1400, .device_state = kDeviceStateSpeaking,
                               .imu_valid = true, .accel_z_g = -0.92f});
    assert(f3.face_down_muted && f3.face_down_entered);
    assert(f3.mute_speaker && f3.screen_off && f3.abort_speaking);

    // While face-down, PS near and double-tap are completely suppressed
    auto f4 = eng.StepSensors({.now_ms = 1800, .device_state = kDeviceStateIdle,
                               .imu_valid = true, .double_tap = true, .accel_z_g = -0.92f,
                               .ltr_valid = true, .ps_raw = 500});
    assert(f4.face_down_muted && f4.mute_speaker && f4.screen_off);
    assert(f4.emotion_override == nullptr && !f4.wake_screen);

    // Flip upright restores speaker and wakes screen
    auto f5 = eng.StepSensors({.now_ms = 2000, .device_state = kDeviceStateIdle,
                               .imu_valid = true, .accel_z_g = 0.96f});
    assert(!f5.face_down_muted && f5.face_down_exited);
    assert(!f5.mute_speaker && !f5.screen_off && f5.wake_screen);
}

void TestShakeProximityAlsAndTiltLookAt() {
    using namespace cores3_pet;
    PetInteractionEngine eng;

    // 1. Slow tilt drives LookAt without triggering shake
    auto t1 = eng.StepSensors({.now_ms = 100, .imu_valid = true,
                               .accel_x_g = 0.55f, .accel_y_g = -0.315f, .accel_z_g = 0.77f,
                               .gyro_x_dps = 20.0f});
    assert(t1.emotion_override == nullptr);
    assert(t1.look_active);
    assert(ApproxEqual(t1.look_x, 1.0f, 0.02f));
    assert(t1.look_y < -0.4f && t1.look_y > -0.6f);

    // Deadzone near flat resets LookAt to (0, 0)
    auto t2 = eng.StepSensors({.now_ms = 150, .imu_valid = true,
                               .accel_x_g = 0.02f, .accel_y_g = -0.02f, .accel_z_g = 1.0f});
    assert(t2.look_active && ApproxEqual(t2.look_x, 0.0f) && ApproxEqual(t2.look_y, 0.0f));

    // 2. Gentle shake (3 samples within 600ms) -> confused
    eng.StepSensors({.now_ms = 300, .imu_valid = true, .accel_x_g = 1.6f, .gyro_y_dps = 220.0f});
    eng.StepSensors({.now_ms = 350, .imu_valid = true, .accel_x_g = -1.6f, .gyro_y_dps = -230.0f});
    auto sh = eng.StepSensors({.now_ms = 400, .imu_valid = true, .accel_x_g = 1.5f, .gyro_y_dps = 210.0f});
    assert(sh.emotion_override != nullptr && std::string(sh.emotion_override) == "confused");
    assert(sh.wake_screen);

    // 3. Wait for confused to expire -> returns to neutral
    auto exp = eng.StepSensors({.now_ms = 3000, .imu_valid = true});
    assert(exp.emotion_override != nullptr && std::string(exp.emotion_override) == "neutral");

    // 4. Touch swipe overrides PS proximity on same tick -> embarrassed
    auto sw = eng.StepSensors({.now_ms = 3100, .touch_active = true, .swipe_triggered_this_tick = true,
                               .imu_valid = true, .ltr_valid = true, .ps_raw = 300});
    assert(sw.emotion_override != nullptr && std::string(sw.emotion_override) == "embarrassed");
    assert(sw.wake_screen);

    // Move hand away (ps_raw <= 100) and expire embarrassed
    eng.StepSensors({.now_ms = 5000, .imu_valid = true, .ltr_valid = true, .ps_raw = 30});

    // 5. ALS dark room hysteresis -> sleepy + dim_backlight (smoked-glass calibrated thresholds)
    auto d_wait = eng.StepSensors({.now_ms = 6000, .imu_valid = true, .ltr_valid = true,
                                   .ps_raw = 20, .als_lux = 0.3f});
    assert(!d_wait.low_light_sleep);
    auto d_enter = eng.StepSensors({.now_ms = 8600, .imu_valid = true, .ltr_valid = true,
                                    .ps_raw = 20, .als_lux = 0.3f});
    assert(d_enter.low_light_sleep && d_enter.dim_backlight);
    assert(d_enter.emotion_override != nullptr && std::string(d_enter.emotion_override) == "sleepy");

    // Hysteresis mid-band (1.0 lux) stays sleepy; typical daytime room (2.7 lux) stays awake
    auto d_mid = eng.StepSensors({.now_ms = 9500, .imu_valid = true, .ltr_valid = true,
                                  .ps_raw = 20, .als_lux = 1.0f});
    assert(d_mid.low_light_sleep && d_mid.dim_backlight);

    // PS proximity while sleeping in dark -> wakes screen & shows surprised!
    auto d_ps = eng.StepSensors({.now_ms = 9700, .imu_valid = true, .ltr_valid = true,
                                 .ps_raw = 240, .als_lux = 0.3f});
    assert(d_ps.wake_screen && !d_ps.dim_backlight);
    assert(d_ps.emotion_override != nullptr && std::string(d_ps.emotion_override) == "surprised");

    // Turn lights back on (>= 1.5 lux for >= 600ms) -> wakes to neutral
    eng.StepSensors({.now_ms = 14000, .imu_valid = true, .ltr_valid = true,
                     .ps_raw = 20, .als_lux = 2.7f});
    auto d_bright = eng.StepSensors({.now_ms = 14700, .imu_valid = true, .ltr_valid = true,
                                     .ps_raw = 20, .als_lux = 2.7f});
    assert(!d_bright.low_light_sleep && !d_bright.dim_backlight && d_bright.wake_screen);
    assert(d_bright.emotion_override != nullptr && std::string(d_bright.emotion_override) == "neutral");

    // 6. Upright desk posture (accel=(0, 1.0, 0)) during startup calibrates rest baseline -> look_y == 0
    PetInteractionEngine upright_eng;
    for (int64_t t = 0; t <= 3000; t += 100) {
        upright_eng.StepSensors({.now_ms = t, .device_state = kDeviceStateStarting,
                                 .imu_valid = true, .accel_x_g = 0.01f,
                                 .accel_y_g = 0.99f, .accel_z_g = -0.01f,
                                 .ltr_valid = true, .als_lux = 0.2f});
    }
    auto u_idle = upright_eng.StepSensors({.now_ms = 3100, .device_state = kDeviceStateIdle,
                                           .imu_valid = true, .accel_x_g = 0.01f,
                                           .accel_y_g = 0.99f, .accel_z_g = -0.01f,
                                           .ltr_valid = true, .als_lux = 2.7f});
    assert(!u_idle.dim_backlight);  // startup dark did not leak into idle!
    assert(ApproxEqual(u_idle.look_x, 0.0f, 0.02f));
    assert(ApproxEqual(u_idle.look_y, 0.0f, 0.05f));
}

void TestWakeEmotionOrderingPlan() {
    using namespace cores3_pet;

    // 1. Sleeping in dark (dimmed=true), proximity wakes screen with "surprised":
    //    plan must schedule wake + exit power save + restore backlight AND apply "surprised"
    //    in the SAME main-thread callback after SetPowerSaveMode(false) so neutral cannot win.
    bool screen_off = false;
    bool dimmed = true;
    SensorDecision prox_wake{};
    prox_wake.wake_screen = true;
    prox_wake.dim_backlight = false;
    prox_wake.emotion_override = "surprised";
    auto p1 = PlanSensorUiDispatch(prox_wake, false, screen_off, dimmed);
    assert(p1.schedule_main_thread);
    assert(p1.call_power_save_wake);
    assert(p1.call_exit_power_save_mode);
    assert(p1.apply_backlight && !p1.dim_backlight);
    assert(p1.emotion_after_wake != nullptr && std::string(p1.emotion_after_wake) == "surprised");
    assert(!dimmed && !screen_off);

    // 2. Touch swipe embarrassed also goes through main-thread FIFO schedule after touch WakeUp
    SensorDecision swipe_emo{};
    swipe_emo.wake_screen = true;
    swipe_emo.emotion_override = "embarrassed";
    auto p2 = PlanSensorUiDispatch(swipe_emo, false, screen_off, dimmed);
    assert(p2.schedule_main_thread);
    assert(p2.call_power_save_wake);
    assert(p2.emotion_after_wake != nullptr && std::string(p2.emotion_after_wake) == "embarrassed");

    // 3. Flip upright from face-down clears screen_off and exits power save before emotion
    screen_off = true;
    dimmed = false;
    SensorDecision flip_up{};
    flip_up.face_down_exited = true;
    flip_up.dim_backlight = false;
    flip_up.emotion_override = "happy";
    auto p3 = PlanSensorUiDispatch(flip_up, false, screen_off, dimmed);
    assert(p3.schedule_main_thread && p3.call_power_save_wake && p3.call_exit_power_save_mode);
    assert(p3.apply_backlight && !p3.dim_backlight);
    assert(p3.emotion_after_wake != nullptr && std::string(p3.emotion_after_wake) == "happy");
    assert(!screen_off);
}

void TestBmi270AndLtr553Decoders() {
    // BMI270 raw conversions & double-tap bitmask
    assert(ApproxEqual(cores3_bmi270::RawAccel4gToG(8192), 1.0f, 1e-3f));
    assert(ApproxEqual(cores3_bmi270::RawAccel4gToG(-8192), -1.0f, 1e-3f));
    assert(ApproxEqual(cores3_bmi270::RawGyro1000DpsToDps(16384), 500.0f, 0.1f));
    assert(cores3_bmi270::IsDoubleTapStatus(0x08, 0x02));
    assert(!cores3_bmi270::IsDoubleTapStatus(0x08, 0x01));
    assert(!cores3_bmi270::IsDoubleTapStatus(0x00, 0x02));

    // LTR-553 ID check, PS 11-bit + saturation decode, ALS lux 4-region formula
    assert(cores3_ltr553::ValidateIds(0x92, 0x05));
    assert(cores3_ltr553::ValidateIds(0x90, 0x05));
    assert(!cores3_ltr553::ValidateIds(0x82, 0x05));
    assert(!cores3_ltr553::ValidateIds(0x92, 0x04));

    bool sat = true;
    assert(cores3_ltr553::DecodePsRaw(0x34, 0x05, sat) == 0x0534);
    assert(!sat);
    assert(cores3_ltr553::DecodePsRaw(0xFF, 0x87, sat) == 0x07FF);
    assert(sat);

    assert(ApproxEqual(cores3_ltr553::DecodeAlsLux(0, 0), 0.0f));
    assert(cores3_ltr553::DecodeAlsLux(10, 100) > 150.0f);     // ratio < 0.45
    assert(cores3_ltr553::DecodeAlsLux(110, 100) > 100.0f);    // 0.45 <= ratio < 0.64
    assert(cores3_ltr553::DecodeAlsLux(300, 100) > 50.0f);     // 0.64 <= ratio < 0.85
    assert(ApproxEqual(cores3_ltr553::DecodeAlsLux(900, 50), 0.0f));  // ratio >= 0.85
}

void TestPhase2SwipeAndTapCombos() {
    using namespace cores3_pet;

    // TC_P2_007: 5s window swipe combo (embarrassed -> loving -> laughing -> kissy -> laughing)
    {
        PetInteractionEngine eng;
        auto run_swipe = [&eng](int64_t t_ms, DeviceState st = kDeviceStateIdle) -> SensorDecision {
            auto a0 = eng.StepTouch({.now_ms = t_ms, .touched = true, .x = 100, .y = 120,
                                     .device_state = st});
            (void)a0;
            auto a1 = eng.StepTouch({.now_ms = t_ms + 20, .touched = true, .x = 135, .y = 120,
                                     .device_state = st});
            auto dec = eng.StepSensors({.now_ms = t_ms + 20, .device_state = st,
                                        .touch_active = true,
                                        .swipe_triggered_this_tick = a1.trigger_swipe_embarrassed});
            eng.StepTouch({.now_ms = t_ms + 40, .touched = false, .x = 135, .y = 120,
                           .device_state = st});
            return dec;
        };

        auto d1 = run_swipe(1000);
        assert(d1.emotion_override != nullptr && std::string(d1.emotion_override) == "embarrassed");
        assert(d1.interaction_event == InteractionEvent::kPetSwipe);

        // Within 2s swipe cooldown -> StepTouch suppresses trigger_swipe_embarrassed
        auto d_cool = run_swipe(2000);
        assert(d_cool.emotion_override == nullptr);

        // After 2s cooldown, within 5s window -> loving -> laughing -> kissy -> laughing
        auto d2 = run_swipe(3200);
        assert(d2.emotion_override != nullptr && std::string(d2.emotion_override) == "loving");
        assert(d2.interaction_event == InteractionEvent::kPetSwipe);

        auto d3 = run_swipe(5400);
        assert(d3.emotion_override != nullptr && std::string(d3.emotion_override) == "laughing");
        assert(d3.interaction_event == InteractionEvent::kPetSwipe);

        auto d4 = run_swipe(7600);
        assert(d4.emotion_override != nullptr && std::string(d4.emotion_override) == "kissy");
        assert(d4.interaction_event == InteractionEvent::kPetSwipe);

        auto d5 = run_swipe(9800);
        assert(d5.emotion_override != nullptr && std::string(d5.emotion_override) == "laughing");

        // Timeout (> 5000ms) resets back to embarrassed
        auto d6 = run_swipe(15000);
        assert(d6.emotion_override != nullptr && std::string(d6.emotion_override) == "embarrassed");

        // Entering active session resets swipe combo
        auto d7 = run_swipe(17200);
        assert(d7.emotion_override != nullptr && std::string(d7.emotion_override) == "loving");
        eng.StepSensors({.now_ms = 17500, .device_state = kDeviceStateListening});
        auto d8 = run_swipe(19500);
        assert(d8.emotion_override != nullptr && std::string(d8.emotion_override) == "embarrassed");
    }

    // TC_P2_008: 4.5s window double-tap combo (happy -> winking -> cool -> winking)
    {
        PetInteractionEngine eng;
        auto run_dtap = [&eng](int64_t t_ms) -> SensorDecision {
            return eng.StepSensors({.now_ms = t_ms, .device_state = kDeviceStateIdle,
                                    .playback_idle = true, .imu_valid = true, .double_tap = true});
        };

        auto t1 = run_dtap(1000);
        assert(t1.emotion_override != nullptr && std::string(t1.emotion_override) == "happy");
        assert(t1.interaction_event == InteractionEvent::kDoubleTap);

        // Within 1.5s cooldown -> suppressed
        auto t_cool = run_dtap(2000);
        assert(t_cool.emotion_override == nullptr);

        // Within 4.5s window -> winking -> cool -> winking
        auto t2 = run_dtap(2600);
        assert(t2.emotion_override != nullptr && std::string(t2.emotion_override) == "winking");
        assert(t2.interaction_event == InteractionEvent::kDoubleTap);

        auto t3 = run_dtap(4200);
        assert(t3.emotion_override != nullptr && std::string(t3.emotion_override) == "cool");
        assert(t3.interaction_event == InteractionEvent::kDoubleTap);

        auto t4 = run_dtap(5800);
        assert(t4.emotion_override != nullptr && std::string(t4.emotion_override) == "winking");

        // Timeout (> 4500ms) resets back to happy
        auto t5 = run_dtap(10500);
        assert(t5.emotion_override != nullptr && std::string(t5.emotion_override) == "happy");
    }

    // TC_P2_009: Speaker 300ms tail, face-down mute, short tap toggle_chat, and 3s hold meeting
    {
        PetInteractionEngine eng;
        // Speaker busy at t=1000..1100, idle at t=1150 -> 300ms tail ends at 1400
        eng.StepSensors({.now_ms = 1000, .device_state = kDeviceStateSpeaking,
                         .playback_idle = false, .imu_valid = true});
        eng.StepSensors({.now_ms = 1100, .device_state = kDeviceStateIdle,
                         .playback_idle = false, .imu_valid = true});
        auto tail = eng.StepSensors({.now_ms = 1350, .device_state = kDeviceStateIdle,
                                     .playback_idle = true, .imu_valid = true, .double_tap = true});
        assert(tail.imu_inhibited);
        assert(tail.emotion_override == nullptr);

        // After 300ms tail, first valid tap starts at happy (not winking!)
        auto after_tail = eng.StepSensors({.now_ms = 1450, .device_state = kDeviceStateIdle,
                                           .playback_idle = true, .imu_valid = true, .double_tap = true});
        assert(!after_tail.imu_inhibited);
        assert(after_tail.emotion_override != nullptr &&
               std::string(after_tail.emotion_override) == "happy");

        // Face-down mute (>= 400ms) blocks and resets combo
        eng.StepSensors({.now_ms = 2000, .imu_valid = true, .accel_z_g = -0.9f});
        auto fd = eng.StepSensors({.now_ms = 2450, .imu_valid = true, .double_tap = true,
                                   .accel_z_g = -0.9f});
        assert(fd.face_down_muted);
        assert(fd.emotion_override == nullptr);
        eng.StepSensors({.now_ms = 2600, .imu_valid = true, .accel_z_g = 0.95f});

        // After face-down exit, combo starts fresh at happy
        auto post_fd = eng.StepSensors({.now_ms = 3100, .imu_valid = true, .double_tap = true});
        assert(post_fd.emotion_override != nullptr &&
               std::string(post_fd.emotion_override) == "happy");

        // Short tap (220ms) still toggles chat; 3s hold still triggers silent meeting
        eng.StepTouch({.now_ms = 4000, .touched = true, .x = 160, .y = 120,
                       .device_state = kDeviceStateIdle});
        auto tap_rel = eng.StepTouch({.now_ms = 4220, .touched = false, .x = 160, .y = 120,
                                      .device_state = kDeviceStateIdle});
        assert(tap_rel.toggle_chat);

        eng.StepTouch({.now_ms = 5000, .touched = true, .x = 160, .y = 120,
                       .device_state = kDeviceStateIdle});
        bool started_meeting = false;
        for (int64_t t = 5100; t <= 8100; t += 100) {
            auto hold_act = eng.StepTouch({.now_ms = t, .touched = true, .x = 160, .y = 120,
                                           .device_state = kDeviceStateIdle});
            if (hold_act.start_silent_meeting) {
                started_meeting = true;
            }
        }
        assert(started_meeting);
    }
}

}  // namespace

int main() {
    TestTouchZeroConflictStateMachine();
    TestSpeakerAntiVibrationInterlock();
    TestFaceDownMuteAndPriorityArbitration();
    TestShakeProximityAlsAndTiltLookAt();
    TestWakeEmotionOrderingPlan();
    TestBmi270AndLtr553Decoders();
    TestPhase2SwipeAndTapCombos();
    std::printf("test_m5_interaction: ALL PASSED\n");
    return 0;
}
