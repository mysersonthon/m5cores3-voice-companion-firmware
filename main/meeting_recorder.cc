#include "meeting_recorder.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>

#include "application.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "network_route.h"
#include "settings.h"
#include "system_info.h"

#define TAG "MeetingRecorder"

namespace {

int64_t NowMs() { return esp_timer_get_time() / 1000; }

void ApplyAuthHeaders(Http* http, const std::string& token) {
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress());
    if (!token.empty()) {
        http->SetHeader("X-Meeting-Token", token);
    }
}

}  // namespace

bool MeetingRecorder::RequestStartAfterTts() {
    auto cur = state_.load();
    if (cur == MeetingState::kRecording || cur == MeetingState::kDraining) {
        ESP_LOGW(TAG, "Meeting recording already active (state=%d)", static_cast<int>(cur));
        return false;
    }
    pending_start_at_ms_.store(NowMs());
    state_.store(MeetingState::kPendingStart);
    ESP_LOGI(TAG, "Armed pending meeting start (waiting for confirmation TTS to finish)");
    return true;
}

bool MeetingRecorder::StartSilent() {
    auto cur = state_.load();
    if (cur != MeetingState::kIdle) {
        ESP_LOGW(TAG, "StartSilent ignored in state=%d", static_cast<int>(cur));
        return false;
    }
    return StartRecordingOnMainThread();
}

void MeetingRecorder::OnPlaybackOrConversationIdle() {
    if (state_.load() != MeetingState::kPendingStart) {
        return;
    }
    auto& app = Application::GetInstance();
    if (!app.GetAudioService().IsPlaybackIdle()) {
        return;
    }
    ESP_LOGI(TAG, "Confirmation TTS playback drained; starting meeting recording");
    // Brief tail guard so speaker acoustic echo dies out before mic capture opens.
    vTaskDelay(pdMS_TO_TICKS(150));
    if (state_.load() == MeetingState::kPendingStart) {
        StartRecordingOnMainThread();
    }
}

void MeetingRecorder::RequestStop(const std::string& stop_reason) {
    auto cur = state_.load();
    if (cur == MeetingState::kPendingStart) {
        state_.store(MeetingState::kIdle);
        ESP_LOGI(TAG, "Cancelled pending meeting start (%s)", stop_reason.c_str());
        return;
    }
    if (cur != MeetingState::kRecording) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        stop_reason_ = stop_reason.empty() ? "user_long_press" : stop_reason;
    }
    if (stop_reason == "low_battery") {
        low_battery_triggered_.store(true);
    }
    stop_hold_progress_pct_.store(0);

    // Flush and drain tail frames while state_ is still kRecording so PushOpusFrame accepts them.
    auto& app = Application::GetInstance();
    app.GetAudioService().EnableMeetingRecording(false);

    uint32_t buffered_frames = 0;
    {
        std::lock_guard<std::mutex> lock(ring_mutex_);
        buffered_frames = buffered_frames_;
    }

    drain_start_ms_.store(NowMs());
    state_.store(MeetingState::kDraining);
    ESP_LOGI(TAG, "Entered kDraining (reason=%s, buffered_frames=%lu)",
             stop_reason.c_str(), static_cast<unsigned long>(buffered_frames));
    PushUiUpdate();
}

void MeetingRecorder::SetStopHoldProgress(int progress_pct) {
    int clamped = std::clamp(progress_pct, 0, 100);
    if (stop_hold_progress_pct_.exchange(clamped) != clamped && IsRecording()) {
        PushUiUpdate();
    }
}

