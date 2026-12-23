#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "device_state.h"
#include "display/presentation_store.h"
#include "session_arbiter.h"

namespace {

// M5-COMP-01: P0 face_down_muted beats active CONVERSATION(SPEAKING, "happy").
void TestComposeP0FaceDownWinsOverSpeaking() {
    PresentationInputs in{};
    in.mode = DeviceMode::kConversation;
    in.device_state = kDeviceStateSpeaking;
    in.conversation_emotion = "happy";
    in.subtitle = "你好世界";
    in.face_down_muted = true;

    const RenderState rs = ComposeRenderState(in, 1000);
    assert(rs.screen_off);
    assert(rs.face_paused);
    assert(rs.mute_speaker);
    assert(!rs.mouth_rms_enabled);
    assert(!rs.show_top_chrome);
    assert(!rs.show_subtitle);
    assert(!rs.show_alert_bar);
}

// M5-COMP-02: P1 MEETING_RECORDING keeps meeting overlay visible and suppresses notification bar.
void TestComposeP1MeetingWinsOverNotification() {
    PresentationInputs in{};
    in.mode = DeviceMode::kMeetingRecording;
    in.device_state = kDeviceStateIdle;
    in.notification_active = true;
    in.notification_audio_playing = true;
    in.notification_title = "反重力任务完成了";
    in.notification_subtitle = "请查收结果";

    const RenderState rs = ComposeRenderState(in, 2000);
    assert(rs.show_meeting_overlay);
    assert(!rs.show_alert_bar);
    assert(rs.face_paused);
    assert(!rs.mouth_rms_enabled);
    assert(!rs.show_top_chrome);
}

// M5-COMP-03: P2 CONVERSATION(THINKING) locks emotion="thinking" & closed mouth, beats ALS dark.
void TestComposeP2ThinkingWinsOverAlsDark() {
    PresentationInputs in{};
    in.mode = DeviceMode::kConversation;
    in.device_state = kDeviceStateThinking;
    in.conversation_emotion = "happy";
    in.als_dark_sleep = true;
    in.power_save_sleep = true;

    const RenderState rs = ComposeRenderState(in, 3000);
    assert(rs.emotion == "thinking");
    assert(!rs.mouth_rms_enabled);
    assert(!rs.dim_backlight);
    assert(rs.show_top_chrome);
}

// M5-COMP-04: P2 CONVERSATION(SPEAKING) keeps cue emotion + RMS mouth, blocks BMI270 double-tap.
void TestComposeP2SpeakingWinsOverSensorReaction() {
    PresentationInputs in{};
    in.mode = DeviceMode::kConversation;
    in.device_state = kDeviceStateSpeaking;
    in.conversation_emotion = "happy";
    in.subtitle = "今天天气很好";
    in.sensor_reaction_emotion = "confused";
    in.sensor_reaction_expires_at_ms = 5000;

    const RenderState rs = ComposeRenderState(in, 3500);
    assert(rs.emotion == "happy");
    assert(rs.mouth_rms_enabled);
    assert(rs.show_subtitle);
    assert(rs.subtitle == "今天天气很好");
}

// M5-COMP-05: P4 sensor reaction wins over P5 ALS dark at t=0, and auto-falls back at t+1001ms.
void TestComposeP4ReactionExpiresIntoP5Sleep() {
    PresentationInputs in{};
    in.mode = DeviceMode::kConversation;
    in.device_state = kDeviceStateIdle;
    in.als_dark_sleep = true;
    in.sensor_reaction_emotion = "happy";
    in.sensor_reaction_expires_at_ms = 11000;  // 1000ms remaining from t0=10000

    const int64_t t0 = 10000;
    const RenderState rs_active = ComposeRenderState(in, t0);
    assert(rs_active.emotion == "happy");
    assert(!rs_active.dim_backlight);
    assert(!rs_active.mouth_rms_enabled);

    const RenderState rs_expired = ComposeRenderState(in, t0 + 1001);
    assert(rs_expired.emotion == "sleepy");
    assert(rs_expired.dim_backlight);
    assert(!rs_expired.mouth_rms_enabled);

    // Also verify PresentationStore::Tick triggers observer on expiry fallback.
    PresentationStore store;
    std::vector<RenderState> emitted;
    store.SetObserver([&emitted](const RenderState& s) { emitted.push_back(s); });
    store.SetModeAndState(DeviceMode::kConversation, kDeviceStateIdle, t0);
    store.SetAlsDarkSleep(true, t0);
    store.SetSensorReaction("happy", t0 + 1000, t0);
    assert(!emitted.empty());
    assert(emitted.back().emotion == "happy");
    assert(!emitted.back().dim_backlight);

    store.Tick(t0 + 1001);
    assert(emitted.back().emotion == "sleepy");
    assert(emitted.back().dim_backlight);
}

struct TraceEvent {
    DeviceMode mode;
    std::string action;
    int seq;
};

class RecordingMode final : public ISessionMode {
public:
    RecordingMode(DeviceMode mode, std::vector<TraceEvent>& trace, int& seq_counter,
                  SessionArbiter* reentrant_arbiter = nullptr,
                  DeviceMode reentrant_target = DeviceMode::kNotification)
        : mode_(mode),
          trace_(trace),
          seq_counter_(seq_counter),
          reentrant_arbiter_(reentrant_arbiter),
          reentrant_target_(reentrant_target) {}

