#include "cores3_face_canvas.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

#define TAG "CoreS3FaceCanvas"
#endif

namespace {

constexpr uint32_t kDefaultFrameIntervalMs = 16;
constexpr uint32_t kMaxFrameIntervalMs = 1000;
constexpr uint32_t kPausedPollMs = 50;

uint32_t ClampFrameIntervalMs(uint32_t interval_ms) {
    return std::clamp<uint32_t>(interval_ms, 1u, kMaxFrameIntervalMs);
}

bool ShouldFreezeBody(const FaceControlInput& ctrl, bool paused, bool hidden_by_overlay) {
    return paused || hidden_by_overlay || ctrl.face_paused || ctrl.screen_off ||
           ctrl.activity_phase == ActivityPhase::kMuted ||
           ctrl.activity_phase == ActivityPhase::kMeeting;
}

#ifdef ESP_PLATFORM
FaceRect ClampFaceRect(const FaceRect& r, int max_w, int max_h) {
    const int x0 = std::max(0, r.x);
    const int y0 = std::max(0, r.y);
    const int x1 = std::min(max_w, r.x + r.w);
    const int y1 = std::min(max_h, r.y + r.h);
    return FaceRect{x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}

FaceRect UniteFaceRect(const FaceRect& a, const FaceRect& b) {
    if (a.IsEmpty()) return b;
    if (b.IsEmpty()) return a;
    const int x0 = std::min(a.x, b.x);
    const int y0 = std::min(a.y, b.y);
    const int x1 = std::max(a.x + a.w, b.x + b.w);
    const int y1 = std::max(a.y + a.h, b.y + b.h);
    return FaceRect{x0, y0, x1 - x0, y1 - y0};
}
#endif

}  // namespace

CoreS3FaceCanvas::~CoreS3FaceCanvas() {
#ifdef ESP_PLATFORM
    Stop();
    ReleaseBuffers();
#endif
}

IBodyMotionSink* CoreS3FaceCanvas::ActiveBodySinkLocked() {
    return (body_sink_ != nullptr) ? body_sink_ : &default_body_sink_;
}

bool CoreS3FaceCanvas::SyncBodyFreezeWithControlLocked() {
    const bool freeze = ShouldFreezeBody(
        control_, paused_.load(std::memory_order_acquire),
        hidden_by_overlay_.load(std::memory_order_acquire));
    std::lock_guard<std::mutex> body_lock(body_mutex_);
    body_frozen_.store(freeze, std::memory_order_release);
    if (freeze) {
        ActiveBodySinkLocked()->EmergencyStop();
    }
    return freeze;
}

bool CoreS3FaceCanvas::SyncBodyFreeze() {
    std::lock_guard<std::mutex> ctrl_lock(control_mutex_);
    return SyncBodyFreezeWithControlLocked();
}

void CoreS3FaceCanvas::SetRenderer(std::unique_ptr<IFaceRenderer> renderer) {
    std::string init_theme;
    {
        std::lock_guard<std::mutex> ctrl_lock(control_mutex_);
        init_theme = theme_name_;
    }
    {
        std::lock_guard<std::mutex> render_lock(render_mutex_);
        face_renderer_ = std::move(renderer);
        if (face_renderer_ != nullptr) {
            if (!init_theme.empty()) {
                face_renderer_->SetTheme(init_theme);
            }
            face_renderer_->InvalidateAll();
            init_theme = face_renderer_->GetTheme();
        }
        pending_dirty_ = FaceRect{};
    }
    {
        std::lock_guard<std::mutex> ctrl_lock(control_mutex_);
        theme_name_ = init_theme;
    }
}

FaceRect CoreS3FaceCanvas::StepFrame(uint32_t dt_ms, uint16_t* fb, int width, int height,
                                     uint32_t* out_next_interval_ms) {
    FaceControlInput local_ctrl{};
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        local_ctrl = control_;
        if (!mouth_rms_enabled_.load(std::memory_order_relaxed)) {
            local_ctrl.speech_rms = 0.0f;
        } else if (rms_provider_) {
            const float raw_rms = rms_provider_();
            local_ctrl.speech_rms =
                std::isfinite(raw_rms) ? std::clamp(raw_rms, 0.0f, 1.0f) : 0.0f;
            local_ctrl.mouth_rms_enabled = true;
        }
    }