void MeetingRecorder::OnClockTick() {
    auto cur = state_.load();
    if (cur == MeetingState::kIdle) {
        return;
    }

    if (cur == MeetingState::kPendingStart) {
        auto& app = Application::GetInstance();
        int64_t elapsed = NowMs() - pending_start_at_ms_.load();
        if ((app.GetDeviceState() == kDeviceStateIdle && app.GetAudioService().IsPlaybackIdle()) ||
            (elapsed >= kPendingStartTimeoutMs && app.GetAudioService().IsPlaybackIdle())) {
            ESP_LOGI(TAG, "Pending start triggered on clock tick (elapsed=%lld ms)",
                     static_cast<long long>(elapsed));
            StartRecordingOnMainThread();
        }
        return;
    }

    tick_counter_++;
    if (cur == MeetingState::kRecording) {
        // Keep backlight dim during recording even if another subsystem touched it.
        if (auto* bl = Board::GetInstance().GetBacklight()) {
            if (bl->brightness() != kRecordingBacklightBrightness) {
                bl->SetBrightness(kRecordingBacklightBrightness, false);
            }
        }
        // Check AXP2101 battery every 5 seconds on pure battery; completely ignore when powered.
        if (tick_counter_ >= kLowBatterySampleIntervalSec &&
            (tick_counter_ % kLowBatterySampleIntervalSec == 0)) {
            RefreshBatteryStatus();
            const int level = battery_level_.load();
            const bool charging = battery_charging_.load();
            const bool vbus_in = battery_vbus_in_.load();
            const bool discharging = battery_discharging_.load();
            const bool external_power = vbus_in || charging;
            if (external_power) {
                low_battery_streak_ = 0;
            } else if (level >= 0 && level <= kCriticalBatteryThreshold) {
                ESP_LOGW(TAG,
                         "Critical low battery on pure battery (level=%d%% <= %d%%); stopping immediately",
                         level, kCriticalBatteryThreshold);
                RequestStop("low_battery");
                return;
            } else if (level >= 0 && level < kLowBatteryThreshold) {
                low_battery_streak_++;
                ESP_LOGW(TAG,
                         "Low battery sample %d/%d during meeting (level=%d%%, vbus=%d, charging=%d, discharging=%d)",
                         low_battery_streak_, kLowBatteryConfirmSamples, level, vbus_in ? 1 : 0,
                         charging ? 1 : 0, discharging ? 1 : 0);
                if (low_battery_streak_ >= kLowBatteryConfirmSamples) {
                    ESP_LOGW(TAG,
                             "Confirmed low battery during meeting (%d%% for %d samples); stopping",
                             level, low_battery_streak_);
                    RequestStop("low_battery");
                    return;
                }
            } else {
                low_battery_streak_ = 0;
            }
            if ((tick_counter_ % 10 == 0) || low_battery_streak_ > 0) {
                ESP_LOGI(TAG,
                         "Meeting battery status: tick=%lu level=%d%% vbus=%d charging=%d discharging=%d streak=%d",
                         static_cast<unsigned long>(tick_counter_), level, vbus_in ? 1 : 0,
                         charging ? 1 : 0, discharging ? 1 : 0, low_battery_streak_);
            }
        }
    }

    PushUiUpdate();
}

void MeetingRecorder::LogResourceSnapshot(const char* phase) const {
    uint32_t in_min = 0;
    uint32_t out_min = 0;
    uint32_t codec_min = 0;
    Application::GetInstance().GetAudioService().GetTaskStackWaterMarks(in_min, out_min, codec_min);
    uint32_t upload_min =
        upload_task_handle_ != nullptr
            ? static_cast<uint32_t>(uxTaskGetStackHighWaterMark(upload_task_handle_))
            : 0;
    ESP_LOGI(TAG,
             "Resource[%s]: sram_free=%u sram_min=%u sram_blk=%u psram_free=%u psram_min=%u "
             "psram_blk=%u stack_min(in=%u out=%u codec=%u upload=%u)",
             phase,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
             static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)),
             static_cast<unsigned>(in_min), static_cast<unsigned>(out_min),
             static_cast<unsigned>(codec_min), static_cast<unsigned>(upload_min));
}

