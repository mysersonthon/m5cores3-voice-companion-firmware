#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "audio/turn_cue_table.h"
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

struct RecordedAbort {
    uint32_t turn_id = 0;
    uint32_t played_ms = 0;
};

struct DirtySyncHarness {
    DeviceStateMachine sm;
    bool playback_idle = true;
    bool voice_processing_enabled = false;
    bool wake_word_enabled = true;
    int reset_decoder_count = 0;
    int send_start_listening_count = 0;
    int thinking_heartbeat_count = 0;
    int popup_sound_count = 0;
    std::vector<RecordedAck> acks;
    std::vector<RecordedAbort> aborts;
    std::vector<TurnCueEntry> presented_cues;
    TurnSyncController ctrl;

    DirtySyncHarness()
        : ctrl(TurnSyncCallbacks{
              .on_state_transition =
                  [this](DeviceState target) {
                      assert(sm.TransitionTo(target));
                      if (target == kDeviceStateThinking || target == kDeviceStateSpeaking) {
                          voice_processing_enabled = false;
                          wake_word_enabled = false;
                      } else if (target == kDeviceStateIdle) {
                          voice_processing_enabled = false;
                          wake_word_enabled = true;
                          ctrl.CancelEchoGuard();
                      }
                      if (target != kDeviceStateConnecting) {
                          ctrl.CancelWakeTimeout();
                      }
                  },
              .on_send_turn_ack =
                  [this](uint32_t turn_id, const std::string& event, uint32_t played_ms,
                         uint32_t last_cue_id) {
                      acks.push_back({turn_id, event, played_ms, last_cue_id});
                  },
              .on_present_cue =
                  [this](const TurnCueEntry& cue) { presented_cues.push_back(cue); },
              .on_stt_final = {},
              .on_reset_decoder = [this]() { ++reset_decoder_count; },
              .is_playback_idle = [this]() { return playback_idle; },
              .on_log = {},
              .on_thinking_heartbeat = [this]() { ++thinking_heartbeat_count; },
              .on_start_listening =
                  [this]() {
                      ++send_start_listening_count;
                      voice_processing_enabled = true;
                      wake_word_enabled = false;
                  },
              .on_play_popup = [this]() { ++popup_sound_count; },
              .on_send_abort =
                  [this](uint32_t turn_id, uint32_t played_ms) {
                      aborts.push_back({turn_id, played_ms});
                  },
              .on_arm_timer = {},
          }) {}

    void BootToIdle() {
        assert(sm.TransitionTo(kDeviceStateStarting));
        assert(sm.TransitionTo(kDeviceStateActivating));
        assert(sm.TransitionTo(kDeviceStateIdle));
        ctrl.ActivateV2();
    }

    void AdvanceToListening(int64_t now_ms = 100) {
        BootToIdle();
        assert(sm.TransitionTo(kDeviceStateConnecting));
        assert(sm.TransitionTo(kDeviceStateListening));
        (void)now_ms;
    }
};

// M5-DIRTY-01: Wake greeting stays in Connecting (0 ResetDecoder, 0 listen(start)),
// first audio -> Speaking, drained -> Listening, and exactly 1 listen(start) after 120ms guard.
void TestWakeGreetingNoClipAndSingleListenStart() {
    DirtySyncHarness h;
    h.BootToIdle();

    assert(h.sm.TransitionTo(kDeviceStateConnecting));
    h.ctrl.OnWakeDetectedSent(1000);
    h.ctrl.Tick(1100);
    assert(h.reset_decoder_count == 0);
    assert(h.send_start_listening_count == 0);
    assert(h.sm.GetState() == kDeviceStateConnecting);

    // 200ms later server sends wake greeting cue + 3 frames + audio_end
    assert(h.ctrl.OnTurnCue({1, 1, "在呢！", "happy", {}, 0, false, 4000}));
    uint32_t pt = 0, pc = 0;
    assert(h.ctrl.PrepareIncomingAudioPacket(pt, pc));
    assert(pt == 1 && pc == 1);

    h.playback_idle = false;
    h.ctrl.OnFirstAudioFramePlayed(1, 1, 1200);
    h.ctrl.OnCueActivated(1, 1, 1200);
    assert(h.sm.GetState() == kDeviceStateSpeaking);
    assert(h.presented_cues.size() == 1);
    assert(h.send_start_listening_count == 0);

    assert(h.ctrl.OnTurnAudioEnd(1, "listening", 1300));
    h.playback_idle = true;
    h.ctrl.OnPlaybackDrained(1400);
    assert(h.sm.GetState() == kDeviceStateListening);
    // Must NOT open mic immediately during 120ms echo guard
    assert(h.send_start_listening_count == 0);

    h.ctrl.Tick(1519);
    assert(h.send_start_listening_count == 0);
    h.ctrl.Tick(1520);
    assert(h.send_start_listening_count == 1);

    // Further ticks must not send duplicate listen(start)
    h.ctrl.Tick(2000);
    assert(h.send_start_listening_count == 1);
}

