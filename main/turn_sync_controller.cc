#include "turn_sync_controller.h"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <utility>

#ifdef ESP_PLATFORM
#include <esp_log.h>
static const char* TAG = "TurnSync";
#endif

namespace {
constexpr int64_t kWakeGreetingTimeoutMs = 3000;
constexpr int64_t kThinkingWatchdogMs = 25000;
constexpr int64_t kSpeakingStallWatchdogMs = 15000;
constexpr int64_t kPostPlaybackEchoGuardMs = 120;
constexpr int64_t kPostInterruptEchoGuardMs = 100;
}  // namespace

TurnSyncController::TurnSyncController(TurnSyncCallbacks callbacks)
    : callbacks_(std::move(callbacks)) {}

void TurnSyncController::SetCallbacks(TurnSyncCallbacks callbacks) {
    std::lock_guard<std::mutex> lock(mutex_);
    callbacks_ = std::move(callbacks);
}

std::string TurnSyncController::FormatSyncLog(uint32_t turn_id, uint32_t cue_id, const char* evt,
                                              int64_t ts_ms) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "[SYNC turn=%lu cue=%lu evt=%s ts_ms=%lld]",
                  static_cast<unsigned long>(turn_id), static_cast<unsigned long>(cue_id), evt,
                  static_cast<long long>(ts_ms));
    return std::string(buf);
}

void TurnSyncController::EmitLog(const std::string& line) const {
    if (line.empty()) {
        return;
    }
#ifdef ESP_PLATFORM
    ESP_LOGI(TAG, "%s", line.c_str());
#endif
    std::function<void(const std::string&)> on_log;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        on_log = callbacks_.on_log;
    }
    if (on_log) {
        on_log(line);
    }
}

void TurnSyncController::ArmNextTimerLocked(int64_t now_ms, std::function<void(uint32_t)>& out_arm,
                                              uint32_t& out_delay_ms) const {
    out_arm = callbacks_.on_arm_timer;
    out_delay_ms = 0;
    if (!out_arm) {
        return;
    }
    int64_t earliest = std::numeric_limits<int64_t>::max();
    if (wake_waiting_) {
        earliest = std::min(earliest, wake_deadline_ms_);
    }
    if (thinking_active_) {
        earliest = std::min(earliest, thinking_deadline_ms_);
    }
    if (speaking_active_ && !audio_end_received_) {
        earliest = std::min(earliest, speaking_deadline_ms_);
    }
    if (display_only_active_ && display_only_deadline_ms_ > 0) {
        earliest = std::min(earliest, display_only_deadline_ms_);
    }
    if (echo_guard_active_) {
        earliest = std::min(earliest, echo_guard_deadline_ms_);
    }
    if (earliest == std::numeric_limits<int64_t>::max()) {
        out_delay_ms = 0;
        return;
    }
    int64_t diff = earliest - now_ms;
    out_delay_ms = (diff <= 1) ? 1u : static_cast<uint32_t>(diff);
}

void TurnSyncController::ActivateV2() {
    std::lock_guard<std::mutex> lock(mutex_);
    v2_active_ = true;
}

void TurnSyncController::OnWakeDetectedSent(int64_t now_ms) {
    std::function<void(uint32_t)> on_arm;
    uint32_t delay_ms = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_known_ms_ = now_ms;
        wake_waiting_ = true;
        wake_deadline_ms_ = now_ms + kWakeGreetingTimeoutMs;
        echo_guard_active_ = false;
        ArmNextTimerLocked(now_ms, on_arm, delay_ms);
    }
    if (on_arm) {
        on_arm(delay_ms);
    }
}

void TurnSyncController::CancelWakeTimeout() {
    std::lock_guard<std::mutex> lock(mutex_);
    wake_waiting_ = false;
}

void TurnSyncController::CancelEchoGuard() {
    std::lock_guard<std::mutex> lock(mutex_);
    echo_guard_active_ = false;
}