    const bool paused = paused_.load(std::memory_order_acquire);
    const bool hidden = hidden_by_overlay_.load(std::memory_order_acquire);
    if (ShouldFreezeBody(local_ctrl, paused, hidden) ||
        body_frozen_.load(std::memory_order_acquire)) {
        SyncBodyFreeze();
        {
            std::lock_guard<std::mutex> render_lock(render_mutex_);
            if (face_renderer_ != nullptr) {
                FaceControlInput frozen_ctrl = local_ctrl;
                frozen_ctrl.face_paused = true;
                face_renderer_->ApplyControl(frozen_ctrl);
                BodyMotionDirective unused_dir{};
                face_renderer_->StepAndRender(0, nullptr, width, height, &unused_dir);
            }
        }
        if (out_next_interval_ms != nullptr) {
            *out_next_interval_ms = kPausedPollMs;
        }
        return FaceRect{};
    }

    FaceRect dirty{};
    BodyMotionDirective body_dir = BodyMotionDirective::Frozen();
    uint32_t next_interval_ms = kDefaultFrameIntervalMs;
    {
        std::lock_guard<std::mutex> render_lock(render_mutex_);
        if (face_renderer_ != nullptr) {
            face_renderer_->ApplyControl(local_ctrl);
            dirty = face_renderer_->StepAndRender(dt_ms, fb, width, height, &body_dir);
            next_interval_ms = ClampFrameIntervalMs(face_renderer_->PreferredFrameIntervalMs());
        }
    }

    bool body_applied = false;
    {
        std::lock_guard<std::mutex> body_lock(body_mutex_);
        if (!body_frozen_.load(std::memory_order_acquire)) {
            ActiveBodySinkLocked()->ApplyDirective(body_dir);
            body_applied = true;
        }
    }
    if (!body_applied) {
        std::lock_guard<std::mutex> render_lock(render_mutex_);
        if (face_renderer_ != nullptr) {
            face_renderer_->InvalidateAll();
        }
        if (out_next_interval_ms != nullptr) {
            *out_next_interval_ms = kPausedPollMs;
        }
        return FaceRect{};
    }

    if (out_next_interval_ms != nullptr) {
        *out_next_interval_ms = next_interval_ms;
    }
    return dirty;
}

uint32_t CoreS3FaceCanvas::PreferredFrameIntervalMs() const {
    std::lock_guard<std::mutex> render_lock(render_mutex_);
    if (face_renderer_ == nullptr) {
        return kDefaultFrameIntervalMs;
    }
    return ClampFrameIntervalMs(face_renderer_->PreferredFrameIntervalMs());
}

bool CoreS3FaceCanvas::ApplyControl(const FaceControlInput& input) {
    const bool derived_paused =
        input.face_paused || input.screen_off ||
        input.activity_phase == ActivityPhase::kMuted ||
        input.activity_phase == ActivityPhase::kMeeting;
    mouth_rms_enabled_.store(input.mouth_rms_enabled, std::memory_order_release);
    {
        std::lock_guard<std::mutex> ctrl_lock(control_mutex_);
        control_ = input;
        paused_.store(derived_paused, std::memory_order_release);
        SyncBodyFreezeWithControlLocked();
    }
    bool recognized = false;
    ResolveEmotionCanonical(input.EmotionView(), &recognized);
    return recognized;
}

bool CoreS3FaceCanvas::SetEmotion(const char* emotion) {
    if (emotion == nullptr || emotion[0] == '\0') {
        return false;
    }
    bool recognized = false;
    ResolveEmotionCanonical(emotion, &recognized);
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        control_.SetEmotion(emotion);
    }
    return recognized;
}

void CoreS3FaceCanvas::LookAt(float x, float y) {
    const float lx = std::isfinite(x) ? std::clamp(x, -1.0f, 1.0f) : 0.0f;
    const float ly = std::isfinite(y) ? std::clamp(y, -1.0f, 1.0f) : 0.0f;
    std::lock_guard<std::mutex> lock(control_mutex_);
    control_.look_x = lx;
    control_.look_y = ly;
    control_.look_active = (lx != 0.0f || ly != 0.0f);
}

void CoreS3FaceCanvas::SetSpeaking(bool speaking) {
    mouth_rms_enabled_.store(speaking, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(control_mutex_);
    control_.mouth_rms_enabled = speaking;
}

void CoreS3FaceCanvas::SetRmsProvider(std::function<float()> provider) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    rms_provider_ = std::move(provider);
}