    DeviceMode mode() const override { return mode_; }

    void OnEnter() override {
        trace_.push_back({mode_, "enter", ++seq_counter_});
        if (reentrant_arbiter_ != nullptr) {
            reentrant_enter_result_ = reentrant_arbiter_->SwitchTo(reentrant_target_);
        }
    }

    void OnExit() override {
        trace_.push_back({mode_, "exit", ++seq_counter_});
        if (reentrant_arbiter_ != nullptr) {
            reentrant_exit_result_ = reentrant_arbiter_->SwitchTo(reentrant_target_);
        }
    }

    bool reentrant_exit_result() const { return reentrant_exit_result_; }
    bool reentrant_enter_result() const { return reentrant_enter_result_; }

private:
    DeviceMode mode_;
    std::vector<TraceEvent>& trace_;
    int& seq_counter_;
    SessionArbiter* reentrant_arbiter_ = nullptr;
    DeviceMode reentrant_target_ = DeviceMode::kNotification;
    bool reentrant_exit_result_ = true;
    bool reentrant_enter_result_ = true;
};

// M5-ARB-01: CONVERSATION -> MEETING_RECORDING strictly calls OnExit() (#1) then OnEnter() (#2),
// and rejects any re-entrant SwitchTo() during the transition.
void TestArbiterOrderedExitThenEnterAndNonReentrant() {
    std::vector<TraceEvent> trace;
    int seq = 0;
    SessionArbiter arbiter(DeviceMode::kConversation);

    RecordingMode conv_mode(DeviceMode::kConversation, trace, seq, &arbiter,
                            DeviceMode::kNotification);
    RecordingMode meet_mode(DeviceMode::kMeetingRecording, trace, seq, &arbiter,
                            DeviceMode::kConversation);
    RecordingMode notify_mode(DeviceMode::kNotification, trace, seq);

    arbiter.RegisterMode(&conv_mode);
    arbiter.RegisterMode(&meet_mode);
    arbiter.RegisterMode(&notify_mode);

    assert(arbiter.SwitchTo(DeviceMode::kMeetingRecording));
    assert(arbiter.current_mode() == DeviceMode::kMeetingRecording);
    assert(trace.size() == 2);
    assert(trace[0].mode == DeviceMode::kConversation && trace[0].action == "exit" &&
           trace[0].seq == 1);
    assert(trace[1].mode == DeviceMode::kMeetingRecording && trace[1].action == "enter" &&
           trace[1].seq == 2);
    assert(!conv_mode.reentrant_exit_result());
    assert(!meet_mode.reentrant_enter_result());
}

// M5-ARB-02: MEETING_RECORDING rejects SwitchTo(kNotification) and keeps mode without OnExit().
void TestArbiterMeetingRejectsNotification() {
    std::vector<TraceEvent> trace;
    int seq = 0;
    SessionArbiter arbiter(DeviceMode::kConversation);

    RecordingMode conv_mode(DeviceMode::kConversation, trace, seq);
    RecordingMode meet_mode(DeviceMode::kMeetingRecording, trace, seq);
    RecordingMode notify_mode(DeviceMode::kNotification, trace, seq);

    arbiter.RegisterMode(&conv_mode);
    arbiter.RegisterMode(&meet_mode);
    arbiter.RegisterMode(&notify_mode);

    assert(arbiter.SwitchTo(DeviceMode::kMeetingRecording));
    trace.clear();

    assert(!arbiter.SwitchTo(DeviceMode::kNotification));
    assert(arbiter.current_mode() == DeviceMode::kMeetingRecording);
    assert(trace.empty());

    assert(!arbiter.SwitchTo(DeviceMode::kConversation));
    assert(arbiter.current_mode() == DeviceMode::kMeetingRecording);
    assert(trace.empty());

    // Explicit exit via ForceSwitchTo restores kConversation cleanly in OnExit -> OnEnter order.
    assert(arbiter.ForceSwitchTo(DeviceMode::kConversation));
    assert(arbiter.current_mode() == DeviceMode::kConversation);
    assert(trace.size() == 2);
    assert(trace[0].mode == DeviceMode::kMeetingRecording && trace[0].action == "exit");
    assert(trace[1].mode == DeviceMode::kConversation && trace[1].action == "enter");
}

// M5-DIRTY-06: Clearing system alert reveals P2 cue, and a 4s top_toast_text during Speaking
// survives intermediate ticks without interrupting Speaking and clears at t+4001ms.
void TestAlertClearAndConversationTopToast() {
    PresentationStore store;
    int64_t t = 10000;
    store.SetModeAndState(DeviceMode::kConversation, kDeviceStateSpeaking, t);
    store.SetStatusText("说话中...", t);
    store.SetSystemAlert(true, "连接失败", "请检查网络", "sad", t);

    RenderState s1 = store.GetRenderState();
    assert(s1.status_text == "连接失败");
    assert(s1.subtitle == "请检查网络");
    assert(!s1.mouth_rms_enabled);

    store.SetSystemAlert(false, "", "", "", t + 10);
    store.SetConversationCue("happy", "你好", t + 20);
    RenderState s2 = store.GetRenderState();
    assert(s2.emotion == "happy");
    assert(s2.subtitle == "你好");
    assert(s2.show_subtitle);
    assert(s2.mouth_rms_enabled);
    assert(s2.status_text == "说话中...");

    store.SetTopToast("通知: 任务完成", t + 20 + 4000, t + 20);
    store.Tick(t + 20 + 2000);
    RenderState s3 = store.GetRenderState();
    assert(s3.mouth_rms_enabled);
    assert(s3.subtitle == "你好");
    assert(s3.top_toast_text == "通知: 任务完成");

    store.Tick(t + 20 + 4001);
    RenderState s4 = store.GetRenderState();
    assert(s4.mouth_rms_enabled);
    assert(s4.top_toast_text.empty());
    assert(s4.status_text == "说话中...");
}

}  // namespace

int main() {
    TestComposeP0FaceDownWinsOverSpeaking();
    TestComposeP1MeetingWinsOverNotification();
    TestComposeP2ThinkingWinsOverAlsDark();
    TestComposeP2SpeakingWinsOverSensorReaction();
    TestComposeP4ReactionExpiresIntoP5Sleep();
    TestArbiterOrderedExitThenEnterAndNonReentrant();
    TestArbiterMeetingRejectsNotification();
    TestAlertClearAndConversationTopToast();
    std::printf("test_m5_presentation_arbiter: ALL PASSED\n");
    return 0;
}