bool TurnSyncController::IsEchoGuardActive() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return echo_guard_active_;
}

bool TurnSyncController::OnTurnState(uint32_t turn_id, const std::string& state, int64_t now_ms) {
    std::function<void(DeviceState)> on_state_transition;
    std::function<void()> on_reset_decoder;
    std::function<void()> on_thinking_heartbeat;
    std::function<void(uint32_t)> on_arm;
    uint32_t delay_ms = 0;
    DeviceState target_state = kDeviceStateUnknown;
    bool need_reset = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        v2_active_ = true;
        last_known_ms_ = now_ms;
        wake_waiting_ = false;
        if (turn_id == 0 || turn_id <= aborted_turn_id_ || turn_id < active_turn_id_) {
            return false;
        }
        on_state_transition = callbacks_.on_state_transition;

        if (state == "thinking") {
            if (turn_id > active_turn_id_) {
                need_reset = (active_turn_id_ != 0 && !turn_completed_);
                active_turn_id_ = turn_id;
                incoming_turn_id_ = turn_id;
                incoming_cue_id_ = 0;
                last_cue_id_ = 0;
                audio_end_received_ = false;
                playback_started_sent_ = false;
                turn_completed_ = false;
                playback_started_ms_ = 0;
                pending_next_state_ = kDeviceStateListening;
                speaking_active_ = false;
                display_only_active_ = false;
                display_only_deadline_ms_ = 0;
                echo_guard_active_ = false;
                thinking_active_ = true;
                thinking_deadline_ms_ = now_ms + kThinkingWatchdogMs;
                cue_table_.Clear();
                if (need_reset) {
                    on_reset_decoder = callbacks_.on_reset_decoder;
                }
                target_state = kDeviceStateThinking;
            } else {
                // Same-turn thinking heartbeat renewal: independent callback, no state machine no-op.
                if (!turn_completed_ && !speaking_active_) {
                    thinking_active_ = true;
                    thinking_deadline_ms_ = now_ms + kThinkingWatchdogMs;
                    on_thinking_heartbeat = callbacks_.on_thinking_heartbeat;
                }
            }
            ArmNextTimerLocked(now_ms, on_arm, delay_ms);
        } else if (state == "listening" || state == "idle") {
            if (turn_completed_ && turn_id == active_turn_id_) {
                return false;
            }
            active_turn_id_ = turn_id;
            turn_completed_ = true;
            incoming_turn_id_ = 0;
            incoming_cue_id_ = 0;
            thinking_active_ = false;
            speaking_active_ = false;
            display_only_active_ = false;
            display_only_deadline_ms_ = 0;
            if (state == "idle") {
                echo_guard_active_ = false;
            }
            target_state = (state == "idle") ? kDeviceStateIdle : kDeviceStateListening;
            ArmNextTimerLocked(now_ms, on_arm, delay_ms);
        } else {
            return false;
        }
    }

    if (on_reset_decoder) {
        on_reset_decoder();
    }
    if (on_thinking_heartbeat) {
        on_thinking_heartbeat();
    }
    if (on_state_transition && target_state != kDeviceStateUnknown) {
        on_state_transition(target_state);
    }
    if (on_arm) {
        on_arm(delay_ms);
    }
    return true;
}

bool TurnSyncController::OnSttFinal(uint32_t turn_id, const std::string& text,
                                    std::vector<TextGlyph> glyphs, uint8_t glyph_bpp) {
    std::function<void(const std::string&, std::vector<TextGlyph>, uint8_t)> on_stt_final;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        v2_active_ = true;
        if (turn_id == 0 || turn_id <= aborted_turn_id_ || turn_id < active_turn_id_) {
            return false;
        }
        on_stt_final = callbacks_.on_stt_final;
    }
    if (on_stt_final) {
        on_stt_final(text, std::move(glyphs), glyph_bpp);
    }
    return true;
}