bool MeetingRecorder::StartRecordingOnMainThread() {
    MeetingState expected = state_.load();
    if (expected != MeetingState::kIdle && expected != MeetingState::kPendingStart) {
        ESP_LOGW(TAG, "StartRecordingOnMainThread ignored in state=%d", static_cast<int>(expected));
        return false;
    }
    if (!state_.compare_exchange_strong(expected, MeetingState::kRecording)) {
        ESP_LOGW(TAG, "StartRecordingOnMainThread race ignored (state=%d)", static_cast<int>(expected));
        return false;
    }

    auto& app = Application::GetInstance();
    auto& board = Board::GetInstance();
    LogResourceSnapshot("start_before_ring");

    // Atomically exit any active mode (Conversation/Notification) before entering MeetingRecording.
    if (!app.GetSessionArbiter().SwitchTo(DeviceMode::kMeetingRecording)) {
        ESP_LOGW(TAG, "SessionArbiter rejected switch to kMeetingRecording");
        state_.store(MeetingState::kIdle);
        return false;
    }

    // Allocate 2.0MB PSRAM ring buffer on demand (graceful fallback to 1.5MB / 1.0MB).
    auto& audio = app.GetAudioService();
    AllocateRingBuffer();
    if (ring_buf_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate PSRAM ring buffer; aborting meeting start");
        state_.store(MeetingState::kIdle);
        app.GetSessionArbiter().ForceSwitchTo(DeviceMode::kConversation);
        if (auto* display = board.GetDisplay()) {
            display->ShowNotification("内存不足，无法启动会议录音", 3000);
        }
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        session_id_.clear();
        stop_reason_ = "user_long_press";
        next_seq_ = 1;
        uploaded_chunks_ = 0;
        uploaded_frames_ = 0;
    }

    recording_start_ms_ = NowMs();
    drain_start_ms_.store(0);
    tick_counter_ = 0;
    low_battery_streak_ = 0;
    stop_upload_requested_.store(false);
    network_ok_.store(true);
    low_battery_triggered_.store(false);
    stop_hold_progress_pct_.store(0);

    // Wake power-save timer and keep device awake (CanEnterSleepMode returns false while active).
    board.SetPowerSaveLevel(PowerSaveLevel::BALANCED);
    if (auto* bl = board.GetBacklight()) {
        bl->SetBrightness(kRecordingBacklightBrightness, false);
    }

    RefreshBatteryStatus();
    ESP_LOGI(TAG, "Meeting battery at start: level=%d%% vbus=%d charging=%d discharging=%d",
             battery_level_.load(), battery_vbus_in_.load() ? 1 : 0,
             battery_charging_.load() ? 1 : 0, battery_discharging_.load() ? 1 : 0);

    // Enable meeting recording FIRST so audio input stays continuously active without an idle gap,
    // then disable AFE voice processing & wake word detection.
    audio.EnableMeetingRecording(true, [this](const uint8_t* data, size_t len, uint32_t dur_ms) {
        PushOpusFrame(data, len, dur_ms);
    });
    audio.EnableVoiceProcessing(false);
    audio.EnableWakeWordDetection(false);

    // Launch decoupled background HTTP upload task.
    BaseType_t ret = xTaskCreate(
        UploadTaskEntry,
        "meeting_upload",
        kUploadTaskStackBytes,
        this,
        3,
        &upload_task_handle_);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create meeting_upload task");
        state_.store(MeetingState::kIdle);
        audio.EnableMeetingRecording(false);
        FreeRingBuffer();
        if (auto* bl = board.GetBacklight()) {
            bl->RestoreBrightness();
        }
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        app.GetSessionArbiter().ForceSwitchTo(DeviceMode::kConversation);
        return false;
    }

    PushUiUpdate();
    LogResourceSnapshot("start_ready");
    ESP_LOGI(TAG, "Meeting recording started (PSRAM ring=%u KB, base_url=%s)",
             static_cast<unsigned>(ring_capacity_ / 1024), ResolveBaseUrl().c_str());
    return true;
}

void MeetingRecorder::CompleteStopOnMainThread() {
    auto& app = Application::GetInstance();
    auto& board = Board::GetInstance();

    app.GetAudioService().EnableMeetingRecording(false);
    FreeRingBuffer();

    state_.store(MeetingState::kIdle);
    stop_hold_progress_pct_.store(0);
    low_battery_triggered_.store(false);

    if (auto* display = board.GetDisplay()) {
        MeetingUiState hidden{};
        hidden.visible = false;
        display->UpdateMeetingOverlay(hidden);
        display->SetMeetingStartHoldProgress(0);
    }

    if (auto* bl = board.GetBacklight()) {
        bl->RestoreBrightness();
    }
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    // Ensure clean return to conversation standby mode via SessionArbiter.
    app.GetSessionArbiter().ForceSwitchTo(DeviceMode::kConversation);

    ESP_LOGI(TAG, "Meeting recording stopped cleanly; restored standby & wake word");
}

