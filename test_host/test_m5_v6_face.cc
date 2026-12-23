#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "cores3_expression_port.h"
#include "display/presentation_store.h"

namespace {

constexpr int kW = 320;
constexpr int kH = 240;

constexpr std::array<const char*, 21> kAll21Emotions = {{
    "neutral", "happy", "laughing", "funny", "sad", "angry", "crying",
    "loving", "embarrassed", "surprised", "shocked", "thinking", "winking", "cool",
    "relaxed", "delicious", "kissy", "confident", "sleepy", "silly", "confused",
}};

int CountNonBlack(const std::vector<uint16_t>& fb, int x0 = 0, int y0 = 0, int x1 = kW, int y1 = kH) {
    int count = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            if (fb[static_cast<size_t>(y) * kW + x] != 0) {
                ++count;
            }
        }
    }
    return count;
}

int VerticalSpanAtX(const std::vector<uint16_t>& fb, int x, int y0, int y1) {
    int min_y = kH;
    int max_y = -1;
    for (int y = y0; y < y1; ++y) {
        if (fb[static_cast<size_t>(y) * kW + x] != 0) {
            min_y = std::min(min_y, y);
            max_y = std::max(max_y, y);
        }
    }
    return (max_y >= min_y) ? (max_y - min_y + 1) : 0;
}

int HorizontalSpanAtY(const std::vector<uint16_t>& fb, int y, int x0, int x1) {
    int min_x = kW;
    int max_x = -1;
    for (int x = x0; x < x1; ++x) {
        if (fb[static_cast<size_t>(y) * kW + x] != 0) {
            min_x = std::min(min_x, x);
            max_x = std::max(max_x, x);
        }
    }
    return (max_x >= min_x) ? (max_x - min_x + 1) : 0;
}

int CountExactColor(const std::vector<uint16_t>& fb, uint16_t color) {
    int count = 0;
    for (uint16_t px : fb) {
        if (px == color) {
            ++count;
        }
    }
    return count;
}

int CountPixelDiff(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b,
                   int x0 = 0, int y0 = 0, int x1 = kW, int y1 = kH) {
    int diff = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const size_t idx = static_cast<size_t>(y) * kW + x;
            if (a[idx] != b[idx]) {
                ++diff;
            }
        }
    }
    return diff;
}

void AvgColorRgb(const std::vector<uint16_t>& fb, double& out_r, double& out_g, double& out_b) {
    double sr = 0.0, sg = 0.0, sb = 0.0;
    int cnt = 0;
    for (uint16_t px : fb) {
        if (px == 0) continue;
        sr += static_cast<double>((px >> 11) << 3);
        sg += static_cast<double>(((px >> 5) & 0x3F) << 2);
        sb += static_cast<double>((px & 0x1F) << 3);
        ++cnt;
    }
    if (cnt > 0) {
        out_r = sr / cnt;
        out_g = sg / cnt;
        out_b = sb / cnt;
    } else {
        out_r = out_g = out_b = 0.0;
    }
}

double CenterOfMassX(const std::vector<uint16_t>& fb, int y0, int y1) {
    double sum_x = 0.0;
    double count = 0.0;
    for (int y = y0; y < y1; ++y) {
        for (int x = 0; x < kW; ++x) {
            if (fb[static_cast<size_t>(y) * kW + x] != 0) {
                sum_x += static_cast<double>(x);
                count += 1.0;
            }
        }
    }
    return (count > 0.0) ? (sum_x / count) : 0.0;
}

// TC_V6_004: All 21 emotions in kSpeaking, default tinted theme, 500ms each ->
// non_black > 800, safe_zone y in [32, 202] ratio > 92%, mouth y in [150, 185] px > 120, 16ms.
void Test_TC_V6_004_All21EmotionsAndSafeZone() {
    std::vector<uint16_t> fb(kW * kH, 0);
    for (const char* emo : kAll21Emotions) {
        auto r = CreateV6FaceRenderer();
        assert(r != nullptr);
        assert(std::string(r->GetTheme()) == "tinted");

        FaceControlInput ctrl{};
        ctrl.activity_phase = ActivityPhase::kSpeaking;
        ctrl.mouth_rms_enabled = true;
        ctrl.speech_rms = 0.0f;
        ctrl.SetEmotion(emo);
        assert(r->ApplyControl(ctrl));
        assert(r->PreferredFrameIntervalMs() == 16u);

        std::fill(fb.begin(), fb.end(), 0);
        FaceRect last_dirty{};
        for (int s = 0; s < 25; ++s) {
            last_dirty = r->StepAndRender(20, fb.data(), kW, kH, nullptr);
        }
        (void)last_dirty;
        const int total_non_black = CountNonBlack(fb);
        const int safe_non_black = CountNonBlack(fb, 0, 32, kW, 203);
        const int mouth_px = CountNonBlack(fb, 80, 155, 240, 190);

        assert(total_non_black > 800);
        const double safe_ratio = static_cast<double>(safe_non_black) / total_non_black;
        assert(safe_ratio > 0.92);
        assert(mouth_px > 120);
    }
}