bool CoreS3FaceCanvas::SetThemeName(std::string_view theme_name) {
    std::string canonical_theme;
    {
        std::lock_guard<std::mutex> render_lock(render_mutex_);
        if (face_renderer_ != nullptr) {
            if (!face_renderer_->SetTheme(theme_name)) {
                return false;
            }
            canonical_theme = face_renderer_->GetTheme();
        } else {
            canonical_theme.assign(theme_name);
        }
    }
    {
        std::lock_guard<std::mutex> ctrl_lock(control_mutex_);
        theme_name_ = canonical_theme;
    }
    return true;
}

std::string CoreS3FaceCanvas::GetThemeName() const {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (!theme_name_.empty()) {
        return theme_name_;
    }
    return "tinted";
}

std::string CoreS3FaceCanvas::GetSupportedThemesCsv() const {
    std::lock_guard<std::mutex> render_lock(render_mutex_);
    if (face_renderer_ == nullptr) {
        return "tinted,white,cyan";
    }
    const char* csv = face_renderer_->SupportedThemesCsv();
    return (csv != nullptr && csv[0] != '\0') ? std::string(csv) : std::string("default");
}

void CoreS3FaceCanvas::SetBodyMotionSink(IBodyMotionSink* body_sink) {
    std::lock_guard<std::mutex> lock(body_mutex_);
    body_sink_ = (body_sink != nullptr) ? body_sink : &default_body_sink_;
    if (body_frozen_.load(std::memory_order_acquire)) {
        ActiveBodySinkLocked()->EmergencyStop();
    }
}

void CoreS3FaceCanvas::SetPaused(bool paused) {
    std::lock_guard<std::mutex> ctrl_lock(control_mutex_);
    control_.face_paused = paused;
    const bool derived_paused =
        paused || control_.screen_off ||
        control_.activity_phase == ActivityPhase::kMuted ||
        control_.activity_phase == ActivityPhase::kMeeting;
    paused_.store(derived_paused, std::memory_order_release);
    SyncBodyFreezeWithControlLocked();
}

void CoreS3FaceCanvas::SetHiddenByOverlay(bool hidden) {
    std::lock_guard<std::mutex> ctrl_lock(control_mutex_);
    hidden_by_overlay_.store(hidden, std::memory_order_release);
    SyncBodyFreezeWithControlLocked();
}

#ifdef ESP_PLATFORM

bool CoreS3FaceCanvas::AllocateBuffers() {
    if (canvas_buf_ != nullptr && render_buf_ != nullptr) {
        return true;
    }
    const size_t bytes =
        static_cast<size_t>(width_) * static_cast<size_t>(height_) * sizeof(uint16_t);
    auto alloc_buf = [bytes]() -> uint16_t* {
        void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (p == nullptr) {
            p = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
        }
        if (p != nullptr) {
            std::memset(p, 0, bytes);
        }
        return static_cast<uint16_t*>(p);
    };
    if (canvas_buf_ == nullptr) {
        canvas_buf_ = alloc_buf();
    }
    if (render_buf_ == nullptr) {
        render_buf_ = alloc_buf();
    }
    if (canvas_buf_ == nullptr || render_buf_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate %uB PSRAM face buffers", static_cast<unsigned>(bytes));
        ReleaseBuffers();
        return false;
    }
    std::memset(&dsc_, 0, sizeof(dsc_));
    dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc_.header.flags = LV_IMAGE_FLAGS_MODIFIABLE;
    dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    dsc_.header.w = static_cast<uint32_t>(width_);
    dsc_.header.h = static_cast<uint32_t>(height_);
    dsc_.header.stride = static_cast<uint32_t>(width_ * sizeof(uint16_t));
    dsc_.data = reinterpret_cast<const uint8_t*>(canvas_buf_);
    dsc_.data_size = static_cast<uint32_t>(bytes);
    return true;
}

void CoreS3FaceCanvas::ReleaseBuffers() {
    if (canvas_buf_ != nullptr) {
        heap_caps_free(canvas_buf_);
        canvas_buf_ = nullptr;
    }
    if (render_buf_ != nullptr) {
        heap_caps_free(render_buf_);
        render_buf_ = nullptr;
    }
}

