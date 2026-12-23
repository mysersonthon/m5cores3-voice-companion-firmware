#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "cores3_expression_port.h"
#include "cores3_face_canvas.h"
#include "cores3_sensors.h"
#include "device_state.h"
#include "display/presentation_store.h"
#include "session_arbiter.h"

namespace {

// M5-DEC-01: PresentationStore distinguishes all 10 ActivityPhase scenarios per Truth Table 3.2.
void TestActivityPhaseTruthTable() {
    // 1. P0: face_down_muted -> kMuted
    {
        PresentationInputs in{};
        in.mode = DeviceMode::kConversation;
        in.device_state = kDeviceStateSpeaking;
        in.face_down_muted = true;
        const RenderState rs = ComposeRenderState(in, 1000);
        assert(rs.activity_phase == ActivityPhase::kMuted);
        assert(rs.emotion == "neutral");
        assert(!rs.mouth_rms_enabled);
    }

    // 2. P1: MeetingRecording -> kMeeting
    {
        PresentationInputs in{};
        in.mode = DeviceMode::kMeetingRecording;
        in.device_state = kDeviceStateIdle;
        const RenderState rs = ComposeRenderState(in, 1000);
        assert(rs.activity_phase == ActivityPhase::kMeeting);
        assert(rs.emotion == "neutral");
        assert(!rs.mouth_rms_enabled);
    }

    // 3. P1: Booting / WifiConfig / Upgrading / SystemAlert -> kBooting
    {
        PresentationInputs in{};
        in.mode = DeviceMode::kBooting;
        assert(ComposeRenderState(in, 1000).activity_phase == ActivityPhase::kBooting);

        in.mode = DeviceMode::kWifiConfig;
        assert(ComposeRenderState(in, 1000).activity_phase == ActivityPhase::kBooting);

        in.mode = DeviceMode::kUpgrading;
        assert(ComposeRenderState(in, 1000).activity_phase == ActivityPhase::kBooting);

        in.mode = DeviceMode::kConversation;
        in.device_state = kDeviceStateIdle;
        in.system_alert_active = true;
        in.system_alert_status = "Alert";
        assert(ComposeRenderState(in, 1000).activity_phase == ActivityPhase::kBooting);
    }

    // 4. P2: Thinking / Speaking / Listening / Connecting
    {
        PresentationInputs in{};
        in.mode = DeviceMode::kConversation;
        in.conversation_emotion = "happy";

        in.device_state = kDeviceStateThinking;
        RenderState rs_think = ComposeRenderState(in, 1000);
        assert(rs_think.activity_phase == ActivityPhase::kThinking);
        assert(rs_think.emotion == "thinking");
        assert(!rs_think.mouth_rms_enabled);

        in.device_state = kDeviceStateSpeaking;
        RenderState rs_speak = ComposeRenderState(in, 1000);
        assert(rs_speak.activity_phase == ActivityPhase::kSpeaking);
        assert(rs_speak.emotion == "happy");
        assert(rs_speak.mouth_rms_enabled);

        in.device_state = kDeviceStateListening;
        RenderState rs_listen = ComposeRenderState(in, 1000);
        assert(rs_listen.activity_phase == ActivityPhase::kListening);
        assert(rs_listen.emotion == "happy");
        assert(!rs_listen.mouth_rms_enabled);

        in.device_state = kDeviceStateConnecting;
        RenderState rs_conn = ComposeRenderState(in, 1000);
        assert(rs_conn.activity_phase == ActivityPhase::kConnecting);
        assert(!rs_conn.mouth_rms_enabled);
    }

    // 5. P3: Notifying -> kNotifying
    {
        PresentationInputs in{};
        in.mode = DeviceMode::kNotification;
        in.notification_active = true;
        in.notification_audio_playing = true;
        const RenderState rs = ComposeRenderState(in, 1000);
        assert(rs.activity_phase == ActivityPhase::kNotifying);
        assert(rs.emotion == "neutral");
        assert(rs.mouth_rms_enabled);
    }

    // 6. P4: Idle with active sensor reaction -> kIdle
    {
        PresentationInputs in{};
        in.mode = DeviceMode::kConversation;
        in.device_state = kDeviceStateIdle;
        in.sensor_reaction_emotion = "happy";
        in.sensor_reaction_expires_at_ms = 2000;
        const RenderState rs = ComposeRenderState(in, 1000);
        assert(rs.activity_phase == ActivityPhase::kIdle);
        assert(rs.emotion == "happy");
        assert(!rs.mouth_rms_enabled);
    }

    // 7. P5: Sleepy (ALS dark or power save) -> kSleepy
    {
        PresentationInputs in{};
        in.mode = DeviceMode::kConversation;
        in.device_state = kDeviceStateIdle;
        in.als_dark_sleep = true;
        const RenderState rs_als = ComposeRenderState(in, 1000);
        assert(rs_als.activity_phase == ActivityPhase::kSleepy);
        assert(rs_als.emotion == "sleepy");

        in.als_dark_sleep = false;
        in.power_save_sleep = true;
        const RenderState rs_ps = ComposeRenderState(in, 1000);
        assert(rs_ps.activity_phase == ActivityPhase::kSleepy);
        assert(rs_ps.emotion == "sleepy");
    }

    // 8. P5: Awake Idle (with and without look_active) -> kIdle
    {
        PresentationInputs in{};
        in.mode = DeviceMode::kConversation;
        in.device_state = kDeviceStateIdle;
        const RenderState rs_idle = ComposeRenderState(in, 1000);
        assert(rs_idle.activity_phase == ActivityPhase::kIdle);
        assert(rs_idle.emotion == "neutral");
        assert(!rs_idle.mouth_rms_enabled);

        in.look_active = true;
        in.look_x = 0.5f;
        in.look_y = -0.25f;
        const RenderState rs_look = ComposeRenderState(in, 1000);
        assert(rs_look.activity_phase == ActivityPhase::kIdle);
        assert(std::fabs(rs_look.look_x - 0.5f) < 1e-4f);
    }
}

// M5-DEC-02: PetInteractionEngine emits InteractionEvent for swipe/double-tap/shake/proximity,
// PresentationStore propagates monotonic interaction_seq and clears event to kNone on expiry.
void TestInteractionEventEdgeAndSequence() {
    using namespace cores3_pet;
    PetInteractionEngine eng;

    // 1. Pet swipe -> kPetSwipe
    auto d_swipe = eng.StepSensors({.now_ms = 1000,
                                    .device_state = kDeviceStateIdle,
                                    .touch_active = true,
                                    .swipe_triggered_this_tick = true,
                                    .imu_valid = true});
    assert(d_swipe.interaction_event == InteractionEvent::kPetSwipe);
    assert(d_swipe.emotion_override != nullptr &&
           std::string(d_swipe.emotion_override) == "embarrassed");

    // Subsequent tick while reaction active -> edge event is kNone
    auto d_idle_tick = eng.StepSensors(
        {.now_ms = 1100, .device_state = kDeviceStateIdle, .imu_valid = true});
    assert(d_idle_tick.interaction_event == InteractionEvent::kNone);

    // Expire swipe
    eng.StepSensors({.now_ms = 3000, .device_state = kDeviceStateIdle, .imu_valid = true});

    // 2. Double tap -> kDoubleTap
    auto d_tap = eng.StepSensors({.now_ms = 3200,
                                  .device_state = kDeviceStateIdle,
                                  .imu_valid = true,
                                  .double_tap = true});
    assert(d_tap.interaction_event == InteractionEvent::kDoubleTap);
    assert(d_tap.emotion_override != nullptr &&
           std::string(d_tap.emotion_override) == "happy");

    // Expire double tap
    eng.StepSensors({.now_ms = 5500, .device_state = kDeviceStateIdle, .imu_valid = true});

    // 3. Shake (3 hits) -> kShake
    eng.StepSensors({.now_ms = 6000, .imu_valid = true, .accel_x_g = 1.6f, .gyro_y_dps = 220.0f});
    eng.StepSensors({.now_ms = 6050, .imu_valid = true, .accel_x_g = -1.6f, .gyro_y_dps = -230.0f});
    auto d_shake = eng.StepSensors(
        {.now_ms = 6100, .imu_valid = true, .accel_x_g = 1.5f, .gyro_y_dps = 210.0f});
    assert(d_shake.interaction_event == InteractionEvent::kShake);
    assert(d_shake.emotion_override != nullptr &&
           std::string(d_shake.emotion_override) == "confused");

    // Expire shake
    eng.StepSensors({.now_ms = 9000, .device_state = kDeviceStateIdle, .imu_valid = true});

    // 4. Proximity rising -> kProximity
    auto d_prox = eng.StepSensors({.now_ms = 9200,
                                   .device_state = kDeviceStateIdle,
                                   .imu_valid = true,
                                   .ltr_valid = true,
                                   .ps_raw = 250});
    assert(d_prox.interaction_event == InteractionEvent::kProximity);
    assert(d_prox.emotion_override != nullptr &&
           std::string(d_prox.emotion_override) == "surprised");

    // 5. PresentationStore propagation, strict monotonic seq, and expiry -> kNone
    PresentationStore store;
    std::vector<RenderState> history;
    store.SetObserver([&history](const RenderState& s) { history.push_back(s); });
    store.SetModeAndState(DeviceMode::kConversation, kDeviceStateIdle, 10000);
    assert(store.GetRenderState().interaction_event == InteractionEvent::kNone);
    assert(store.GetRenderState().interaction_seq == 0);

    store.SetSensorReaction("embarrassed", InteractionEvent::kPetSwipe, 11500, 10000);
    const RenderState s1 = store.GetRenderState();
    assert(s1.activity_phase == ActivityPhase::kIdle);
    assert(s1.interaction_event == InteractionEvent::kPetSwipe);
    assert(s1.interaction_seq == 1);

    // Repeating same gesture emotion still increments interaction_seq & notifies observer
    const size_t count_before = history.size();
    store.SetSensorReaction("embarrassed", InteractionEvent::kPetSwipe, 12000, 10500);
    const RenderState s2 = store.GetRenderState();
    assert(history.size() == count_before + 1);
    assert(s2.interaction_event == InteractionEvent::kPetSwipe);
    assert(s2.interaction_seq == 2);

    // Expiry resets interaction_event to kNone while preserving monotonic seq
    store.Tick(12001);
    const RenderState s3 = store.GetRenderState();
    assert(s3.interaction_event == InteractionEvent::kNone);
    assert(s3.emotion == "neutral");
    assert(s3.interaction_seq == 2);

    // Next event continues monotonically (seq == 3)
    store.SetSensorReaction("happy", InteractionEvent::kDoubleTap, 14000, 12500);
    const RenderState s4 = store.GetRenderState();
    assert(s4.interaction_event == InteractionEvent::kDoubleTap);
    assert(s4.interaction_seq == 3);

    // P0/P2 suppresses P4 interaction_event
    store.SetFaceDownMuted(true, 12600);
    assert(store.GetRenderState().activity_phase == ActivityPhase::kMuted);
    assert(store.GetRenderState().interaction_event == InteractionEvent::kNone);
}

// M5-DEC-03: Pluggable IFaceRenderer + IBodyMotionSink + NullBodyMotionSink contract.
class FakeCustomFaceRenderer final : public IFaceRenderer {
public:
    const char* Name() const override { return "fake_custom"; }
    bool ApplyControl(const FaceControlInput& input) override {
        last_input = input;
        bool recognized = false;
        const char* canonical = ResolveEmotionCanonical(input.EmotionView(), &recognized);
        active_emotion = canonical;
        return recognized;
    }
    FaceRect StepAndRender(uint32_t dt_ms, uint16_t* fb, int width, int height,
                           BodyMotionDirective* out_body = nullptr) override {
        last_dt_ms = std::min<uint32_t>(dt_ms, 100u);
        if (out_body != nullptr) {
            *out_body = (last_input.activity_phase == ActivityPhase::kMuted ||
                         last_input.activity_phase == ActivityPhase::kMeeting)
                            ? BodyMotionDirective::Frozen()
                            : BodyMotionDirective{.active = true,
                                                  .gesture = BodyGesture::kListenTilt,
                                                  .yaw_deg = 12.0f,
                                                  .pitch_deg = -5.0f,
                                                  .roll_deg = 7.0f};
            out_body->ClampAngles();
        }
        if (fb == nullptr || width <= 0 || height <= 0) {
            return FaceRect{};
        }
        fb[0] = 0xFFFF;
        return FaceRect{10, 20, 40, 40};
    }