void MeetingRecorder::AllocateRingBuffer() {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    if (ring_buf_ != nullptr) {
        heap_caps_free(ring_buf_);
        ring_buf_ = nullptr;
    }
    static constexpr size_t kCandidateSizes[] = {
        2048 * 1024,
        1536 * 1024,
        1024 * 1024,
    };
    for (size_t sz : kCandidateSizes) {
        uint8_t* ptr = static_cast<uint8_t*>(
            heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (ptr != nullptr) {
            ring_buf_ = ptr;
            ring_capacity_ = sz;
            break;
        }
        ESP_LOGW(TAG, "PSRAM alloc %u KB failed, trying fallback", static_cast<unsigned>(sz / 1024));
    }
    ring_head_ = 0;
    ring_tail_ = 0;
    ring_used_ = 0;
    buffered_frames_ = 0;
    total_recorded_frames_ = 0;
    dropped_frames_ = 0;
    head_abs_byte_ = 0;
    head_abs_frame_ = 0;
}

void MeetingRecorder::FreeRingBuffer() {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    if (ring_buf_ != nullptr) {
        heap_caps_free(ring_buf_);
        ring_buf_ = nullptr;
    }
    ring_capacity_ = 0;
    ring_head_ = 0;
    ring_tail_ = 0;
    ring_used_ = 0;
    buffered_frames_ = 0;
}

void MeetingRecorder::ReadFromRingLocked(size_t offset, uint8_t* dst, size_t len) const {
    if (len == 0) {
        return;
    }
    size_t first = std::min(len, ring_capacity_ - offset);
    std::memcpy(dst, ring_buf_ + offset, first);
    if (len > first) {
        std::memcpy(dst + first, ring_buf_, len - first);
    }
}

void MeetingRecorder::WriteToRingLocked(size_t offset, const uint8_t* src, size_t len) {
    if (len == 0) {
        return;
    }
    size_t first = std::min(len, ring_capacity_ - offset);
    std::memcpy(ring_buf_ + offset, src, first);
    if (len > first) {
        std::memcpy(ring_buf_, src + first, len - first);
    }
}

bool MeetingRecorder::EvictOldestFrameLocked() {
    if (ring_used_ < 2 || buffered_frames_ == 0) {
        ring_head_ = 0;
        ring_tail_ = 0;
        ring_used_ = 0;
        buffered_frames_ = 0;
        return false;
    }
    uint8_t hdr[2];
    ReadFromRingLocked(ring_head_, hdr, 2);
    uint16_t frame_len = static_cast<uint16_t>(hdr[0]) | (static_cast<uint16_t>(hdr[1]) << 8);
    size_t total = 2 + static_cast<size_t>(frame_len);
    if (total > ring_used_) {
        // Defensive recovery against any corrupted header: clear buffer rather than loop forever.
        ring_head_ = ring_tail_;
        ring_used_ = 0;
        buffered_frames_ = 0;
        dropped_frames_++;
        return false;
    }
    ring_head_ = (ring_head_ + total) % ring_capacity_;
    ring_used_ -= total;
    buffered_frames_--;
    dropped_frames_++;
    head_abs_byte_ += total;
    head_abs_frame_ += 1;
    return true;
}

void MeetingRecorder::PushOpusFrame(const uint8_t* data, size_t len, uint32_t duration_ms) {
    (void)duration_ms;
    if (data == nullptr || len == 0 || len > 0xFFFF) {
        return;
    }
    if (state_.load() != MeetingState::kRecording) {
        return;
    }

    const size_t need = 2 + len;
    std::lock_guard<std::mutex> lock(ring_mutex_);
    if (ring_buf_ == nullptr || need > ring_capacity_) {
        return;
    }

    while (ring_capacity_ - ring_used_ < need) {
        if (!EvictOldestFrameLocked()) {
            break;
        }
    }
    if (ring_capacity_ - ring_used_ < need) {
        return;
    }

    uint8_t hdr[2] = {
        static_cast<uint8_t>(len & 0xFF),
        static_cast<uint8_t>((len >> 8) & 0xFF),
    };
    WriteToRingLocked(ring_tail_, hdr, 2);
    ring_tail_ = (ring_tail_ + 2) % ring_capacity_;
    WriteToRingLocked(ring_tail_, data, len);
    ring_tail_ = (ring_tail_ + len) % ring_capacity_;
    ring_used_ += need;
    buffered_frames_++;
    total_recorded_frames_++;
    if (total_recorded_frames_ <= 5 || (total_recorded_frames_ % 50 == 0)) {
        ESP_LOGI(TAG, "Meeting Opus frame #%lu: len=%u bytes",
                 static_cast<unsigned long>(total_recorded_frames_), static_cast<unsigned>(len));
    }
}

bool MeetingRecorder::PeekChunkToUpload(PendingChunk& out, bool force_flush) {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    if (ring_buf_ == nullptr || ring_used_ == 0 || buffered_frames_ == 0) {
        return false;
    }

    uint32_t buffered_ms = buffered_frames_ * kFrameDurationMs;
    if (!force_flush && buffered_ms < kChunkTargetDurationMs && ring_used_ < kChunkMinBytes) {
        return false;
    }

    out.payload.clear();
    out.frame_count = 0;
    out.start_abs_byte = head_abs_byte_;
    out.start_abs_frame = head_abs_frame_;

    size_t cursor = ring_head_;
    size_t remaining = ring_used_;
    uint32_t frames_left = buffered_frames_;
    out.payload.reserve(std::min(ring_used_, kChunkMaxBytes));

    while (remaining >= 2 && frames_left > 0) {
        uint8_t hdr[2];
        ReadFromRingLocked(cursor, hdr, 2);
        uint16_t frame_len = static_cast<uint16_t>(hdr[0]) | (static_cast<uint16_t>(hdr[1]) << 8);
        size_t entry_size = 2 + static_cast<size_t>(frame_len);
        if (entry_size > remaining) {
            break;
        }
        if (!out.payload.empty() && out.payload.size() + entry_size > kChunkMaxBytes) {
            break;
        }
        size_t old_size = out.payload.size();
        out.payload.resize(old_size + entry_size);
        ReadFromRingLocked(cursor, reinterpret_cast<uint8_t*>(out.payload.data() + old_size),
                           entry_size);
        cursor = (cursor + entry_size) % ring_capacity_;
        remaining -= entry_size;
        frames_left--;
        out.frame_count++;
    }

    return out.frame_count > 0 && !out.payload.empty();
}

void MeetingRecorder::ConsumeUploadedChunk(const PendingChunk& chunk) {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    if (ring_buf_ == nullptr) {
        return;
    }

    uint64_t end_abs_byte = chunk.start_abs_byte + chunk.payload.size();
    uint64_t end_abs_frame = chunk.start_abs_frame + chunk.frame_count;

    if (end_abs_byte <= head_abs_byte_) {
        // Already evicted by overflow while upload was in flight.
        return;
    }

    size_t bytes_to_advance = static_cast<size_t>(end_abs_byte - head_abs_byte_);
    uint32_t frames_to_advance =
        (end_abs_frame > head_abs_frame_) ? static_cast<uint32_t>(end_abs_frame - head_abs_frame_) : 0;

    if (bytes_to_advance > ring_used_) {
        bytes_to_advance = ring_used_;
    }
    if (frames_to_advance > buffered_frames_) {
        frames_to_advance = buffered_frames_;
    }

    ring_head_ = (ring_head_ + bytes_to_advance) % ring_capacity_;
    ring_used_ -= bytes_to_advance;
    buffered_frames_ -= frames_to_advance;
    head_abs_byte_ += bytes_to_advance;
    head_abs_frame_ += frames_to_advance;
}

std::string MeetingRecorder::ResolveBaseUrl() const {
    const auto route = NetworkRoute::Resolve();
    ESP_LOGI(TAG, "Resolved meeting base_url: route=%s ssid=%s url=%s",
             route.mode_name(), route.ssid.empty() ? "<empty>" : route.ssid.c_str(),
             route.base_url.c_str());
    return route.base_url;
}

std::string MeetingRecorder::GetApiToken() const {
#ifdef CONFIG_MEETING_API_TOKEN
    return std::string(CONFIG_MEETING_API_TOKEN);
#else
    return {};
#endif
}

bool MeetingRecorder::PostStartSession(const std::string& base_url, const std::string& token) {
    auto* network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return false;
    }
    auto http = network->CreateHttp(4);
    if (!http) {
        return false;
    }

    CJsonUniquePtr req(cJSON_CreateObject());
    if (!req) {
        return false;
    }
    std::string device_id = SystemInfo::GetMacAddress();
    cJSON_AddStringToObject(req.get(), "device_id", device_id.c_str());
    cJSON_AddNumberToObject(req.get(), "sample_rate", 16000);
    cJSON_AddNumberToObject(req.get(), "frame_ms", kFrameDurationMs);
    CJsonStringUniquePtr body(cJSON_PrintUnformatted(req.get()));
    if (!body) {
        return false;
    }

    http->SetTimeout(8000);
    http->SetHeader("Content-Type", "application/json");
    ApplyAuthHeaders(http.get(), token);
    http->SetContent(std::string(body.get()));

    std::string url = base_url + "/api/meeting/start";
    if (auto opened = http->Open("POST", url); !opened) {
        ESP_LOGW(TAG, "POST /api/meeting/start open failed: %s", opened.error().ToString().c_str());
        return false;
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        ESP_LOGW(TAG, "POST /api/meeting/start status=%d", status ? *status : -1);
        http->Close();
        return false;
    }
    std::string resp_body = http->ReadAll();
    http->Close();

    CJsonUniquePtr resp(cJSON_ParseWithLength(resp_body.data(), resp_body.size()));
    if (!resp || !cJSON_IsObject(resp.get())) {
        ESP_LOGW(TAG, "Invalid JSON from /api/meeting/start");
        return false;
    }
    cJSON* sid = cJSON_GetObjectItem(resp.get(), "session_id");
    if (!cJSON_IsString(sid) || sid->valuestring == nullptr || sid->valuestring[0] == '\0') {
        ESP_LOGW(TAG, "Missing session_id in /api/meeting/start response");
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        session_id_ = sid->valuestring;
    }
    ESP_LOGI(TAG, "Meeting session started: %s", sid->valuestring);
    LogResourceSnapshot("post_start_ok");
    return true;
}

