#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "device_state.h"
#include "device_state_machine.h"
#include "turn_sync_controller.h"

namespace {

struct RecordedAck {
    uint32_t turn_id = 0;
    std::string event;
    uint32_t played_ms = 0;
    uint32_t last_cue_id = 0;
};

struct RecordedCue {
    uint32_t turn_id = 0;
    uint32_t cue_id = 0;
    std::string text;
    std::string emotion;
};

struct TestHarness {
    DeviceStateMachine sm;
    bool playback_idle = true;
    int reset_decoder_count = 0;
    std::vector<RecordedAck> acks;
    std::vector<RecordedCue> presented_cues;
    std::vector<std::string> logs;
    TurnSyncController controller;

    TestHarness()
        : controller(TurnSyncCallbacks{
              .on_state_transition =
                  [this](DeviceState target) { assert(sm.TransitionTo(target)); },
              .on_send_turn_ack =
                  [this](uint32_t turn_id, const std::string& event, uint32_t played_ms,
                         uint32_t last_cue_id) {
                      acks.push_back({turn_id, event, played_ms, last_cue_id});
                  },
              .on_present_cue =
                  [this](const TurnCueEntry& cue) {
                      presented_cues.push_back(
                          {cue.turn_id, cue.cue_id, cue.text, cue.emotion});
                  },
              .on_stt_final = {},
              .on_reset_decoder = [this]() { ++reset_decoder_count; },
              .is_playback_idle = [this]() { return playback_idle; },
              .on_log = [this](const std::string& line) { logs.push_back(line); },
          }) {}