bool TurnSyncController::OnTurnCue(TurnCueEntry entry) {
    std::function<void(const TurnCueEntry&)> on_present_cue;
    std::function<void(uint32_t)> on_arm;
    uint32_t delay_ms = 0;
    bool present_immediately = false;
    TurnCueEntry copy_for_present;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        v2_active_ = true;
        wake_waiting_ = false;
        if (entry.turn_id == 0 || entry.cue_id == 0 || entry.turn_id <= aborted_turn_id_ ||
            entry.turn_id < active_turn_id_) {
            return false;
        }
        if (entry.turn_id > active_turn_id_) {
            active_turn_id_ = entry.turn_id;
            last_cue_id_ = 0;
            audio_end_received_ = false;
            playback_started_sent_ = false;
            turn_completed_ = false;
            playback_started_ms_ = 0;
            pending_next_state_ = kDeviceStateListening;
            display_only_active_ = false;
            display_only_deadline_ms_ = 0;
        } else if (turn_completed_) {
            return false;
        }

        const uint32_t turn_id = entry.turn_id;
        const uint32_t cue_id = entry.cue_id;
        if (entry.display_only) {
            thinking_active_ = false;
            speaking_active_ = false;
            display_only_active_ = true;
            display_only_hold_ms_ = entry.hold_ms > 0 ? entry.hold_ms : 4000u;
            display_only_deadline_ms_ =
                (audio_end_received_ && last_known_ms_ > 0)
                    ? (last_known_ms_ + static_cast<int64_t>(display_only_hold_ms_))
                    : 0;
            last_cue_id_ = cue_id;
            on_present_cue = callbacks_.on_present_cue;
            copy_for_present = entry;
            present_immediately = true;
            ArmNextTimerLocked(last_known_ms_, on_arm, delay_ms);
        } else {
            if (!cue_table_.Upsert(std::move(entry))) {
                return false;
            }
            incoming_turn_id_ = turn_id;
            incoming_cue_id_ = cue_id;
        }
    }

    if (present_immediately && on_present_cue) {
        on_present_cue(copy_for_present);
    }
    if (on_arm) {
        on_arm(delay_ms);
    }
    return true;
}

bool TurnSyncController::PrepareIncomingAudioPacket(uint32_t& packet_turn_id,
                                                    uint32_t& packet_cue_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (incoming_turn_id_ == 0 || incoming_turn_id_ <= aborted_turn_id_ ||
        incoming_turn_id_ < active_turn_id_ || turn_completed_) {
        return false;
    }
    packet_turn_id = incoming_turn_id_;
    packet_cue_id = incoming_cue_id_;
    return true;
}

void TurnSyncController::OnFirstAudioFramePlayed(uint32_t turn_id, uint32_t cue_id,
                                                 int64_t now_ms) {
    std::function<void(DeviceState)> on_state_transition;
    std::function<void(uint32_t, const std::string&, uint32_t, uint32_t)> on_send_turn_ack;
    std::function<void(uint32_t)> on_arm;
    uint32_t delay_ms = 0;
    std::string log_line;
    uint32_t ack_cue_id = cue_id;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_known_ms_ = now_ms;
        if (turn_id == 0 || turn_id <= aborted_turn_id_ || turn_id < active_turn_id_ ||
            turn_completed_) {
            return;
        }
        if (playback_started_sent_ && turn_id == active_turn_id_) {
            if (speaking_active_) {
                speaking_deadline_ms_ = now_ms + kSpeakingStallWatchdogMs;
            }
            return;
        }
        wake_waiting_ = false;
        thinking_active_ = false;
        display_only_active_ = false;
        display_only_deadline_ms_ = 0;
        echo_guard_active_ = false;
        speaking_active_ = true;
        speaking_deadline_ms_ = now_ms + kSpeakingStallWatchdogMs;
        playback_started_sent_ = true;
        playback_started_ms_ = now_ms;
        if (cue_id != 0) {
            last_cue_id_ = cue_id;
        } else {
            ack_cue_id = last_cue_id_;
        }
        on_state_transition = callbacks_.on_state_transition;
        on_send_turn_ack = callbacks_.on_send_turn_ack;
        log_line = FormatSyncLog(turn_id, ack_cue_id, "playback_started", now_ms);
        ArmNextTimerLocked(now_ms, on_arm, delay_ms);
    }

    if (on_state_transition) {
        on_state_transition(kDeviceStateSpeaking);
    }
    if (on_send_turn_ack) {
        on_send_turn_ack(turn_id, "playback_started", 0, ack_cue_id);
    }
    if (on_arm) {
        on_arm(delay_ms);
    }
    EmitLog(log_line);
}