    FaceControlInput last_input{};
    const char* active_emotion = "neutral";
    uint32_t last_dt_ms = 0;
};

class RecordingBodyMotionSink final : public IBodyMotionSink {
public:
    void ApplyDirective(const BodyMotionDirective& directive) override {
        directives.push_back(directive);
    }
    void EmergencyStop() override { ++emergency_stops; }
    const char* Name() const override { return "recording"; }

    std::vector<BodyMotionDirective> directives;
    int emergency_stops = 0;
};

void TestPluggableFaceRendererAndBodySink() {
    FakeCustomFaceRenderer custom_face;
    IFaceRenderer* face = &custom_face;
    RecordingBodyMotionSink body_sink;
    NullBodyMotionSink null_sink;
    IBodyMotionSink* null_ptr_sink = &null_sink;

    assert(std::string(face->Name()) == "fake_custom");
    assert(std::string(null_ptr_sink->Name()) == "null");

    // Valid emotion via MakeFaceControlInput
    PresentationInputs pin{};
    pin.mode = DeviceMode::kConversation;
    pin.device_state = kDeviceStateListening;
    pin.conversation_emotion = "happy";
    const RenderState rs = ComposeRenderState(pin, 1000);
    const FaceControlInput ctrl = MakeFaceControlInput(rs, 0.0f);
    assert(face->ApplyControl(ctrl));
    assert(std::string(custom_face.active_emotion) == "happy");

    // Unknown emotion returns false and safely falls back to "neutral"
    FaceControlInput bad_ctrl{};
    bad_ctrl.SetEmotion("robot_2");
    assert(!face->ApplyControl(bad_ctrl));
    assert(std::string(custom_face.active_emotion) == "neutral");

    // fb == nullptr returns empty FaceRect{} without crashing, while BodyMotionDirective still outputs
    BodyMotionDirective dir{};
    const FaceRect empty_rect = face->StepAndRender(9999, nullptr, 320, 240, &dir);
    assert(empty_rect.IsEmpty());
    assert(custom_face.last_dt_ms == 100u);
    assert(dir.active);
    body_sink.ApplyDirective(dir);
    assert(body_sink.directives.size() == 1);

    // Valid framebuffer renders dirty rect
    std::vector<uint16_t> fb(320 * 240, 0);
    const FaceRect dirty = face->StepAndRender(16, fb.data(), 320, 240, &dir);
    assert(!dirty.IsEmpty());
    assert(fb[0] == 0xFFFF);

    // NullBodyMotionSink handles ApplyDirective & EmergencyStop silently
    null_ptr_sink->ApplyDirective(dir);
    null_ptr_sink->EmergencyStop();

    // Muted phase produces frozen body directive and supports EmergencyStop
    FaceControlInput muted_ctrl{};
    muted_ctrl.activity_phase = ActivityPhase::kMuted;
    face->ApplyControl(muted_ctrl);
    face->StepAndRender(16, fb.data(), 320, 240, &dir);
    assert(!dir.active && dir.gesture == BodyGesture::kFrozen);
    assert(dir.yaw_deg == 0.0f && dir.pitch_deg == 0.0f && dir.roll_deg == 0.0f);
    body_sink.EmergencyStop();
    assert(body_sink.emergency_stops == 1);
}

// M5-DEC-04: ResolveEmotionCanonical normalizes 21 standard emotions, case/whitespace variants,
// semantic aliases, and safely degrades unknown/empty names to "neutral" with recognized=false.
void TestResolveEmotionCanonical() {
    const char* kStandard21[21] = {
        "neutral", "happy", "laughing", "funny", "sad", "angry", "crying",
        "loving", "embarrassed", "surprised", "shocked", "thinking", "winking", "cool",
        "relaxed", "delicious", "kissy", "confident", "sleepy", "silly", "confused",
    };

    for (const char* name : kStandard21) {
        bool recognized = false;
        const char* out = ResolveEmotionCanonical(name, &recognized);
        assert(recognized);
        assert(std::string(out) == name);
    }

    // Case & whitespace variants
    {
        bool recognized = false;
        assert(std::string(ResolveEmotionCanonical("HAPPY", &recognized)) == "happy");
        assert(recognized);
        assert(std::string(ResolveEmotionCanonical("  Thinking \t", &recognized)) == "thinking");
        assert(recognized);
    }

    // Semantic aliases
    struct AliasCase {
        const char* alias;
        const char* expected;
    };
    const AliasCase kAliases[] = {
        {"joy", "happy"},
        {"Cheerful", "happy"},
        {"dizzy", "confused"},
        {"puzzled", "confused"},
        {"shy", "embarrassed"},
        {"blush", "embarrassed"},
        {"tired", "sleepy"},
        {"calm", "neutral"},
        {"mad", "angry"},
        {"love", "loving"},
    };
    for (const auto& c : kAliases) {
        bool recognized = false;
        const char* out = ResolveEmotionCanonical(c.alias, &recognized);
        assert(recognized);
        assert(std::string(out) == c.expected);
    }

    // Unknown / empty inputs degrade safely to "neutral" with recognized=false
    for (const char* bad : {"robot_2", "", "   ", "nonexistent_emotion_xyz"}) {
        bool recognized = true;
        const char* out = ResolveEmotionCanonical(bad, &recognized);
        assert(!recognized);
        assert(out != nullptr);
        assert(std::string(out) == "neutral");
    }
}

// M5-DEC-05: IdleAutonomyController produces natural saccade & blink in 8s stationary kIdle,
// yields smoothly on state/tilt/reaction transitions, and enforces Truth Table 3.2 & safety clamps.
void TestIdleAutonomyAndBodySafety() {
    IdleAutonomyController ctrl;
    FaceControlInput idle_in{};
    idle_in.activity_phase = ActivityPhase::kIdle;
    idle_in.SetEmotion("neutral");

    bool saw_nonzero_gaze = false;
    bool saw_blink = false;
    float last_gaze_mag = 0.0f;
    for (int i = 0; i < 200; ++i) {  // 200 * 40ms = 8000ms
        const IdleAutonomyOutput out = ctrl.Step(idle_in, 40);
        assert(out.autonomy_active);
        assert(out.body.active);
        assert(out.body.gesture == BodyGesture::kIdleBreathe);
        assert(std::fabs(out.body.yaw_deg) <= BodyMotionDirective::kMaxYawDeg);
        assert(std::fabs(out.body.pitch_deg) <= BodyMotionDirective::kMaxPitchDeg);
        assert(std::fabs(out.body.roll_deg) <= BodyMotionDirective::kMaxRollDeg);
        const float mag = std::fabs(out.gaze_x) + std::fabs(out.gaze_y);
        if (mag > 0.05f) {
            saw_nonzero_gaze = true;
            last_gaze_mag = mag;
        }
        if (out.blink_close > 0.5f) {
            saw_blink = true;
        }
    }
    assert(saw_nonzero_gaze);
    assert(saw_blink);
    assert(last_gaze_mag > 0.0f);

    // Yield on kListening: autonomy_active=false immediately, gaze decays smoothly to 0,
    // and body matches Truth Table 3.2 (kListenTilt, roll≈+7, pitch≈-5).
    FaceControlInput listen_in{};
    listen_in.activity_phase = ActivityPhase::kListening;
    listen_in.SetEmotion("neutral");
    IdleAutonomyOutput listen_first = ctrl.Step(listen_in, 20);
    assert(!listen_first.autonomy_active);
    assert(listen_first.body.active);
    assert(listen_first.body.gesture == BodyGesture::kListenTilt);
    for (int i = 0; i < 15; ++i) {
        listen_first = ctrl.Step(listen_in, 20);
    }
    assert(std::fabs(listen_first.gaze_x) < 1e-3f && std::fabs(listen_first.gaze_y) < 1e-3f);
    assert(std::fabs(listen_first.body.roll_deg - 7.0f) <= 2.0f);
    assert(std::fabs(listen_first.body.pitch_deg - (-5.0f)) <= 2.0f);

    // Yield on kThinking -> kThinkTilt, roll≈+7
    FaceControlInput think_in{};
    think_in.activity_phase = ActivityPhase::kThinking;
    think_in.SetEmotion("thinking");
    IdleAutonomyOutput think_out{};
    for (int i = 0; i < 15; ++i) {
        think_out = ctrl.Step(think_in, 20);
    }
    assert(!think_out.autonomy_active);
    assert(think_out.body.active);
    assert(think_out.body.gesture == BodyGesture::kThinkTilt);
    assert(std::fabs(think_out.body.roll_deg - 7.0f) <= 2.0f);

    // Yield on kSpeaking + high RMS -> nod pitch variation
    FaceControlInput speak_quiet{};
    speak_quiet.activity_phase = ActivityPhase::kSpeaking;
    speak_quiet.mouth_rms_enabled = true;
    speak_quiet.speech_rms = 0.0f;
    const IdleAutonomyOutput sq = ctrl.Step(speak_quiet, 20);
    assert(!sq.autonomy_active);
    assert(sq.body.active);

    FaceControlInput speak_loud = speak_quiet;
    speak_loud.speech_rms = 0.9f;
    float min_pitch = 100.0f;
    float max_pitch = -100.0f;
    for (int i = 0; i < 20; ++i) {
        const IdleAutonomyOutput sl = ctrl.Step(speak_loud, 25);
        assert(!sl.autonomy_active);
        assert(sl.body.active);
        min_pitch = std::min(min_pitch, sl.body.pitch_deg);
        max_pitch = std::max(max_pitch, sl.body.pitch_deg);
    }
    assert(max_pitch - min_pitch > 1.0f);

    // Yield on kSleepy -> kSleepDroop, pitch≈+12
    FaceControlInput sleepy_in{};
    sleepy_in.activity_phase = ActivityPhase::kSleepy;
    sleepy_in.SetEmotion("sleepy");
    sleepy_in.dim_backlight = true;
    IdleAutonomyOutput sleepy_out{};
    for (int i = 0; i < 15; ++i) {
        sleepy_out = ctrl.Step(sleepy_in, 20);
    }
    assert(!sleepy_out.autonomy_active);
    assert(sleepy_out.body.active);
    assert(sleepy_out.body.gesture == BodyGesture::kSleepDroop);
    assert(std::fabs(sleepy_out.body.pitch_deg - 12.0f) <= 2.0f);

    // Yield on external tilt look_active=true during kIdle
    ctrl.Reset();
    for (int i = 0; i < 80; ++i) {
        ctrl.Step(idle_in, 40);
    }
    FaceControlInput tilt_in = idle_in;
    tilt_in.look_active = true;
    tilt_in.look_x = 0.8f;
    tilt_in.look_y = -0.5f;
    IdleAutonomyOutput tilt_out{};
    for (int i = 0; i < 20; ++i) {
        tilt_out = ctrl.Step(tilt_in, 20);
    }
    assert(!tilt_out.autonomy_active);
    assert(std::fabs(tilt_out.gaze_x) < 1e-3f && std::fabs(tilt_out.gaze_y) < 1e-3f);
    assert(tilt_out.body.active);
    assert(tilt_out.body.gesture == BodyGesture::kLookTrack);
    assert(tilt_out.body.yaw_deg > 5.0f && tilt_out.body.pitch_deg < -2.0f);

    // P4 physical interactions map to expected body gestures and suppress autonomy
    struct EventGestureCase {
        InteractionEvent ev;
        const char* emo;
        BodyGesture expected;
    };
    const EventGestureCase kEvCases[] = {
        {InteractionEvent::kPetSwipe, "embarrassed", BodyGesture::kShyNuzzle},
        {InteractionEvent::kDoubleTap, "happy", BodyGesture::kHappyBounce},
        {InteractionEvent::kShake, "confused", BodyGesture::kDizzyWobble},
        {InteractionEvent::kProximity, "surprised", BodyGesture::kSurprisePop},
    };
    for (const auto& ec : kEvCases) {
        FaceControlInput p4 = idle_in;
        p4.interaction_event = ec.ev;
        p4.SetEmotion(ec.emo);
        const IdleAutonomyOutput p4_out = ctrl.Step(p4, 20);
        assert(!p4_out.autonomy_active);
        assert(p4_out.body.active);
        assert(p4_out.body.gesture == ec.expected);
    }

    // kMuted and kMeeting force active=false, kFrozen, all Euler angles 0
    for (ActivityPhase stop_phase : {ActivityPhase::kMuted, ActivityPhase::kMeeting}) {
        FaceControlInput stop_in{};
        stop_in.activity_phase = stop_phase;
        const IdleAutonomyOutput stop_out = ctrl.Step(stop_in, 20);
        assert(!stop_out.autonomy_active);
        assert(stop_out.gaze_x == 0.0f && stop_out.gaze_y == 0.0f);
        assert(stop_out.blink_close == 0.0f);
        assert(!stop_out.body.active);
        assert(stop_out.body.gesture == BodyGesture::kFrozen);
        assert(stop_out.body.yaw_deg == 0.0f && stop_out.body.pitch_deg == 0.0f &&
               stop_out.body.roll_deg == 0.0f);
    }

    // Boundary safety: dt_ms==0, dt_ms>5000 (clamped to 100ms), extreme/NaN look_x/y
    ctrl.Reset();
    const IdleAutonomyOutput zero_dt = ctrl.Step(idle_in, 0);
    assert(zero_dt.gaze_x == 0.0f && zero_dt.gaze_y == 0.0f && zero_dt.blink_close == 0.0f);

    FaceControlInput extreme_tilt = idle_in;
    extreme_tilt.look_active = true;
    extreme_tilt.look_x = 100.0f;
    extreme_tilt.look_y = -100.0f;
    const IdleAutonomyOutput clamped_out = ctrl.Step(extreme_tilt, 9000);
    assert(std::isfinite(clamped_out.body.yaw_deg) &&
           std::fabs(clamped_out.body.yaw_deg) <= BodyMotionDirective::kMaxYawDeg);
    assert(std::isfinite(clamped_out.body.pitch_deg) &&
           std::fabs(clamped_out.body.pitch_deg) <= BodyMotionDirective::kMaxPitchDeg);
    assert(std::isfinite(clamped_out.body.roll_deg) &&
           std::fabs(clamped_out.body.roll_deg) <= BodyMotionDirective::kMaxRollDeg);
}

// M5-DEC-06: V6FaceRendererAdapter implements IFaceRenderer,
// integrate IdleAutonomyController, enforce Truth Table 3.2 BodyMotionDirective safety
// guardrails, and preserve all 21 emotions.
template <typename FactoryFn>
void TestFaceRendererAdapterContract(FactoryFn&& create_renderer,
                                     const char* expected_default_theme) {
    std::unique_ptr<IFaceRenderer> renderer = create_renderer();
    assert(renderer != nullptr);
    assert(renderer->Name() != nullptr);
    assert(std::string(renderer->GetTheme()) == expected_default_theme);

    // Theme switching via string interface
    assert(renderer->SetTheme("cyan"));
    assert(std::string(renderer->GetTheme()) == "cyan");
    assert(renderer->SetTheme("WHITE"));
    assert(std::string(renderer->GetTheme()) == "white");
    assert(!renderer->SetTheme("purple"));
    assert(std::string(renderer->GetTheme()) == "white");

    // Unknown / empty emotion returns false and degrades safely to "neutral"
    {
        FaceControlInput bad{};
        bad.activity_phase = ActivityPhase::kIdle;
        bad.SetEmotion("robot_2");
        assert(!renderer->ApplyControl(bad));
        std::vector<uint16_t> fb(320 * 240, 0);
        BodyMotionDirective dir{};
        const FaceRect dirty = renderer->StepAndRender(16, fb.data(), 320, 240, &dir);
        assert(!dirty.IsEmpty());
        assert(dir.active);
    }

    // fb == nullptr returns empty FaceRect{} without crashing, while still outputting BodyMotionDirective
    {
        FaceControlInput in{};
        in.activity_phase = ActivityPhase::kListening;
        in.SetEmotion("neutral");
        assert(renderer->ApplyControl(in));
        BodyMotionDirective dir{};
        const FaceRect empty_rect = renderer->StepAndRender(16, nullptr, 320, 240, &dir);
        assert(empty_rect.IsEmpty());
        assert(dir.active);
        assert(dir.gesture == BodyGesture::kListenTilt);
    }

    // All 21 standard emotions render cleanly through IFaceRenderer without regression
    {
        const char* kStandard21[21] = {
            "neutral", "happy", "laughing", "funny", "sad", "angry", "crying",
            "loving", "embarrassed", "surprised", "shocked", "thinking", "winking", "cool",
            "relaxed", "delicious", "kissy", "confident", "sleepy", "silly", "confused",
        };
        std::vector<uint16_t> fb(320 * 240, 0);
        for (const char* emo : kStandard21) {
            auto r21 = create_renderer();
            FaceControlInput ctrl{};
            ctrl.activity_phase = ActivityPhase::kSpeaking;
            ctrl.mouth_rms_enabled = true;
            ctrl.speech_rms = 0.0f;
            ctrl.SetEmotion(emo);
            assert(r21->ApplyControl(ctrl));
            FaceRect last_rect{};
            for (int step = 0; step < 25; ++step) {
                last_rect = r21->StepAndRender(20, fb.data(), 320, 240, nullptr);
            }
            assert(!last_rect.IsEmpty());
            int non_black = 0;
            for (uint16_t px : fb) {
                if (px != 0) {
                    ++non_black;
                }
            }
            assert(non_black > 500);
        }
    }

    // M5-DEC-06 Truth Table 3.2: kListening -> kListenTilt (roll≈+7, pitch≈-5)
    {
        auto r = create_renderer();
        FaceControlInput in{};
        in.activity_phase = ActivityPhase::kListening;
        in.SetEmotion("neutral");
        assert(r->ApplyControl(in));
        assert(!r->IsSleepyMode());
        BodyMotionDirective dir{};
        for (int i = 0; i < 20; ++i) {
            r->StepAndRender(20, nullptr, 320, 240, &dir);
        }
        assert(dir.active);
        assert(dir.gesture == BodyGesture::kListenTilt);
        assert(std::fabs(dir.roll_deg - 7.0f) <= 2.0f);
        assert(std::fabs(dir.pitch_deg - (-5.0f)) <= 2.0f);
    }

    // M5-DEC-06 Truth Table 3.2: kThinking -> kThinkTilt (roll≈+7)
    {
        auto r = create_renderer();
        FaceControlInput in{};
        in.activity_phase = ActivityPhase::kThinking;
        in.SetEmotion("happy");  // kThinking forces "thinking"
        assert(r->ApplyControl(in));
        BodyMotionDirective dir{};
        for (int i = 0; i < 20; ++i) {
            r->StepAndRender(20, nullptr, 320, 240, &dir);
        }
        assert(dir.active);
        assert(dir.gesture == BodyGesture::kThinkTilt);
        assert(std::fabs(dir.roll_deg - 7.0f) <= 2.0f);
    }

    // M5-DEC-06 Truth Table 3.2: kSpeaking + high RMS -> nodding + mouth opening in framebuffer
    {
        auto r = create_renderer();
        std::vector<uint16_t> fb(320 * 240, 0);
        auto count_mouth_px = [&fb]() {
            int cnt = 0;
            for (int y = 145; y < 205; ++y) {
                for (int x = 90; x < 230; ++x) {
                    if (fb[static_cast<size_t>(y) * 320 + x] != 0) {
                        ++cnt;
                    }
                }
            }
            return cnt;
        };

        FaceControlInput quiet{};
        quiet.activity_phase = ActivityPhase::kSpeaking;
        quiet.mouth_rms_enabled = true;
        quiet.speech_rms = 0.0f;
        quiet.SetEmotion("neutral");
        assert(r->ApplyControl(quiet));
        r->StepAndRender(16, fb.data(), 320, 240, nullptr);
        const int silent_mouth_px = count_mouth_px();

        FaceControlInput loud = quiet;
        loud.speech_rms = 0.9f;
        assert(r->ApplyControl(loud));
        float min_pitch = 100.0f;
        float max_pitch = -100.0f;
        BodyMotionDirective dir{};
        for (int i = 0; i < 20; ++i) {
            r->StepAndRender(25, fb.data(), 320, 240, &dir);
            assert(dir.active);
            min_pitch = std::min(min_pitch, dir.pitch_deg);
            max_pitch = std::max(max_pitch, dir.pitch_deg);
        }
        assert(max_pitch - min_pitch > 1.0f);
        assert(count_mouth_px() > silent_mouth_px + 80);
    }

    // M5-DEC-06 Truth Table 3.2: kSleepy -> IsSleepyMode() + kSleepDroop (pitch≈+12)
    {
        auto r = create_renderer();
        FaceControlInput sleepy{};
        sleepy.activity_phase = ActivityPhase::kSleepy;
        sleepy.SetEmotion("sleepy");
        assert(r->ApplyControl(sleepy));
        assert(r->IsSleepyMode());
        BodyMotionDirective dir{};
        for (int i = 0; i < 20; ++i) {
            r->StepAndRender(20, nullptr, 320, 240, &dir);
        }
        assert(dir.active);
        assert(dir.gesture == BodyGesture::kSleepDroop);
        assert(std::fabs(dir.pitch_deg - 12.0f) <= 2.0f);
    }

    // M5-DEC-06: kIdle autonomy drives natural body/gaze within 8s and yields to external tilt
    {
        auto r = create_renderer();
        FaceControlInput idle{};
        idle.activity_phase = ActivityPhase::kIdle;
        idle.SetEmotion("neutral");
        assert(r->ApplyControl(idle));
        BodyMotionDirective dir{};
        float max_abs_yaw = 0.0f;
        for (int i = 0; i < 200; ++i) {
            r->StepAndRender(40, nullptr, 320, 240, &dir);
            assert(dir.active);
            assert(dir.gesture == BodyGesture::kIdleBreathe);
            max_abs_yaw = std::max(max_abs_yaw, std::fabs(dir.yaw_deg));
        }
        assert(max_abs_yaw > 0.5f);

        FaceControlInput tilt = idle;
        tilt.look_active = true;
        tilt.look_x = 0.8f;
        tilt.look_y = -0.4f;
        assert(r->ApplyControl(tilt));
        for (int i = 0; i < 20; ++i) {
            r->StepAndRender(20, nullptr, 320, 240, &dir);
        }
        assert(dir.active);
        assert(dir.gesture == BodyGesture::kLookTrack);
        assert(dir.yaw_deg > 5.0f && dir.pitch_deg < -1.5f);
    }

    // M5-DEC-06: kMuted / kMeeting / face_paused / screen_off -> active=false, kFrozen, zero angles
    {
        auto r = create_renderer();
        for (ActivityPhase stop_phase : {ActivityPhase::kMuted, ActivityPhase::kMeeting}) {
            FaceControlInput stop{};
            stop.activity_phase = stop_phase;
            stop.SetEmotion("happy");
            stop.mouth_rms_enabled = true;
            stop.speech_rms = 0.9f;
            r->ApplyControl(stop);
            BodyMotionDirective dir{};
            r->StepAndRender(16, nullptr, 320, 240, &dir);
            assert(!dir.active);
            assert(dir.gesture == BodyGesture::kFrozen);
            assert(dir.yaw_deg == 0.0f && dir.pitch_deg == 0.0f && dir.roll_deg == 0.0f &&
                   dir.speed_norm == 0.0f);
        }

        FaceControlInput paused_in{};
        paused_in.activity_phase = ActivityPhase::kIdle;
        paused_in.face_paused = true;
        r->ApplyControl(paused_in);
        BodyMotionDirective dir{};
        r->StepAndRender(16, nullptr, 320, 240, &dir);
        assert(!dir.active && dir.gesture == BodyGesture::kFrozen);

        FaceControlInput screen_off_in{};
        screen_off_in.activity_phase = ActivityPhase::kIdle;
        screen_off_in.screen_off = true;
        r->ApplyControl(screen_off_in);
        r->StepAndRender(16, nullptr, 320, 240, &dir);
        assert(!dir.active && dir.gesture == BodyGesture::kFrozen);
    }

    // M5-DEC-06: Safety angle clamp under extreme look/dt inputs
    {
        auto r = create_renderer();
        FaceControlInput ext{};
        ext.activity_phase = ActivityPhase::kIdle;
        ext.look_active = true;
        ext.look_x = 100.0f;
        ext.look_y = -100.0f;
        r->ApplyControl(ext);
        BodyMotionDirective dir{};
        r->StepAndRender(9999, nullptr, 320, 240, &dir);
        assert(std::isfinite(dir.yaw_deg) &&
               std::fabs(dir.yaw_deg) <= BodyMotionDirective::kMaxYawDeg);
        assert(std::isfinite(dir.pitch_deg) &&
               std::fabs(dir.pitch_deg) <= BodyMotionDirective::kMaxPitchDeg);
        assert(std::isfinite(dir.roll_deg) &&
               std::fabs(dir.roll_deg) <= BodyMotionDirective::kMaxRollDeg);
    }
}

void TestV6FaceRendererAdapterContract() {
    TestFaceRendererAdapterContract([]() { return CreateV6FaceRenderer(); }, "tinted");
}

// TC_V6_001 & TC_V6_002: EmotionRegistry::Canonicalize and ResolveForRenderer degradation.
void TestEmotionRegistryContract() {
    // Canonicalize normalizes standard emotions, aliases, whitespace/case, and rejects unknown
    {
        bool recognized = false;
        assert(std::string(EmotionRegistry::Canonicalize("  LAUGHING ", &recognized)) == "laughing");
        assert(recognized);
        assert(std::string(EmotionRegistry::Canonicalize("joy", &recognized)) == "happy");
        assert(recognized);
        assert(std::string(EmotionRegistry::Canonicalize("robot_2", &recognized)) == "neutral");
        assert(!recognized);
    }

    // TC_V6_001: Supported subset {"neutral", "happy", "sad"} degrades "laughing" -> "happy"
    {
        const char* supported[] = {"neutral", "happy", "sad"};
        bool recognized = false;
        const char* out = EmotionRegistry::ResolveForRenderer("laughing", supported, 3, &recognized);
        assert(out != nullptr);
        assert(std::string(out) == "happy");
        assert(recognized);

        // Alias "haha" -> canonical "laughing" -> degrades to "happy"
        recognized = false;
        out = EmotionRegistry::ResolveForRenderer("haha", supported, 3, &recognized);
        assert(out != nullptr);
        assert(std::string(out) == "happy");
        assert(recognized);

        // Direct match in subset stays exact
        recognized = false;
        out = EmotionRegistry::ResolveForRenderer("sad", supported, 3, &recognized);
        assert(out != nullptr);
        assert(std::string(out) == "sad");
        assert(recognized);
    }

    // TC_V6_002: Unknown emotion "robot_2" on {"neutral", "happy"} -> "neutral", recognized=false
    {
        const char* supported[] = {"neutral", "happy"};
        bool recognized = true;
        const char* out = EmotionRegistry::ResolveForRenderer("robot_2", supported, 2, &recognized);
        assert(out != nullptr);
        assert(std::string(out) == "neutral");
        assert(!recognized);
    }

    // Boundary: subset without "neutral", nullptr entries, and empty subset
    {
        const char* no_neutral[] = {nullptr, "happy", "sad"};
        bool recognized = true;
        const char* out = EmotionRegistry::ResolveForRenderer("robot_2", no_neutral, 3, &recognized);
        assert(out != nullptr);
        assert(std::string(out) == "happy");
        assert(!recognized);

        recognized = false;
        out = EmotionRegistry::ResolveForRenderer("crying", no_neutral, 3, &recognized);
        assert(out != nullptr);
        assert(std::string(out) == "sad");
        assert(recognized);

        recognized = false;
        out = EmotionRegistry::ResolveForRenderer("joy", nullptr, 0, &recognized);
        assert(out != nullptr);
        assert(std::string(out) == "happy");
        assert(recognized);
    }
}

class DefaultSeamFaceRenderer final : public IFaceRenderer {
public:
    const char* Name() const override { return "default_seam"; }
    bool ApplyControl(const FaceControlInput& input) override {
        sleepy_ = (input.activity_phase == ActivityPhase::kSleepy);
        return true;
    }
    FaceRect StepAndRender(uint32_t, uint16_t*, int, int, BodyMotionDirective* out_body) override {
        if (out_body != nullptr) {
            *out_body = BodyMotionDirective::Frozen();
        }
        return FaceRect{};
    }
    bool IsSleepyMode() const override { return sleepy_; }

private:
    bool sleepy_ = false;
};

class CustomIntervalFaceRenderer final : public IFaceRenderer {
public:
    explicit CustomIntervalFaceRenderer(uint32_t interval_ms) : interval_ms_(interval_ms) {}