// TC_V6_005: kIdle (neutral) & resting emotions -> flat solid bar at (160,172), height 4..7px
void Test_TC_V6_005_IdleSolidMechanicalBar() {
    auto r = CreateDefaultFaceRenderer();
    assert(r != nullptr);
    assert(std::string(r->Name()) == "v6");
    assert(r->PreferredFrameIntervalMs() == 16u);

    FaceControlInput ctrl{};
    ctrl.activity_phase = ActivityPhase::kIdle;
    ctrl.SetEmotion("neutral");
    ctrl.mouth_rms_enabled = false;
    ctrl.speech_rms = 0.0f;
    assert(r->ApplyControl(ctrl));

    std::vector<uint16_t> fb(kW * kH, 0);
    BodyMotionDirective dir{};
    const FaceRect dirty = r->StepAndRender(16, fb.data(), kW, kH, &dir);
    assert(!dirty.IsEmpty());
    assert(dir.active && dir.gesture == BodyGesture::kIdleBreathe);

    assert(fb[172 * kW + 160] != 0);
    const int bar_h = VerticalSpanAtX(fb, 160, 155, 195);
    assert(bar_h >= 4 && bar_h <= 7);

    // Zero hollow ring / zero smile curvature: center row y=172 solid across [142..178]
    for (int x = 142; x <= 178; ++x) {
        assert(fb[172 * kW + x] != 0);
    }

    // All 21 emotions must have a clean flat mechanical bar (4..7px) at rest (speech_rms=0)
    for (const char* emo : kAll21Emotions) {
        auto rr = CreateV6FaceRenderer();
        FaceControlInput rest_in{};
        rest_in.activity_phase = ActivityPhase::kSpeaking;
        rest_in.SetEmotion(emo);
        rest_in.mouth_rms_enabled = true;
        rest_in.speech_rms = 0.0f;
        rr->ApplyControl(rest_in);
        std::fill(fb.begin(), fb.end(), 0);
        for (int s = 0; s < 25; ++s) {
            rr->StepAndRender(20, fb.data(), kW, kH, nullptr);
        }
        const int mh = VerticalSpanAtX(fb, 160, 155, 195);
        assert(mh >= 4 && mh <= 7);
    }
}

// TC_V6_006: kSpeaking (neutral), mouth_rms_enabled=true, speech_rms=0.85 for 160ms ->
// wide horizontal solid rect (height>=19px, width>height), center 5x5 100% filled
void Test_TC_V6_006_SpeakingSolidMechanicalRectMouth() {
    auto r = CreateV6FaceRenderer();
    FaceControlInput ctrl{};
    ctrl.activity_phase = ActivityPhase::kSpeaking;
    ctrl.SetEmotion("neutral");
    ctrl.mouth_rms_enabled = true;
    ctrl.speech_rms = 0.85f;
    assert(r->ApplyControl(ctrl));

    std::vector<uint16_t> fb(kW * kH, 0);
    BodyMotionDirective dir{};
    for (int i = 0; i < 10; ++i) {
        r->StepAndRender(16, fb.data(), kW, kH, &dir);
    }
    assert(dir.active && dir.gesture == BodyGesture::kSpeakNod);
    assert(r->PreferredFrameIntervalMs() == 16u);

    const int mouth_h = VerticalSpanAtX(fb, 160, 145, 200);
    const int mouth_w = HorizontalSpanAtY(fb, 172, 100, 220);
    assert(mouth_h >= 19);
    assert(mouth_w > mouth_h);

    for (int y = 170; y <= 174; ++y) {
        for (int x = 158; x <= 162; ++x) {
            assert(fb[static_cast<size_t>(y) * kW + x] != 0);
        }
    }
}

// TC_V6_007: Themes tinted (default), white (0xFFFF), cyan (0x079F), invalid "purple" -> false
void Test_TC_V6_007_ThemesAndTintedPalette() {
    auto r = CreateV6FaceRenderer();
    assert(std::string(r->GetTheme()) == "tinted");
    assert(std::string(r->SupportedThemesCsv()) == "tinted,white,cyan");
    assert(!r->SetTheme("purple"));
    assert(std::string(r->GetTheme()) == "tinted");

    std::vector<uint16_t> fb(kW * kH, 0);
    auto render_settled = [&](const char* emo) {
        FaceControlInput ctrl{};
        ctrl.activity_phase = ActivityPhase::kSpeaking;
        ctrl.SetEmotion(emo);
        ctrl.mouth_rms_enabled = true;
        ctrl.speech_rms = 0.5f;
        r->ApplyControl(ctrl);
        for (int i = 0; i < 16; ++i) {
            r->StepAndRender(20, fb.data(), kW, kH, nullptr);
        }
    };

    double rr = 0, rg = 0, rb = 0;
    // Unified ice-blue-cyan base (#38E8FF) for neutral, happy, embarrassed
    render_settled("neutral");
    AvgColorRgb(fb, rr, rg, rb);
    assert(rb > rr + 80.0 && rg > rr + 60.0);
    const double neutral_luma = 0.299 * rr + 0.587 * rg + 0.114 * rb;

    render_settled("happy");
    AvgColorRgb(fb, rr, rg, rb);
    assert(rb > rr + 80.0 && rg > rr + 60.0);

    render_settled("embarrassed");
    AvgColorRgb(fb, rr, rg, rb);
    assert(rb > rr + 80.0 && rg > rr + 60.0);

    render_settled("angry");
    AvgColorRgb(fb, rr, rg, rb);
    assert(rr > rg + 50.0 && rr > rb + 50.0);

    render_settled("sad");
    AvgColorRgb(fb, rr, rg, rb);
    assert(rb > rr + 50.0 && rb > rg + 20.0);

    render_settled("loving");
    AvgColorRgb(fb, rr, rg, rb);
    assert(rr > rg + 40.0 && rb > rg + 15.0);

    render_settled("sleepy");
    AvgColorRgb(fb, rr, rg, rb);
    const double sleepy_luma = 0.299 * rr + 0.587 * rg + 0.114 * rb;
    assert(rb > rr + 40.0 && sleepy_luma < neutral_luma - 30.0);

    assert(r->SetTheme("WHITE"));
    assert(std::string(r->GetTheme()) == "white");
    render_settled("neutral");
    assert(CountExactColor(fb, 0xFFFF) > 1000);
    assert(fb[172 * kW + 160] == 0xFFFF);

    assert(r->SetTheme("cyan"));
    assert(std::string(r->GetTheme()) == "cyan");
    render_settled("neutral");
    assert(CountExactColor(fb, 0x079F) > 1000);
    assert(fb[172 * kW + 160] == 0x079F);
}