// M5-DIRTY-02: 3000ms wake timeout auto-recovers to Listening + popup + start_listening.
void TestWakeGreeting3sTimeoutRecovery() {
    DirtySyncHarness h;
    h.BootToIdle();

    assert(h.sm.TransitionTo(kDeviceStateConnecting));
    h.ctrl.OnWakeDetectedSent(1000);
    h.ctrl.Tick(3999);
    assert(h.sm.GetState() == kDeviceStateConnecting);
    assert(h.send_start_listening_count == 0);

    h.ctrl.Tick(4000);
    assert(h.sm.GetState() == kDeviceStateListening);
    assert(h.popup_sound_count == 1);
    assert(h.send_start_listening_count == 1);
}

// M5-DIRTY-03: 25s Thinking watchdog + independent 5s heartbeat renewal.
void TestThinking25sWatchdogAndHeartbeatRenewal() {
    // Part 1: silent 25000ms -> Listening
    {
        DirtySyncHarness h;
        h.AdvanceToListening();
        assert(h.ctrl.OnTurnState(1, "thinking", 1000));
        assert(h.sm.GetState() == kDeviceStateThinking);

        h.ctrl.Tick(25999);
        assert(h.sm.GetState() == kDeviceStateThinking);
        h.ctrl.Tick(26000);
        assert(h.sm.GetState() == kDeviceStateListening);
        assert(h.send_start_listening_count == 1);
    }

    // Part 2: 5s/10s/15s/20s/25s heartbeats renew watchdog; audio at 28s enters Speaking cleanly
    {
        DirtySyncHarness h;
        h.AdvanceToListening();
        assert(h.ctrl.OnTurnState(1, "thinking", 1000));
        for (int s : {5000, 10000, 15000, 20000, 25000}) {
            h.ctrl.Tick(1000 + s - 10);
            assert(h.sm.GetState() == kDeviceStateThinking);
            assert(h.ctrl.OnTurnState(1, "thinking", 1000 + s));
        }
        assert(h.thinking_heartbeat_count == 5);
        h.ctrl.Tick(28000);
        assert(h.sm.GetState() == kDeviceStateThinking);

        assert(h.ctrl.OnTurnCue({1, 1, "久等了", "neutral", {}, 0, false, 4000}));
        h.playback_idle = false;
        h.ctrl.OnFirstAudioFramePlayed(1, 1, 29000);
        assert(h.sm.GetState() == kDeviceStateSpeaking);
    }
}

// M5-DIRTY-04: 15s Speaking stall watchdog auto-recovers to Listening when idle.
void TestSpeaking15sStallRecovery() {
    DirtySyncHarness h;
    h.AdvanceToListening();

    assert(h.ctrl.OnTurnState(1, "thinking", 1000));
    assert(h.ctrl.OnTurnCue({1, 1, "半截话", "neutral", {}, 0, false, 4000}));
    h.playback_idle = false;
    h.ctrl.OnFirstAudioFramePlayed(1, 1, 2000);
    h.ctrl.OnAudioFramePlayed(2120);
    assert(h.sm.GetState() == kDeviceStateSpeaking);

    // Playback queue becomes idle without turn.audio_end
    h.playback_idle = true;
    h.ctrl.Tick(17119);
    assert(h.sm.GetState() == kDeviceStateSpeaking);
    h.ctrl.Tick(17120);
    assert(h.sm.GetState() == kDeviceStateListening);
    assert(h.send_start_listening_count == 1);
}