void TurnSyncController::OnAudioFramePlayed(int64_t now_ms) {
    std::function<void(uint32_t)> on_arm;
    uint32_t delay_ms = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_known_ms_ = now_ms;
        if (!speaking_active_ || turn_completed_) {
            return;
        }
        speaking_deadline_ms_ = now_ms + kSpeakingStallWatchdogMs;
        ArmNextTimerLocked(now_ms, on_arm, delay_ms);
    }
    if (on_arm) {
        on_arm(delay_ms);
    }
}

void TurnSyncController::OnCueActivated(uint32_t turn_id, uint32_t cue_id, int64_t now_ms) {
    std::function<void(const TurnCueEntry&)> on_present_cue;
    std::optional<TurnCueEntry> entry;
    std::string log_line;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_known_ms_ = now_ms;
        if (turn_id == 0 || cue_id == 0 || turn_id <= aborted_turn_id_ ||
            turn_id < active_turn_id_ || turn_completed_) {
            return;
        }
        if (speaking_active_) {
            speaking_deadline_ms_ = now_ms + kSpeakingStallWatchdogMs;
        }
        entry = cue_table_.ConsumeIfNew(turn_id, cue_id);
        if (!entry.has_value()) {
            return;
        }
        last_cue_id_ = cue_id;
        on_present_cue = callbacks_.on_present_cue;
        log_line = FormatSyncLog(turn_id, cue_id, "cue_activated", now_ms);
    }

    if (on_present_cue && entry.has_value()) {
        on_present_cue(*entry);
    }
    EmitLog(log_line);
}

bool TurnSyncController::OnTurnAudioEnd(uint32_t turn_id, const std::string& next_state,
                                        int64_t now_ms) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        v2_active_ = true;
        last_known_ms_ = now_ms;
        wake_waiting_ = false;
        if (turn_id == 0 || turn_id <= aborted_turn_id_ || turn_id < active_turn_id_ ||
            turn_completed_) {
            return false;
        }
        if (next_state != "listening" && next_state != "idle") {
            return false;
        }
        audio_end_received_ = true;
        pending_next_state_ = (next_state == "idle") ? kDeviceStateIdle : kDeviceStateListening;
    }

    TryCompleteTurn(now_ms);
    return true;
}

void TurnSyncController::OnPlaybackDrained(int64_t now_ms) { TryCompleteTurn(now_ms); }