// TC_V6_008: kListening (neutral) vs kIdle (neutral) -> pixel diff > 300, aurora cyan + top pulse, closed mouth, kListenTilt
void Test_TC_V6_008_ListeningDistinction() {
    std::vector<uint16_t> fb_idle(kW * kH, 0);
    std::vector<uint16_t> fb_listen(kW * kH, 0);

    auto r_idle = CreateV6FaceRenderer();
    FaceControlInput idle_in{};
    idle_in.activity_phase = ActivityPhase::kIdle;
    idle_in.SetEmotion("neutral");
    r_idle->ApplyControl(idle_in);
    r_idle->StepAndRender(16, fb_idle.data(), kW, kH, nullptr);

    auto r_listen = CreateV6FaceRenderer();
    FaceControlInput listen_in{};
    listen_in.activity_phase = ActivityPhase::kListening;
    listen_in.SetEmotion("neutral");
    r_listen->ApplyControl(listen_in);
    BodyMotionDirective dir{};
    for (int i = 0; i < 20; ++i) {
        r_listen->StepAndRender(20, fb_listen.data(), kW, kH, &dir);
    }

    assert(dir.active && dir.gesture == BodyGesture::kListenTilt);
    assert(r_listen->PreferredFrameIntervalMs() == 16u);
    assert(CountPixelDiff(fb_idle, fb_listen) > 300);

    // Top focus pulse around y=42
    assert(CountNonBlack(fb_listen, 130, 36, 190, 48) > 20);
    // Aurora cyan tint: B > R and G > R
    double rr = 0, rg = 0, rb = 0;
    AvgColorRgb(fb_listen, rr, rg, rb);
    assert(rb > rr + 80.0 && rg > rr + 60.0);
    // Closed mechanical mouth bar
    const int mh = VerticalSpanAtX(fb_listen, 160, 155, 195);
    assert(mh >= 4 && mh <= 7);
}

// TC_V6_009: kThinking forces thinking eyes + tech blue + closed mouth even if emotion="happy" & rms=0.9
void Test_TC_V6_009_ThinkingLockedMouthAndEyes() {
    auto r = CreateV6FaceRenderer();
    FaceControlInput in{};
    in.activity_phase = ActivityPhase::kThinking;
    in.SetEmotion("happy");
    in.mouth_rms_enabled = true;
    in.speech_rms = 0.9f;
    assert(r->ApplyControl(in));

    std::vector<uint16_t> fb(kW * kH, 0);
    BodyMotionDirective dir{};
    for (int i = 0; i < 20; ++i) {
        r->StepAndRender(20, fb.data(), kW, kH, &dir);
    }
    assert(dir.active && dir.gesture == BodyGesture::kThinkTilt);
    assert(r->PreferredFrameIntervalMs() == 16u);

    // Mouth forced closed (<= 7px)
    const int mh = VerticalSpanAtX(fb, 160, 155, 195);
    assert(mh >= 4 && mh <= 7);

    // Tech blue color (B > R)
    double rr = 0, rg = 0, rb = 0;
    AvgColorRgb(fb, rr, rg, rb);
    assert(rb > rr + 70.0);

    // Matches canonical thinking expression (thought dots present at top right)
    assert(CountNonBlack(fb, 215, 36, 275, 65) > 20);
}

