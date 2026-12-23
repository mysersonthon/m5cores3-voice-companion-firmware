#ifndef _MEETING_RECORDER_H_
#define _MEETING_RECORDER_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

enum class MeetingState {
    kIdle,
    kPendingStart,
    kRecording,
    kDraining,
};

struct MeetingUiState {
    bool visible = false;
    bool draining = false;
    bool network_ok = true;
    bool buffer_overflow = false;
    bool low_battery_warning = false;
    uint32_t recorded_sec = 0;
    uint32_t uploaded_sec = 0;
    uint32_t buffered_sec = 0;
    uint32_t dropped_frames = 0;
    int battery_level = -1;
    bool charging = false;
    int hold_progress_pct = 0;
};

class MeetingRecorder {
public:
    static MeetingRecorder& GetInstance() {
        static MeetingRecorder instance;
        return instance;
    }

    MeetingRecorder(const MeetingRecorder&) = delete;
    MeetingRecorder& operator=(const MeetingRecorder&) = delete;

    // Called from MCP tool `self.meeting.start`: arm pending start until TTS finishes.
    bool RequestStartAfterTts();

    // Called from main task (e.g. standby 3s long-press): start silently immediately.
    bool StartSilent();

    // Called from main task when TTS finishes / audio channel closes / playback drains.
    void OnPlaybackOrConversationIdle();

    // Called from main task (3s long-press during recording or low battery <15%).
    void RequestStop(const std::string& stop_reason);

    // Called from Application::Run() 1Hz clock tick.
    void OnClockTick();

    // Called from AudioService OpusCodecTask for every encoded 60ms Opus frame.
    void PushOpusFrame(const uint8_t* data, size_t len, uint32_t duration_ms);

    // Called from touchpad handler to reflect 3s stop hold progress on overlay (0..100).
    void SetStopHoldProgress(int progress_pct);

    std::string ResolveBaseUrl() const;

    MeetingState GetState() const { return state_.load(); }
    bool IsActive() const {
        auto s = state_.load();
        return s == MeetingState::kPendingStart || s == MeetingState::kRecording ||
               s == MeetingState::kDraining;
    }
    bool IsPendingStart() const { return state_.load() == MeetingState::kPendingStart; }
    bool IsRecording() const { return state_.load() == MeetingState::kRecording; }
    bool IsDraining() const { return state_.load() == MeetingState::kDraining; }

private:
    MeetingRecorder() = default;
    ~MeetingRecorder() = default;

    static constexpr uint32_t kFrameDurationMs = 60;
    static constexpr uint32_t kChunkTargetDurationMs = 20000;
    static constexpr size_t kChunkMinBytes = 32 * 1024;
    static constexpr size_t kChunkMaxBytes = 64 * 1024;
    static constexpr int64_t kDrainTimeoutMs = 30000;
    static constexpr int64_t kLowBatteryDrainTimeoutMs = 8000;
    static constexpr int64_t kPendingStartTimeoutMs = 12000;
    static constexpr int kLowBatteryThreshold = 15;
    static constexpr int kCriticalBatteryThreshold = 5;
    static constexpr uint32_t kLowBatterySampleIntervalSec = 5;
    static constexpr int kLowBatteryConfirmSamples = 2;
    static constexpr uint32_t kUploadTaskStackBytes = 12288;
    static constexpr uint8_t kRecordingBacklightBrightness = 12;

    bool StartRecordingOnMainThread();
    void CompleteStopOnMainThread();
    void LogResourceSnapshot(const char* phase) const;
    void AllocateRingBuffer();
    void FreeRingBuffer();

    // Ring buffer helpers (caller must hold ring_mutex_)
    void ReadFromRingLocked(size_t offset, uint8_t* dst, size_t len) const;
    void WriteToRingLocked(size_t offset, const uint8_t* src, size_t len);
    bool EvictOldestFrameLocked();

    struct PendingChunk {
        std::string payload;
        uint32_t frame_count = 0;
        uint64_t start_abs_byte = 0;
        uint64_t start_abs_frame = 0;
    };
    bool PeekChunkToUpload(PendingChunk& out, bool force_flush);
    void ConsumeUploadedChunk(const PendingChunk& chunk);

    // Upload task
    static void UploadTaskEntry(void* arg);
    void UploadTaskLoop();
    std::string GetApiToken() const;
    bool PostStartSession(const std::string& base_url, const std::string& token);
    bool PostChunk(const std::string& base_url, const std::string& token, uint32_t seq,
                   uint32_t duration_ms, const std::string& payload);
    bool PostFinish(const std::string& base_url, const std::string& token);
    void SleepInterruptibleMs(int ms);
    void RefreshBatteryStatus();
    void PushUiUpdate();

    std::atomic<MeetingState> state_{MeetingState::kIdle};
    std::atomic<bool> stop_upload_requested_{false};
    std::atomic<bool> network_ok_{true};
    std::atomic<bool> low_battery_triggered_{false};
    std::atomic<int> stop_hold_progress_pct_{0};
    std::atomic<int> battery_level_{-1};
    std::atomic<bool> battery_charging_{false};
    std::atomic<bool> battery_vbus_in_{false};
    std::atomic<bool> battery_discharging_{false};

    std::atomic<int64_t> pending_start_at_ms_{0};
    int64_t recording_start_ms_ = 0;
    std::atomic<int64_t> drain_start_ms_{0};
    uint32_t tick_counter_ = 0;
    int low_battery_streak_ = 0;

    std::mutex meta_mutex_;
    std::string session_id_;
    std::string stop_reason_ = "user_long_press";
    uint32_t next_seq_ = 1;
    uint32_t uploaded_chunks_ = 0;
    uint32_t uploaded_frames_ = 0;

    // PSRAM ring buffer
    std::mutex ring_mutex_;
    uint8_t* ring_buf_ = nullptr;
    size_t ring_capacity_ = 0;
    size_t ring_head_ = 0;
    size_t ring_tail_ = 0;
    size_t ring_used_ = 0;
    uint32_t buffered_frames_ = 0;
    uint32_t total_recorded_frames_ = 0;
    uint32_t dropped_frames_ = 0;
    uint64_t head_abs_byte_ = 0;
    uint64_t head_abs_frame_ = 0;

    TaskHandle_t upload_task_handle_ = nullptr;
};

#endif  // _MEETING_RECORDER_H_