    const char* Name() const override { return "custom_interval"; }
    bool ApplyControl(const FaceControlInput& input) override {
        last_input = input;
        return true;
    }
    FaceRect StepAndRender(uint32_t, uint16_t* fb, int width, int height,
                           BodyMotionDirective* out_body) override {
        if (out_body != nullptr) {
            *out_body = (last_input.face_paused || last_input.activity_phase == ActivityPhase::kMuted)
                            ? BodyMotionDirective::Frozen()
                            : BodyMotionDirective{.active = true,
                                                  .gesture = BodyGesture::kIdleBreathe,
                                                  .yaw_deg = 1.0f};
        }
        if (fb == nullptr || width <= 0 || height <= 0) {
            return FaceRect{};
        }
        fb[0] = 0x07FF;
        return FaceRect{0, 0, 16, 16};
    }
    uint32_t PreferredFrameIntervalMs() const override { return interval_ms_; }
    void set_interval_ms(uint32_t ms) { interval_ms_ = ms; }

    FaceControlInput last_input{};

private:
    uint32_t interval_ms_ = 16;
};

// TC_V6_003: IFaceRenderer defaults + CoreS3FaceCanvas schedules via PreferredFrameIntervalMs().
void TestFaceCanvasFrameIntervalSeam() {
    // 1. Default IFaceRenderer contract: SupportedThemesCsv() == "default",
    //    PreferredFrameIntervalMs() == (IsSleepyMode() ? 40 : 16).
    {
        DefaultSeamFaceRenderer def;
        assert(std::string(def.SupportedThemesCsv()) == "default");
        FaceControlInput awake{};
        awake.activity_phase = ActivityPhase::kIdle;
        def.ApplyControl(awake);
        assert(!def.IsSleepyMode());
        assert(def.PreferredFrameIntervalMs() == 16u);

        FaceControlInput sleepy{};
        sleepy.activity_phase = ActivityPhase::kSleepy;
        def.ApplyControl(sleepy);
        assert(def.IsSleepyMode());
        assert(def.PreferredFrameIntervalMs() == 40u);
    }

    // 2. CoreS3FaceCanvas consumes custom IFaceRenderer::PreferredFrameIntervalMs() (40ms / 16ms)
    {
        CoreS3FaceCanvas canvas;
        RecordingBodyMotionSink body_sink;
        canvas.SetBodyMotionSink(&body_sink);

        auto custom = std::make_unique<CustomIntervalFaceRenderer>(40u);
        CustomIntervalFaceRenderer* custom_raw = custom.get();
        canvas.SetRenderer(std::move(custom));

        FaceControlInput idle{};
        idle.activity_phase = ActivityPhase::kIdle;
        idle.SetEmotion("neutral");
        assert(canvas.ApplyControl(idle));

        std::vector<uint16_t> fb(320 * 240, 0);
        uint32_t next_interval_ms = 0;
        const FaceRect dirty1 = canvas.StepFrame(16, fb.data(), 320, 240, &next_interval_ms);
        assert(!dirty1.IsEmpty());
        assert(next_interval_ms == 40u);
        assert(canvas.PreferredFrameIntervalMs() == 40u);
        assert(body_sink.directives.size() == 1);

        custom_raw->set_interval_ms(16u);
        const FaceRect dirty2 = canvas.StepFrame(40, fb.data(), 320, 240, &next_interval_ms);
        assert(!dirty2.IsEmpty());
        assert(next_interval_ms == 16u);
        assert(canvas.PreferredFrameIntervalMs() == 16u);

        // Zero interval clamps safely to >= 1ms
        custom_raw->set_interval_ms(0u);
        canvas.StepFrame(16, fb.data(), 320, 240, &next_interval_ms);
        assert(next_interval_ms == 1u);

        // Paused canvas freezes body and polls at 50ms
        canvas.SetPaused(true);
        const FaceRect paused_dirty = canvas.StepFrame(16, fb.data(), 320, 240, &next_interval_ms);
        assert(paused_dirty.IsEmpty());
        assert(next_interval_ms == 50u);
        assert(body_sink.emergency_stops >= 1);
    }
}

// TC_V6_015: Host default V6 factory + CoreS3FaceCanvas default tinted theme + SupportedThemesCsv seam.
void TestHostV6MigrationSeam() {
    auto def_renderer = CreateDefaultFaceRenderer();
    assert(def_renderer != nullptr);
    assert(std::string(def_renderer->Name()) == "v6");
    assert(std::string(def_renderer->GetTheme()) == "tinted");
    assert(std::string(def_renderer->SupportedThemesCsv()) == "tinted,white,cyan");

    CoreS3FaceCanvas canvas;
    canvas.SetRenderer(std::move(def_renderer));
    assert(canvas.GetThemeName() == "tinted");
    assert(canvas.GetSupportedThemesCsv() == "tinted,white,cyan");

    assert(canvas.SetThemeName("white"));
    assert(canvas.GetThemeName() == "white");
    assert(canvas.SetThemeName("cyan"));
    assert(canvas.GetThemeName() == "cyan");
    assert(canvas.SetThemeName("tinted"));
    assert(canvas.GetThemeName() == "tinted");
    assert(!canvas.SetThemeName("purple"));
    assert(canvas.GetThemeName() == "tinted");
}

// TC_P2_001 ~ TC_P2_004: IdleAutonomyController idle show & 1-frame interrupt contracts
void TestPhase2IdleShowContracts() {
    constexpr std::array<const char*, 6> kSafePool = {{
        "cool", "winking", "thinking", "relaxed", "silly", "sleepy",
    }};
    auto in_safe_pool = [&kSafePool](const char* emo) -> bool {
        if (emo == nullptr) return false;
        for (const char* s : kSafePool) {
            if (std::strcmp(emo, s) == 0) return true;
        }
        return false;
    };

    FaceControlInput idle_in{};
    idle_in.activity_phase = ActivityPhase::kIdle;
    idle_in.SetEmotion("neutral");

    // TC_P2_001: 8s pure idle never triggers idle show, preserves kIdleBreathe + gaze/blink
    {
        IdleAutonomyController ctrl;
        for (int i = 0; i < 200; ++i) {
            const IdleAutonomyOutput out = ctrl.Step(idle_in, 40);
            assert(out.autonomy_active);
            assert(out.idle_show_emotion == nullptr);
            assert(out.body.gesture == BodyGesture::kIdleBreathe);
        }
    }

    // TC_P2_002: Triggers within [18s, 28s], lasts [3.5s, 4.5s], recovers to nullptr
    {
        IdleAutonomyController ctrl;
        int trigger_ms = -1;
        int end_ms = -1;
        const char* active_emo = nullptr;
        for (int t_ms = 20; t_ms <= 35000; t_ms += 20) {
            const IdleAutonomyOutput out = ctrl.Step(idle_in, 20);
            if (trigger_ms < 0 && out.idle_show_emotion != nullptr) {
                trigger_ms = t_ms;
                active_emo = out.idle_show_emotion;
                assert(in_safe_pool(active_emo));
            } else if (trigger_ms >= 0 && end_ms < 0) {
                if (out.idle_show_emotion == nullptr) {
                    end_ms = t_ms;
                    break;
                }
                assert(std::strcmp(out.idle_show_emotion, active_emo) == 0);
            }
        }
        assert(trigger_ms >= 18000 && trigger_ms <= 28000);
        const int dur_ms = end_ms - trigger_ms;
        assert(dur_ms >= 3500 && dur_ms <= 4500);
    }

    // TC_P2_003: 12 consecutive shows -> safe pool only, no adjacent repeat, dual-instance deterministic
    {
        IdleAutonomyController c1;
        IdleAutonomyController c2;
        std::vector<std::string> seq1;
        std::vector<std::string> seq2;
        bool prev_active = false;
        for (int step = 0; step < 12000 && seq1.size() < 12; ++step) {
            const IdleAutonomyOutput o1 = c1.Step(idle_in, 40);
            const IdleAutonomyOutput o2 = c2.Step(idle_in, 40);
            assert((o1.idle_show_emotion == nullptr) == (o2.idle_show_emotion == nullptr));
            if (o1.idle_show_emotion != nullptr) {
                assert(std::strcmp(o1.idle_show_emotion, o2.idle_show_emotion) == 0);
                assert(in_safe_pool(o1.idle_show_emotion));
                assert(std::strcmp(o1.idle_show_emotion, "angry") != 0);
                assert(std::strcmp(o1.idle_show_emotion, "crying") != 0);
                assert(std::strcmp(o1.idle_show_emotion, "shocked") != 0);
                assert(std::strcmp(o1.idle_show_emotion, "sad") != 0);
                if (!prev_active) {
                    if (!seq1.empty()) {
                        assert(seq1.back() != o1.idle_show_emotion);
                    }
                    seq1.emplace_back(o1.idle_show_emotion);
                    seq2.emplace_back(o2.idle_show_emotion);
                }
                prev_active = true;
            } else {
                prev_active = false;
            }
        }
        assert(seq1.size() == 12);
        assert(seq1 == seq2);

        // Reset() reproduces exact same sequence from the start
        c1.Reset();
        std::string first_after_reset;
        for (int step = 0; step < 800; ++step) {
            const IdleAutonomyOutput o = c1.Step(idle_in, 40);
            if (o.idle_show_emotion != nullptr) {
                first_after_reset = o.idle_show_emotion;
                break;
            }
        }
        assert(first_after_reset == seq1[0]);
    }

    // TC_P2_004: 1-frame interrupt clears idle_show_emotion and resets wait timer across all triggers
    {
        auto make_interrupt_cases = [&idle_in]() {
            std::vector<FaceControlInput> cases;
            {
                FaceControlInput c = idle_in;
                c.activity_phase = ActivityPhase::kListening;
                cases.push_back(c);
            }
            {
                FaceControlInput c = idle_in;
                c.activity_phase = ActivityPhase::kSpeaking;
                c.mouth_rms_enabled = true;
                c.speech_rms = 0.6f;
                cases.push_back(c);
            }
            {
                FaceControlInput c = idle_in;
                c.look_active = true;
                c.look_x = 0.7f;
                cases.push_back(c);
            }
            {
                FaceControlInput c = idle_in;
                c.interaction_event = InteractionEvent::kPetSwipe;
                c.interaction_seq = 1;
                c.SetEmotion("embarrassed");
                cases.push_back(c);
            }
            {
                FaceControlInput c = idle_in;
                c.activity_phase = ActivityPhase::kSleepy;
                c.SetEmotion("sleepy");
                c.dim_backlight = true;
                cases.push_back(c);
            }
            {
                FaceControlInput c = idle_in;
                c.activity_phase = ActivityPhase::kMuted;
                cases.push_back(c);
            }
            {
                FaceControlInput c = idle_in;
                c.activity_phase = ActivityPhase::kMeeting;
                cases.push_back(c);
            }
            {
                FaceControlInput c = idle_in;
                c.dim_backlight = true;
                cases.push_back(c);
            }
            {
                FaceControlInput c = idle_in;
                c.face_paused = true;
                cases.push_back(c);
            }
            {
                FaceControlInput c = idle_in;
                c.screen_off = true;
                cases.push_back(c);
            }
            return cases;
        };

        for (const FaceControlInput& interrupt_in : make_interrupt_cases()) {
            IdleAutonomyController ctrl;
            auto v6 = CreateV6FaceRenderer();
            std::vector<uint16_t> fb(320 * 240, 0);
            v6->ApplyControl(idle_in);

            // Advance until idle show is 1.5s in progress
            int show_elapsed_ms = -1;
            for (int step = 0; step < 800; ++step) {
                const IdleAutonomyOutput out = ctrl.Step(idle_in, 40);
                v6->ApplyControl(idle_in);
                v6->StepAndRender(40, fb.data(), 320, 240, nullptr);
                if (out.idle_show_emotion != nullptr) {
                    show_elapsed_ms = (show_elapsed_ms < 0) ? 40 : (show_elapsed_ms + 40);
                    if (show_elapsed_ms >= 1500) {
                        break;
                    }
                }
            }
            assert(show_elapsed_ms >= 1500);

            // Interrupt in 1 frame
            const IdleAutonomyOutput int_out = ctrl.Step(interrupt_in, 16);
            assert(int_out.idle_show_emotion == nullptr);
            assert(!int_out.autonomy_active);

            v6->ApplyControl(interrupt_in);
            BodyMotionDirective dir{};
            v6->StepAndRender(16, fb.data(), 320, 240, &dir);
            if (interrupt_in.activity_phase == ActivityPhase::kMuted ||
                interrupt_in.activity_phase == ActivityPhase::kMeeting ||
                interrupt_in.face_paused || interrupt_in.screen_off) {
                assert(!dir.active && dir.gesture == BodyGesture::kFrozen);
            } else {
                // Settle 300ms and verify V6 smoothly completes transition without getting stuck
                for (int k = 0; k < 20; ++k) {
                    v6->StepAndRender(16, fb.data(), 320, 240, &dir);
                }
                assert(dir.active);
            }

            // Returning to kIdle + neutral must have reset wait timer (no re-trigger within 8s)
            for (int k = 0; k < 200; ++k) {
                const IdleAutonomyOutput back = ctrl.Step(idle_in, 40);
                assert(back.idle_show_emotion == nullptr);
            }
        }
    }
}

}  // namespace

int main() {
    TestActivityPhaseTruthTable();
    TestInteractionEventEdgeAndSequence();
    TestPluggableFaceRendererAndBodySink();
    TestResolveEmotionCanonical();
    TestIdleAutonomyAndBodySafety();
    TestV6FaceRendererAdapterContract();
    TestEmotionRegistryContract();
    TestFaceCanvasFrameIntervalSeam();
    TestHostV6MigrationSeam();
    TestPhase2IdleShowContracts();
    std::printf("test_m5_expression_decoupling: ALL PASSED\n");
    return 0;
}