// TC_V6_010: crying tears, confused rotating spirals + '?', delicious zero drool below y=185
void Test_TC_V6_010_CryingConfusedDeliciousContract() {
    std::vector<uint16_t> fb(kW * kH, 0);

    // 1. crying
    {
        auto r = CreateV6FaceRenderer();
        FaceControlInput in{};
        in.activity_phase = ActivityPhase::kSpeaking;
        in.SetEmotion("crying");
        r->ApplyControl(in);
        for (int i = 0; i < 15; ++i) {
            r->StepAndRender(20, fb.data(), kW, kH, nullptr);
        }
        // Tears under eyes (outside mouth x in [125..195])
        const int left_tears = CountNonBlack(fb, 70, 130, 115, 198);
        const int right_tears = CountNonBlack(fb, 205, 130, 250, 198);
        assert(left_tears > 10 && right_tears > 10);
    }

    // 2. confused
    {
        auto r = CreateV6FaceRenderer();
        FaceControlInput in{};
        in.activity_phase = ActivityPhase::kSpeaking;
        in.SetEmotion("confused");
        r->ApplyControl(in);
        std::vector<uint16_t> fb1(kW * kH, 0);
        std::vector<uint16_t> fb2(kW * kH, 0);
        for (int i = 0; i < 10; ++i) {
            r->StepAndRender(20, fb1.data(), kW, kH, nullptr);
        }
        fb2 = fb1;
        r->StepAndRender(40, fb2.data(), kW, kH, nullptr);
        const int eye_rot_diff = CountPixelDiff(fb1, fb2, 60, 50, 260, 150);
        assert(eye_rot_diff > 150);
        // '?' symbol at top-right
        assert(CountNonBlack(fb2, 240, 35, 290, 85) > 20);
    }

    // 3. delicious: ZERO drool pixels in y in [185, 225], unified solid rect mouth
    {
        auto r = CreateV6FaceRenderer();
        FaceControlInput in{};
        in.activity_phase = ActivityPhase::kSpeaking;
        in.SetEmotion("delicious");
        in.mouth_rms_enabled = true;
        in.speech_rms = 0.6f;
        r->ApplyControl(in);
        for (int i = 0; i < 20; ++i) {
            r->StepAndRender(20, fb.data(), kW, kH, nullptr);
        }
        assert(CountNonBlack(fb, 0, 185, kW, 225) == 0);
        assert(fb[172 * kW + 160] != 0);
    }
}

// TC_V6_011: After static kSpeaking(neutral) frame, changing only speech_rms 0 -> 0.75 updates mouth-only dirty rect
void Test_TC_V6_011_SpeakingMouthOnlyDirtyRect() {
    auto r = CreateV6FaceRenderer();
    FaceControlInput in{};
    in.activity_phase = ActivityPhase::kSpeaking;
    in.SetEmotion("neutral");
    in.mouth_rms_enabled = true;
    in.speech_rms = 0.0f;
    r->ApplyControl(in);

    std::vector<uint16_t> fb(kW * kH, 0);
    for (int i = 0; i < 20; ++i) {
        r->StepAndRender(16, fb.data(), kW, kH, nullptr);
    }

    in.speech_rms = 0.75f;
    r->ApplyControl(in);
    const FaceRect mouth_dirty = r->StepAndRender(16, fb.data(), kW, kH, nullptr);
    assert(!mouth_dirty.IsEmpty());
    assert(mouth_dirty.y >= 135);
    assert(mouth_dirty.w <= 120);
    assert(mouth_dirty.h <= 60);
    assert(r->PreferredFrameIntervalMs() == 16u);
}

// TC_V6_012: kSleepy(sleepy) -> dim twilight blue + Zzz + 40ms frame interval + kSleepDroop
void Test_TC_V6_012_SleepyModeAnd25Fps() {
    std::vector<uint16_t> fb_neutral(kW * kH, 0);
    auto r_n = CreateV6FaceRenderer();
    FaceControlInput n_in{};
    n_in.activity_phase = ActivityPhase::kIdle;
    n_in.SetEmotion("neutral");
    r_n->ApplyControl(n_in);
    r_n->StepAndRender(16, fb_neutral.data(), kW, kH, nullptr);

    auto r_s = CreateV6FaceRenderer();
    FaceControlInput s_in{};
    s_in.activity_phase = ActivityPhase::kSleepy;
    s_in.SetEmotion("sleepy");
    s_in.dim_backlight = true;
    assert(r_s->ApplyControl(s_in));
    assert(r_s->IsSleepyMode());
    assert(r_s->PreferredFrameIntervalMs() == 40u);

    std::vector<uint16_t> fb_sleepy(kW * kH, 0);
    BodyMotionDirective dir{};
    for (int i = 0; i < 20; ++i) {
        r_s->StepAndRender(40, fb_sleepy.data(), kW, kH, &dir);
    }
    assert(dir.active && dir.gesture == BodyGesture::kSleepDroop);

    double nr = 0, ng = 0, nb = 0;
    double sr = 0, sg = 0, sb = 0;
    AvgColorRgb(fb_neutral, nr, ng, nb);
    AvgColorRgb(fb_sleepy, sr, sg, sb);
    const double n_luma = 0.299 * nr + 0.587 * ng + 0.114 * nb;
    const double s_luma = 0.299 * sr + 0.587 * sg + 0.114 * sb;
    assert(s_luma < n_luma - 30.0);
    assert(sb > sr + 40.0);
    // Zzz at top right
    assert(CountNonBlack(fb_sleepy, 235, 35, 290, 95) > 15);
    // Resting flat mechanical mouth bar (4..7px)
    const int mh = VerticalSpanAtX(fb_sleepy, 160, 155, 195);
    assert(mh >= 4 && mh <= 7);
}