void TurnSyncController::TryCompleteTurn(int64_t now_ms) {
    std::function<bool()> is_playback_idle;
    std::function<void(uint32_t)> on_arm;
    uint32_t delay_ms = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_known_ms_ = now_ms;
        if (!audio_end_received_ || turn_completed_ || active_turn_id_ == 0 ||
            active_turn_id_ <= aborted_turn_id_) {
            return;
        }
        if (display_only_active_) {
            if (display_only_deadline_ms_ == 0) {
                display_only_deadline_ms_ = now_ms + static_cast<int64_t>(display_only_hold_ms_);
            }
            ArmNextTimerLocked(now_ms, on_arm, delay_ms);
            // Defer turn completion until hold_ms expires or user taps early.
            goto arm_and_return;
        }
        is_playback_idle = callbacks_.is_playback_idle;
    }

    {
        const bool idle = is_playback_idle ? is_playback_idle() : true;
        if (!idle) {
            return;
        }

        uint32_t turn_id = 0;
        uint32_t last_cue = 0;
        uint32_t played_ms = 0;
        DeviceState next_state = kDeviceStateListening;
        std::function<void(uint32_t, const std::string&, uint32_t, uint32_t)> on_send_turn_ack;
        std::function<void(DeviceState)> on_state_transition;
        std::function<void()> on_start_listening;
        std::string log_line;
        bool fire_listen_now = false;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!audio_end_received_ || turn_completed_ || active_turn_id_ == 0 ||
                active_turn_id_ <= aborted_turn_id_ || display_only_active_) {
                return;
            }
            turn_completed_ = true;
            thinking_active_ = false;
            speaking_active_ = false;
            incoming_turn_id_ = 0;
            incoming_cue_id_ = 0;
            turn_id = active_turn_id_;
            last_cue = last_cue_id_;
            next_state = pending_next_state_;
            if (playback_started_sent_ && now_ms >= playback_started_ms_) {
                played_ms = static_cast<uint32_t>(now_ms - playback_started_ms_);
            }
            on_send_turn_ack = callbacks_.on_send_turn_ack;
            on_state_transition = callbacks_.on_state_transition;
            on_start_listening = callbacks_.on_start_listening;
            if (next_state == kDeviceStateListening && on_start_listening) {
                if (playback_started_sent_) {
                    echo_guard_active_ = true;
                    echo_guard_deadline_ms_ = now_ms + kPostPlaybackEchoGuardMs;
                    ArmNextTimerLocked(now_ms, on_arm, delay_ms);
                } else {
                    fire_listen_now = true;
                }
            }
            log_line = FormatSyncLog(turn_id, last_cue, "playback_done", now_ms);
        }

        if (on_send_turn_ack) {
            on_send_turn_ack(turn_id, "playback_done", played_ms, last_cue);
        }
        if (on_state_transition) {
            on_state_transition(next_state);
        }
        if (fire_listen_now && on_start_listening) {
            on_start_listening();
        }
        if (on_arm) {
            on_arm(delay_ms);
        }
        EmitLog(log_line);
        return;
    }

arm_and_return:
    if (on_arm) {
        on_arm(delay_ms);
    }
}

uint32_t TurnSyncController::OnAbort(int64_t now_ms, DeviceState target_state) {
    uint32_t aborted_id = 0;
    uint32_t played_ms = 0;
    uint32_t last_cue = 0;
    bool should_emit_ack = false;
    std::function<void()> on_reset_decoder;
    std::function<void(uint32_t, const std::string&, uint32_t, uint32_t)> on_send_turn_ack;
    std::function<void(DeviceState)> on_state_transition;
    std::string log_line;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_known_ms_ = now_ms;
        wake_waiting_ = false;
        thinking_active_ = false;
        speaking_active_ = false;
        display_only_active_ = false;
        display_only_deadline_ms_ = 0;
        aborted_id = std::max(aborted_turn_id_, active_turn_id_);
        if (aborted_id == 0) {
            return 0;
        }
        const bool had_active_uncompleted =
            (active_turn_id_ > aborted_turn_id_) && !turn_completed_;
        aborted_turn_id_ = aborted_id;
        if (incoming_turn_id_ <= aborted_turn_id_) {
            incoming_turn_id_ = 0;
            incoming_cue_id_ = 0;
        }
        cue_table_.AbortUpTo(aborted_turn_id_);
        audio_end_received_ = false;
        turn_completed_ = true;
        last_cue = last_cue_id_;
        if (playback_started_sent_ && now_ms >= playback_started_ms_) {
            played_ms = static_cast<uint32_t>(now_ms - playback_started_ms_);
        }
        if (!had_active_uncompleted) {
            return aborted_id;
        }
        should_emit_ack = true;
        on_reset_decoder = callbacks_.on_reset_decoder;
        on_send_turn_ack = callbacks_.on_send_turn_ack;
        on_state_transition = callbacks_.on_state_transition;
        log_line = FormatSyncLog(aborted_id, last_cue, "aborted", now_ms);
    }

    if (on_reset_decoder) {
        on_reset_decoder();
    }
    if (should_emit_ack && on_send_turn_ack) {
        on_send_turn_ack(aborted_id, "aborted", played_ms, last_cue);
    }
    if (on_state_transition && target_state != kDeviceStateUnknown) {
        on_state_transition(target_state);
    }
    EmitLog(log_line);
    return aborted_id;
}