bool MeetingRecorder::PostChunk(const std::string& base_url, const std::string& token,
                                uint32_t seq, uint32_t duration_ms, const std::string& payload) {
    auto* network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return false;
    }
    auto http = network->CreateHttp(4);
    if (!http) {
        return false;
    }

    std::string sid;
    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        sid = session_id_;
    }
    if (sid.empty()) {
        return false;
    }

    char query[160];
    snprintf(query, sizeof(query), "/api/meeting/chunk?session_id=%s&seq=%lu&duration_ms=%lu",
             sid.c_str(), static_cast<unsigned long>(seq), static_cast<unsigned long>(duration_ms));

    http->SetTimeout(12000);
    http->SetHeader("Content-Type", "application/octet-stream");
    http->SetHeader("Content-Length", std::to_string(payload.size()));
    ApplyAuthHeaders(http.get(), token);

    std::string url = base_url + query;
    if (auto opened = http->Open("POST", url); !opened) {
        ESP_LOGW(TAG, "POST chunk seq=%lu open failed: %s", static_cast<unsigned long>(seq),
                 opened.error().ToString().c_str());
        return false;
    }
    constexpr size_t kWriteSliceBytes = 8192;
    size_t offset = 0;
    while (offset < payload.size()) {
        size_t slice = std::min(kWriteSliceBytes, payload.size() - offset);
        auto wrote = http->Write(payload.data() + offset, slice);
        if (!wrote || *wrote != static_cast<int>(slice)) {
            ESP_LOGW(TAG, "POST chunk seq=%lu write failed at %u/%u",
                     static_cast<unsigned long>(seq), static_cast<unsigned>(offset),
                     static_cast<unsigned>(payload.size()));
            http->Close();
            return false;
        }
        offset += slice;
    }
    auto status = http->GetStatusCode();
    bool ok = status.has_value() && (*status == 200);
    if (ok) {
        (void)http->ReadAll();
    } else {
        ESP_LOGW(TAG, "POST chunk seq=%lu status=%d", static_cast<unsigned long>(seq),
                 status ? *status : -1);
    }
    http->Close();
    if (seq == 1) {
        LogResourceSnapshot("post_chunk_1");
    }
    return ok;
}