// TC_V6_013: LookAt(-1, 0) vs LookAt(+1, 0) for 480ms -> eye CoM dx > 22px, mouth follows (~0.62)
void Test_TC_V6_013_LookAtSecondaryMotion() {
    auto run_look = [](float lx, std::vector<uint16_t>& out_fb, BodyMotionDirective& out_dir) {
        auto r = CreateV6FaceRenderer();
        FaceControlInput in{};
        in.activity_phase = ActivityPhase::kIdle;
        in.SetEmotion("neutral");
        in.look_active = true;
        in.look_x = lx;
        in.look_y = 0.0f;
        r->ApplyControl(in);
        for (int i = 0; i < 30; ++i) {
            r->StepAndRender(16, out_fb.data(), kW, kH, &out_dir);
        }
    };

    std::vector<uint16_t> fb_left(kW * kH, 0);
    std::vector<uint16_t> fb_right(kW * kH, 0);
    BodyMotionDirective dir_l{}, dir_r{};
    run_look(-1.0f, fb_left, dir_l);
    run_look(1.0f, fb_right, dir_r);

    assert(dir_l.active && dir_l.gesture == BodyGesture::kLookTrack);
    assert(dir_r.active && dir_r.gesture == BodyGesture::kLookTrack);

    const double eye_com_l = CenterOfMassX(fb_left, 40, 145);
    const double eye_com_r = CenterOfMassX(fb_right, 40, 145);
    const double eye_dx = eye_com_r - eye_com_l;
    assert(eye_dx > 22.0);

    const double mouth_com_l = CenterOfMassX(fb_left, 155, 190);
    const double mouth_com_r = CenterOfMassX(fb_right, 155, 190);
    const double mouth_dx = mouth_com_r - mouth_com_l;
    assert(mouth_dx > 10.0 && mouth_dx < eye_dx);
}

// TC_V6_014: kMuted / kMeeting / face_paused / screen_off fault boundary
void Test_TC_V6_014_SafetyFreezeAndFaultTolerance() {
    const float nan_val = std::numeric_limits<float>::quiet_NaN();
    for (int mode = 0; mode < 4; ++mode) {
        auto r = CreateV6FaceRenderer();
        std::vector<uint16_t> fb(kW * kH, 0);

        // First drive loud speaking so mouth is open before fault/freeze
        FaceControlInput loud{};
        loud.activity_phase = ActivityPhase::kSpeaking;
        loud.SetEmotion("angry");
        loud.mouth_rms_enabled = true;
        loud.speech_rms = 0.95f;
        r->ApplyControl(loud);
        for (int i = 0; i < 8; ++i) {
            r->StepAndRender(16, fb.data(), kW, kH, nullptr);
        }

        FaceControlInput fault{};
        fault.activity_phase = (mode == 0) ? ActivityPhase::kMuted
                             : (mode == 1) ? ActivityPhase::kMeeting
                                           : ActivityPhase::kIdle;
        fault.face_paused = (mode == 2);
        fault.screen_off = (mode == 3);
        fault.SetEmotion("angry");
        fault.mouth_rms_enabled = true;
        fault.speech_rms = 0.9f;
        fault.look_active = true;
        fault.look_x = nan_val;
        fault.look_y = nan_val;
        r->ApplyControl(fault);

        BodyMotionDirective dir{};
        const FaceRect null_rect = r->StepAndRender(99999u, nullptr, kW, kH, &dir);
        assert(null_rect.IsEmpty());
        assert(!dir.active && dir.gesture == BodyGesture::kFrozen);
        assert(dir.yaw_deg == 0.0f && dir.pitch_deg == 0.0f && dir.roll_deg == 0.0f &&
               dir.speed_norm == 0.0f);

        // Render to real fb -> mouth forced closed (<= 7px) and subsequent frames emit empty dirty rect
        r->StepAndRender(16, fb.data(), kW, kH, &dir);
        assert(!dir.active && dir.gesture == BodyGesture::kFrozen);
        const int mh = VerticalSpanAtX(fb, 160, 155, 195);
        assert(mh >= 4 && mh <= 7);

        const FaceRect idle_frozen_dirty = r->StepAndRender(16, fb.data(), kW, kH, &dir);
        assert(idle_frozen_dirty.IsEmpty());
    }
}