void TurnSyncController::OnUserInterrupt(int64_t now_ms, bool was_speaking) {
    uint32_t turn_id_for_abort = 0;
    uint32_t played_ms = 0;
    bool was_display_only = false;
    std::function<void(uint32_t, uint32_t)> on_send_abort;
    std::function<void()> on_start_listening;
    std::function<void(DeviceState)> on_state_transition;
    std::function<void(uint32_t)> on_arm;
    uint32_t delay_ms = 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_known_ms_ = now_ms;
        was_display_only = display_only_active_;
        on_send_abort = callbacks_.on_send_abort;
        on_start_listening = callbacks_.on_start_listening;
        on_state_transition = callbacks_.on_state_transition;
        if (was_display_only) {
            display_only_active_ = false;
            display_only_deadline_ms_ = 0;
            thinking_active_ = false;
            speaking_active_ = false;
            turn_completed_ = true;
            incoming_turn_id_ = 0;
            incoming_cue_id_ = 0;
            if (active_turn_id_ > aborted_turn_id_) {
                aborted_turn_id_ = active_turn_id_;
            }
        } else if (was_speaking && playback_started_sent_ && now_ms >= playback_started_ms_) {
            played_ms = static_cast<uint32_t>(now_ms - playback_started_ms_);
        }
    }

    if (was_display_only) {
        if (on_state_transition) {
            on_state_transition(kDeviceStateListening);
        }
        if (on_start_listening) {
            on_start_listening();
        }
        return;
    }

    turn_id_for_abort = OnAbort(now_ms, kDeviceStateListening);
    if (turn_id_for_abort == 0 && on_state_transition) {
        on_state_transition(kDeviceStateListening);
    }
    if (turn_id_for_abort > 0 && on_send_abort) {
        on_send_abort(turn_id_for_abort, played_ms);
    }

    if (was_speaking) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            echo_guard_active_ = true;
            echo_guard_deadline_ms_ = now_ms + kPostInterruptEchoGuardMs;
            ArmNextTimerLocked(now_ms, on_arm, delay_ms);
        }
        if (on_arm) {
            on_arm(delay_ms);
        }
    } else if (on_start_listening) {
        on_start_listening();
    }
}