bool MeetingRecorder::PostFinish(const std::string& base_url, const std::string& token) {
    std::string sid;
    std::string reason;
    uint32_t total_chunks = 0;
    uint32_t total_dur_ms = 0;
    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        sid = session_id_;
        reason = stop_reason_;
        total_chunks = uploaded_chunks_;
        total_dur_ms = uploaded_frames_ * kFrameDurationMs;
    }
    if (sid.empty()) {
        return false;
    }

    auto* network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return false;
    }
    auto http = network->CreateHttp(4);
    if (!http) {
        return false;
    }

    CJsonUniquePtr req(cJSON_CreateObject());
    if (!req) {
        return false;
    }
    cJSON_AddStringToObject(req.get(), "session_id", sid.c_str());
    cJSON_AddNumberToObject(req.get(), "total_chunks", total_chunks);
    cJSON_AddNumberToObject(req.get(), "total_duration_ms", total_dur_ms);
    cJSON_AddStringToObject(req.get(), "stop_reason", reason.c_str());
    CJsonStringUniquePtr body(cJSON_PrintUnformatted(req.get()));
    if (!body) {
        return false;
    }

    http->SetTimeout(8000);
    http->SetHeader("Content-Type", "application/json");
    ApplyAuthHeaders(http.get(), token);
    http->SetContent(std::string(body.get()));

    std::string url = base_url + "/api/meeting/finish";
    if (auto opened = http->Open("POST", url); !opened) {
        ESP_LOGW(TAG, "POST /api/meeting/finish open failed: %s",
                 opened.error().ToString().c_str());
        return false;
    }
    auto status = http->GetStatusCode();
    bool ok = status.has_value() && (*status == 202 || *status == 200);
    if (ok) {
        (void)http->ReadAll();
        ESP_LOGI(TAG, "POST /api/meeting/finish accepted (status=%d, chunks=%lu, dur_ms=%lu)",
                 *status, static_cast<unsigned long>(total_chunks),
                 static_cast<unsigned long>(total_dur_ms));
    } else {
        ESP_LOGW(TAG, "POST /api/meeting/finish failed status=%d", status ? *status : -1);
    }
    http->Close();
    return ok;
}