// TC_V6_016: 1000-step deterministic random interrupt fuzzing:
// 1. All dirty rects in bounds [0,320]x[0,240]
// 2. Incremental partial dirty rendering == full InvalidateAll redraw 100% pixel-exact at every step
// 3. Finite clamped BodyMotionDirective
// 4. Returning to kIdle for 600ms never gets stuck mid-blink or non-zero RMS
void Test_TC_V6_016_Fuzz1000ZeroGhosting() {
    auto r_partial = CreateV6FaceRenderer();
    auto r_full = CreateV6FaceRenderer();

    std::vector<uint16_t> fb_partial(kW * kH, 0);
    std::vector<uint16_t> fb_full(kW * kH, 0);

    uint32_t rng = 0x5EED2026u;
    auto next_u32 = [&rng]() -> uint32_t {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return rng;
    };

    constexpr std::array<ActivityPhase, 10> kPhases = {{
        ActivityPhase::kBooting, ActivityPhase::kIdle, ActivityPhase::kConnecting,
        ActivityPhase::kListening, ActivityPhase::kThinking, ActivityPhase::kSpeaking,
        ActivityPhase::kNotifying, ActivityPhase::kSleepy, ActivityPhase::kMeeting,
        ActivityPhase::kMuted,
    }};
    constexpr std::array<InteractionEvent, 6> kEvents = {{
        InteractionEvent::kNone, InteractionEvent::kPetSwipe, InteractionEvent::kDoubleTap,
        InteractionEvent::kShake, InteractionEvent::kProximity, InteractionEvent::kWakeBurst,
    }};
    constexpr std::array<const char*, 24> kEmotionInputs = {{
        "neutral", "happy", "laughing", "funny", "sad", "angry", "crying",
        "loving", "embarrassed", "surprised", "shocked", "thinking", "winking", "cool",
        "relaxed", "delicious", "kissy", "confident", "sleepy", "silly", "confused",
        "joy", "robot_2", "",
    }};
    constexpr std::array<const char*, 4> kThemes = {{"tinted", "white", "cyan", "tinted"}};
    constexpr std::array<uint32_t, 6> kDts = {{0u, 1u, 16u, 40u, 100u, 9999u}};

    const float nan_val = std::numeric_limits<float>::quiet_NaN();
    uint32_t seq = 1;

    for (int step = 0; step < 1000; ++step) {
        if ((next_u32() % 17u) == 0u) {
            const char* th = kThemes[next_u32() % kThemes.size()];
            assert(r_partial->SetTheme(th));
            assert(r_full->SetTheme(th));
        }

        FaceControlInput in{};
        in.activity_phase = kPhases[next_u32() % kPhases.size()];
        in.interaction_event = kEvents[next_u32() % kEvents.size()];
        if (in.interaction_event != InteractionEvent::kNone) {
            in.interaction_seq = seq++;
        }
        in.SetEmotion(kEmotionInputs[next_u32() % kEmotionInputs.size()]);
        in.mouth_rms_enabled = (next_u32() % 2u) == 0u;
        const uint32_t rms_pick = next_u32() % 10u;
        in.speech_rms = (rms_pick == 0) ? nan_val
                      : (rms_pick == 1) ? 99.0f
                      : (rms_pick == 2) ? -5.0f
                                        : static_cast<float>(next_u32() % 101u) * 0.01f;
        in.look_active = (next_u32() % 3u) == 0u;
        in.look_x = ((next_u32() % 20u) == 0u)
                        ? nan_val
                        : (static_cast<float>(static_cast<int>(next_u32() % 241u) - 120) * 0.01f);
        in.look_y = ((next_u32() % 20u) == 0u)
                        ? nan_val
                        : (static_cast<float>(static_cast<int>(next_u32() % 241u) - 120) * 0.01f);
        in.face_paused = (next_u32() % 13u) == 0u;
        in.screen_off = (next_u32() % 19u) == 0u;
        in.dim_backlight = (next_u32() % 7u) == 0u;

        const bool rec_p = r_partial->ApplyControl(in);
        const bool rec_f = r_full->ApplyControl(in);
        assert(rec_p == rec_f);

        const uint32_t dt_ms = kDts[next_u32() % kDts.size()];
        BodyMotionDirective dir_p{}, dir_f{};
        const FaceRect dirty_p = r_partial->StepAndRender(dt_ms, fb_partial.data(), kW, kH, &dir_p);
        r_full->InvalidateAll();
        const FaceRect dirty_f = r_full->StepAndRender(dt_ms, fb_full.data(), kW, kH, &dir_f);
        (void)dirty_f;

        if (!dirty_p.IsEmpty()) {
            assert(dirty_p.x >= 0 && dirty_p.y >= 0);
            assert(dirty_p.x + dirty_p.w <= kW && dirty_p.y + dirty_p.h <= kH);
        } else {
            assert(dirty_p.w == 0 && dirty_p.h == 0);
        }

        // Pixel-for-pixel zero ghosting invariant
        assert(fb_partial == fb_full);

        // Body directive finiteness & safety bounds
        assert(dir_p == dir_f);
        assert(std::isfinite(dir_p.yaw_deg) &&
               std::fabs(dir_p.yaw_deg) <= BodyMotionDirective::kMaxYawDeg);
        assert(std::isfinite(dir_p.pitch_deg) &&
               std::fabs(dir_p.pitch_deg) <= BodyMotionDirective::kMaxPitchDeg);
        assert(std::isfinite(dir_p.roll_deg) &&
               std::fabs(dir_p.roll_deg) <= BodyMotionDirective::kMaxRollDeg);
        assert(std::isfinite(dir_p.speed_norm) && dir_p.speed_norm >= 0.0f &&
               dir_p.speed_norm <= 1.0f);
    }

    // Settle back to kIdle for 600ms: never stuck in non-zero RMS or half-open blink state
    FaceControlInput settle{};
    settle.activity_phase = ActivityPhase::kIdle;
    settle.SetEmotion("neutral");
    settle.mouth_rms_enabled = false;
    settle.speech_rms = 0.0f;
    r_partial->ApplyControl(settle);
    r_full->ApplyControl(settle);

    for (int i = 0; i < 38; ++i) {  // 38 * 16ms = 608ms
        r_partial->StepAndRender(16, fb_partial.data(), kW, kH, nullptr);
        r_full->InvalidateAll();
        r_full->StepAndRender(16, fb_full.data(), kW, kH, nullptr);
        assert(fb_partial == fb_full);
    }

    // TC_P2_006: Long pure-idle stretch (>= 29s so idle show triggers & runs) + random interrupts
    for (int idle_step = 0; idle_step < 1850; ++idle_step) {
        r_partial->ApplyControl(settle);
        r_full->ApplyControl(settle);
        BodyMotionDirective dp{}, df{};
        const FaceRect dirty_p = r_partial->StepAndRender(16, fb_partial.data(), kW, kH, &dp);
        r_full->InvalidateAll();
        r_full->StepAndRender(16, fb_full.data(), kW, kH, &df);
        if (!dirty_p.IsEmpty()) {
            assert(dirty_p.x >= 0 && dirty_p.y >= 0);
            assert(dirty_p.x + dirty_p.w <= kW && dirty_p.y + dirty_p.h <= kH);
        }
        assert(fb_partial == fb_full);
        assert(dp == df);
    }

    // Interrupt mid/post idle show with 200 random frames, verifying zero ghosting
    for (int step = 0; step < 200; ++step) {
        FaceControlInput in{};
        in.activity_phase = kPhases[next_u32() % kPhases.size()];
        in.interaction_event = kEvents[next_u32() % kEvents.size()];
        if (in.interaction_event != InteractionEvent::kNone) {
            in.interaction_seq = seq++;
        }
        in.SetEmotion(kEmotionInputs[next_u32() % kEmotionInputs.size()]);
        in.mouth_rms_enabled = (next_u32() % 2u) == 0u;
        in.speech_rms = static_cast<float>(next_u32() % 101u) * 0.01f;
        in.look_active = (next_u32() % 3u) == 0u;
        in.look_x = static_cast<float>(static_cast<int>(next_u32() % 201u) - 100) * 0.01f;
        in.look_y = static_cast<float>(static_cast<int>(next_u32() % 201u) - 100) * 0.01f;
        r_partial->ApplyControl(in);
        r_full->ApplyControl(in);
        const uint32_t dt_ms = kDts[next_u32() % kDts.size()];
        r_partial->StepAndRender(dt_ms, fb_partial.data(), kW, kH, nullptr);
        r_full->InvalidateAll();
        r_full->StepAndRender(dt_ms, fb_full.data(), kW, kH, nullptr);
        assert(fb_partial == fb_full);
    }

    r_partial->ApplyControl(settle);
    r_full->ApplyControl(settle);
    for (int i = 0; i < 38; ++i) {
        r_partial->StepAndRender(16, fb_partial.data(), kW, kH, nullptr);
        r_full->InvalidateAll();
        r_full->StepAndRender(16, fb_full.data(), kW, kH, nullptr);
        assert(fb_partial == fb_full);
    }

    // Mouth must be fully closed bar (4..7px)
    const int mouth_h = VerticalSpanAtX(fb_partial, 160, 155, 195);
    assert(mouth_h >= 4 && mouth_h <= 7);

    // Eyes must not be stuck half-open; if a natural 180ms autonomy blink happened to hit 608ms,
    // verify full eye open within <= 200ms more.
    int left_eye_h = VerticalSpanAtX(fb_partial, 106, 50, 155);
    for (int extra = 0; extra < 13 && left_eye_h < 50; ++extra) {
        r_partial->StepAndRender(16, fb_partial.data(), kW, kH, nullptr);
        left_eye_h = VerticalSpanAtX(fb_partial, 106, 50, 155);
    }
    assert(left_eye_h >= 55);
}