    void AdvanceToListening() {
        assert(sm.TransitionTo(kDeviceStateStarting));
        assert(sm.TransitionTo(kDeviceStateActivating));
        assert(sm.TransitionTo(kDeviceStateIdle));
        assert(sm.TransitionTo(kDeviceStateConnecting));
        assert(sm.TransitionTo(kDeviceStateListening));
    }
};

// M5-V2-01: DeviceStateMachine supports Thinking transitions and GetStateName("thinking").
void TestDeviceStateMachineThinking() {
    assert(std::string(DeviceStateMachine::GetStateName(kDeviceStateThinking)) == "thinking");

    {
        DeviceStateMachine sm;
        assert(sm.TransitionTo(kDeviceStateStarting));
        assert(sm.TransitionTo(kDeviceStateActivating));
        assert(sm.TransitionTo(kDeviceStateIdle));
        assert(sm.TransitionTo(kDeviceStateConnecting));
        assert(sm.TransitionTo(kDeviceStateListening));
        assert(sm.TransitionTo(kDeviceStateThinking));
        assert(sm.GetState() == kDeviceStateThinking);
        assert(sm.TransitionTo(kDeviceStateSpeaking));
        assert(sm.GetState() == kDeviceStateSpeaking);
        assert(sm.TransitionTo(kDeviceStateListening));
        assert(sm.GetState() == kDeviceStateListening);
    }

    {
        DeviceStateMachine sm;
        assert(sm.TransitionTo(kDeviceStateStarting));
        assert(sm.TransitionTo(kDeviceStateActivating));
        assert(sm.TransitionTo(kDeviceStateIdle));
        assert(sm.TransitionTo(kDeviceStateConnecting));
        assert(sm.TransitionTo(kDeviceStateListening));
        assert(sm.TransitionTo(kDeviceStateThinking));
        assert(sm.TransitionTo(kDeviceStateIdle));
        assert(sm.GetState() == kDeviceStateIdle);
    }
}

// M5-V2-02: Full TurnSyncController cycle from thinking -> cue (deferred) -> playback_started ->
// cue_activated -> audio_end + drain -> playback_done -> listening.
void TestTurnSyncFullCycle() {
    TestHarness h;
    h.AdvanceToListening();

    assert(h.controller.OnTurnState(1, "thinking", 100));
    assert(h.sm.GetState() == kDeviceStateThinking);
    assert(h.controller.active_turn_id() == 1);

    // turn.cue must buffer into CueTable without touching screen before audio frame plays.
    assert(h.controller.OnTurnCue({1, 1, "你好", "happy", {}, 0}));
    assert(h.presented_cues.empty());
    assert(h.acks.empty());
    assert(h.sm.GetState() == kDeviceStateThinking);

    uint32_t pkt_turn = 0;
    uint32_t pkt_cue = 0;
    assert(h.controller.PrepareIncomingAudioPacket(pkt_turn, pkt_cue));
    assert(pkt_turn == 1 && pkt_cue == 1);

    // First audio frame triggers playback_started + Speaking + cue presentation.
    h.playback_idle = false;
    h.controller.OnFirstAudioFramePlayed(pkt_turn, pkt_cue, 150);
    assert(h.sm.GetState() == kDeviceStateSpeaking);
    assert(h.acks.size() == 1);
    assert(h.acks[0].turn_id == 1 && h.acks[0].event == "playback_started");
    assert(h.acks[0].played_ms == 0 && h.acks[0].last_cue_id == 1);

    h.controller.OnCueActivated(pkt_turn, pkt_cue, 150);
    assert(h.presented_cues.size() == 1);
    assert(h.presented_cues[0].text == "你好");
    assert(h.presented_cues[0].emotion == "happy");

    // turn.audio_end arrives before queue drains: must wait for playback_idle.
    assert(h.controller.OnTurnAudioEnd(1, "listening", 300));
    assert(h.acks.size() == 1);
    assert(h.sm.GetState() == kDeviceStateSpeaking);

    // Queue drains -> playback_done + transition to listening.
    h.playback_idle = true;
    h.controller.OnPlaybackDrained(450);
    assert(h.acks.size() == 2);
    assert(h.acks[1].turn_id == 1 && h.acks[1].event == "playback_done");
    assert(h.acks[1].played_ms == 300 && h.acks[1].last_cue_id == 1);
    assert(h.sm.GetState() == kDeviceStateListening);

    assert(h.logs.size() == 3);
    assert(h.logs[0] == "[SYNC turn=1 cue=1 evt=playback_started ts_ms=150]");
    assert(h.logs[1] == "[SYNC turn=1 cue=1 evt=cue_activated ts_ms=150]");
    assert(h.logs[2] == "[SYNC turn=1 cue=1 evt=playback_done ts_ms=450]");
}

// M5-V2-03: Abort emits aborted ack and drops all late packets/cues/audio_end for turn_id <= 1.
void TestTurnSyncAbortDropsLateTurnPackets() {
    TestHarness h;
    h.AdvanceToListening();

    assert(h.controller.OnTurnState(1, "thinking", 100));
    assert(h.controller.OnTurnCue({1, 1, "第一句", "happy", {}, 0}));
    h.playback_idle = false;
    h.controller.OnFirstAudioFramePlayed(1, 1, 150);
    h.controller.OnCueActivated(1, 1, 150);
    assert(h.sm.GetState() == kDeviceStateSpeaking);
    assert(h.presented_cues.size() == 1);

    const uint32_t aborted = h.controller.OnAbort(300, kDeviceStateIdle);
    assert(aborted == 1);
    assert(h.reset_decoder_count == 1);
    assert(h.sm.GetState() == kDeviceStateIdle);
    assert(h.acks.size() == 2);
    assert(h.acks[1].turn_id == 1 && h.acks[1].event == "aborted");
    assert(h.acks[1].played_ms == 150 && h.acks[1].last_cue_id == 1);

    // Late turn 1 cue, audio frame, and audio_end must all be dropped.
    assert(!h.controller.OnTurnCue({1, 2, "迟到句", "angry", {}, 0}));
    uint32_t pkt_turn = 0;
    uint32_t pkt_cue = 0;
    assert(!h.controller.PrepareIncomingAudioPacket(pkt_turn, pkt_cue));
    assert(!h.controller.OnTurnAudioEnd(1, "listening", 350));

    h.playback_idle = true;
    h.controller.OnPlaybackDrained(360);
    assert(h.sm.GetState() == kDeviceStateIdle);
    assert(h.presented_cues.size() == 1);
    assert(h.acks.size() == 2);
}

// M5-V2-04: After turn 1 abort, turn 2 cleanly takes over and completes full cycle.
void TestTurnSyncTurn2TakeoverAfterAbort() {
    TestHarness h;
    h.AdvanceToListening();

    assert(h.controller.OnTurnState(1, "thinking", 100));
    assert(h.controller.OnTurnCue({1, 1, "旧回合", "happy", {}, 0}));
    h.playback_idle = false;
    h.controller.OnFirstAudioFramePlayed(1, 1, 150);
    h.controller.OnCueActivated(1, 1, 150);
    h.controller.OnAbort(250, kDeviceStateIdle);

    // Server starts turn 2.
    assert(h.controller.OnTurnState(2, "thinking", 500));
    assert(h.controller.active_turn_id() == 2);
    assert(h.sm.GetState() == kDeviceStateThinking);

    assert(h.controller.OnTurnCue({2, 1, "新回合", "cool", {}, 0}));
    assert(h.presented_cues.size() == 1);

    uint32_t pkt_turn = 0;
    uint32_t pkt_cue = 0;
    assert(h.controller.PrepareIncomingAudioPacket(pkt_turn, pkt_cue));
    assert(pkt_turn == 2 && pkt_cue == 1);

    h.controller.OnFirstAudioFramePlayed(pkt_turn, pkt_cue, 550);
    assert(h.sm.GetState() == kDeviceStateSpeaking);
    h.controller.OnCueActivated(pkt_turn, pkt_cue, 550);
    assert(h.presented_cues.size() == 2);
    assert(h.presented_cues[1].turn_id == 2);
    assert(h.presented_cues[1].text == "新回合");
    assert(h.presented_cues[1].emotion == "cool");

    // If queue is already idle when audio_end arrives, TurnSyncController completes immediately.
    h.playback_idle = true;
    assert(h.controller.OnTurnAudioEnd(2, "listening", 700));
    assert(h.sm.GetState() == kDeviceStateListening);
    assert(h.acks.size() == 4);
    assert(h.acks[2].turn_id == 2 && h.acks[2].event == "playback_started");
    assert(h.acks[3].turn_id == 2 && h.acks[3].event == "playback_done");
    assert(h.acks[3].played_ms == 150 && h.acks[3].last_cue_id == 1);
}

// Additional V2 coverage: stt.final filtering + multi-cue transition + next_state="idle".
void TestSttFinalAndMultiCueToIdle() {
    std::vector<std::string> stt_texts;
    DeviceStateMachine sm;
    assert(sm.TransitionTo(kDeviceStateStarting));
    assert(sm.TransitionTo(kDeviceStateActivating));
    assert(sm.TransitionTo(kDeviceStateIdle));
    assert(sm.TransitionTo(kDeviceStateConnecting));
    assert(sm.TransitionTo(kDeviceStateListening));

    bool playback_idle = false;
    std::vector<RecordedAck> acks;
    std::vector<RecordedCue> cues;

    TurnSyncController ctrl(TurnSyncCallbacks{
        .on_state_transition = [&sm](DeviceState target) { assert(sm.TransitionTo(target)); },
        .on_send_turn_ack =
            [&acks](uint32_t turn_id, const std::string& event, uint32_t played_ms,
                    uint32_t last_cue_id) {
                acks.push_back({turn_id, event, played_ms, last_cue_id});
            },
        .on_present_cue =
            [&cues](const TurnCueEntry& cue) {
                cues.push_back({cue.turn_id, cue.cue_id, cue.text, cue.emotion});
            },
        .on_stt_final =
            [&stt_texts](const std::string& text, std::vector<TextGlyph>, uint8_t) {
                stt_texts.push_back(text);
            },
        .on_reset_decoder = {},
        .is_playback_idle = [&playback_idle]() { return playback_idle; },
        .on_log = {},
    });

    assert(ctrl.OnSttFinal(1, "打开台灯", {}, 0));
    assert(stt_texts.size() == 1 && stt_texts[0] == "打开台灯");
    assert(ctrl.OnTurnState(1, "thinking", 100));
    assert(ctrl.OnTurnCue({1, 1, "好的。", "happy", {}, 0}));
    assert(ctrl.OnTurnCue({1, 2, "已打开。", "confident", {}, 0}));
    assert(cues.empty());

    ctrl.OnFirstAudioFramePlayed(1, 1, 120);
    ctrl.OnCueActivated(1, 1, 120);
    // Repeated frame for cue 1 must not re-present.
    ctrl.OnCueActivated(1, 1, 140);
    assert(cues.size() == 1 && cues[0].cue_id == 1);

    ctrl.OnCueActivated(1, 2, 200);
    assert(cues.size() == 2 && cues[1].cue_id == 2 && cues[1].emotion == "confident");

    assert(ctrl.OnTurnAudioEnd(1, "idle", 250));
    playback_idle = true;
    ctrl.OnPlaybackDrained(320);
    assert(sm.GetState() == kDeviceStateIdle);
    assert(acks.size() == 2);
    assert(acks[1].event == "playback_done" && acks[1].last_cue_id == 2 &&
           acks[1].played_ms == 200);

    // Late stt.final for completed/smaller turn_id after turn 2 starts must be dropped.
    assert(ctrl.OnTurnState(2, "thinking", 400));
    assert(!ctrl.OnSttFinal(1, "旧识别", {}, 0));
    assert(stt_texts.size() == 1);
}

// Regression: ultra-short single-frame reply serialized on main loop:
// OnFirstAudioFramePlayed -> OnCueActivated -> OnTurnAudioEnd (queue already drained).
void TestSingleFrameShortReplyEventOrdering() {
    TestHarness h;
    h.AdvanceToListening();

    assert(h.controller.OnTurnState(1, "thinking", 900));
    assert(h.controller.OnTurnCue({1, 1, "好的", "happy", {}, 0}));
    assert(h.presented_cues.empty());

    // Single frame played and already drained by the time scheduled tasks run in order.
    h.playback_idle = true;
    h.controller.OnFirstAudioFramePlayed(1, 1, 1000);
    h.controller.OnCueActivated(1, 1, 1000);
    assert(h.controller.OnTurnAudioEnd(1, "listening", 1040));

    assert(h.presented_cues.size() == 1);
    assert(h.presented_cues[0].turn_id == 1 && h.presented_cues[0].cue_id == 1);
    assert(h.presented_cues[0].text == "好的" && h.presented_cues[0].emotion == "happy");

    assert(h.acks.size() == 2);
    assert(h.acks[0].turn_id == 1 && h.acks[0].event == "playback_started" &&
           h.acks[0].played_ms == 0 && h.acks[0].last_cue_id == 1);
    assert(h.acks[1].turn_id == 1 && h.acks[1].event == "playback_done" &&
           h.acks[1].played_ms == 40 && h.acks[1].last_cue_id == 1);

    assert(h.sm.GetState() == kDeviceStateListening);
    assert(h.logs.size() == 3);
    assert(h.logs[0] == "[SYNC turn=1 cue=1 evt=playback_started ts_ms=1000]");
    assert(h.logs[1] == "[SYNC turn=1 cue=1 evt=cue_activated ts_ms=1000]");
    assert(h.logs[2] == "[SYNC turn=1 cue=1 evt=playback_done ts_ms=1040]");
}

}  // namespace

int main() {
    TestDeviceStateMachineThinking();
    TestTurnSyncFullCycle();
    TestTurnSyncAbortDropsLateTurnPackets();
    TestTurnSyncTurn2TakeoverAfterAbort();
    TestSttFinalAndMultiCueToIdle();
    TestSingleFrameShortReplyEventOrdering();
    std::printf("test_m5_turn_sync: ALL PASSED\n");
    return 0;
}