void MeetingRecorder::SleepInterruptibleMs(int ms) {
    int slept = 0;
    while (slept < ms && !stop_upload_requested_.load()) {
        int step = std::min(200, ms - slept);
        vTaskDelay(pdMS_TO_TICKS(step));
        slept += step;
        if (state_.load() == MeetingState::kDraining && slept >= 200) {
            break;
        }
    }
}

void MeetingRecorder::UploadTaskEntry(void* arg) {
    auto* self = static_cast<MeetingRecorder*>(arg);
    self->UploadTaskLoop();
    self->LogResourceSnapshot("upload_exit");
    self->upload_task_handle_ = nullptr;
    Application::GetInstance().Schedule([self]() { self->CompleteStopOnMainThread(); });
    vTaskDelete(nullptr);
}

void MeetingRecorder::UploadTaskLoop() {
    const std::string token = GetApiToken();
    int start_retry_ms = 2000;
    int chunk_backoff_ms = 1000;
    PendingChunk chunk;
    chunk.payload.reserve(kChunkMaxBytes);

    while (!stop_upload_requested_.load()) {
        const auto cur_state = state_.load();
        const bool draining = (cur_state == MeetingState::kDraining);
        const int64_t drain_timeout_ms =
            low_battery_triggered_.load() ? kLowBatteryDrainTimeoutMs : kDrainTimeoutMs;
        if (draining && (NowMs() - drain_start_ms_.load() >= drain_timeout_ms)) {
            ESP_LOGW(TAG, "Meeting drain timed out after %lld ms",
                     static_cast<long long>(drain_timeout_ms));
            break;
        }

        bool has_session = false;
        {
            std::lock_guard<std::mutex> lock(meta_mutex_);
            has_session = !session_id_.empty();
        }

        if (!has_session) {
            const std::string base_url = ResolveBaseUrl();
            if (base_url.empty()) {
                ESP_LOGE(TAG, "Cannot resolve meeting server base URL");
            } else if (PostStartSession(base_url, token)) {
                network_ok_.store(true);
                start_retry_ms = 2000;
                continue;
            }
            network_ok_.store(false);
            if (draining) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            } else {
                SleepInterruptibleMs(start_retry_ms);
                start_retry_ms = std::min(start_retry_ms + 1000, 5000);
            }
            continue;
        }

        if (PeekChunkToUpload(chunk, draining)) {
            uint32_t seq = 1;
            {
                std::lock_guard<std::mutex> lock(meta_mutex_);
                seq = next_seq_;
            }
            uint32_t dur_ms = chunk.frame_count * kFrameDurationMs;
            const std::string base_url = ResolveBaseUrl();
            if (base_url.empty()) {
                ESP_LOGE(TAG, "Cannot resolve meeting server base URL");
            }
            if (!base_url.empty() && PostChunk(base_url, token, seq, dur_ms, chunk.payload)) {
                ConsumeUploadedChunk(chunk);
                {
                    std::lock_guard<std::mutex> lock(meta_mutex_);
                    next_seq_++;
                    uploaded_chunks_++;
                    uploaded_frames_ += chunk.frame_count;
                }
                network_ok_.store(true);
                chunk_backoff_ms = 1000;
                ESP_LOGI(TAG, "Uploaded meeting chunk seq=%lu (%u bytes, %lu ms, frames=%lu, avg=%u B)",
                         static_cast<unsigned long>(seq),
                         static_cast<unsigned>(chunk.payload.size()),
                         static_cast<unsigned long>(dur_ms),
                         static_cast<unsigned long>(chunk.frame_count),
                         chunk.frame_count > 0
                             ? static_cast<unsigned>(chunk.payload.size() / chunk.frame_count)
                             : 0u);
            } else {
                network_ok_.store(false);
                if (draining) {
                    vTaskDelay(pdMS_TO_TICKS(std::min(chunk_backoff_ms, 2000)));
                } else {
                    SleepInterruptibleMs(chunk_backoff_ms);
                }
                chunk_backoff_ms = std::min(chunk_backoff_ms * 2, 15000);
            }
            continue;
        }

        if (draining) {
            // All buffered tail frames uploaded; notify server /api/meeting/finish.
            bool finished = false;
            for (int attempt = 0; attempt < 3; ++attempt) {
                if (NowMs() - drain_start_ms_.load() >= drain_timeout_ms) {
                    break;
                }
                const std::string base_url = ResolveBaseUrl();
                if (!base_url.empty() && PostFinish(base_url, token)) {
                    finished = true;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            if (!finished) {
                ESP_LOGW(TAG, "Meeting /finish did not get 202 before exit");
            }
            break;
        }

        SleepInterruptibleMs(300);
    }
}

void MeetingRecorder::RefreshBatteryStatus() {
    int level = -1;
    bool charging = false;
    bool discharging = false;
    auto& board = Board::GetInstance();
    if (board.GetBatteryLevel(level, charging, discharging)) {
        battery_level_.store(level);
        battery_charging_.store(charging);
        battery_discharging_.store(discharging);
    }
    battery_vbus_in_.store(board.IsVbusIn());
}

void MeetingRecorder::PushUiUpdate() {
    auto* display = Board::GetInstance().GetDisplay();
    if (display == nullptr) {
        return;
    }

    MeetingUiState ui{};
    auto cur = state_.load();
    ui.visible = (cur == MeetingState::kRecording || cur == MeetingState::kDraining);
    ui.draining = (cur == MeetingState::kDraining);
    ui.network_ok = network_ok_.load();
    ui.low_battery_warning = low_battery_triggered_.load();
    ui.battery_level = battery_level_.load();
    ui.charging = battery_charging_.load();
    ui.hold_progress_pct = stop_hold_progress_pct_.load();

    {
        std::lock_guard<std::mutex> lock(ring_mutex_);
        ui.recorded_sec = (total_recorded_frames_ * kFrameDurationMs) / 1000;
        ui.buffered_sec = (buffered_frames_ * kFrameDurationMs) / 1000;
        ui.dropped_frames = dropped_frames_;
        ui.buffer_overflow = (dropped_frames_ > 0);
    }
    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        ui.uploaded_sec = (uploaded_frames_ * kFrameDurationMs) / 1000;
    }

    display->UpdateMeetingOverlay(ui);
}
