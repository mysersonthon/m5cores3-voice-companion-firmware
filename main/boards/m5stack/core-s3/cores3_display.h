#ifndef CORES3_DISPLAY_H
#define CORES3_DISPLAY_H

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

#ifdef ESP_PLATFORM
#include "cores3_expression_port.h"
#include "cores3_face_canvas.h"
#include "display/display.h"
#include "display/lcd_display.h"
#include "display/presentation_store.h"

#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <lvgl.h>

class LvglTheme;
#endif

namespace cores3_text {

inline constexpr size_t kDefaultM5MaxBytes = 220;

// Sanitizes LLM/system text before showing on the 2-inch M5CoreS3 screen:
// - Removes fenced code blocks (``` / ~~~, including unclosed streaming blocks)
// - Filters multi-line or long Shell/PowerShell/CLI command lines
// - Strips Markdown headings, formatting markers, link URLs, and table clutter
// - Preserves empty strings verbatim so callers can hide the subtitle bar
std::string SanitizeM5DisplayText(std::string_view input,
                                   size_t max_bytes = kDefaultM5MaxBytes);

}  // namespace cores3_text

#ifdef ESP_PLATFORM

// Manages the bottom notification flash bar (alert_bar_) on CoreS3OttoDisplay.
class CoreS3AlertBar {
public:
    CoreS3AlertBar() = default;

    void ShowLocked(const char* title, LvglTheme* theme);
    void HideLocked();
    void ApplyThemeLocked(LvglTheme* theme);
    void SyncVisibilityLocked(bool show_alert);

    bool is_active() const { return active_; }

private:
    lv_obj_t* bar_ = nullptr;
    lv_obj_t* text_label_ = nullptr;
    lv_obj_t* check_label_ = nullptr;
    bool active_ = false;
};

// Helper owned by CoreS3OttoDisplay to manage the LVGL meeting recording overlay
// and the bottom 3-second hold-to-start progress bar under DisplayLockGuard.
class CoreS3MeetingOverlay {
public:
    CoreS3MeetingOverlay() = default;

    void DestroyLocked();

    // Returns true if active state changed and the screen should invalidate.
    bool UpdateLocked(const MeetingUiState& state, LvglTheme* theme);
    void SetStartHoldProgressLocked(int progress_pct, LvglTheme* theme);
    void MoveForegroundIfActiveLocked();

    bool is_active() const { return active_; }

private:
    static const lv_font_t* GetThemeTextFont(LvglTheme* theme);
    void EnsureOverlayCreatedLocked(LvglTheme* theme);
    void EnsureStartBarCreatedLocked(LvglTheme* theme);

    lv_obj_t* overlay_ = nullptr;
    lv_obj_t* dot_ = nullptr;
    lv_obj_t* title_label_ = nullptr;
    lv_obj_t* timer_label_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* warn_label_ = nullptr;
    lv_obj_t* hint_label_ = nullptr;
    lv_obj_t* stop_bar_ = nullptr;

    lv_obj_t* start_bar_ = nullptr;
    lv_obj_t* start_label_ = nullptr;
    lv_obj_t* start_progress_ = nullptr;

    bool active_ = false;
};

class CoreS3OttoDisplay : public SpiLcdDisplay {
public:
    CoreS3OttoDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                      int width, int height, int offset_x, int offset_y,
                      bool mirror_x, bool mirror_y, bool swap_xy,
                      std::unique_ptr<IFaceRenderer> face_renderer = nullptr,
                      IBodyMotionSink* body_sink = nullptr);
    ~CoreS3OttoDisplay() override;

    void SetupUI() override;
    void SetTheme(Theme* theme) override;
    void SetStatus(const char* status) override;
    using SpiLcdDisplay::ShowNotification;
    void ShowNotification(const char* notification, int duration_ms = 3000) override;
    void UpdateStatusBar(bool update_all = false) override;
    void SetChatMessage(const char* role, const char* content) override;
    bool SetEmotion(const char* emotion) override;
    void SetPowerSaveMode(bool on) override;

    bool SupportsRenderState() const override { return true; }
    void ApplyRenderState(const RenderState& state) override;

    void ShowAlertFlash(const char* title, const char* subtitle) override;
    void HideAlertFlash() override;
    void UpdateMeetingOverlay(const MeetingUiState& state) override;
    void SetMeetingStartHoldProgress(int progress_pct) override;

    // Real-time procedural pet controls (thread-safe)
    void LookAt(float x, float y);
    void SetSpeaking(bool speaking);
    bool SetThemeName(std::string_view theme_name, bool persist = true);
    std::string GetThemeName() const;
    std::string GetSupportedThemesCsv() const;
    void SetBodyMotionSink(IBodyMotionSink* body_sink);

    void SetFacePaused(bool paused);
    bool IsFacePaused() const { return face_canvas_.IsPaused(); }

private:
    static void SetHiddenIfChangedLocked(lv_obj_t* obj, bool hidden);
    static void MoveForegroundIfNeededLocked(lv_obj_t* obj);
    void StyleBottomBarLocked();
    void ProjectLvglStateLocked(const RenderState& state);

    lv_obj_t* offline_badge_ = nullptr;
    CoreS3AlertBar alert_bar_;
    CoreS3MeetingOverlay meeting_overlay_;
    CoreS3FaceCanvas face_canvas_;
    std::unique_ptr<IFaceRenderer> pending_face_renderer_;
    IBodyMotionSink* body_sink_ = nullptr;
    std::string theme_name_ = "tinted";

    RenderState last_applied_state_{};
    bool has_applied_state_ = false;
};

#endif  // ESP_PLATFORM

#endif  // CORES3_DISPLAY_H
