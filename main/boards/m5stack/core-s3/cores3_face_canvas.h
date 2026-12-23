#ifndef CORES3_FACE_CANVAS_H
#define CORES3_FACE_CANVAS_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "cores3_expression_port.h"

#ifdef ESP_PLATFORM
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
#endif

// Renderer-agnostic PSRAM RGB565 LVGL canvas host & frame scheduler.
// Drives rendering via IFaceRenderer and body motion via IBodyMotionSink without
// depending on any concrete face engine header.
class CoreS3FaceCanvas {
public:
    struct CommitHooks {
        std::function<bool(int timeout_ms)> lock;
        std::function<void()> unlock;
        std::function<bool()> is_visible;
    };

    CoreS3FaceCanvas() = default;
    ~CoreS3FaceCanvas();

    CoreS3FaceCanvas(const CoreS3FaceCanvas&) = delete;
    CoreS3FaceCanvas& operator=(const CoreS3FaceCanvas&) = delete;

#ifdef ESP_PLATFORM
    bool InitLocked(lv_obj_t* parent, int width, int height,
                    std::unique_ptr<IFaceRenderer> renderer = nullptr,
                    IBodyMotionSink* body_sink = nullptr);
    void DestroyObjectLocked();
    void ReleaseBuffers();

    void Start(CommitHooks hooks);
    void Stop();
#endif

    void SetRenderer(std::unique_ptr<IFaceRenderer> renderer);
    FaceRect StepFrame(uint32_t dt_ms, uint16_t* fb, int width, int height,
                       uint32_t* out_next_interval_ms = nullptr);
    uint32_t PreferredFrameIntervalMs() const;

    bool ApplyControl(const FaceControlInput& input);
    bool SetEmotion(const char* emotion);
    void LookAt(float x, float y);
    void SetSpeaking(bool speaking);
    void SetRmsProvider(std::function<float()> provider);
    bool SetThemeName(std::string_view theme_name);
    std::string GetThemeName() const;
    std::string GetSupportedThemesCsv() const;
    void SetBodyMotionSink(IBodyMotionSink* body_sink);
    void SetPaused(bool paused);
    bool IsPaused() const { return paused_.load(std::memory_order_relaxed); }
    void SetHiddenByOverlay(bool hidden);

private:
    IBodyMotionSink* ActiveBodySinkLocked();
    bool SyncBodyFreezeWithControlLocked();
    bool SyncBodyFreeze();

#ifdef ESP_PLATFORM
    static void RenderTaskEntry(void* arg);
    void RenderTaskLoop();
    bool AllocateBuffers();

    lv_obj_t* image_obj_ = nullptr;
    lv_img_dsc_t dsc_{};
    uint16_t* canvas_buf_ = nullptr;
    uint16_t* render_buf_ = nullptr;
    CommitHooks hooks_{};
    TaskHandle_t task_ = nullptr;
    std::atomic<bool> running_{false};
#endif

    int width_ = 320;
    int height_ = 240;

    mutable std::mutex control_mutex_;
    FaceControlInput control_{};
    std::function<float()> rms_provider_;
    std::string theme_name_;

    mutable std::mutex render_mutex_;
    std::unique_ptr<IFaceRenderer> face_renderer_;
    FaceRect pending_dirty_{};

    mutable std::mutex body_mutex_;
    NullBodyMotionSink default_body_sink_{};
    IBodyMotionSink* body_sink_ = &default_body_sink_;
    std::atomic<bool> body_frozen_{false};

    std::atomic<bool> paused_{false};
    std::atomic<bool> hidden_by_overlay_{false};
    std::atomic<bool> mouth_rms_enabled_{false};
};

#endif  // CORES3_FACE_CANVAS_H