// M5-DIRTY-05: Wake word disabled in Thinking/Speaking; single tap interrupts seamlessly
// (0ms in Thinking, ResetDecoder + aborted(1200) + 150ms echo guard in Speaking, stale packets dropped).
void TestNoWakeInThinkingSpeakingAndSingleTapInterrupt() {
    // 1. Thinking -> tap -> 0ms Listening
    {
        DirtySyncHarness h;
        h.AdvanceToListening();
        assert(h.ctrl.OnTurnState(1, "thinking", 1000));
        assert(h.sm.GetState() == kDeviceStateThinking);
        assert(h.wake_word_enabled == false);

        h.ctrl.OnUserInterrupt(1500, false);
        assert(h.sm.GetState() == kDeviceStateListening);
        assert(h.send_start_listening_count == 1);
        assert(h.aborts.size() == 1 && h.aborts[0].turn_id == 1 && h.aborts[0].played_ms == 0);
        assert(!h.acks.empty() && h.acks.back().event == "aborted" && h.acks.back().played_ms == 0);
    }

    // 2. Speaking at 1200ms -> tap -> ResetDecoder + aborted(1200) + 100ms Listening + drops stale packets
    {
        DirtySyncHarness h;
        h.AdvanceToListening();
        assert(h.ctrl.OnTurnState(1, "thinking", 1000));
        assert(h.ctrl.OnTurnCue({1, 1, "正在说话", "happy", {}, 0, false, 4000}));
        h.playback_idle = false;
        h.ctrl.OnFirstAudioFramePlayed(1, 1, 2000);
        h.ctrl.OnCueActivated(1, 1, 2000);
        assert(h.sm.GetState() == kDeviceStateSpeaking);
        assert(h.wake_word_enabled == false);

        h.ctrl.OnUserInterrupt(3200, true);
        assert(h.reset_decoder_count == 1);
        assert(h.sm.GetState() == kDeviceStateListening);
        assert(h.acks.back().event == "aborted" && h.acks.back().played_ms == 1200);
        assert(h.aborts.back().turn_id == 1 && h.aborts.back().played_ms == 1200);
        assert(h.send_start_listening_count == 0);  // waits 100ms short echo guard

        // Late cue/audio/audio_end for turn 1 must be dropped
        assert(!h.ctrl.OnTurnCue({1, 2, "迟到句", "neutral", {}, 0, false, 4000}));
        uint32_t pt = 0, pc = 0;
        assert(!h.ctrl.PrepareIncomingAudioPacket(pt, pc));
        assert(!h.ctrl.OnTurnAudioEnd(1, "listening", 3250));

        h.ctrl.Tick(3299);
        assert(h.send_start_listening_count == 0);
        h.ctrl.Tick(3300);
        assert(h.send_start_listening_count == 1);
    }
}

// M5-DIRTY-07: Dual TTS failure display_only=true holds 4000ms (or until early tap) then Listening.
void TestDisplayOnly4sHoldAndEarlyTap() {
    // Hold full 4000ms
    {
        DirtySyncHarness h;
        h.AdvanceToListening();
        assert(h.ctrl.OnTurnState(1, "thinking", 1000));
        assert(h.ctrl.OnTurnCue({1, 1, "网络异常", "neutral", {}, 0, true, 4000}));
        assert(h.presented_cues.size() == 1);
        assert(h.presented_cues[0].text == "网络异常");
        assert(h.ctrl.OnTurnAudioEnd(1, "listening", 1050));

        h.ctrl.Tick(5049);
        assert(h.sm.GetState() != kDeviceStateListening);
        h.ctrl.Tick(5050);
        assert(h.sm.GetState() == kDeviceStateListening);
        assert(h.send_start_listening_count == 1);
    }

    // Early tap dismisses display_only immediately
    {
        DirtySyncHarness h;
        h.AdvanceToListening();
        assert(h.ctrl.OnTurnState(1, "thinking", 1000));
        assert(h.ctrl.OnTurnCue({1, 1, "网络异常", "neutral", {}, 0, true, 4000}));
        assert(h.ctrl.OnTurnAudioEnd(1, "listening", 1050));

        h.ctrl.OnUserInterrupt(1500, false);
        assert(h.sm.GetState() == kDeviceStateListening);
        assert(h.send_start_listening_count == 1);
    }
}

