#include "cores3_display.h"

#include <algorithm>
#include <array>
#include <cctype>

#ifdef ESP_PLATFORM
#include "application.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "meeting_recorder.h"
#include "settings.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <material_symbols.h>

#include <cstdio>
#include <cstring>
#endif

// ---- SanitizeM5DisplayText (pure C++23) ------------------------------------

namespace cores3_text {
namespace {

std::string_view TrimSv(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

bool StartsWithAsciiNoCase(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool ContainsSv(std::string_view s, std::string_view needle) {
    return s.find(needle) != std::string_view::npos;
}

bool IsTableSeparatorLine(std::string_view line) {
    line = TrimSv(line);
    if (line.empty() || line.find('|') == std::string_view::npos) {
        return false;
    }
    bool has_dash = false;
    for (char ch : line) {
        if (ch == '-') {
            has_dash = true;
        } else if (ch != '|' && ch != ':' && ch != ' ' && ch != '\t') {
            return false;
        }
    }
    return has_dash;
}

bool IsShellCommandStart(std::string_view line) {
    static constexpr std::array<std::string_view, 32> kCmdPrefixes = {
        "PS>", "PS ", "$ ", "#!", "pwsh ", "pwsh.exe", "powershell",
        "idf.py", "git ", "python ", "python3 ", "pip ", "pip3 ",
        "npm ", "npx ", "node ", "curl ", "wget ", "ssh ", "scp ",
        "sudo ", "docker ", "kubectl ", "cmake ", "ninja ", "export ",
        "set-location", "get-", "set-", "new-", "remove-", "invoke-",
    };
    for (const auto prefix : kCmdPrefixes) {
        if (StartsWithAsciiNoCase(line, prefix)) {
            return true;
        }
    }
    if (StartsWithAsciiNoCase(line, "$env:") || StartsWithAsciiNoCase(line, "cd ") ||
        StartsWithAsciiNoCase(line, "ls ") || StartsWithAsciiNoCase(line, "cat ") ||
        StartsWithAsciiNoCase(line, "grep ") || StartsWithAsciiNoCase(line, "rg ")) {
        return true;
    }
    return false;
}

bool HasCodeOrCliTokens(std::string_view line) {
    if (ContainsSv(line, "&&") || ContainsSv(line, "||") || ContainsSv(line, "$env:") ||
        ContainsSv(line, "::") || ContainsSv(line, "->") || ContainsSv(line, "=>") ||
        ContainsSv(line, "```") || ContainsSv(line, "~~~")) {
        return true;
    }
    if (ContainsSv(line, " | ") && ContainsSv(line, " -")) {
        return true;
    }
    int code_punct = 0;
    for (char ch : line) {
        if (ch == '{' || ch == '}' || ch == ';') {
            ++code_punct;
        }
    }
    return code_punct >= 2;
}

bool IsLikelyCodeOrCommandLine(std::string_view line) {
    line = TrimSv(line);
    if (line.empty()) {
        return false;
    }
    if (IsShellCommandStart(line)) {
        return true;
    }
    if (HasCodeOrCliTokens(line)) {
        return true;
    }
    // Windows drive/script invocation with flags, e.g. C:\mingw\bin\g++.exe -std=...
    if (line.size() >= 3 && std::isalpha(static_cast<unsigned char>(line[0])) &&
        line[1] == ':' && (line[2] == '\\' || line[2] == '/')) {
        return true;
    }
    if (line.size() >= 2 && line[0] == '.' && (line[1] == '/' || line[1] == '\\')) {
        return true;
    }
    static constexpr std::array<std::string_view, 8> kCodeStarts = {
        "#include ", "import ", "from ", "def ", "class ", "struct ", "return ", "const ",
    };
    for (const auto kw : kCodeStarts) {
        if (StartsWithAsciiNoCase(line, kw) && (ContainsSv(line, "(") || ContainsSv(line, ";") ||
                                                ContainsSv(line, "<") || ContainsSv(line, ":"))) {
            return true;
        }
    }
    return false;
}

std::string StripFencedBlocks(std::string_view input, bool& removed_code) {
    std::string out;
    out.reserve(input.size());

    size_t pos = 0;
    bool in_fence = false;
    std::string_view fence_marker;

    while (pos < input.size()) {
        size_t nl = input.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? input.substr(pos)
                                    : input.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        std::string_view trimmed = TrimSv(line);

        if (!in_fence) {
            if (trimmed.rfind("```", 0) == 0 || trimmed.rfind("~~~", 0) == 0) {
                in_fence = true;
                fence_marker = trimmed.substr(0, 3);
                removed_code = true;
            } else {
                // Handle inline single-line ```code``` fence if present on one line
                size_t f1 = line.find("```");
                if (f1 != std::string_view::npos) {
                    size_t f2 = line.find("```", f1 + 3);
                    removed_code = true;
                    out.append(line.substr(0, f1));
                    if (f2 != std::string_view::npos) {
                        out.append(line.substr(f2 + 3));
                    }
                    out.push_back('\n');
                } else {
                    out.append(line);
                    out.push_back('\n');
                }
            }
        } else {
            if (trimmed.rfind(fence_marker, 0) == 0 && trimmed.size() <= 6) {
                in_fence = false;
            }
        }

        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return out;
}

std::string CleanMarkdownInline(std::string_view line, bool& removed_code) {
    line = TrimSv(line);
    // Strip heading markers
    while (!line.empty() && line.front() == '#') {
        line.remove_prefix(1);
    }
    line = TrimSv(line);
    // Strip blockquote marker
    while (!line.empty() && line.front() == '>') {
        line.remove_prefix(1);
        line = TrimSv(line);
    }
    // Strip unordered bullet marker
    if (line.size() >= 2 &&
        (line[0] == '-' || line[0] == '*' || line[0] == '+') && line[1] == ' ') {
        line.remove_prefix(2);
        line = TrimSv(line);
    }

    std::string out;
    out.reserve(line.size());
    size_t i = 0;
    while (i < line.size()) {
        // Image ![alt](url) or Link [label](url)
        if ((line[i] == '!' && i + 1 < line.size() && line[i + 1] == '[') || line[i] == '[') {
            const size_t open_b = (line[i] == '!') ? (i + 1) : i;
            const size_t close_b = line.find(']', open_b + 1);
            if (close_b != std::string_view::npos && close_b + 1 < line.size() &&
                line[close_b + 1] == '(') {
                const size_t close_p = line.find(')', close_b + 2);
                if (close_p != std::string_view::npos) {
                    out.append(line.substr(open_b + 1, close_b - open_b - 1));
                    i = close_p + 1;
                    continue;
                }
            }
        }

        // Inline backticks `...`
        if (line[i] == '`') {
            const size_t end_bt = line.find('`', i + 1);
            if (end_bt != std::string_view::npos) {
                std::string_view inner = line.substr(i + 1, end_bt - i - 1);
                if (inner.size() > 28 || HasCodeOrCliTokens(inner) || IsShellCommandStart(inner)) {
                    removed_code = true;
                } else {
                    out.append(inner);
                }
                i = end_bt + 1;
                continue;
            }
            ++i;
            continue;
        }

        // Emphasis markers *, _, ~
        if (line[i] == '*' || line[i] == '~') {
            ++i;
            continue;
        }
        if (line[i] == '_') {
            const bool prev_space = (i == 0 || std::isspace(static_cast<unsigned char>(line[i - 1])));
            const bool next_space =
                (i + 1 >= line.size() || std::isspace(static_cast<unsigned char>(line[i + 1])));
            if (prev_space || next_space || (i + 1 < line.size() && line[i + 1] == '_')) {
                ++i;
                continue;
            }
        }

        if (line[i] == '|') {
            out.push_back(' ');
            ++i;
            continue;
        }

        out.push_back(line[i]);
        ++i;
    }
    return out;
}

std::string CollapseWhitespace(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool prev_space = true;
    for (unsigned char ch : s) {
        if (std::isspace(ch)) {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(static_cast<char>(ch));
            prev_space = false;
        }
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

std::string TruncateUtf8Safe(std::string_view s, size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return std::string(s);
    }
    if (max_bytes <= 3) {
        return std::string(s.substr(0, max_bytes));
    }
    size_t cut = max_bytes - 3;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    std::string out(s.substr(0, cut));
    out.append("...");
    return out;
}

}  // namespace

std::string SanitizeM5DisplayText(std::string_view input, size_t max_bytes) {
    if (TrimSv(input).empty()) {
        return {};
    }

    bool removed_code = false;
    std::string no_fences = StripFencedBlocks(input, removed_code);

    std::string merged;
    merged.reserve(no_fences.size());

    size_t pos = 0;
    while (pos < no_fences.size()) {
        size_t nl = no_fences.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? std::string_view(no_fences).substr(pos)
                                    : std::string_view(no_fences).substr(pos, nl - pos);
        if (IsTableSeparatorLine(line)) {
            // Drop markdown table divider lines.
        } else if (IsLikelyCodeOrCommandLine(line)) {
            removed_code = true;
        } else {
            std::string cleaned = CleanMarkdownInline(line, removed_code);
            std::string_view trimmed = TrimSv(cleaned);
            if (!trimmed.empty()) {
                if (!merged.empty()) {
                    merged.push_back(' ');
                }
                merged.append(trimmed);
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }

    std::string collapsed = CollapseWhitespace(merged);
    if (collapsed.empty() && removed_code) {
        collapsed = "相关代码或命令已省略";
    }
    return TruncateUtf8Safe(collapsed, max_bytes);
}

}  // namespace cores3_text

#ifdef ESP_PLATFORM

namespace {

constexpr char kPetSettingsNs[] = "cores3_pet";
constexpr char kPetThemeKey[] = "theme_v6";

void SetHiddenIfChanged(lv_obj_t* obj, bool hidden) {
    if (obj == nullptr) {
        return;
    }
    const bool currently_hidden = lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN);
    if (hidden && !currently_hidden) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else if (!hidden && currently_hidden) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

void MoveForegroundIfNeeded(lv_obj_t* obj) {
    if (obj == nullptr) {
        return;
    }
    lv_obj_t* parent = lv_obj_get_parent(obj);
    if (parent != nullptr && lv_obj_get_child(parent, -1) != obj) {
        lv_obj_move_foreground(obj);
    }
}

}  // namespace

// ---- CoreS3AlertBar --------------------------------------------------------

void CoreS3AlertBar::ShowLocked(const char* title, LvglTheme* theme) {
    HideLocked();
    active_ = true;

    const lv_font_t* text_font = nullptr;
    const lv_font_t* icon_font = nullptr;
    lv_color_t bg_color = lv_color_hex(0x000000);
    lv_color_t text_color = lv_color_hex(0xFFFFFF);
    int pad_h = 8;
    int gap = 6;
    int bar_height = 36;
    if (theme != nullptr) {
        if (auto font_ptr = theme->text_font()) {
            text_font = font_ptr->font();
        }
        if (auto font_ptr = theme->icon_font()) {
            icon_font = font_ptr->font();
        }
        bg_color = theme->background_color();
        text_color = theme->text_color();
        pad_h = theme->spacing(4);
        gap = theme->spacing(3);
        if (text_font != nullptr) {
            bar_height = text_font->line_height + theme->spacing(8);
        }
    }

    bar_ = lv_obj_create(lv_screen_active());
    lv_obj_set_size(bar_, LV_HOR_RES, bar_height);
    lv_obj_set_style_radius(bar_, 0, 0);
    lv_obj_set_style_bg_color(bar_, bg_color, 0);
    lv_obj_set_style_bg_opa(bar_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar_, 0, 0);
    lv_obj_set_style_pad_all(bar_, 0, 0);
    lv_obj_set_style_pad_left(bar_, pad_h, 0);
    lv_obj_set_style_pad_right(bar_, pad_h, 0);
    lv_obj_set_style_pad_column(bar_, gap, 0);
    lv_obj_set_flex_flow(bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(bar_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(bar_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(bar_, LV_ALIGN_BOTTOM_MID, 0, 0);

    text_label_ = lv_label_create(bar_);
    const char* display_title =
        (title != nullptr && title[0] != '\0') ? title : "反重力任务完成了";
    lv_label_set_text(text_label_, display_title);
    if (text_font != nullptr) {
        lv_obj_set_style_text_font(text_label_, text_font, 0);
    }
    lv_obj_set_style_text_color(text_label_, text_color, 0);
    lv_obj_set_style_max_width(text_label_, LV_HOR_RES - 48, 0);
    lv_label_set_long_mode(text_label_, LV_LABEL_LONG_DOT);

    check_label_ = lv_label_create(bar_);
    lv_label_set_text(check_label_, MATERIAL_SYMBOLS_CHECK_CIRCLE);
    if (icon_font != nullptr) {
        lv_obj_set_style_text_font(check_label_, icon_font, 0);
    }
    lv_obj_set_style_text_color(check_label_, lv_color_hex(0x4ADE80), 0);

    lv_obj_move_foreground(bar_);
}

void CoreS3AlertBar::HideLocked() {
    active_ = false;
    if (bar_ != nullptr) {
        lv_obj_del(bar_);
        bar_ = nullptr;
        text_label_ = nullptr;
        check_label_ = nullptr;
    }
}

void CoreS3AlertBar::ApplyThemeLocked(LvglTheme* theme) {
    if (!active_ || bar_ == nullptr || theme == nullptr) {
        return;
    }
    if (text_label_ != nullptr) {
        if (auto font_ptr = theme->text_font()) {
            lv_obj_set_style_text_font(text_label_, font_ptr->font(), 0);
        }
    }
    if (check_label_ != nullptr) {
        if (auto font_ptr = theme->icon_font()) {
            lv_obj_set_style_text_font(check_label_, font_ptr->font(), 0);
        }
    }
}

void CoreS3AlertBar::SyncVisibilityLocked(bool show_alert) {
    if (bar_ == nullptr) {
        return;
    }
    SetHiddenIfChanged(bar_, !show_alert);
    if (show_alert) {
        MoveForegroundIfNeeded(bar_);
    }
}

// ---- CoreS3MeetingOverlay --------------------------------------------------

const lv_font_t* CoreS3MeetingOverlay::GetThemeTextFont(LvglTheme* theme) {
    if (theme != nullptr) {
        if (auto font_ptr = theme->text_font()) {
            return font_ptr->font();
        }
    }
    return nullptr;
}

void CoreS3MeetingOverlay::DestroyLocked() {
    if (overlay_ != nullptr) {
        lv_obj_del(overlay_);
        overlay_ = nullptr;
        dot_ = nullptr;
        title_label_ = nullptr;
        timer_label_ = nullptr;
        status_label_ = nullptr;
        warn_label_ = nullptr;
        hint_label_ = nullptr;
        stop_bar_ = nullptr;
    }
    if (start_bar_ != nullptr) {
        lv_obj_del(start_bar_);
        start_bar_ = nullptr;
        start_label_ = nullptr;
        start_progress_ = nullptr;
    }
    active_ = false;
}

bool CoreS3MeetingOverlay::UpdateLocked(const MeetingUiState& state, LvglTheme* theme) {
    const bool was_active = active_;
    active_ = state.visible;
    if (!state.visible) {
        SetHiddenIfChanged(overlay_, true);
        return was_active;
    }

    EnsureOverlayCreatedLocked(theme);
    SetHiddenIfChanged(overlay_, false);
    MoveForegroundIfNeeded(overlay_);

    if (state.draining) {
        lv_obj_set_style_bg_color(dot_, lv_color_hex(0xF59E0B), 0);
        lv_label_set_text(title_label_, "正在上传尾音并保存...");
    } else {
        lv_obj_set_style_bg_color(dot_, lv_color_hex(0xEF4444), 0);
        lv_label_set_text(title_label_, "会议录音中");
    }

    char time_buf[24];
    const uint32_t h = state.recorded_sec / 3600;
    const uint32_t m = (state.recorded_sec % 3600) / 60;
    const uint32_t s = state.recorded_sec % 60;
    std::snprintf(time_buf, sizeof(time_buf), "%02lu:%02lu:%02lu",
                  static_cast<unsigned long>(h),
                  static_cast<unsigned long>(m),
                  static_cast<unsigned long>(s));
    lv_label_set_text(timer_label_, time_buf);

    char status_buf[96];
    const uint32_t up_m = state.uploaded_sec / 60;
    const uint32_t up_s = state.uploaded_sec % 60;
    if (state.battery_level >= 0) {
        std::snprintf(status_buf, sizeof(status_buf), "已传 %02lu:%02lu · 缓冲 %lus · 电量 %s%d%%",
                      static_cast<unsigned long>(up_m),
                      static_cast<unsigned long>(up_s),
                      static_cast<unsigned long>(state.buffered_sec),
                      state.charging ? "+" : "",
                      state.battery_level);
    } else {
        std::snprintf(status_buf, sizeof(status_buf), "已传 %02lu:%02lu · 缓冲 %lus",
                      static_cast<unsigned long>(up_m),
                      static_cast<unsigned long>(up_s),
                      static_cast<unsigned long>(state.buffered_sec));
    }
    lv_label_set_text(status_label_, status_buf);

    if (state.low_battery_warning) {
        lv_label_set_text(warn_label_, "电量低于 15%，正在自动保存尾音");
        lv_obj_set_style_text_color(warn_label_, lv_color_hex(0xEF4444), 0);
        lv_obj_remove_flag(warn_label_, LV_OBJ_FLAG_HIDDEN);
    } else if (state.buffer_overflow) {
        char warn_buf[64];
        std::snprintf(warn_buf, sizeof(warn_buf), "断网缓冲溢出，已覆盖旧帧 (%lu)",
                      static_cast<unsigned long>(state.dropped_frames));
        lv_label_set_text(warn_label_, warn_buf);
        lv_obj_set_style_text_color(warn_label_, lv_color_hex(0xEF4444), 0);
        lv_obj_remove_flag(warn_label_, LV_OBJ_FLAG_HIDDEN);
    } else if (!state.network_ok) {
        lv_label_set_text(warn_label_, "网络中断，本地缓冲录音中...");
        lv_obj_set_style_text_color(warn_label_, lv_color_hex(0xF59E0B), 0);
        lv_obj_remove_flag(warn_label_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(warn_label_, LV_OBJ_FLAG_HIDDEN);
    }

    if (state.draining) {
        lv_label_set_text(hint_label_, "请稍候，正在安全保存尾音...");
        lv_bar_set_value(stop_bar_, 100, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(stop_bar_, lv_color_hex(0xF59E0B), LV_PART_INDICATOR);
    } else {
        lv_label_set_text(hint_label_, "长按屏幕 3 秒结束录音");
        lv_bar_set_value(stop_bar_, state.hold_progress_pct, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(stop_bar_, lv_color_hex(0xEF4444), LV_PART_INDICATOR);
    }
    return false;
}

void CoreS3MeetingOverlay::SetStartHoldProgressLocked(int progress_pct, LvglTheme* theme) {
    if (progress_pct <= 0 || active_) {
        if (start_bar_ != nullptr) {
            lv_obj_add_flag(start_bar_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    EnsureStartBarCreatedLocked(theme);
    lv_bar_set_value(start_progress_, progress_pct, LV_ANIM_OFF);
    lv_obj_remove_flag(start_bar_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(start_bar_);
}

void CoreS3MeetingOverlay::MoveForegroundIfActiveLocked() {
    if (overlay_ != nullptr && active_) {
        SetHiddenIfChanged(overlay_, false);
        MoveForegroundIfNeeded(overlay_);
    }
}

void CoreS3MeetingOverlay::EnsureOverlayCreatedLocked(LvglTheme* theme) {
    if (overlay_ != nullptr) {
        return;
    }
    const lv_font_t* text_font = GetThemeTextFont(theme);

    overlay_ = lv_obj_create(lv_screen_active());
    lv_obj_set_size(overlay_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(overlay_, 0, 0);
    lv_obj_set_style_radius(overlay_, 0, 0);
    lv_obj_set_style_bg_color(overlay_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(overlay_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(overlay_, 0, 0);
    lv_obj_set_style_pad_all(overlay_, 12, 0);
    lv_obj_set_style_pad_row(overlay_, 8, 0);
    lv_obj_set_flex_flow(overlay_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(overlay_, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(overlay_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(overlay_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(overlay_, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* header = lv_obj_create(overlay_);
    lv_obj_set_size(header, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_set_style_pad_column(header, 8, 0);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    dot_ = lv_obj_create(header);
    lv_obj_set_size(dot_, 12, 12);
    lv_obj_set_style_radius(dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot_, lv_color_hex(0xEF4444), 0);
    lv_obj_set_style_bg_opa(dot_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(dot_, 0, 0);

    title_label_ = lv_label_create(header);
    lv_label_set_text(title_label_, "会议录音中");
    if (text_font != nullptr) {
        lv_obj_set_style_text_font(title_label_, text_font, 0);
    }
    lv_obj_set_style_text_color(title_label_, lv_color_hex(0xE5E7EB), 0);

    timer_label_ = lv_label_create(overlay_);
    lv_label_set_text(timer_label_, "00:00:00");
#if LV_FONT_MONTSERRAT_36
    lv_obj_set_style_text_font(timer_label_, &lv_font_montserrat_36, 0);
#elif LV_FONT_MONTSERRAT_28
    lv_obj_set_style_text_font(timer_label_, &lv_font_montserrat_28, 0);
#else
    if (text_font != nullptr) {
        lv_obj_set_style_text_font(timer_label_, text_font, 0);
    }
#endif
    lv_obj_set_style_text_color(timer_label_, lv_color_hex(0xFFFFFF), 0);

    lv_obj_t* info_box = lv_obj_create(overlay_);
    lv_obj_set_size(info_box, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(info_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(info_box, 0, 0);
    lv_obj_set_style_pad_all(info_box, 0, 0);
    lv_obj_set_style_pad_row(info_box, 4, 0);
    lv_obj_set_flex_flow(info_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(info_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(info_box, LV_OBJ_FLAG_SCROLLABLE);

    status_label_ = lv_label_create(info_box);
    lv_label_set_text(status_label_, "已传 00:00 · 缓冲 0s");
    if (text_font != nullptr) {
        lv_obj_set_style_text_font(status_label_, text_font, 0);
    }
    lv_obj_set_style_text_color(status_label_, lv_color_hex(0x9CA3AF), 0);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_CLIP);

    warn_label_ = lv_label_create(info_box);
    lv_label_set_text(warn_label_, "");
    if (text_font != nullptr) {
        lv_obj_set_style_text_font(warn_label_, text_font, 0);
    }
    lv_obj_set_style_text_color(warn_label_, lv_color_hex(0xF59E0B), 0);
    lv_obj_add_flag(warn_label_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* footer = lv_obj_create(overlay_);
    lv_obj_set_size(footer, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(footer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(footer, 0, 0);
    lv_obj_set_style_pad_all(footer, 0, 0);
    lv_obj_set_style_pad_row(footer, 6, 0);
    lv_obj_set_flex_flow(footer, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(footer, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(footer, LV_OBJ_FLAG_SCROLLABLE);

    hint_label_ = lv_label_create(footer);
    lv_label_set_text(hint_label_, "长按屏幕 3 秒结束录音");
    if (text_font != nullptr) {
        lv_obj_set_style_text_font(hint_label_, text_font, 0);
    }
    lv_obj_set_style_text_color(hint_label_, lv_color_hex(0x6B7280), 0);

    stop_bar_ = lv_bar_create(footer);
    lv_obj_set_size(stop_bar_, 260, 6);
    lv_bar_set_range(stop_bar_, 0, 100);
    lv_bar_set_value(stop_bar_, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(stop_bar_, lv_color_hex(0x1F2937), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(stop_bar_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(stop_bar_, lv_color_hex(0xEF4444), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(stop_bar_, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(stop_bar_, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(stop_bar_, 3, LV_PART_INDICATOR);
}

void CoreS3MeetingOverlay::EnsureStartBarCreatedLocked(LvglTheme* theme) {
    if (start_bar_ != nullptr) {
        return;
    }
    const lv_font_t* text_font = GetThemeTextFont(theme);

    start_bar_ = lv_obj_create(lv_screen_active());
    lv_obj_set_size(start_bar_, LV_HOR_RES, 48);
    lv_obj_set_style_radius(start_bar_, 0, 0);
    lv_obj_set_style_bg_color(start_bar_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(start_bar_, LV_OPA_90, 0);
    lv_obj_set_style_border_width(start_bar_, 0, 0);
    lv_obj_set_style_pad_all(start_bar_, 6, 0);
    lv_obj_set_style_pad_row(start_bar_, 4, 0);
    lv_obj_set_flex_flow(start_bar_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(start_bar_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(start_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(start_bar_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(start_bar_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(start_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);

    start_label_ = lv_label_create(start_bar_);
    lv_label_set_text(start_label_, "继续长按静默开始会议录音");
    if (text_font != nullptr) {
        lv_obj_set_style_text_font(start_label_, text_font, 0);
    }
    lv_obj_set_style_text_color(start_label_, lv_color_hex(0xE5E7EB), 0);

    start_progress_ = lv_bar_create(start_bar_);
    lv_obj_set_size(start_progress_, 260, 6);
    lv_bar_set_range(start_progress_, 0, 100);
    lv_bar_set_value(start_progress_, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(start_progress_, lv_color_hex(0x1F2937), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(start_progress_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(start_progress_, lv_color_hex(0x22C55E), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(start_progress_, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(start_progress_, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(start_progress_, 3, LV_PART_INDICATOR);
}

// ---- CoreS3OttoDisplay -----------------------------------------------------

CoreS3OttoDisplay::CoreS3OttoDisplay(esp_lcd_panel_io_handle_t panel_io,
                                     esp_lcd_panel_handle_t panel,
                                     int width, int height, int offset_x, int offset_y,
                                     bool mirror_x, bool mirror_y, bool swap_xy,
                                     std::unique_ptr<IFaceRenderer> face_renderer,
                                     IBodyMotionSink* body_sink)
    : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y,
                    mirror_x, mirror_y, swap_xy),
      pending_face_renderer_(face_renderer ? std::move(face_renderer) : CreateDefaultFaceRenderer()),
      body_sink_(body_sink) {
    if (auto* dark_theme = LvglThemeManager::GetInstance().GetTheme("dark")) {
        current_theme_ = dark_theme;
    }
    Settings settings(kPetSettingsNs, false);
    const std::string saved_theme = settings.GetString(kPetThemeKey, "tinted");
    if (pending_face_renderer_ != nullptr) {
        if (!pending_face_renderer_->SetTheme(saved_theme)) {
            pending_face_renderer_->SetTheme("tinted");
        }
        theme_name_ = pending_face_renderer_->GetTheme();
    } else {
        theme_name_ = saved_theme;
    }
    face_canvas_.SetThemeName(theme_name_);
    face_canvas_.SetBodyMotionSink(body_sink_);
}

CoreS3OttoDisplay::~CoreS3OttoDisplay() {
    face_canvas_.Stop();
    {
        DisplayLockGuard lock(this);
        if (lock) {
            alert_bar_.HideLocked();
            face_canvas_.DestroyObjectLocked();
            if (offline_badge_ != nullptr) {
                lv_obj_del(offline_badge_);
                offline_badge_ = nullptr;
            }
            meeting_overlay_.DestroyLocked();
        }
    }
    face_canvas_.ReleaseBuffers();
}

void CoreS3OttoDisplay::SetupUI() {
    SpiLcdDisplay::SetupUI();
    if (auto* dark_theme = LvglThemeManager::GetInstance().GetTheme("dark")) {
        SpiLcdDisplay::SetTheme(dark_theme);
    }
    {
        DisplayLockGuard lock(this);
        if (lock) {
            StyleBottomBarLocked();
            lv_obj_t* face_parent = (emoji_box_ != nullptr) ? emoji_box_ : lv_screen_active();
            if (emoji_box_ != nullptr) {
                lv_obj_set_size(emoji_box_, width_, height_);
                lv_obj_align(emoji_box_, LV_ALIGN_TOP_LEFT, 0, 0);
            }
            if (emoji_label_ != nullptr) {
                lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
            }
            if (emoji_image_ != nullptr) {
                lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
            }
            face_canvas_.InitLocked(face_parent, width_, height_,
                                    std::move(pending_face_renderer_), body_sink_);

            const lv_font_t* icon_font = nullptr;
            if (auto* lvgl_theme = static_cast<LvglTheme*>(current_theme_)) {
                if (auto font_ptr = lvgl_theme->icon_font()) {
                    icon_font = font_ptr->font();
                }
            }
            offline_badge_ = lv_label_create(lv_screen_active());
            lv_label_set_text(offline_badge_, MATERIAL_SYMBOLS_WIFI_OFF);
            if (icon_font != nullptr) {
                lv_obj_set_style_text_font(offline_badge_, icon_font, 0);
            }
            lv_obj_set_style_text_color(offline_badge_, lv_color_hex(0xFF5A5F), 0);
            lv_obj_align(offline_badge_, LV_ALIGN_TOP_RIGHT, -10, 10);
            lv_obj_add_flag(offline_badge_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    face_canvas_.SetEmotion("neutral");
    face_canvas_.SetRmsProvider([]() -> float {
        return Application::GetInstance().GetAudioService().GetOutputRmsLevel();
    });
    face_canvas_.Start({
        .lock = [this](int timeout_ms) { return Lock(timeout_ms); },
        .unlock = [this]() { Unlock(); },
        .is_visible = [this]() {
            return setup_ui_called_ &&
                   (emoji_box_ == nullptr || !lv_obj_has_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN));
        },
    });
    ApplyRenderState(Application::GetInstance().GetPresentationStore().GetRenderState());
}

void CoreS3OttoDisplay::SetTheme(Theme* theme) {
    auto* dark_theme = LvglThemeManager::GetInstance().GetTheme("dark");
    SpiLcdDisplay::SetTheme(dark_theme != nullptr ? dark_theme : theme);
    DisplayLockGuard lock(this);
    if (lock) {
        StyleBottomBarLocked();
        alert_bar_.ApplyThemeLocked(static_cast<LvglTheme*>(current_theme_));
        if (has_applied_state_) {
            ProjectLvglStateLocked(last_applied_state_);
        }
    }
}

void CoreS3OttoDisplay::SetStatus(const char* status) {
    {
        DisplayLockGuard lock(this);
        if (lock && status != nullptr && status_label_ != nullptr &&
            !lv_obj_has_flag(status_label_, LV_OBJ_FLAG_HIDDEN) &&
            (notification_label_ == nullptr ||
             lv_obj_has_flag(notification_label_, LV_OBJ_FLAG_HIDDEN)) &&
            std::strcmp(lv_label_get_text(status_label_), status) == 0) {
            return;
        }
    }
    SpiLcdDisplay::SetStatus(status);
}

void CoreS3OttoDisplay::ShowNotification(const char* notification, int duration_ms) {
    SpiLcdDisplay::ShowNotification(notification, duration_ms);
}

void CoreS3OttoDisplay::UpdateStatusBar(bool update_all) {
    SpiLcdDisplay::UpdateStatusBar(update_all);
}

void CoreS3OttoDisplay::SetChatMessage(const char* role, const char* content) {
    const std::string sanitized =
        cores3_text::SanitizeM5DisplayText(content != nullptr ? content : "");
    SpiLcdDisplay::SetChatMessage(role, sanitized.c_str());
}

bool CoreS3OttoDisplay::SetEmotion(const char* emotion) {
    return face_canvas_.SetEmotion(emotion);
}

void CoreS3OttoDisplay::SetPowerSaveMode(bool on) {
    Application::GetInstance().GetPresentationStore().SetPowerSaveSleep(
        on, esp_timer_get_time() / 1000);
}

void CoreS3OttoDisplay::ApplyRenderState(const RenderState& state) {
    face_canvas_.SetHiddenByOverlay(state.show_meeting_overlay);
    face_canvas_.ApplyControl(MakeFaceControlInput(state));

    const bool lvgl_changed =
        !has_applied_state_ ||
        state.show_top_chrome != last_applied_state_.show_top_chrome ||
        state.show_subtitle != last_applied_state_.show_subtitle ||
        state.subtitle != last_applied_state_.subtitle ||
        state.status_text != last_applied_state_.status_text ||
        state.top_toast_text != last_applied_state_.top_toast_text ||
        state.show_alert_bar != last_applied_state_.show_alert_bar ||
        state.alert_title != last_applied_state_.alert_title ||
        state.show_meeting_overlay != last_applied_state_.show_meeting_overlay ||
        state.show_offline_badge != last_applied_state_.show_offline_badge;

    if (lvgl_changed && setup_ui_called_) {
        DisplayLockGuard lock(this);
        if (lock) {
            ProjectLvglStateLocked(state);
        }
    }

    last_applied_state_ = state;
    has_applied_state_ = true;
}

void CoreS3OttoDisplay::ProjectLvglStateLocked(const RenderState& state) {
    if (!setup_ui_called_) {
        return;
    }

    SetHiddenIfChangedLocked(top_bar_, !state.show_top_chrome);
    SetHiddenIfChangedLocked(status_bar_, !state.show_top_chrome);

    const bool toast_active = !state.top_toast_text.empty();
    const bool toast_changed = !has_applied_state_ ||
                               state.top_toast_text != last_applied_state_.top_toast_text;
    if (toast_active) {
        if (notification_label_ != nullptr) {
            if (toast_changed) {
                lv_label_set_text(notification_label_, state.top_toast_text.c_str());
            }
            lv_obj_remove_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);
            if (status_label_ != nullptr) {
                lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            }
        } else if (status_label_ != nullptr) {
            if (toast_changed) {
                lv_label_set_text(status_label_, state.top_toast_text.c_str());
            }
            lv_obj_remove_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        if (notification_label_ != nullptr) {
            lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);
        }
        if (status_label_ != nullptr && !state.status_text.empty() &&
            (!has_applied_state_ || toast_changed ||
             state.status_text != last_applied_state_.status_text)) {
            lv_label_set_text(status_label_, state.status_text.c_str());
            lv_obj_remove_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    hide_subtitle_ = !state.show_subtitle;
    if (chat_message_label_ != nullptr &&
        (!has_applied_state_ || state.subtitle != last_applied_state_.subtitle)) {
        const std::string sanitized = cores3_text::SanitizeM5DisplayText(state.subtitle);
        lv_anim_delete(chat_message_label_, nullptr);
        lv_label_set_text(chat_message_label_, sanitized.c_str());
#if CONFIG_USE_MULTILINE_CHAT_MESSAGE
        if (bottom_bar_ != nullptr) {
            lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);
        }
#endif
    }

    if (bottom_bar_ != nullptr) {
        const bool hide_bottom = !state.show_subtitle || state.subtitle.empty();
        SetHiddenIfChangedLocked(bottom_bar_, hide_bottom);
        if (!hide_bottom) {
            MoveForegroundIfNeededLocked(bottom_bar_);
        }
    }

    if (state.show_alert_bar) {
        if (!alert_bar_.is_active() ||
            !has_applied_state_ ||
            state.alert_title != last_applied_state_.alert_title) {
            alert_bar_.ShowLocked(state.alert_title.c_str(),
                                  static_cast<LvglTheme*>(current_theme_));
        }
        alert_bar_.SyncVisibilityLocked(true);
    } else if (alert_bar_.is_active()) {
        alert_bar_.HideLocked();
        lv_obj_invalidate(lv_screen_active());
    }

    if (offline_badge_ != nullptr) {
        SetHiddenIfChangedLocked(offline_badge_, !state.show_offline_badge);
        if (state.show_offline_badge) {
            MoveForegroundIfNeededLocked(offline_badge_);
        }
    }

    if (state.show_meeting_overlay) {
        if (!meeting_overlay_.is_active()) {
            MeetingUiState init_ui{};
            init_ui.visible = true;
            meeting_overlay_.UpdateLocked(init_ui, static_cast<LvglTheme*>(current_theme_));
        }
        meeting_overlay_.MoveForegroundIfActiveLocked();
    } else if (meeting_overlay_.is_active()) {
        MeetingUiState hidden_ui{};
        hidden_ui.visible = false;
        meeting_overlay_.UpdateLocked(hidden_ui, static_cast<LvglTheme*>(current_theme_));
        lv_obj_invalidate(lv_screen_active());
    }
}

void CoreS3OttoDisplay::LookAt(float x, float y) {
    face_canvas_.LookAt(x, y);
}

void CoreS3OttoDisplay::SetSpeaking(bool speaking) {
    face_canvas_.SetSpeaking(speaking);
}

bool CoreS3OttoDisplay::SetThemeName(std::string_view theme_name, bool persist) {
    if (pending_face_renderer_ != nullptr) {
        if (!pending_face_renderer_->SetTheme(theme_name)) {
            return false;
        }
        theme_name_ = pending_face_renderer_->GetTheme();
        face_canvas_.SetThemeName(theme_name_);
    } else {
        if (!face_canvas_.SetThemeName(theme_name)) {
            return false;
        }
        theme_name_ = face_canvas_.GetThemeName();
    }
    if (persist) {
        Settings settings(kPetSettingsNs, true);
        settings.SetString(kPetThemeKey, theme_name_);
    }
    return true;
}

std::string CoreS3OttoDisplay::GetThemeName() const {
    if (pending_face_renderer_ != nullptr) {
        return pending_face_renderer_->GetTheme();
    }
    return face_canvas_.GetThemeName();
}

std::string CoreS3OttoDisplay::GetSupportedThemesCsv() const {
    if (pending_face_renderer_ != nullptr) {
        const char* csv = pending_face_renderer_->SupportedThemesCsv();
        return (csv != nullptr && csv[0] != '\0') ? std::string(csv) : std::string("default");
    }
    return face_canvas_.GetSupportedThemesCsv();
}

void CoreS3OttoDisplay::SetBodyMotionSink(IBodyMotionSink* body_sink) {
    body_sink_ = body_sink;
    face_canvas_.SetBodyMotionSink(body_sink);
}

void CoreS3OttoDisplay::SetFacePaused(bool paused) {
    face_canvas_.SetPaused(paused);
}

void CoreS3OttoDisplay::ShowAlertFlash(const char* title, const char* subtitle) {
    (void)subtitle;
    DisplayLockGuard lock(this);
    if (!lock || !setup_ui_called_) {
        return;
    }
    alert_bar_.ShowLocked(title, static_cast<LvglTheme*>(current_theme_));
}

void CoreS3OttoDisplay::HideAlertFlash() {
    DisplayLockGuard lock(this);
    if (!lock) {
        return;
    }
    alert_bar_.HideLocked();
    if (setup_ui_called_) {
        lv_obj_invalidate(lv_screen_active());
    }
}

void CoreS3OttoDisplay::UpdateMeetingOverlay(const MeetingUiState& state) {
    DisplayLockGuard lock(this);
    if (!lock || !setup_ui_called_) {
        return;
    }
    const bool need_invalidate =
        meeting_overlay_.UpdateLocked(state, static_cast<LvglTheme*>(current_theme_));
    face_canvas_.SetHiddenByOverlay(meeting_overlay_.is_active());
    if (need_invalidate) {
        lv_obj_invalidate(lv_screen_active());
    }
}

void CoreS3OttoDisplay::SetMeetingStartHoldProgress(int progress_pct) {
    DisplayLockGuard lock(this);
    if (!lock || !setup_ui_called_) {
        return;
    }
    meeting_overlay_.SetStartHoldProgressLocked(
        progress_pct, static_cast<LvglTheme*>(current_theme_));
}

void CoreS3OttoDisplay::SetHiddenIfChangedLocked(lv_obj_t* obj, bool hidden) {
    SetHiddenIfChanged(obj, hidden);
}

void CoreS3OttoDisplay::MoveForegroundIfNeededLocked(lv_obj_t* obj) {
    MoveForegroundIfNeeded(obj);
}

void CoreS3OttoDisplay::StyleBottomBarLocked() {
    int line_height = 20;
    if (auto* lvgl_theme = static_cast<LvglTheme*>(current_theme_)) {
        if (auto font_ptr = lvgl_theme->text_font()) {
            if (const lv_font_t* text_font = font_ptr->font();
                text_font != nullptr && text_font->line_height > 0) {
                line_height = text_font->line_height;
            }
        }
    }
    if (bottom_bar_ != nullptr) {
        lv_obj_set_size(bottom_bar_, LV_HOR_RES, line_height + 10);
        lv_obj_set_style_radius(bottom_bar_, 0, 0);
        lv_obj_set_style_bg_color(bottom_bar_, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(bottom_bar_, LV_OPA_70, 0);
        lv_obj_set_style_border_width(bottom_bar_, 0, 0);
        lv_obj_set_style_pad_top(bottom_bar_, 0, 0);
        lv_obj_set_style_pad_bottom(bottom_bar_, 0, 0);
        lv_obj_set_style_pad_left(bottom_bar_, 8, 0);
        lv_obj_set_style_pad_right(bottom_bar_, 8, 0);
        lv_obj_set_scrollbar_mode(bottom_bar_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);
    }
    if (chat_message_label_ != nullptr) {
        lv_obj_set_width(chat_message_label_, LV_HOR_RES - 16);
        lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(chat_message_label_, lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(chat_message_label_, LV_ALIGN_CENTER, 0, 0);

        static lv_anim_t scroll_anim;
        lv_anim_init(&scroll_anim);
        lv_anim_set_delay(&scroll_anim, 600);
        lv_anim_set_repeat_count(&scroll_anim, LV_ANIM_REPEAT_INFINITE);
        lv_obj_set_style_anim(chat_message_label_, &scroll_anim, LV_PART_MAIN);
        lv_obj_set_style_anim_duration(chat_message_label_,
                                       lv_anim_speed_clamped(60, 300, 60000), LV_PART_MAIN);
    }
}

#endif  // ESP_PLATFORM