bool CoreS3FaceCanvas::InitLocked(lv_obj_t* parent, int width, int height,
                                  std::unique_ptr<IFaceRenderer> renderer,
                                  IBodyMotionSink* body_sink) {
    width_ = width;
    height_ = height;
    if (!AllocateBuffers()) {
        return false;
    }

    {
        std::lock_guard<std::mutex> body_lock(body_mutex_);
        body_sink_ = (body_sink != nullptr) ? body_sink : &default_body_sink_;
    }

    FaceControlInput init_ctrl{};
    std::string init_theme;
    {
        std::lock_guard<std::mutex> ctrl_lock(control_mutex_);
        init_ctrl = control_;
        init_theme = theme_name_;
    }

    BodyMotionDirective init_body = BodyMotionDirective::Frozen();
    {
        std::lock_guard<std::mutex> render_lock(render_mutex_);
        if (renderer != nullptr) {
            face_renderer_ = std::move(renderer);
        } else if (face_renderer_ == nullptr) {
            face_renderer_ = CreateDefaultFaceRenderer();
        }
        if (face_renderer_ != nullptr) {
            if (!init_theme.empty()) {
                face_renderer_->SetTheme(init_theme);
            }
            face_renderer_->ApplyControl(init_ctrl);
            face_renderer_->InvalidateAll();
            face_renderer_->StepAndRender(0, render_buf_, width_, height_, &init_body);
            init_theme = face_renderer_->GetTheme();
        }
        pending_dirty_ = FaceRect{};
    }

    {
        std::lock_guard<std::mutex> ctrl_lock(control_mutex_);
        theme_name_ = init_theme;
        std::lock_guard<std::mutex> body_lock(body_mutex_);
        const bool frozen = ShouldFreezeBody(
            control_, paused_.load(std::memory_order_acquire),
            hidden_by_overlay_.load(std::memory_order_acquire));
        body_frozen_.store(frozen, std::memory_order_release);
        if (frozen) {
            ActiveBodySinkLocked()->EmergencyStop();
        } else {
            ActiveBodySinkLocked()->ApplyDirective(init_body);
        }
    }

    std::memcpy(canvas_buf_, render_buf_, dsc_.data_size);

    image_obj_ = lv_image_create(parent);
    lv_obj_set_size(image_obj_, width_, height_);
    lv_obj_set_pos(image_obj_, 0, 0);
    lv_obj_remove_flag(image_obj_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(image_obj_, LV_OBJ_FLAG_SCROLLABLE);
    lv_image_set_src(image_obj_, &dsc_);
    return true;
}

void CoreS3FaceCanvas::DestroyObjectLocked() {
    if (image_obj_ != nullptr) {
        lv_obj_del(image_obj_);
        image_obj_ = nullptr;
    }
}

void CoreS3FaceCanvas::Start(CommitHooks hooks) {
    if (task_ != nullptr || render_buf_ == nullptr || canvas_buf_ == nullptr) {
        return;
    }
    SyncBodyFreeze();
    hooks_ = std::move(hooks);
    running_.store(true, std::memory_order_release);
    BaseType_t ok = xTaskCreatePinnedToCore(
        RenderTaskEntry, "face_canvas", 4096, this, 2, &task_, 0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create face_canvas task");
        running_.store(false, std::memory_order_release);
        task_ = nullptr;
    }
}

void CoreS3FaceCanvas::Stop() {
    running_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> body_lock(body_mutex_);
        body_frozen_.store(true, std::memory_order_release);
        ActiveBodySinkLocked()->EmergencyStop();
    }
    if (task_ != nullptr) {
        for (int i = 0; i < 40 && task_ != nullptr; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

void CoreS3FaceCanvas::RenderTaskEntry(void* arg) {
    auto* self = static_cast<CoreS3FaceCanvas*>(arg);
    self->RenderTaskLoop();
    self->task_ = nullptr;
    vTaskDelete(nullptr);
}

void CoreS3FaceCanvas::RenderTaskLoop() {
    int64_t last_us = esp_timer_get_time();
    bool body_stopped_sent = false;

    while (running_.load(std::memory_order_acquire)) {
        FaceControlInput local_ctrl{};
        {
            std::lock_guard<std::mutex> lock(control_mutex_);
            local_ctrl = control_;
            if (!mouth_rms_enabled_.load(std::memory_order_relaxed)) {
                local_ctrl.speech_rms = 0.0f;
            } else if (rms_provider_) {
                const float raw_rms = rms_provider_();
                local_ctrl.speech_rms =
                    std::isfinite(raw_rms) ? std::clamp(raw_rms, 0.0f, 1.0f) : 0.0f;
                local_ctrl.mouth_rms_enabled = true;
            }
        }

        const bool paused = paused_.load(std::memory_order_acquire);
        const bool hidden = hidden_by_overlay_.load(std::memory_order_acquire);
        if (ShouldFreezeBody(local_ctrl, paused, hidden) ||
            body_frozen_.load(std::memory_order_acquire)) {
            if (!body_stopped_sent) {
                if (!SyncBodyFreeze()) {
                    continue;
                }
                {
                    std::lock_guard<std::mutex> render_lock(render_mutex_);
                    if (face_renderer_ != nullptr) {
                        FaceControlInput frozen_ctrl = local_ctrl;
                        frozen_ctrl.face_paused = true;
                        face_renderer_->ApplyControl(frozen_ctrl);
                        BodyMotionDirective unused_dir{};
                        face_renderer_->StepAndRender(0, nullptr, width_, height_, &unused_dir);
                    }
                }
                body_stopped_sent = true;
            }
            vTaskDelay(pdMS_TO_TICKS(kPausedPollMs));
            last_us = esp_timer_get_time();
            continue;
        }
        body_stopped_sent = false;

        const int64_t now_us = esp_timer_get_time();
        uint32_t dt_ms = static_cast<uint32_t>((now_us - last_us) / 1000);
        if (dt_ms == 0) {
            dt_ms = 1;
        }
        last_us = now_us;

        FaceRect dirty{};
        BodyMotionDirective body_dir = BodyMotionDirective::Frozen();
        uint32_t next_interval_ms = kDefaultFrameIntervalMs;
        {
            std::lock_guard<std::mutex> render_lock(render_mutex_);
            if (face_renderer_ != nullptr) {
                face_renderer_->ApplyControl(local_ctrl);
                dirty = face_renderer_->StepAndRender(dt_ms, render_buf_, width_, height_, &body_dir);
                next_interval_ms = ClampFrameIntervalMs(face_renderer_->PreferredFrameIntervalMs());
            }
        }

        bool commit_frame = false;
        {
            std::lock_guard<std::mutex> body_lock(body_mutex_);
            if (!body_frozen_.load(std::memory_order_acquire) &&
                running_.load(std::memory_order_acquire)) {
                ActiveBodySinkLocked()->ApplyDirective(body_dir);
                commit_frame = true;
            }
        }

        if (!commit_frame) {
            {
                std::lock_guard<std::mutex> render_lock(render_mutex_);
                if (face_renderer_ != nullptr) {
                    face_renderer_->InvalidateAll();
                }
            }
            pending_dirty_ = FaceRect{};
            vTaskDelay(pdMS_TO_TICKS(kPausedPollMs));
            last_us = esp_timer_get_time();
            continue;
        }

        pending_dirty_ = UniteFaceRect(pending_dirty_, dirty);

        bool aborted_mid_commit = false;
        if (!pending_dirty_.IsEmpty() && hooks_.lock && hooks_.lock(10)) {
            if (body_frozen_.load(std::memory_order_acquire) ||
                !running_.load(std::memory_order_acquire)) {
                aborted_mid_commit = true;
            } else if (image_obj_ != nullptr && canvas_buf_ != nullptr &&
                       (!hooks_.is_visible || hooks_.is_visible())) {
                const FaceRect sub = ClampFaceRect(pending_dirty_, width_, height_);
                if (!sub.IsEmpty()) {
                    const size_t row_bytes = static_cast<size_t>(sub.w) * sizeof(uint16_t);
                    for (int y = sub.y; y < sub.y + sub.h; ++y) {
                        const size_t off = static_cast<size_t>(y) * width_ + sub.x;
                        std::memcpy(canvas_buf_ + off, render_buf_ + off, row_bytes);
                    }
                    lv_area_t coords{};
                    lv_obj_get_coords(image_obj_, &coords);
                    lv_area_t area{
                        coords.x1 + sub.x,
                        coords.y1 + sub.y,
                        coords.x1 + sub.x + sub.w - 1,
                        coords.y1 + sub.y + sub.h - 1,
                    };
                    lv_obj_invalidate_area(image_obj_, &area);
                }
                pending_dirty_ = FaceRect{};
            }
            hooks_.unlock();
        }
        if (aborted_mid_commit) {
            {
                std::lock_guard<std::mutex> render_lock(render_mutex_);
                if (face_renderer_ != nullptr) {
                    face_renderer_->InvalidateAll();
                }
            }
            pending_dirty_ = FaceRect{};
        }

        vTaskDelay(pdMS_TO_TICKS(next_interval_ms));
    }
}

#endif  // ESP_PLATFORM