// M5-DIRTY-08: Leaving Listening mid-120ms echo guard cancels timer so Idle never opens mic.
void TestEchoGuardCancelledWhenLeavingListening() {
    DirtySyncHarness h;
    h.AdvanceToListening();

    assert(h.ctrl.OnTurnState(1, "thinking", 1000));
    assert(h.ctrl.OnTurnCue({1, 1, "你好", "happy", {}, 0, false, 4000}));
    h.playback_idle = false;
    h.ctrl.OnFirstAudioFramePlayed(1, 1, 1100);
    h.ctrl.OnCueActivated(1, 1, 1100);
    assert(h.ctrl.OnTurnAudioEnd(1, "listening", 1200));
    h.playback_idle = true;
    h.ctrl.OnPlaybackDrained(1300);
    assert(h.sm.GetState() == kDeviceStateListening);
    assert(h.send_start_listening_count == 0);

    // At +60ms (1360ms), network disconnects -> Idle
    h.ctrl.Tick(1360);
    assert(h.sm.TransitionTo(kDeviceStateIdle));
    h.ctrl.CancelEchoGuard();

    // Advance past +120ms -> must NOT fire start_listening
    h.ctrl.Tick(1600);
    assert(h.sm.GetState() == kDeviceStateIdle);
    assert(h.send_start_listening_count == 0);
}

// Cross-session turn=1 playback tracking reset ensures playback_started & cue_activated fire again.
void TestCrossSessionResetRetriggersTurnOnePlayback() {
    TurnPlaybackTracker tracker;
    bool first_frame = false;
    bool new_cue = false;

    // Session 1 plays turn=1, cue=1
    tracker.Advance(1, 1, first_frame, new_cue);
    assert(first_frame && new_cue);
    tracker.Advance(1, 1, first_frame, new_cue);
    assert(!first_frame && !new_cue);

    // Reconnect resets tracking; Session 2 starting at turn=1, cue=1 must fire both callbacks
    tracker.Reset();
    tracker.Advance(1, 1, first_frame, new_cue);
    assert(first_frame && new_cue);
}

// Fix-1 & Fix-3: OpenAudioChannel runs ResetSession() before ActivateV2(); Connecting->Thinking allowed.
void TestHandshakeResetThenActivateV2AndConnectingToThinking() {
    DirtySyncHarness h;
    h.BootToIdle();
    // Simulate OpenAudioChannel order: ResetSession() then ActivateV2()
    h.ctrl.ResetSession();
    h.ctrl.ActivateV2();
    assert(h.ctrl.IsV2Active());

    assert(h.sm.TransitionTo(kDeviceStateConnecting));
    h.ctrl.OnWakeDetectedSent(1000);
    assert(h.reset_decoder_count == 0);
    assert(h.send_start_listening_count == 0);

    // Fallback uncached wake response transitions Connecting -> Thinking cleanly
    assert(h.ctrl.OnTurnState(1, "thinking", 1050));
    assert(h.sm.GetState() == kDeviceStateThinking);
}

}  // namespace

int main() {
    TestWakeGreetingNoClipAndSingleListenStart();
    TestWakeGreeting3sTimeoutRecovery();
    TestThinking25sWatchdogAndHeartbeatRenewal();
    TestSpeaking15sStallRecovery();
    TestNoWakeInThinkingSpeakingAndSingleTapInterrupt();
    TestDisplayOnly4sHoldAndEarlyTap();
    TestEchoGuardCancelledWhenLeavingListening();
    TestHandshakeResetThenActivateV2AndConnectingToThinking();
    TestCrossSessionResetRetriggersTurnOnePlayback();
    std::printf("test_m5_dirty_sync: ALL PASSED\n");
    return 0;
}