// TC_P2_005: Idle show "sleepy" renders sleepy visuals via 0.22s morph WITHOUT 40ms down-clocking
void Test_TC_P2_005_IdleShowSleepyIsolation() {
    auto r = CreateV6FaceRenderer();
    IdleAutonomyController mirror;
    std::vector<uint16_t> fb(kW * kH, 0);

    FaceControlInput idle{};
    idle.activity_phase = ActivityPhase::kIdle;
    idle.SetEmotion("neutral");
    assert(r->ApplyControl(idle));

    std::vector<uint16_t> fb_neutral(kW * kH, 0);
    r->StepAndRender(16, fb_neutral.data(), kW, kH, nullptr);
    double nr = 0, ng = 0, nb = 0;
    AvgColorRgb(fb_neutral, nr, ng, nb);

    // Advance until deterministic idle show picks "sleepy" (re-applying idle every frame like FaceCanvas)
    bool saw_sleepy_show = false;
    bool recovered_after_sleepy = false;
    int sleepy_frames = 0;
    BodyMotionDirective dir{};

    for (int step = 0; step < 15000; ++step) {
        const IdleAutonomyOutput m_out = mirror.Step(idle, 40);
        assert(r->ApplyControl(idle));
        r->StepAndRender(40, fb.data(), kW, kH, &dir);

        assert(!r->IsSleepyMode());
        assert(r->PreferredFrameIntervalMs() == 16u);
        assert(dir.active && dir.gesture == BodyGesture::kIdleBreathe);

        if (m_out.idle_show_emotion != nullptr &&
            std::strcmp(m_out.idle_show_emotion, "sleepy") == 0) {
            saw_sleepy_show = true;
            ++sleepy_frames;
            if (sleepy_frames == 10) {  // 400ms > 220ms morph: settled into sleepy visuals
                double sr = 0, sg = 0, sb = 0;
                AvgColorRgb(fb, sr, sg, sb);
                assert(sb > sr + 40.0);
                assert(CountNonBlack(fb, 235, 35, 290, 95) > 15);
                const int mh = VerticalSpanAtX(fb, 160, 155, 195);
                assert(mh >= 4 && mh <= 7);
            }
        } else if (saw_sleepy_show && m_out.idle_show_emotion == nullptr) {
            // Advance 320ms (>220ms morph) and verify smooth recovery back to neutral ice-blue
            for (int k = 0; k < 8; ++k) {
                mirror.Step(idle, 40);
                r->ApplyControl(idle);
                r->StepAndRender(40, fb.data(), kW, kH, &dir);
            }
            double rr = 0, rg = 0, rb = 0;
            AvgColorRgb(fb, rr, rg, rb);
            assert(std::fabs(rr - nr) < 15.0 && std::fabs(rg - ng) < 15.0);
            assert(CountNonBlack(fb, 260, 35, 290, 62) == 0);
            recovered_after_sleepy = true;
            break;
        }
    }
    assert(saw_sleepy_show);
    assert(recovered_after_sleepy);

    // External kIdle + "sleepy" or ActivityPhase::kSleepy still triggers 40ms sleepy mode
    FaceControlInput ext_sleepy = idle;
    ext_sleepy.SetEmotion("sleepy");
    assert(r->ApplyControl(ext_sleepy));
    assert(r->IsSleepyMode());
    assert(r->PreferredFrameIntervalMs() == 40u);
}

