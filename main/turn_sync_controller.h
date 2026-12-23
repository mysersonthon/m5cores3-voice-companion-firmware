#ifndef TURN_SYNC_CONTROLLER_H
#define TURN_SYNC_CONTROLLER_H

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "audio/turn_cue_table.h"
#include "device_state.h"

struct TurnSyncCallbacks {
    std::function<void(DeviceState target_state)> on_state_transition;
    std::function<void(uint32_t turn_id, const std::string& event, uint32_t played_ms,
                       uint32_t last_cue_id)>
        on_send_turn_ack;
    std::function<void(const TurnCueEntry& cue)> on_present_cue;
    std::function<void(const std::string& text, std::vector<TextGlyph> glyphs, uint8_t glyph_bpp)>
        on_stt_final;
    std::function<void()> on_reset_decoder;
    std::function<bool()> is_playback_idle;
    std::function<void(const std::string& log_line)> on_log;
    std::function<void()> on_thinking_heartbeat;
    std::function<void()> on_start_listening;
    std::function<void()> on_play_popup;
    std::function<void(uint32_t turn_id, uint32_t played_ms)> on_send_abort;
    std::function<void(uint32_t delay_ms)> on_arm_timer;
};

// Pure C++23 Protocol V2 turn synchronization state machine (no ESP-IDF dependency).
class TurnSyncController {
public:
    explicit TurnSyncController(TurnSyncCallbacks callbacks = {});

    void SetCallbacks(TurnSyncCallbacks callbacks);

    bool OnTurnState(uint32_t turn_id, const std::string& state, int64_t now_ms);
    bool OnSttFinal(uint32_t turn_id, const std::string& text, std::vector<TextGlyph> glyphs,
                    uint8_t glyph_bpp);
    bool OnTurnCue(TurnCueEntry entry);
    bool OnTurnAudioEnd(uint32_t turn_id, const std::string& next_state, int64_t now_ms);

    // Tags incoming audio packet with current (incoming_turn_id_, incoming_cue_id_).
    // Returns false when the packet belongs to an aborted/stale turn and must be dropped.
    bool PrepareIncomingAudioPacket(uint32_t& packet_turn_id, uint32_t& packet_cue_id) const;

    void OnFirstAudioFramePlayed(uint32_t turn_id, uint32_t cue_id, int64_t now_ms);
    void OnAudioFramePlayed(int64_t now_ms);
    void OnCueActivated(uint32_t turn_id, uint32_t cue_id, int64_t now_ms);
    void OnPlaybackDrained(int64_t now_ms);

    // Wakeup / Echo guard / Watchdogs / Single-tap interrupt lifecycle
    void ActivateV2();
    void OnWakeDetectedSent(int64_t now_ms);
    void CancelWakeTimeout();
    void CancelEchoGuard();
    bool IsEchoGuardActive() const;
    void OnUserInterrupt(int64_t now_ms, bool was_speaking);
    void Tick(int64_t now_ms);

    // Marks active turn aborted, resets decoder/cue table, and emits "aborted" turn_ack.
    // Returns the aborted turn_id (0 if no active uncompleted turn).
    uint32_t OnAbort(int64_t now_ms, DeviceState target_state = kDeviceStateIdle);
    void ResetSession();

    bool IsV2Active() const;
    uint32_t active_turn_id() const;
    uint32_t aborted_turn_id() const;
    uint32_t incoming_turn_id() const;
    uint32_t incoming_cue_id() const;
    uint32_t last_cue_id() const;

private:
    static std::string FormatSyncLog(uint32_t turn_id, uint32_t cue_id, const char* evt,
                                     int64_t ts_ms);
    void EmitLog(const std::string& line) const;
    void TryCompleteTurn(int64_t now_ms);
    void ArmNextTimerLocked(int64_t now_ms, std::function<void(uint32_t)>& out_arm,
                            uint32_t& out_delay_ms) const;

    mutable std::mutex mutex_;
    TurnSyncCallbacks callbacks_;
    TurnCueTable cue_table_;
    bool v2_active_ = false;
    uint32_t active_turn_id_ = 0;
    uint32_t aborted_turn_id_ = 0;
    uint32_t incoming_turn_id_ = 0;
    uint32_t incoming_cue_id_ = 0;
    uint32_t last_cue_id_ = 0;
    bool audio_end_received_ = false;
    bool playback_started_sent_ = false;
    bool turn_completed_ = false;
    int64_t playback_started_ms_ = 0;
    DeviceState pending_next_state_ = kDeviceStateListening;
    bool wake_waiting_ = false;
    int64_t wake_deadline_ms_ = 0;
    bool thinking_active_ = false;
    int64_t thinking_deadline_ms_ = 0;
    bool speaking_active_ = false;
    int64_t speaking_deadline_ms_ = 0;
    bool display_only_active_ = false;
    uint32_t display_only_hold_ms_ = 4000;
    int64_t display_only_deadline_ms_ = 0;
    bool echo_guard_active_ = false;
    int64_t echo_guard_deadline_ms_ = 0;
    int64_t last_known_ms_ = 0;
};

#endif  // TURN_SYNC_CONTROLLER_H