void TurnSyncController::Tick(int64_t now_ms) {
    bool fire_wake_timeout = false;
    bool fire_thinking_timeout = false;
    bool check_speaking_stall = false;
    bool fire_display_only_done = false;
    bool fire_echo_guard = false;
    DeviceState display_only_next = kDeviceStateListening;
    std::function<bool()> is_playback_idle;
    std::function<void()> on_play_popup;
    std::function<void()> on_start_listening;
    std::function<void(DeviceState)> on_state_transition;
    std::function<void(uint32_t)> on_arm;
    uint32_t delay_ms = 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_known_ms_ = now_ms;
        on_play_popup = callbacks_.on_play_popup;
        on_start_listening = callbacks_.on_start_listening;
        on_state_transition = callbacks_.on_state_transition;
        is_playback_idle = callbacks_.is_playback_idle;

        if (wake_waiting_ && now_ms >= wake_deadline_ms_) {
            wake_waiting_ = false;
            fire_wake_timeout = true;
        }
        if (thinking_active_ && now_ms >= thinking_deadline_ms_) {
            thinking_active_ = false;
            aborted_turn_id_ = std::max(aborted_turn_id_, active_turn_id_);
            turn_completed_ = true;
            incoming_turn_id_ = 0;
            incoming_cue_id_ = 0;
            fire_thinking_timeout = true;
        }
        if (speaking_active_ && !audio_end_received_ && now_ms >= speaking_deadline_ms_) {
            check_speaking_stall = true;
        }
        if (display_only_active_ && display_only_deadline_ms_ > 0 &&
            now_ms >= display_only_deadline_ms_) {
            display_only_active_ = false;
            display_only_deadline_ms_ = 0;
            turn_completed_ = true;
            incoming_turn_id_ = 0;
            incoming_cue_id_ = 0;
            display_only_next = pending_next_state_;
            fire_display_only_done = true;
        }
        if (echo_guard_active_ && now_ms >= echo_guard_deadline_ms_) {
            echo_guard_active_ = false;
            fire_echo_guard = true;
        }
    }

    if (check_speaking_stall) {
        const bool idle = is_playback_idle ? is_playback_idle() : true;
        std::lock_guard<std::mutex> lock(mutex_);
        if (speaking_active_ && !audio_end_received_ && now_ms >= speaking_deadline_ms_) {
            if (idle) {
                speaking_active_ = false;
                aborted_turn_id_ = std::max(aborted_turn_id_, active_turn_id_);
                turn_completed_ = true;
                incoming_turn_id_ = 0;
                incoming_cue_id_ = 0;
                fire_thinking_timeout = true;
            } else {
                speaking_deadline_ms_ = now_ms + 1000;
            }
        }
    }

    if (fire_wake_timeout) {
        if (on_play_popup) {
            on_play_popup();
        }
        if (on_state_transition) {
            on_state_transition(kDeviceStateListening);
        }
        if (on_start_listening) {
            on_start_listening();
        }
    }
    if (fire_thinking_timeout) {
        if (on_state_transition) {
            on_state_transition(kDeviceStateListening);
        }
        if (on_start_listening) {
            on_start_listening();
        }
    }
    if (fire_display_only_done) {
        if (on_state_transition) {
            on_state_transition(display_only_next);
        }
        if (display_only_next == kDeviceStateListening && on_start_listening) {
            on_start_listening();
        }
    }
    if (fire_echo_guard && on_start_listening) {
        on_start_listening();
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ArmNextTimerLocked(now_ms, on_arm, delay_ms);
    }
    if (on_arm) {
        on_arm(delay_ms);
    }
}

void TurnSyncController::ResetSession() {
    std::lock_guard<std::mutex> lock(mutex_);
    v2_active_ = false;
    active_turn_id_ = 0;
    aborted_turn_id_ = 0;
    incoming_turn_id_ = 0;
    incoming_cue_id_ = 0;
    last_cue_id_ = 0;
    audio_end_received_ = false;
    playback_started_sent_ = false;
    turn_completed_ = false;
    playback_started_ms_ = 0;
    pending_next_state_ = kDeviceStateListening;
    wake_waiting_ = false;
    wake_deadline_ms_ = 0;
    thinking_active_ = false;
    thinking_deadline_ms_ = 0;
    speaking_active_ = false;
    speaking_deadline_ms_ = 0;
    display_only_active_ = false;
    display_only_hold_ms_ = 4000;
    display_only_deadline_ms_ = 0;
    echo_guard_active_ = false;
    echo_guard_deadline_ms_ = 0;
    cue_table_.Reset();
}

bool TurnSyncController::IsV2Active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return v2_active_;
}

uint32_t TurnSyncController::active_turn_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_turn_id_;
}

uint32_t TurnSyncController::aborted_turn_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return aborted_turn_id_;
}

uint32_t TurnSyncController::incoming_turn_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return incoming_turn_id_;
}

uint32_t TurnSyncController::incoming_cue_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return incoming_cue_id_;
}

uint32_t TurnSyncController::last_cue_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_cue_id_;
}