// TC_V6_017: Empirical benchmark (200 frames kSpeaking + 200 frames kIdle)
void Test_TC_V6_017_EmpiricalBenchAndDirtyArea() {
    auto bench_phase = [](ActivityPhase phase, bool speak_rms, const char* label) {
        auto r = CreateV6FaceRenderer();
        FaceControlInput in{};
        in.activity_phase = phase;
        in.SetEmotion("neutral");
        in.mouth_rms_enabled = speak_rms;
        in.speech_rms = 0.0f;
        r->ApplyControl(in);

        std::vector<uint16_t> fb(kW * kH, 0);
        // Settle initial morph/frame
        for (int i = 0; i < 20; ++i) {
            r->StepAndRender(16, fb.data(), kW, kH, nullptr);
        }

        std::vector<double> times_us;
        times_us.reserve(200);
        double sum_area_pct = 0.0;
        double max_area_pct = 0.0;

        for (int f = 0; f < 200; ++f) {
            if (speak_rms) {
                in.speech_rms = 0.15f + 0.75f * std::fabs(std::sin(static_cast<float>(f) * 0.25f));
                r->ApplyControl(in);
            }
            const auto t0 = std::chrono::steady_clock::now();
            const FaceRect dirty = r->StepAndRender(16, fb.data(), kW, kH, nullptr);
            const auto t1 = std::chrono::steady_clock::now();
            const double us =
                std::chrono::duration<double, std::micro>(t1 - t0).count();
            times_us.push_back(us);

            const double area = static_cast<double>(dirty.w) * static_cast<double>(dirty.h);
            const double pct = (area / static_cast<double>(kW * kH)) * 100.0;
            sum_area_pct += pct;
            max_area_pct = std::max(max_area_pct, pct);
        }

        std::sort(times_us.begin(), times_us.end());
        double sum_us = 0.0;
        for (double u : times_us) sum_us += u;
        const double avg_us = sum_us / times_us.size();
        const double p99_us = times_us[static_cast<size_t>(times_us.size() * 99 / 100)];
        const double avg_area_pct = sum_area_pct / 200.0;

        std::printf("TC_V6_017 [%s]: avg=%.1f us, p99=%.1f us, avg_dirty=%.2f%%, max_dirty=%.2f%%\n",
                    label, avg_us, p99_us, avg_area_pct, max_area_pct);

        if (speak_rms) {
            assert(avg_area_pct < 10.0);
            assert(max_area_pct < 10.0);
        }
    };

    bench_phase(ActivityPhase::kSpeaking, true, "kSpeaking_RMS");
    bench_phase(ActivityPhase::kIdle, false, "kIdle_Autonomy");
}

}  // namespace

int main() {
    Test_TC_V6_004_All21EmotionsAndSafeZone();
    Test_TC_V6_005_IdleSolidMechanicalBar();
    Test_TC_V6_006_SpeakingSolidMechanicalRectMouth();
    Test_TC_V6_007_ThemesAndTintedPalette();
    Test_TC_V6_008_ListeningDistinction();
    Test_TC_V6_009_ThinkingLockedMouthAndEyes();
    Test_TC_V6_010_CryingConfusedDeliciousContract();
    Test_TC_V6_011_SpeakingMouthOnlyDirtyRect();
    Test_TC_V6_012_SleepyModeAnd25Fps();
    Test_TC_V6_013_LookAtSecondaryMotion();
    Test_TC_V6_014_SafetyFreezeAndFaultTolerance();
    Test_TC_V6_016_Fuzz1000ZeroGhosting();
    Test_TC_V6_017_EmpiricalBenchAndDirtyArea();
    Test_TC_P2_005_IdleShowSleepyIsolation();
    std::printf("test_m5_v6_face: ALL PASSED\n");
    return 0;
}
