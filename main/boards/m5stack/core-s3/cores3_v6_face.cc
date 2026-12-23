#include "cores3_v6_face.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <new>
#include <utility>

namespace cores3_v6 {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 2.0f * kPi;
constexpr float kDegToRad = kPi / 180.0f;

constexpr float kRefW = 320.0f;
constexpr float kRefH = 240.0f;
constexpr float kRefCx = 160.0f;
constexpr float kRefEyeY = 100.0f;
constexpr float kRefEyeGap = 54.0f;
constexpr float kRefLeftX = kRefCx - kRefEyeGap;   // 106.0f
constexpr float kRefRightX = kRefCx + kRefEyeGap;  // 214.0f
constexpr float kRefMouthY = 172.0f;
constexpr float kBaseEyeW = 74.0f;
constexpr float kBaseEyeH = 74.0f;
constexpr float kBaseEyeR = 37.0f;
constexpr float kClosedStroke = 12.0f;

struct Rgb8 {
    uint8_t r = 255;
    uint8_t g = 255;
    uint8_t b = 255;

    bool operator==(const Rgb8&) const = default;
};

constexpr Rgb8 kColorBlack{0, 0, 0};
constexpr Rgb8 kColorWhite{255, 255, 255};
constexpr Rgb8 kColorCyan{0, 240, 255};
constexpr Rgb8 kColorPinkBlush{255, 110, 150};

// Tinted palette aligned 1:1 with V6 prototype:
// Unified ice-blue-cyan base (#38E8FF), brighter aurora cyan on listening (#7AF2FF),
// and selective accent tints only for strong emotions.
constexpr Rgb8 kTintBase{56, 232, 255};        // #38E8FF
constexpr Rgb8 kTintListen{122, 242, 255};     // #7AF2FF
constexpr Rgb8 kTintLove{255, 122, 168};       // #FF7AA8
constexpr Rgb8 kTintAngry{255, 107, 107};      // #FF6B6B
constexpr Rgb8 kTintSad{126, 182, 255};        // #7EB6FF
constexpr Rgb8 kTintThink{96, 200, 255};       // #60C8FF
constexpr Rgb8 kTintPlayful{255, 209, 102};    // #FFD166
constexpr Rgb8 kTintSleepy{107, 136, 200};     // #6B88C8

struct Point {
    float x = 0.0f;
    float y = 0.0f;
};

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    bool IsEmpty() const { return w <= 0 || h <= 0; }
    bool operator==(const Rect&) const = default;

    Rect Clamped(int max_w, int max_h) const {
        const int x0 = std::max(0, x);
        const int y0 = std::max(0, y);
        const int x1 = std::min(max_w, x + w);
        const int y1 = std::min(max_h, y + h);
        return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
    }

    static Rect Unite(const Rect& a, const Rect& b) {
        if (a.IsEmpty()) return b;
        if (b.IsEmpty()) return a;
        const int x0 = std::min(a.x, b.x);
        const int y0 = std::min(a.y, b.y);
        const int x1 = std::max(a.x + a.w, b.x + b.w);
        const int y1 = std::max(a.y + a.h, b.y + b.h);
        return {x0, y0, x1 - x0, y1 - y0};
    }

    static Rect Intersect(const Rect& a, const Rect& b) {
        if (a.IsEmpty() || b.IsEmpty()) return {};
        const int x0 = std::max(a.x, b.x);
        const int y0 = std::max(a.y, b.y);
        const int x1 = std::min(a.x + a.w, b.x + b.w);
        const int y1 = std::min(a.y + a.h, b.y + b.h);
        return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
    }

    bool Intersects(const Rect& o) const {
        if (IsEmpty() || o.IsEmpty()) return false;
        return x < o.x + o.w && x + w > o.x && y < o.y + o.h && y + h > o.y;
    }
};

struct Surface {
    uint16_t* fb = nullptr;
    int width = 0;
    int height = 0;
    Rect clip{};
};

struct Xform {
    float scale = 1.0f;
    float ox = 0.0f;
    float oy = 0.0f;

    float MapX(float rx) const { return ox + rx * scale; }
    float MapY(float ry) const { return oy + ry * scale; }
};

Xform MakeXform(int w, int h) {
    const float sx = static_cast<float>(w) / kRefW;
    const float sy = static_cast<float>(h) / kRefH;
    const float sc = std::min(sx, sy);
    return Xform{
        .scale = sc,
        .ox = (static_cast<float>(w) - kRefW * sc) * 0.5f,
        .oy = (static_cast<float>(h) - kRefH * sc) * 0.5f,
    };
}

constexpr uint16_t Rgb888To565(uint8_t r, uint8_t g, uint8_t b) {
    return static_cast<uint16_t>(((static_cast<uint16_t>(r) >> 3) << 11) |
                                 ((static_cast<uint16_t>(g) >> 2) << 5) |
                                 (static_cast<uint16_t>(b) >> 3));
}

float Clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }
float Lerp(float a, float b, float t) { return a + (b - a) * t; }

float EaseOutCubic(float t) {
    const float u = 1.0f - Clamp01(t);
    return 1.0f - u * u * u;
}

float Smooth(float v) {
    v = Clamp01(v);
    return v * v * (3.0f - 2.0f * v);
}

float Wave(float t, float cycles, float phase = 0.0f) {
    return std::sin(kTwoPi * (cycles * t + phase));
}

float Cycle(float t, int cycles, float offset = 0.0f) {
    float v = std::fmod(static_cast<float>(cycles) * t + offset, 1.0f);
    return (v < 0.0f) ? (v + 1.0f) : v;
}

float Window(float t, float start, float end, float ramp = 0.3f) {
    if (t <= start || t >= end) {
        return 0.0f;
    }
    const float span = (end - start) * ramp;
    return Smooth(std::min((t - start) / span, (end - t) / span));
}

float Blink(float t, float at, float length = 0.08f) {
    const float dist = std::fabs(t - at) / (length * 0.5f);
    return (dist < 1.0f) ? Smooth(1.0f - dist) : 0.0f;
}

float Quantize16(float v) { return std::round(v * 16.0f) * 0.0625f; }
float Quantize32(float v) { return std::round(v * 32.0f) * 0.03125f; }
float Quantize64(float v) { return std::round(v * 64.0f) * 0.015625f; }
float Quantize128(float v) { return std::round(v * 128.0f) * 0.0078125f; }

struct EyeParams {
    float x = kRefLeftX;
    float y = kRefEyeY;
    float w = kBaseEyeW;
    float h = kBaseEyeH;
    float round_r = kBaseEyeR;
    float tilt = 0.0f;
    float open = 1.0f;
    float lid = 0.0f;
    float lid_slant = 0.0f;
    float hole = 0.0f;
    float hole_x = 0.0f;
    float hole_y = 0.0f;
    float glint = 0.0f;
    float glint_x = 0.0f;
    float glint_y = 0.0f;
    float heart = 0.0f;
    float shine = -1.0f;
    float bend = 0.0f;
    float kink = 0.0f;
    float spiral = 0.0f;
    float spiral_phase = 0.0f;

    bool operator==(const EyeParams&) const = default;
};

struct MouthParams {
    float width = 54.0f;
    float open = 0.0f;
    float x_offset = 0.0f;
    float y_offset = 0.0f;

    bool operator==(const MouthParams&) const = default;
};

struct BlushSpec {
    float left_x = 0.0f;
    float right_x = 0.0f;
    float y = 0.0f;
    float amount = 0.0f;
    float phase = 0.0f;

    bool operator==(const BlushSpec&) const = default;
};

struct DropSpec {
    float x = 0.0f;
    float y = 0.0f;
    float radius = 0.0f;
    float stretch = 2.2f;

    bool operator==(const DropSpec&) const = default;
};

struct HeartSpec {
    float x = 0.0f;
    float y = 0.0f;
    float size = 0.0f;

    bool operator==(const HeartSpec&) const = default;
};

struct ZSpec {
    float x = 0.0f;
    float y = 0.0f;
    float size = 0.0f;

    bool operator==(const ZSpec&) const = default;
};

struct SparkleSpec {
    float x = 0.0f;
    float y = 0.0f;
    float size = 0.0f;

    bool operator==(const SparkleSpec&) const = default;
};

struct FaceFrame {
    EmotionId emotion = EmotionId::kNeutral;
    Rgb8 primary = kTintBase;
    bool mono_theme = false;

    EyeParams left{};
    EyeParams right{};
    MouthParams mouth{};
    BlushSpec blush{};

    float dx = 0.0f;
    float dy = 0.0f;
    float mouth_dx = 0.0f;
    float mouth_dy = 0.0f;
    float extras_dx = 0.0f;
    float extras_dy = 0.0f;

    static constexpr int kMaxDrops = 8;
    std::array<DropSpec, kMaxDrops> drops{};
    uint8_t drop_count = 0;

    static constexpr int kMaxHearts = 2;
    std::array<HeartSpec, kMaxHearts> hearts{};
    uint8_t heart_count = 0;

    static constexpr int kMaxZzz = 3;
    std::array<ZSpec, kMaxZzz> zzz{};
    uint8_t zzz_count = 0;

    static constexpr int kMaxSparkles = 2;
    std::array<SparkleSpec, kMaxSparkles> sparkles{};
    uint8_t sparkle_count = 0;

    float anger_x = 0.0f;
    float anger_y = 0.0f;
    float anger_size = 0.0f;

    float question_x = 0.0f;
    float question_y = 0.0f;
    float question_size = 0.0f;

    float surprise_burst = 0.0f;
    float gloom_amount = 0.0f;
    float gloom_phase = 0.0f;
    float thought_t = 0.0f;
    float thought_amount = 0.0f;
    float glasses_amount = 0.0f;
    float listen_pulse = 0.0f;  // [0..1] top focus bar width factor in kListening/kConnecting
    float listen_pulse_phase = 0.0f;
};

// ---- Expression & Palette Helpers ------------------------------------------

constexpr std::array<const char*, static_cast<size_t>(EmotionId::kCount)> kEmotionNames = {{
    "neutral", "happy", "laughing", "funny", "sad", "angry", "crying",
    "loving", "embarrassed", "surprised", "shocked", "thinking", "winking", "cool",
    "relaxed", "delicious", "kissy", "confident", "sleepy", "silly", "confused",
}};

EmotionId EmotionFromCanonical(const char* canonical) {
    if (canonical == nullptr) {
        return EmotionId::kNeutral;
    }
    for (size_t i = 0; i < kEmotionNames.size(); ++i) {
        if (std::strcmp(canonical, kEmotionNames[i]) == 0) {
            return static_cast<EmotionId>(i);
        }
    }
    return EmotionId::kNeutral;
}

Rgb8 TintedColorFor(ActivityPhase phase, EmotionId emo) {
    if (phase == ActivityPhase::kMuted || phase == ActivityPhase::kMeeting) {
        return kTintBase;
    }
    if (phase == ActivityPhase::kConnecting || phase == ActivityPhase::kListening) {
        return kTintListen;
    }
    if (phase == ActivityPhase::kThinking || emo == EmotionId::kThinking) {
        return kTintThink;
    }
    if (phase == ActivityPhase::kSleepy || emo == EmotionId::kSleepy) {
        return kTintSleepy;
    }
    switch (emo) {
        case EmotionId::kLoving:
        case EmotionId::kKissy:
            return kTintLove;
        case EmotionId::kAngry:
            return kTintAngry;
        case EmotionId::kSad:
        case EmotionId::kCrying:
            return kTintSad;
        case EmotionId::kConfused:
        case EmotionId::kSilly:
        case EmotionId::kDelicious:
            return kTintPlayful;
        case EmotionId::kNeutral:
        case EmotionId::kHappy:
        case EmotionId::kLaughing:
        case EmotionId::kFunny:
        case EmotionId::kEmbarrassed:
        case EmotionId::kSurprised:
        case EmotionId::kShocked:
        case EmotionId::kWinking:
        case EmotionId::kCool:
        case EmotionId::kRelaxed:
        case EmotionId::kConfident:
        default:
            return kTintBase;
    }
}

bool EqualsIgnoreCaseTrimmed(std::string_view sv, const char* lit) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
        sv.remove_suffix(1);
    }
    const size_t len = std::strlen(lit);
    if (sv.size() != len) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        if (std::tolower(static_cast<unsigned char>(sv[i])) !=
            std::tolower(static_cast<unsigned char>(lit[i]))) {
            return false;
        }
    }
    return true;
}

const char* ThemeName(Theme theme) {
    switch (theme) {
        case Theme::kWhite: return "white";
        case Theme::kCyan: return "cyan";
        case Theme::kTinted:
        default: return "tinted";
    }
}

EyeParams MakeEye(float x, float y = kRefEyeY, float w = kBaseEyeW, float h = kBaseEyeH) {
    EyeParams e{};
    e.x = x;
    e.y = y;
    e.w = w;
    e.h = h;
    e.round_r = std::min(w, h) * 0.5f;
    return e;
}

void MakePair(FaceFrame& f, float y = kRefEyeY, float w = kBaseEyeW, float h = kBaseEyeH) {
    f.left = MakeEye(kRefLeftX, y, w, h);
    f.right = MakeEye(kRefRightX, y, w, h);
}

void SetClosedPair(FaceFrame& f, float y, float w, float bend, float tilt = 0.0f) {
    MakePair(f, y, w, kBaseEyeH);
    f.left.open = f.right.open = 0.0f;
    f.left.bend = f.right.bend = bend;
    f.left.tilt = f.right.tilt = tilt;
}

EyeParams ScaledEye(EyeParams e, float factor) {
    e.w *= factor;
    e.h *= factor;
    e.round_r *= factor;
    return e;
}

EyeParams ShutEye(EyeParams e, float amount) {
    if (amount > 0.0f) {
        e.open *= Clamp01(1.0f - amount);
    }
    return e;
}

EyeParams MixEye(const EyeParams& a, const EyeParams& b, float t) {
    EyeParams out{};
    out.x = Lerp(a.x, b.x, t);
    out.y = Lerp(a.y, b.y, t);
    out.w = Lerp(a.w, b.w, t);
    out.h = Lerp(a.h, b.h, t);
    out.round_r = Lerp(a.round_r, b.round_r, t);
    out.tilt = Lerp(a.tilt, b.tilt, t);
    out.open = Lerp(a.open, b.open, t);
    out.lid = Lerp(a.lid, b.lid, t);
    out.lid_slant = Lerp(a.lid_slant, b.lid_slant, t);
    out.hole = Lerp(a.hole, b.hole, t);
    out.hole_x = Lerp(a.hole_x, b.hole_x, t);
    out.hole_y = Lerp(a.hole_y, b.hole_y, t);
    out.glint = Lerp(a.glint, b.glint, t);
    out.glint_x = Lerp(a.glint_x, b.glint_x, t);
    out.glint_y = Lerp(a.glint_y, b.glint_y, t);
    out.heart = Lerp(a.heart, b.heart, t);
    out.shine = (a.shine >= 0.0f && b.shine >= 0.0f)
                    ? Lerp(a.shine, b.shine, t)
                    : (t >= 0.5f ? b.shine : a.shine);
    out.bend = Lerp(a.bend, b.bend, t);
    out.kink = Lerp(a.kink, b.kink, t);
    out.spiral = Lerp(a.spiral, b.spiral, t);
    out.spiral_phase = (t >= 0.5f) ? b.spiral_phase : a.spiral_phase;
    return out;
}

EyeParams PoseEye(const EyeParams& start, const EyeParams& target, float amount) {
    if (target.open > 0.0f || (target.bend == 0.0f && target.kink == 0.0f)) {
        return MixEye(start, target, amount);
    }
    EyeParams flat_target = target;
    flat_target.bend = 0.0f;
    flat_target.kink = 0.0f;
    EyeParams shut = MixEye(start, flat_target, Clamp01(amount * 2.0f));
    const float shape = Clamp01(amount * 2.0f - 1.0f);
    shut.bend = target.bend * shape;
    shut.kink = target.kink * shape;
    return shut;
}

void AddDrop(FaceFrame& f, float x, float y, float radius, float stretch = 2.2f) {
    if (f.drop_count < FaceFrame::kMaxDrops && radius > 0.4f) {
        f.drops[f.drop_count++] = {x, y, radius, stretch};
    }
}

void AddHeart(FaceFrame& f, float x, float y, float size) {
    if (f.heart_count < FaceFrame::kMaxHearts && size > 0.5f) {
        f.hearts[f.heart_count++] = {x, y, size};
    }
}

void AddSparkle(FaceFrame& f, float x, float y, float size) {
    if (f.sparkle_count < FaceFrame::kMaxSparkles && size > 0.5f) {
        f.sparkles[f.sparkle_count++] = {x, y, size};
    }
}

void ScaleExtras(FaceFrame& f, float s) {
    f.dx *= s;
    f.dy *= s;
    f.blush.amount *= s;
    for (uint8_t i = 0; i < f.drop_count; ++i) {
        f.drops[i].radius *= s;
    }
    for (uint8_t i = 0; i < f.heart_count; ++i) {
        f.hearts[i].size *= s;
    }
    for (uint8_t i = 0; i < f.zzz_count; ++i) {
        f.zzz[i].size *= s;
    }
    for (uint8_t i = 0; i < f.sparkle_count; ++i) {
        f.sparkles[i].size *= s;
    }
    f.anger_size *= s;
    f.question_size *= s;
    f.surprise_burst *= s;
    f.gloom_amount *= s;
    f.thought_amount *= s;
    f.glasses_amount *= s;
}

constexpr std::array<float, static_cast<size_t>(EmotionId::kCount)> kPeriods = {{
    4.00f, 3.20f, 3.20f, 3.20f, 3.52f, 3.20f, 3.20f,
    3.20f, 3.52f, 3.20f, 3.20f, 3.52f, 3.20f, 3.52f,
    3.52f, 3.20f, 3.20f, 3.52f, 4.00f, 3.20f, 3.20f,
}};

float ExprPeriodSec(EmotionId id) {
    const size_t idx = static_cast<size_t>(id);
    return (idx < kPeriods.size()) ? kPeriods[idx] : 4.00f;
}

void EvalExpression(EmotionId id, float t, FaceFrame& f) {
    f = FaceFrame{};
    f.emotion = id;
    MakePair(f);

    switch (id) {
        case EmotionId::kNeutral: {
            // Steady full-round eyes; clean flat mechanical bar at rest
            f.mouth = {54.0f + 1.5f * Wave(t, 1.0f), 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kHappy: {
            SetClosedPair(f, kRefEyeY - 4.0f, 74.0f, -22.0f);
            f.dy = -3.0f * std::fabs(Wave(t, 2.0f));
            f.mouth = {56.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kLaughing: {
            const float squeeze = 1.0f + 0.14f * Wave(t, 4.0f);
            SetClosedPair(f, kRefEyeY - 2.0f, 70.0f, -20.0f * squeeze);
            f.dx = 1.5f * Wave(t, 8.0f);
            f.dy = -5.0f * std::fabs(Wave(t, 4.0f));
            f.mouth = {56.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kFunny: {
            SetClosedPair(f, kRefEyeY - 4.0f, 68.0f, -18.0f, -12.0f);
            f.dx = 2.0f * Wave(t, 6.0f);
            f.dy = -2.5f * std::fabs(Wave(t, 3.0f));
            for (int side_idx = 0; side_idx < 2; ++side_idx) {
                const float side = (side_idx == 0) ? -1.0f : 1.0f;
                const float bx = (side_idx == 0) ? 56.0f : 264.0f;
                for (float off : {0.0f, 0.5f}) {
                    const float u = Cycle(t, 3, off);
                    const float size = 8.0f * Smooth(u / 0.15f) * (1.0f - 0.35f * u);
                    AddDrop(f, bx + side * (6.0f + 16.0f * u),
                            kRefEyeY + 4.0f - 14.0f * u + 50.0f * u * u, size, 2.0f);
                }
            }
            f.mouth = {54.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kSad: {
            MakePair(f, kRefEyeY + 8.0f, 70.0f, 70.0f);
            f.left.lid = f.right.lid = 0.32f;
            f.left.lid_slant = f.right.lid_slant = -16.0f;
            const float closed = Blink(t, 0.56f, 0.12f);
            f.left = ShutEye(f.left, closed);
            f.right = ShutEye(f.right, closed);
            f.dy = 2.5f * Wave(t, 1.0f, 0.75f) + 2.0f;
            const float u = (t - 0.30f) / 0.50f;
            if (u > 0.0f && u < 1.0f) {
                const float sz = 7.0f * Smooth(u / 0.25f) * Smooth((1.0f - u) / 0.15f);
                AddDrop(f, kRefRightX + 30.0f, kRefEyeY + 28.0f + 34.0f * u * u, sz, 2.1f);
            }
            f.mouth = {52.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kAngry: {
            MakePair(f, kRefEyeY + 4.0f, 78.0f, 72.0f);
            f.left.tilt = f.right.tilt = 5.0f;
            f.left.lid = f.right.lid = 0.42f;
            f.left.lid_slant = f.right.lid_slant = 26.0f;
            f.dx = 1.4f * Wave(t, 11.0f);
            f.anger_x = 266.0f;
            f.anger_y = 52.0f;
            f.anger_size = 12.0f * (1.0f + 0.16f * std::fabs(Wave(t, 3.0f)));
            f.mouth = {52.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kCrying: {
            SetClosedPair(f, kRefEyeY - 2.0f, 68.0f, 4.0f, -14.0f);
            f.dy = -2.5f * std::fabs(Wave(t, 4.0f));
            for (float bx : {kRefLeftX - 18.0f, kRefRightX + 18.0f}) {
                for (int idx = 0; idx < 3; ++idx) {
                    const float u = Cycle(t, 3, static_cast<float>(idx) / 3.0f);
                    const float sz = 7.5f * Smooth(u / 0.12f) * Smooth((1.0f - u) / 0.15f);
                    AddDrop(f, bx, Lerp(kRefEyeY + 14.0f, 190.0f, u), sz, 2.3f);
                }
            }
            f.mouth = {52.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kLoving: {
            MakePair(f, kRefEyeY - 2.0f, 80.0f, 76.0f);
            f.left.heart = f.right.heart = 1.0f;
            const float bp = Cycle(t, 3);
            const float beat = 0.10f * Window(bp, 0.0f, 0.22f, 0.5f) +
                               0.06f * Window(bp, 0.24f, 0.44f, 0.5f);
            f.left = ScaledEye(f.left, 1.0f + beat);
            f.right = ScaledEye(f.right, 1.0f + beat);
            f.dy = -1.5f * Wave(t, 2.0f);
            const float u = Cycle(t, 2);
            AddHeart(f, kRefCx + 6.0f * Wave(u, 1.0f), Lerp(144.0f, 48.0f, u),
                     16.0f * Smooth(u / 0.25f) * Smooth((1.0f - u) / 0.30f));
            f.mouth = {54.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kEmbarrassed: {
            const float dart = -8.0f - 3.0f * Wave(t, 2.0f);
            MakePair(f, kRefEyeY + 4.0f, 66.0f, 64.0f);
            f.left.x += dart;
            f.right.x += dart;
            f.left.lid = f.right.lid = 0.24f;
            f.left.lid_slant = f.right.lid_slant = -10.0f;
            const float closed = std::max(Blink(t, 0.48f, 0.07f), Blink(t, 0.58f, 0.07f));
            f.left = ShutEye(f.left, closed);
            f.right = ShutEye(f.right, closed);
            f.dx = 1.0f * Wave(t, 9.0f);
            f.blush = {kRefLeftX - 8.0f, kRefRightX + 8.0f, kRefEyeY + 42.0f, 1.0f, t};
            AddDrop(f, 264.0f, 56.0f + 14.0f * Cycle(t, 1), 6.0f, 2.1f);
            f.mouth = {40.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kSurprised: {
            const float stretch = 1.0f + 0.04f * Wave(t, 3.0f);
            MakePair(f, kRefEyeY - 2.0f, 68.0f, 96.0f * stretch);
            const float closed = std::max(Blink(t, 0.58f, 0.07f), Blink(t, 0.68f, 0.07f));
            f.left = ShutEye(f.left, closed);
            f.right = ShutEye(f.right, closed);
            f.dy = -1.5f * Wave(t, 3.0f);
            f.surprise_burst = 1.0f;
            f.mouth = {52.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kShocked: {
            MakePair(f, kRefEyeY - 2.0f, 76.0f, 94.0f);
            f.left.hole = f.right.hole = 0.56f;
            f.left.glint = f.right.glint = 11.0f;
            f.left.glint_x = f.right.glint_x = 2.0f * Wave(t, 9.0f);
            f.dx = 1.8f * Wave(t, 13.0f);
            f.gloom_amount = 1.0f;
            f.gloom_phase = t;
            AddDrop(f, 266.0f, 58.0f + 16.0f * Cycle(t, 2), 6.0f, 2.1f);
            f.mouth = {52.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kThinking: {
            const float drift = 3.0f * Wave(t, 1.0f);
            f.left = MakeEye(kRefLeftX + 10.0f + drift, kRefEyeY - 2.0f, 68.0f, 68.0f);
            f.left.lid = 0.32f;
            f.left.lid_slant = 16.0f;
            f.right = MakeEye(kRefRightX + 10.0f + drift, kRefEyeY - 3.0f, 68.0f, 68.0f);
            f.thought_t = Cycle(t, 2);
            f.thought_amount = 1.0f;
            f.mouth = {38.0f, 0.0f, 6.0f, 0.0f};
            break;
        }
        case EmotionId::kWinking: {
            f.left = MakeEye(kRefLeftX, kRefEyeY - 2.0f, 76.0f, 78.0f);
            f.right = MakeEye(kRefRightX, kRefEyeY - 4.0f, 68.0f, kBaseEyeH);
            f.right.open = 0.0f;
            f.right.bend = -18.0f;
            f.right.tilt = -8.0f;
            f.dy = -2.0f * std::fabs(Wave(t, 2.0f));
            AddSparkle(f, 264.0f, 58.0f, 9.0f + 2.5f * std::fabs(Wave(t, 3.0f)));
            f.mouth = {54.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kCool: {
            MakePair(f, kRefEyeY - 2.0f, 82.0f, 50.0f);
            f.left.round_r = f.right.round_r = 12.0f;
            f.left.tilt = f.right.tilt = -3.0f;
            f.left.shine = (t - 0.42f) / 0.20f;
            f.right.shine = (t - 0.46f) / 0.20f;
            f.dy = 1.2f * Wave(t, 1.0f) - 4.0f * Window(t, 0.72f, 0.86f);
            f.glasses_amount = 1.0f;
            f.mouth = {52.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kRelaxed: {
            const float breathe = 1.0f + 0.04f * Wave(t, 2.0f);
            SetClosedPair(f, kRefEyeY + 2.0f, 70.0f * breathe, 12.0f);
            f.dx = 2.5f * Wave(t, 1.0f);
            f.dy = 2.0f * Wave(t, 2.0f, 0.25f);
            f.mouth = {52.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kDelicious: {
            // Happy curved eyes + warm amber + dual sparkles; strictly ZERO drool!
            SetClosedPair(f, kRefEyeY - 6.0f, 72.0f, -20.0f);
            f.dx = 2.0f * Wave(t, 2.0f);
            const float pulse = std::fabs(Wave(t, 3.0f));
            AddSparkle(f, 264.0f, 54.0f, 9.5f + 2.5f * pulse);
            AddSparkle(f, 56.0f, 64.0f, 7.0f + 1.5f * (1.0f - pulse));
            f.mouth = {54.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kKissy: {
            SetClosedPair(f, kRefEyeY - 4.0f, 66.0f, -18.0f, -8.0f);
            f.dy = -1.5f * Wave(t, 2.0f);
            for (const auto& hs : {std::pair{0.0f, 19.0f}, std::pair{0.5f, 14.0f}}) {
                const float u = Cycle(t, 2, hs.first);
                const float vis = Smooth(u / 0.20f) * Smooth((1.0f - u) / 0.25f);
                AddHeart(f, kRefCx + 8.0f * Wave(u, 1.5f), Lerp(144.0f, 46.0f, u), hs.second * vis);
            }
            f.mouth = {38.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kConfident: {
            const float glance = 8.0f + 3.0f * Wave(t, 1.0f);
            const float smug = Window(t, 0.55f, 0.75f);
            f.left = MakeEye(kRefLeftX + glance, kRefEyeY + 2.0f, 74.0f, 64.0f);
            f.left.lid = 0.36f - 0.10f * smug;
            f.left.lid_slant = -6.0f;
            f.right = MakeEye(kRefRightX + glance, kRefEyeY + 2.0f, 74.0f, 64.0f);
            f.right.lid = 0.48f;
            f.right.lid_slant = 8.0f;
            f.dy = -2.5f * smug;
            f.mouth = {52.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kSleepy: {
            MakePair(f, kRefEyeY + 8.0f, 70.0f, 56.0f);
            f.left.open = f.right.open = 0.36f;
            f.left.lid = f.right.lid = 0.45f;
            f.left.tilt = f.right.tilt = -3.0f;
            f.dy = 2.0f * Wave(t, 2.0f);
            for (int idx = 0; idx < 2; ++idx) {
                const float u = Cycle(t, 2, static_cast<float>(idx) * 0.5f);
                const float vis = Smooth(u / 0.15f) * Smooth((1.0f - u) / 0.20f);
                const float sz = (4.8f + 4.2f * u) * vis;
                if (sz > 0.5f && f.zzz_count < FaceFrame::kMaxZzz) {
                    f.zzz[f.zzz_count++] = {244.0f + 34.0f * u, 86.0f - 46.0f * u, sz};
                }
            }
            f.mouth = {40.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kSilly: {
            f.left = MakeEye(kRefLeftX - 4.0f, kRefEyeY - 2.0f, 80.0f, 80.0f);
            f.left.hole = 0.34f;
            f.left.hole_x = 10.0f * std::cos(kTwoPi * 2.0f * t);
            f.left.hole_y = 10.0f * std::sin(kTwoPi * 2.0f * t);
            f.right = MakeEye(kRefRightX + 4.0f, kRefEyeY + 2.0f, 58.0f, kBaseEyeH);
            f.right.open = 0.0f;
            f.right.kink = 16.0f;
            const float sway = 4.0f * Wave(t, 2.0f);
            f.left.y += sway;
            f.right.y -= sway;
            f.mouth = {54.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kConfused: {
            const float look = 4.0f * Wave(t, 1.0f);
            f.left = MakeEye(kRefLeftX + look, kRefEyeY - 4.0f, 72.0f, 76.0f);
            f.left.spiral = 1.0f;
            f.left.spiral_phase = kTwoPi * 3.0f * t;
            f.right = MakeEye(kRefRightX + look, kRefEyeY + 6.0f, 64.0f, 58.0f);
            f.right.tilt = 8.0f;
            f.right.lid = 0.25f;
            f.right.lid_slant = -12.0f;
            f.right.spiral = 0.90f;
            f.right.spiral_phase = -kTwoPi * 3.0f * t;
            const float sway = Wave(t, 2.0f);
            f.question_x = 264.0f + 3.0f * sway;
            f.question_y = 48.0f - 2.0f * std::fabs(sway);
            f.question_size = 10.5f;
            f.mouth = {52.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        case EmotionId::kCount:
            break;
    }
}

void QuantizeEye(EyeParams& e) {
    e.x = Quantize32(e.x);
    e.y = Quantize32(e.y);
    e.w = Quantize32(e.w);
    e.h = Quantize32(e.h);
    e.round_r = Quantize16(e.round_r);
    e.tilt = Quantize32(e.tilt);
    e.open = Quantize64(e.open);
    e.lid = Quantize64(e.lid);
    e.lid_slant = Quantize32(e.lid_slant);
    e.hole = Quantize64(e.hole);
    e.hole_x = Quantize16(e.hole_x);
    e.hole_y = Quantize16(e.hole_y);
    e.glint = Quantize16(e.glint);
    e.glint_x = Quantize16(e.glint_x);
    e.glint_y = Quantize16(e.glint_y);
    e.heart = Quantize64(e.heart);
    e.shine = (e.shine < 0.0f || e.shine > 1.0f) ? -1.0f : Quantize64(e.shine);
    e.bend = Quantize16(e.bend);
    e.kink = Quantize16(e.kink);
    e.spiral = Quantize64(e.spiral);
    e.spiral_phase = Quantize32(e.spiral_phase);
}

void QuantizeFrame(FaceFrame& f) {
    QuantizeEye(f.left);
    QuantizeEye(f.right);
    f.mouth.width = Quantize64(f.mouth.width);
    f.mouth.open = Quantize64(f.mouth.open);
    f.mouth.x_offset = Quantize16(f.mouth.x_offset);
    f.mouth.y_offset = Quantize16(f.mouth.y_offset);
    f.blush.left_x = Quantize16(f.blush.left_x);
    f.blush.right_x = Quantize16(f.blush.right_x);
    f.blush.y = Quantize16(f.blush.y);
    f.blush.amount = Quantize64(f.blush.amount);
    f.blush.phase = Quantize32(f.blush.phase);
    f.dx = Quantize16(f.dx);
    f.dy = Quantize16(f.dy);
    f.mouth_dx = Quantize16(f.mouth_dx);
    f.mouth_dy = Quantize16(f.mouth_dy);
    f.extras_dx = Quantize16(f.extras_dx);
    f.extras_dy = Quantize16(f.extras_dy);
    for (uint8_t i = 0; i < f.drop_count; ++i) {
        f.drops[i].x = Quantize16(f.drops[i].x);
        f.drops[i].y = Quantize16(f.drops[i].y);
        f.drops[i].radius = Quantize16(f.drops[i].radius);
        f.drops[i].stretch = Quantize32(f.drops[i].stretch);
    }
    for (uint8_t i = 0; i < f.heart_count; ++i) {
        f.hearts[i].x = Quantize16(f.hearts[i].x);
        f.hearts[i].y = Quantize16(f.hearts[i].y);
        f.hearts[i].size = Quantize16(f.hearts[i].size);
    }
    for (uint8_t i = 0; i < f.zzz_count; ++i) {
        f.zzz[i].x = Quantize16(f.zzz[i].x);
        f.zzz[i].y = Quantize16(f.zzz[i].y);
        f.zzz[i].size = Quantize16(f.zzz[i].size);
    }
    for (uint8_t i = 0; i < f.sparkle_count; ++i) {
        f.sparkles[i].x = Quantize16(f.sparkles[i].x);
        f.sparkles[i].y = Quantize16(f.sparkles[i].y);
        f.sparkles[i].size = Quantize16(f.sparkles[i].size);
    }
    f.anger_x = Quantize16(f.anger_x);
    f.anger_y = Quantize16(f.anger_y);
    f.anger_size = Quantize16(f.anger_size);
    f.question_x = Quantize16(f.question_x);
    f.question_y = Quantize16(f.question_y);
    f.question_size = Quantize16(f.question_size);
    f.surprise_burst = Quantize64(f.surprise_burst);
    f.gloom_amount = Quantize64(f.gloom_amount);
    f.gloom_phase = Quantize32(f.gloom_phase);
    f.thought_t = Quantize128(f.thought_t);
    f.thought_amount = Quantize64(f.thought_amount);
    f.glasses_amount = Quantize64(f.glasses_amount);
    f.listen_pulse = Quantize64(f.listen_pulse);
    f.listen_pulse_phase = Quantize128(f.listen_pulse_phase);
}

// ---- Rasterizer Primitives -------------------------------------------------

void BlendPixel(Surface& s, int x, int y, Rgb8 fg, float cov) {
    if (cov <= 0.01f) {
        return;
    }
    uint16_t* dst = &s.fb[y * s.width + x];
    if (cov >= 0.99f) {
        *dst = Rgb888To565(fg.r, fg.g, fg.b);
        return;
    }
    const uint16_t bg = *dst;
    if (bg == 0) {
        const uint8_t r = static_cast<uint8_t>(fg.r * cov);
        const uint8_t g = static_cast<uint8_t>(fg.g * cov);
        const uint8_t b = static_cast<uint8_t>(fg.b * cov);
        *dst = Rgb888To565(r, g, b);
        return;
    }
    const float bg_r = static_cast<float>((bg >> 11) << 3);
    const float bg_g = static_cast<float>(((bg >> 5) & 0x3F) << 2);
    const float bg_b = static_cast<float>((bg & 0x1F) << 3);
    const float inv = 1.0f - cov;
    const uint8_t r = static_cast<uint8_t>(std::clamp(bg_r * inv + fg.r * cov, 0.0f, 255.0f));
    const uint8_t g = static_cast<uint8_t>(std::clamp(bg_g * inv + fg.g * cov, 0.0f, 255.0f));
    const uint8_t b = static_cast<uint8_t>(std::clamp(bg_b * inv + fg.b * cov, 0.0f, 255.0f));
    *dst = Rgb888To565(r, g, b);
}

Rect ClipBounds(const Surface& s, int x0, int y0, int x1, int y1) {
    const int cx0 = std::max(s.clip.x, x0);
    const int cy0 = std::max(s.clip.y, y0);
    const int cx1 = std::min(s.clip.x + s.clip.w, x1);
    const int cy1 = std::min(s.clip.y + s.clip.h, y1);
    return {cx0, cy0, std::max(0, cx1 - cx0), std::max(0, cy1 - cy0)};
}

float SdEllipse(float px, float py, float rx, float ry) {
    if (rx <= 0.05f || ry <= 0.05f) {
        return 100.0f;
    }
    const float nx = px / rx;
    const float ny = py / ry;
    const float k0 = std::sqrt(nx * nx + ny * ny);
    if (k0 < 1e-5f) {
        return -std::min(rx, ry);
    }
    const float gx = nx / rx;
    const float gy = ny / ry;
    const float k1 = std::sqrt(gx * gx + gy * gy);
    return (k1 > 1e-6f) ? (k0 * (k0 - 1.0f) / k1) : 0.0f;
}

float SdRoundedBox(float px, float py, float hw, float hh, float rx, float ry) {
    const float rx_c = std::min(rx, hw);
    const float ry_c = std::min(ry, hh);
    const float bx = std::max(0.0f, hw - rx_c);
    const float by = std::max(0.0f, hh - ry_c);
    const float qx = std::fabs(px) - bx;
    const float qy = std::fabs(py) - by;
    if (qx <= 0.0f && qy <= 0.0f) {
        return std::max(qx - rx_c, qy - ry_c);
    }
    if (qx > 0.0f && qy <= 0.0f) {
        return qx - rx_c;
    }
    if (qx <= 0.0f && qy > 0.0f) {
        return qy - ry_c;
    }
    return SdEllipse(qx, qy, rx_c, ry_c);
}

float DistSqToSegment(float px, float py, float ax, float ay, float bx, float by) {
    const float vx = bx - ax;
    const float vy = by - ay;
    const float wx = px - ax;
    const float wy = py - ay;
    const float len2 = vx * vx + vy * vy;
    if (len2 <= 1e-6f) {
        return wx * wx + wy * wy;
    }
    const float t = std::clamp((wx * vx + wy * vy) / len2, 0.0f, 1.0f);
    const float dx = wx - vx * t;
    const float dy = wy - vy * t;
    return dx * dx + dy * dy;
}

void ClearRect(Surface& s, const Rect& r, uint16_t color = 0x0000) {
    const Rect rc = r.Clamped(s.width, s.height);
    if (rc.IsEmpty()) {
        return;
    }
    for (int y = rc.y; y < rc.y + rc.h; ++y) {
        uint16_t* row = s.fb + y * s.width + rc.x;
        if (color == 0) {
            std::memset(row, 0, static_cast<size_t>(rc.w) * sizeof(uint16_t));
        } else {
            std::fill(row, row + rc.w, color);
        }
    }
}

void FillRoundedBox(Surface& s, float cx, float cy, float w, float h, float r, Rgb8 color,
                    float alpha = 1.0f) {
    if (w <= 0.2f || h <= 0.2f || alpha <= 0.01f) {
        return;
    }
    const float hw = w * 0.5f;
    const float hh = h * 0.5f;
    const Rect box = ClipBounds(s, static_cast<int>(std::floor(cx - hw - 1.5f)),
                                static_cast<int>(std::floor(cy - hh - 1.5f)),
                                static_cast<int>(std::ceil(cx + hw + 1.5f)),
                                static_cast<int>(std::ceil(cy + hh + 1.5f)));
    for (int y = box.y; y < box.y + box.h; ++y) {
        const float py = static_cast<float>(y) + 0.5f - cy;
        for (int x = box.x; x < box.x + box.w; ++x) {
            const float px = static_cast<float>(x) + 0.5f - cx;
            const float cov = Clamp01(0.5f - SdRoundedBox(px, py, hw, hh, r, r)) * alpha;
            BlendPixel(s, x, y, color, cov);
        }
    }
}

void FillEllipse(Surface& s, float cx, float cy, float rx, float ry, Rgb8 color,
                 float alpha = 1.0f) {
    if (rx <= 0.1f || ry <= 0.1f || alpha <= 0.01f) {
        return;
    }
    const Rect box = ClipBounds(s, static_cast<int>(std::floor(cx - rx - 1.5f)),
                                static_cast<int>(std::floor(cy - ry - 1.5f)),
                                static_cast<int>(std::ceil(cx + rx + 1.5f)),
                                static_cast<int>(std::ceil(cy + ry + 1.5f)));
    for (int y = box.y; y < box.y + box.h; ++y) {
        const float py = static_cast<float>(y) + 0.5f - cy;
        for (int x = box.x; x < box.x + box.w; ++x) {
            const float px = static_cast<float>(x) + 0.5f - cx;
            const float cov = Clamp01(0.5f - SdEllipse(px, py, rx, ry)) * alpha;
            BlendPixel(s, x, y, color, cov);
        }
    }
}

void DrawPolyline(Surface& s, const Point* pts, int count, float width, Rgb8 color) {
    if (pts == nullptr || count <= 0 || width <= 0.2f) {
        return;
    }
    const float rad = width * 0.5f;
    float min_x = pts[0].x, max_x = pts[0].x;
    float min_y = pts[0].y, max_y = pts[0].y;
    for (int i = 1; i < count; ++i) {
        min_x = std::min(min_x, pts[i].x);
        max_x = std::max(max_x, pts[i].x);
        min_y = std::min(min_y, pts[i].y);
        max_y = std::max(max_y, pts[i].y);
    }
    const float pad = rad + 1.5f;
    const Rect box = ClipBounds(s, static_cast<int>(std::floor(min_x - pad)),
                                static_cast<int>(std::floor(min_y - pad)),
                                static_cast<int>(std::ceil(max_x + pad)),
                                static_cast<int>(std::ceil(max_y + pad)));
    if (box.IsEmpty()) {
        return;
    }
    const float max_d2 = (rad + 1.0f) * (rad + 1.0f);
    for (int y = box.y; y < box.y + box.h; ++y) {
        const float py = static_cast<float>(y) + 0.5f;
        for (int x = box.x; x < box.x + box.w; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            float best_d2 = max_d2 + 1.0f;
            if (count == 1) {
                const float dx = px - pts[0].x;
                const float dy = py - pts[0].y;
                best_d2 = dx * dx + dy * dy;
            } else {
                for (int i = 0; i + 1 < count; ++i) {
                    const float ax = pts[i].x, ay = pts[i].y;
                    const float bx = pts[i + 1].x, by = pts[i + 1].y;
                    if (px < std::min(ax, bx) - pad || px > std::max(ax, bx) + pad ||
                        py < std::min(ay, by) - pad || py > std::max(ay, by) + pad) {
                        continue;
                    }
                    const float d2 = DistSqToSegment(px, py, ax, ay, bx, by);
                    if (d2 < best_d2) {
                        best_d2 = d2;
                    }
                }
            }
            if (best_d2 <= max_d2) {
                const float sd = std::sqrt(best_d2) - rad;
                BlendPixel(s, x, y, color, Clamp01(0.5f - sd));
            }
        }
    }
}

void DrawSegment(Surface& s, float x0, float y0, float x1, float y1, float width, Rgb8 color) {
    const Point pts[2] = {{x0, y0}, {x1, y1}};
    DrawPolyline(s, pts, 2, width, color);
}

void FillPolygon(Surface& s, const Point* pts, int count, Rgb8 color) {
    if (pts == nullptr || count < 3) {
        return;
    }
    float min_x = pts[0].x, max_x = pts[0].x;
    float min_y = pts[0].y, max_y = pts[0].y;
    for (int i = 1; i < count; ++i) {
        min_x = std::min(min_x, pts[i].x);
        max_x = std::max(max_x, pts[i].x);
        min_y = std::min(min_y, pts[i].y);
        max_y = std::max(max_y, pts[i].y);
    }
    const Rect box = ClipBounds(s, static_cast<int>(std::floor(min_x - 1.5f)),
                                static_cast<int>(std::floor(min_y - 1.5f)),
                                static_cast<int>(std::ceil(max_x + 1.5f)),
                                static_cast<int>(std::ceil(max_y + 1.5f)));
    if (box.IsEmpty()) {
        return;
    }
    for (int y = box.y; y < box.y + box.h; ++y) {
        const float py = static_cast<float>(y) + 0.5f;
        for (int x = box.x; x < box.x + box.w; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            bool inside = false;
            float min_d2 = 4.0f;
            for (int i = 0, j = count - 1; i < count; j = i++) {
                const float xi = pts[i].x, yi = pts[i].y;
                const float xj = pts[j].x, yj = pts[j].y;
                if (((yi > py) != (yj > py)) &&
                    (px < (xj - xi) * (py - yi) / (yj - yi + 1e-12f) + xi)) {
                    inside = !inside;
                }
                const float d2 = DistSqToSegment(px, py, xi, yi, xj, yj);
                if (d2 < min_d2) {
                    min_d2 = d2;
                }
            }
            const float d = std::sqrt(min_d2);
            const float sd = inside ? -d : d;
            BlendPixel(s, x, y, color, Clamp01(0.5f - sd));
        }
    }
}

void DrawHeart(Surface& s, float cx, float cy, float w, float h, float heart_morph, Rgb8 color) {
    if (w <= 1.0f || h <= 1.0f) {
        return;
    }
    constexpr int kSamples = 36;
    std::array<Point, kSamples> pts{};
    constexpr float kMinX = -16.0f, kMaxX = 16.0f;
    constexpr float kMinY = -11.93f, kMaxY = 17.0f;
    for (int i = 0; i < kSamples; ++i) {
        const float t = kTwoPi * static_cast<float>(i) / static_cast<float>(kSamples);
        const float st = std::sin(t);
        const float hx_raw = 16.0f * st * st * st;
        const float hy_raw = -(13.0f * std::cos(t) - 5.0f * std::cos(2.0f * t) -
                               2.0f * std::cos(3.0f * t) - std::cos(4.0f * t));
        const float hx = (hx_raw - kMinX) / (kMaxX - kMinX) - 0.5f;
        const float hy = (hy_raw - kMinY) / (kMaxY - kMinY) - 0.5f;
        const float ex = 0.5f * st;
        const float ey = -0.5f * std::cos(t);
        pts[i] = {cx + Lerp(ex, hx, heart_morph) * w, cy + Lerp(ey, hy, heart_morph) * h};
    }
    FillPolygon(s, pts.data(), kSamples, color);
}

void DrawDrop(Surface& s, float cx, float cy, float radius, float stretch, Rgb8 color) {
    if (radius <= 0.3f) {
        return;
    }
    const float dist = radius * stretch;
    const float edge = std::asin(std::clamp(radius / dist, -1.0f, 1.0f));
    const float start = -kPi * 0.5f + (kPi * 0.5f - edge);
    const float end = 1.5f * kPi - (kPi * 0.5f - edge);
    constexpr int kArcPts = 14;
    std::array<Point, kArcPts + 1> poly{};
    poly[0] = {cx, cy - dist};
    for (int i = 0; i < kArcPts; ++i) {
        const float a = Lerp(start, end, static_cast<float>(i) / static_cast<float>(kArcPts - 1));
        poly[i + 1] = {cx + radius * std::cos(a), cy + radius * std::sin(a)};
    }
    FillPolygon(s, poly.data(), kArcPts + 1, color);
}

void DrawSparkle(Surface& s, float cx, float cy, float size, Rgb8 color) {
    if (size <= 0.5f) {
        return;
    }
    std::array<Point, 8> star{};
    for (int i = 0; i < 8; ++i) {
        const float r = (i % 2 == 0) ? size : (size * 0.32f);
        const float a = (kPi * 0.25f) * static_cast<float>(i);
        star[i] = {cx + r * std::sin(a), cy - r * std::cos(a)};
    }
    FillPolygon(s, star.data(), 8, color);
}

void DrawEye(Surface& s, const EyeParams& eye, int side, float scale, Rgb8 color) {
    const float cx = eye.x;
    const float cy = eye.y;
    const float w = eye.w * scale;
    const float h = eye.h * scale;
    const float stroke_px = kClosedStroke * scale;
    const float angle_rad = (eye.tilt * static_cast<float>(side)) * kDegToRad;
    const float ca = std::cos(angle_rad);
    const float sa = std::sin(angle_rad);

    if (eye.open <= 0.001f) {
        const float half = std::max(2.0f, w * 0.5f - stroke_px * 0.5f);
        if (std::fabs(eye.kink) > 0.1f) {
            const float kink_px = eye.kink * scale;
            const float outer_dx = -static_cast<float>(side) * half;
            const float inner_dx = static_cast<float>(side) * half;
            const Point pts[3] = {
                {cx + outer_dx * ca - (-kink_px) * sa, cy + outer_dx * sa + (-kink_px) * ca},
                {cx + inner_dx * ca, cy + inner_dx * sa},
                {cx + outer_dx * ca - (kink_px) * sa, cy + outer_dx * sa + (kink_px) * ca},
            };
            DrawPolyline(s, pts, 3, stroke_px, color);
        } else {
            constexpr int kSteps = 13;
            std::array<Point, kSteps> pts{};
            const float bend_px = eye.bend * scale;
            for (int i = 0; i < kSteps; ++i) {
                const float u = static_cast<float>(i) / 6.0f - 1.0f;
                const float lx = half * u;
                const float ly = bend_px * (1.0f - u * u);
                pts[i] = {cx + lx * ca - ly * sa, cy + lx * sa + ly * ca};
            }
            DrawPolyline(s, pts.data(), kSteps, stroke_px, color);
        }
        return;
    }

    const float height = Lerp(stroke_px, h, eye.open);
    if (eye.heart > 0.05f) {
        DrawHeart(s, cx, cy, w, height, eye.heart, color);
        return;
    }

    const float hw = w * 0.5f;
    const float hh = height * 0.5f;
    const float base_r = std::min(eye.round_r * scale, std::min(hw, hh));
    const float lid = eye.lid * eye.open;
    const float slant = eye.lid_slant * eye.open;
    const bool has_lid = (lid > 0.0f || std::fabs(slant) > 0.05f);
    const float lid_slope = std::tan(slant * kDegToRad) * static_cast<float>(side);
    const float lid_y = -hh + lid * height;

    const float hole_rx = eye.hole * hw;
    const float hole_ry = eye.hole * hh;
    const float hole_cx = eye.hole_x * scale;
    const float hole_cy = eye.hole_y * scale;
    const float glint_r = eye.glint * 0.5f * scale;
    const float glint_cx = eye.glint_x * scale;
    const float glint_cy = eye.glint_y * scale;

    const bool has_shine = (eye.shine >= 0.0f && eye.shine <= 1.0f);
    const float shine_center = Lerp(-hw - 20.0f * scale, hw + 20.0f * scale, eye.shine);
    const float shine_dx = 16.0f * scale;
    const float shine_dy = 34.0f * scale;

    const float bound_r = std::sqrt(hw * hw + hh * hh) + 2.0f;
    const Rect box = ClipBounds(s, static_cast<int>(std::floor(cx - bound_r)),
                                static_cast<int>(std::floor(cy - bound_r)),
                                static_cast<int>(std::ceil(cx + bound_r)),
                                static_cast<int>(std::ceil(cy + bound_r)));
    for (int y = box.y; y < box.y + box.h; ++y) {
        const float dy = static_cast<float>(y) + 0.5f - cy;
        for (int x = box.x; x < box.x + box.w; ++x) {
            const float dx = static_cast<float>(x) + 0.5f - cx;
            const float lx = dx * ca + dy * sa;
            const float ly = -dx * sa + dy * ca;

            float cov = Clamp01(0.5f - SdRoundedBox(lx, ly, hw, hh, base_r, base_r));
            if (cov <= 0.01f) {
                continue;
            }
            if (has_lid) {
                cov *= Clamp01((ly - (lid_y + lx * lid_slope)) + 0.5f);
            }
            if (eye.spiral > 0.05f) {
                const float r = std::sqrt(lx * lx + ly * ly);
                const float theta = std::atan2(ly, lx);
                const float spacing = 10.5f * scale;
                const float u = r / spacing - (theta + eye.spiral_phase) / kTwoPi;
                const float frac = u - std::floor(u + 0.5f);
                const float d_spiral = std::min(std::fabs(frac) * spacing - 2.6f * scale,
                                                r - 3.0f * scale);
                const float sp_cov = Clamp01(0.5f - d_spiral);
                cov *= Lerp(1.0f, sp_cov, Clamp01(eye.spiral));
            }
            if (eye.hole > 0.0f) {
                cov *= Clamp01(SdEllipse(lx - hole_cx, ly - hole_cy, hole_rx, hole_ry) + 0.5f);
            }
            if (glint_r > 0.2f) {
                const float g_dist = std::sqrt((lx - glint_cx) * (lx - glint_cx) +
                                               (ly - glint_cy) * (ly - glint_cy)) - glint_r;
                cov = std::max(cov, Clamp01(0.5f - g_dist));
            }
            if (has_shine) {
                const float d1 = std::sqrt(DistSqToSegment(lx, ly, shine_center - shine_dx,
                                                           shine_dy, shine_center + shine_dx,
                                                           -shine_dy)) - 3.0f * scale;
                const float d2 = std::sqrt(DistSqToSegment(
                                     lx, ly, shine_center + 10.0f * scale - shine_dx, shine_dy,
                                     shine_center + 10.0f * scale + shine_dx, -shine_dy)) -
                                 1.4f * scale;
                cov *= Clamp01(std::min(d1, d2) + 0.5f);
            }
            BlendPixel(s, x, y, color, cov);
        }
    }
}

void ComputeMouthGeometry(const FaceFrame& f, const Xform& xf,
                          float& out_mx, float& out_my, float& out_mw, float& out_mh,
                          float& out_mr) {
    const float eff_open = Clamp01(f.mouth.open);
    out_mx = xf.MapX(kRefCx + f.mouth_dx + f.mouth.x_offset);
    out_my = xf.MapY(kRefMouthY + f.mouth_dy + f.mouth.y_offset);
    out_mw = f.mouth.width * (1.0f - 0.08f * eff_open) * xf.scale;
    out_mh = (5.0f + eff_open * 17.0f) * xf.scale;
    out_mr = 2.5f * xf.scale;
}

Rect MouthBounds(const FaceFrame& f, const Xform& xf) {
    float mx = 0.0f, my = 0.0f, mw = 0.0f, mh = 0.0f, mr = 0.0f;
    ComputeMouthGeometry(f, xf, mx, my, mw, mh, mr);
    const float pad = 3.0f * xf.scale;
    const float hw = mw * 0.5f + pad;
    const float hh = mh * 0.5f + pad;
    return {static_cast<int>(std::floor(mx - hw)), static_cast<int>(std::floor(my - hh)),
            static_cast<int>(std::ceil(hw * 2.0f)), static_cast<int>(std::ceil(hh * 2.0f))};
}

void DrawMouth(Surface& surf, const FaceFrame& f, const Xform& xf) {
    float mx = 0.0f, my = 0.0f, mw = 0.0f, mh = 0.0f, mr = 0.0f;
    ComputeMouthGeometry(f, xf, mx, my, mw, mh, mr);
    FillRoundedBox(surf, mx, my, mw, mh, mr, f.primary, 1.0f);
}

Rect EyeBounds(const EyeParams& e, float dx, float dy, const Xform& xf) {
    const float ex = xf.MapX(e.x + dx);
    const float ey = xf.MapY(e.y + dy);
    const float w = e.w * xf.scale;
    const float h = e.h * xf.scale;
    const float diag = std::sqrt(w * w + h * h) * 0.5f;
    const float rx = std::max(w * 0.58f, diag) + 8.0f * xf.scale;
    const float ry = std::max({h * 0.58f, diag, std::fabs(e.bend) * xf.scale + 16.0f * xf.scale,
                               std::fabs(e.kink) * xf.scale + 16.0f * xf.scale}) +
                     8.0f * xf.scale;
    return {static_cast<int>(std::floor(ex - rx)), static_cast<int>(std::floor(ey - ry)),
            static_cast<int>(std::ceil(rx * 2.0f)), static_cast<int>(std::ceil(ry * 2.0f))};
}

Rect ExtrasBounds(const FaceFrame& f, const Xform& xf) {
    Rect r{};
    auto grow = [&](float cx, float cy, float rx, float ry) {
        Rect b{static_cast<int>(std::floor(cx - rx)), static_cast<int>(std::floor(cy - ry)),
               static_cast<int>(std::ceil(rx * 2.0f)), static_cast<int>(std::ceil(ry * 2.0f))};
        r = Rect::Unite(r, b);
    };
    const float ex_dx = f.extras_dx;
    const float ex_dy = f.extras_dy;
    if (f.blush.amount > 0.02f && !f.mono_theme) {
        grow(xf.MapX(f.blush.left_x + ex_dx), xf.MapY(f.blush.y + ex_dy),
             24.0f * xf.scale, 14.0f * xf.scale);
        grow(xf.MapX(f.blush.right_x + ex_dx), xf.MapY(f.blush.y + ex_dy),
             24.0f * xf.scale, 14.0f * xf.scale);
    }
    for (uint8_t i = 0; i < f.drop_count; ++i) {
        const auto& d = f.drops[i];
        grow(xf.MapX(d.x + ex_dx), xf.MapY(d.y + ex_dy),
             d.radius * xf.scale + 4.0f, d.radius * d.stretch * xf.scale + 4.0f);
    }
    for (uint8_t i = 0; i < f.heart_count; ++i) {
        const auto& h = f.hearts[i];
        grow(xf.MapX(h.x + ex_dx), xf.MapY(h.y + ex_dy),
             h.size * 0.7f * xf.scale + 4.0f, h.size * 0.7f * xf.scale + 4.0f);
    }
    for (uint8_t i = 0; i < f.zzz_count; ++i) {
        const auto& z = f.zzz[i];
        grow(xf.MapX(z.x + ex_dx), xf.MapY(z.y + ex_dy),
             z.size * 1.8f * xf.scale + 4.0f, z.size * 1.8f * xf.scale + 4.0f);
    }
    for (uint8_t i = 0; i < f.sparkle_count; ++i) {
        const auto& sp = f.sparkles[i];
        grow(xf.MapX(sp.x + ex_dx), xf.MapY(sp.y + ex_dy),
             sp.size * xf.scale + 4.0f, sp.size * xf.scale + 4.0f);
    }
    if (f.anger_size > 0.5f) {
        grow(xf.MapX(f.anger_x + ex_dx), xf.MapY(f.anger_y + ex_dy),
             f.anger_size * 2.0f * xf.scale, f.anger_size * 2.0f * xf.scale);
    }
    if (f.question_size > 0.5f) {
        grow(xf.MapX(f.question_x + ex_dx),
             xf.MapY(f.question_y + ex_dy) + f.question_size * xf.scale,
             f.question_size * 1.8f * xf.scale, f.question_size * 2.4f * xf.scale);
    }
    if (f.surprise_burst > 0.05f) {
        grow(xf.MapX(kRefLeftX - 50.0f + ex_dx), xf.MapY(56.0f + ex_dy),
             26.0f * xf.scale, 26.0f * xf.scale);
        grow(xf.MapX(kRefRightX + 50.0f + ex_dx), xf.MapY(56.0f + ex_dy),
             26.0f * xf.scale, 26.0f * xf.scale);
    }
    if (f.gloom_amount > 0.05f) {
        grow(xf.MapX(kRefCx + ex_dx), xf.MapY(46.0f + ex_dy),
             28.0f * xf.scale, 18.0f * xf.scale);
    }
    if (f.thought_amount > 0.05f) {
        grow(xf.MapX(250.0f + ex_dx), xf.MapY(45.0f + ex_dy),
             32.0f * xf.scale, 18.0f * xf.scale);
    }
    if (f.glasses_amount > 0.05f) {
        grow(xf.MapX(kRefCx + ex_dx), xf.MapY(kRefEyeY - 22.0f + ex_dy),
             118.0f * xf.scale, 24.0f * xf.scale);
    }
    if (f.listen_pulse > 0.05f) {
        grow(xf.MapX(kRefCx), xf.MapY(42.0f), 28.0f * xf.scale, 8.0f * xf.scale);
    }
    return r;
}

void DrawExtrasBg(Surface& surf, const FaceFrame& f, const Xform& xf) {
    const float ex_dx = f.extras_dx;
    const float ex_dy = f.extras_dy;
    if (f.glasses_amount > 0.05f) {
        const float w = 5.5f * f.glasses_amount * xf.scale;
        const float top = xf.MapY(kRefEyeY - 22.0f + ex_dy);
        const float l_in = xf.MapX(f.left.x + f.left.w * 0.5f - 4.0f);
        const float r_in = xf.MapX(f.right.x - f.right.w * 0.5f + 4.0f);
        const float l_out = xf.MapX(f.left.x - f.left.w * 0.5f);
        const float r_out = xf.MapX(f.right.x + f.right.w * 0.5f);
        DrawSegment(surf, l_in, top, r_in, top, w, f.primary);
        DrawSegment(surf, l_out + 2.0f * xf.scale, top - 2.0f * xf.scale,
                    l_out - 10.0f * xf.scale, top - 10.0f * xf.scale, w * 0.8f, f.primary);
        DrawSegment(surf, r_out - 2.0f * xf.scale, top - 2.0f * xf.scale,
                    r_out + 10.0f * xf.scale, top - 10.0f * xf.scale, w * 0.8f, f.primary);
    }
    if (f.blush.amount > 0.02f && !f.mono_theme) {
        const float amt = Clamp01(f.blush.amount);
        for (float ox : {f.blush.left_x, f.blush.right_x}) {
            const float cx = xf.MapX(ox + ex_dx);
            const float cy = xf.MapY(f.blush.y + ex_dy);
            FillEllipse(surf, cx, cy, 17.0f * xf.scale, 8.0f * xf.scale, kColorPinkBlush, 0.45f * amt);
        }
    }
}

void DrawExtrasFg(Surface& surf, const FaceFrame& f, const Xform& xf) {
    const float ex_dx = f.extras_dx;
    const float ex_dy = f.extras_dy;
    const Rgb8 primary = f.primary;

    if (f.listen_pulse > 0.05f) {
        const float w = (28.0f + 12.0f * std::sin(f.listen_pulse_phase)) * f.listen_pulse * xf.scale;
        const float h = 4.0f * xf.scale;
        FillRoundedBox(surf, xf.MapX(kRefCx), xf.MapY(42.0f), w, h, h * 0.5f, primary, 1.0f);
    }
    for (uint8_t i = 0; i < f.drop_count; ++i) {
        const auto& d = f.drops[i];
        DrawDrop(surf, xf.MapX(d.x + ex_dx), xf.MapY(d.y + ex_dy),
                 d.radius * xf.scale, d.stretch, primary);
    }
    for (uint8_t i = 0; i < f.heart_count; ++i) {
        const auto& h = f.hearts[i];
        DrawHeart(surf, xf.MapX(h.x + ex_dx), xf.MapY(h.y + ex_dy),
                  h.size * xf.scale, h.size * 0.92f * xf.scale, 1.0f, primary);
    }
    for (uint8_t i = 0; i < f.sparkle_count; ++i) {
        const auto& sp = f.sparkles[i];
        DrawSparkle(surf, xf.MapX(sp.x + ex_dx), xf.MapY(sp.y + ex_dy),
                    sp.size * xf.scale, primary);
    }
    if (f.anger_size > 0.5f) {
        const float ax = xf.MapX(f.anger_x + ex_dx);
        const float ay = xf.MapY(f.anger_y + ex_dy);
        const float sz = f.anger_size * xf.scale;
        for (int sx : {-1, 1}) {
            for (int sy : {-1, 1}) {
                const float cx = ax + sx * sz * 0.95f;
                const float cy = ay + sy * sz * 0.95f;
                const float facing = std::atan2(static_cast<float>(-sy), static_cast<float>(-sx));
                std::array<Point, 7> arc{};
                for (int k = 0; k < 7; ++k) {
                    const float a = facing + (-50.0f + k * (100.0f / 6.0f)) * kDegToRad;
                    arc[k] = {cx + sz * 0.62f * std::cos(a), cy + sz * 0.62f * std::sin(a)};
                }
                DrawPolyline(surf, arc.data(), 7, sz * 0.30f, primary);
            }
        }
    }
    if (f.question_size > 0.5f) {
        const float qx = xf.MapX(f.question_x + ex_dx);
        const float qy = xf.MapY(f.question_y + ex_dy);
        const float sz = f.question_size * xf.scale;
        std::array<Point, 11> hook{};
        for (int i = 0; i < 10; ++i) {
            const float a = kPi + (2.6f * kPi * 0.5f) * (static_cast<float>(i) / 9.0f);
            hook[i] = {qx + sz * std::cos(a), qy + sz * std::sin(a)};
        }
        hook[10] = {qx, qy + sz * 1.5f};
        DrawPolyline(surf, hook.data(), 11, sz * 0.55f, primary);
        FillEllipse(surf, qx, qy + sz * 2.35f, sz * 0.31f, sz * 0.31f, primary);
    }
    for (uint8_t i = 0; i < f.zzz_count; ++i) {
        const auto& z = f.zzz[i];
        const float zx = xf.MapX(z.x + ex_dx);
        const float zy = xf.MapY(z.y + ex_dy);
        const float s = z.size * xf.scale;
        const Point pts[4] = {{zx - s, zy - s}, {zx + s, zy - s}, {zx - s, zy + s}, {zx + s, zy + s}};
        DrawPolyline(surf, pts, 4, std::max(1.5f, s * 0.45f), primary);
    }
    if (f.surprise_burst > 0.05f) {
        const float b = f.surprise_burst;
        for (auto pair : {std::pair{kRefLeftX - 50.0f, -1}, std::pair{kRefRightX + 50.0f, 1}}) {
            const float cx = xf.MapX(pair.first + ex_dx);
            const float cy = xf.MapY(56.0f + ex_dy);
            for (int deg : {-40, 0, 40}) {
                const float a = static_cast<float>(deg + pair.second * 30) * kDegToRad;
                const float r0 = 8.0f * xf.scale;
                const float r1 = (8.0f + 11.0f * b) * xf.scale;
                DrawSegment(surf, cx + r0 * std::sin(a), cy - r0 * std::cos(a),
                            cx + r1 * std::sin(a), cy - r1 * std::cos(a),
                            3.8f * b * xf.scale, primary);
            }
        }
    }
    if (f.gloom_amount > 0.05f) {
        for (int idx = 0; idx < 3; ++idx) {
            const float gx = xf.MapX(144.0f + idx * 16.0f + ex_dx);
            const float gy = xf.MapY(38.0f + ex_dy);
            const float len = (12.0f + 4.0f * std::sin(kTwoPi * (4.0f * f.gloom_phase + idx / 3.0f))) *
                              f.gloom_amount * xf.scale;
            DrawSegment(surf, gx, gy, gx, gy + len, 3.8f * f.gloom_amount * xf.scale, primary);
        }
    }
    if (f.thought_amount > 0.05f) {
        const float u = f.thought_t;
        constexpr std::array<std::pair<float, float>, 3> kDots = {{{234.0f, 7.5f}, {250.0f, 9.5f}, {268.0f, 11.5f}}};
        for (int idx = 0; idx < 3; ++idx) {
            const float a0 = Clamp01((u - 0.12f - idx * 0.16f) / 0.08f);
            const float a1 = Clamp01((0.92f - u) / 0.08f);
            const float vis = (a0 * a0 * (3.0f - 2.0f * a0)) * (a1 * a1 * (3.0f - 2.0f * a1));
            const float rad = kDots[idx].second * 0.5f * vis * f.thought_amount * xf.scale;
            FillEllipse(surf, xf.MapX(kDots[idx].first + ex_dx),
                        xf.MapY(49.0f - idx * 4.5f + ex_dy), rad, rad, primary);
        }
    }
}

bool ExtrasEqual(const FaceFrame& a, const FaceFrame& b) {
    if (a.mono_theme != b.mono_theme ||
        a.blush != b.blush ||
        a.extras_dx != b.extras_dx ||
        a.extras_dy != b.extras_dy ||
        a.drop_count != b.drop_count ||
        a.heart_count != b.heart_count ||
        a.zzz_count != b.zzz_count ||
        a.sparkle_count != b.sparkle_count ||
        a.anger_x != b.anger_x || a.anger_y != b.anger_y || a.anger_size != b.anger_size ||
        a.question_x != b.question_x || a.question_y != b.question_y || a.question_size != b.question_size ||
        a.surprise_burst != b.surprise_burst ||
        a.gloom_amount != b.gloom_amount || a.gloom_phase != b.gloom_phase ||
        a.thought_t != b.thought_t || a.thought_amount != b.thought_amount ||
        a.glasses_amount != b.glasses_amount ||
        a.listen_pulse != b.listen_pulse || a.listen_pulse_phase != b.listen_pulse_phase) {
        return false;
    }
    if (a.glasses_amount > 0.05f &&
        (a.dx != b.dx || a.left.x != b.left.x || a.left.w != b.left.w ||
         a.right.x != b.right.x || a.right.w != b.right.w)) {
        return false;
    }
    for (uint8_t i = 0; i < a.drop_count; ++i) {
        if (a.drops[i] != b.drops[i]) return false;
    }
    for (uint8_t i = 0; i < a.heart_count; ++i) {
        if (a.hearts[i] != b.hearts[i]) return false;
    }
    for (uint8_t i = 0; i < a.zzz_count; ++i) {
        if (a.zzz[i] != b.zzz[i]) return false;
    }
    for (uint8_t i = 0; i < a.sparkle_count; ++i) {
        if (a.sparkles[i] != b.sparkles[i]) return false;
    }
    return true;
}

}  // namespace
}  // namespace cores3_v6

struct V6FaceRendererAdapter::Impl {
    enum Region : int {
        kRegLeftEye = 0,
        kRegRightEye = 1,
        kRegMouth = 2,
        kRegExtras = 3,
        kRegCount = 4
    };

    cores3_v6::Theme theme = cores3_v6::Theme::kTinted;
    FaceControlInput control{};
    IdleAutonomyController autonomy{};

    cores3_v6::EmotionId base_emotion = cores3_v6::EmotionId::kNeutral;
    cores3_v6::EmotionId prev_emotion = cores3_v6::EmotionId::kNeutral;
    cores3_v6::EmotionId curr_emotion = cores3_v6::EmotionId::kNeutral;
    ActivityPhase prev_phase = ActivityPhase::kBooting;
    uint32_t last_interaction_seq = 0;
    InteractionEvent last_interaction_event = InteractionEvent::kNone;

    bool has_applied = false;
    bool has_rendered = false;
    bool force_full = true;
    cores3_v6::Theme prev_theme = cores3_v6::Theme::kTinted;
    uint16_t* prev_fb = nullptr;
    int prev_w = 0;
    int prev_h = 0;

    float morph_progress = 1.0f;
    float elapsed_sec = 0.0f;
    float expr_time_sec = 0.0f;

    // Color interpolation (220ms smooth RGB morph in tinted mode)
    cores3_v6::Rgb8 color_from = cores3_v6::kTintBase;
    cores3_v6::Rgb8 color_to = cores3_v6::kTintBase;
    cores3_v6::Rgb8 curr_color = cores3_v6::kTintBase;
    float color_progress = 1.0f;

    // L7 micro-motion state: overshoot spring, secondary motion, anticipation, hitstop
    float look_x = 0.0f;
    float look_y = 0.0f;
    float look_vx = 0.0f;
    float look_vy = 0.0f;
    float mouth_follow_x = 0.0f;
    float mouth_follow_y = 0.0f;
    float extras_follow_x = 0.0f;
    float extras_follow_y = 0.0f;
    float speech_env = 0.0f;
    float target_speech_rms = 0.0f;
    float anticipation_rem_sec = 0.0f;
    float hitstop_rem_sec = 0.0f;
    float listen_pulse_phase = 0.0f;

    cores3_v6::FaceFrame scratch_from{};
    cores3_v6::FaceFrame scratch_to{};
    cores3_v6::FaceFrame curr_frame{};
    cores3_v6::FaceFrame prev_frame{};
    std::array<cores3_v6::Rect, kRegCount> prev_rects{};

    bool IsStopped() const {
        return control.activity_phase == ActivityPhase::kMuted ||
               control.activity_phase == ActivityPhase::kMeeting ||
               control.face_paused || control.screen_off;
    }

    bool IsPureIdle() const {
        return !IsStopped() &&
               control.activity_phase == ActivityPhase::kIdle &&
               !control.dim_backlight &&
               !control.look_active &&
               control.interaction_event == InteractionEvent::kNone &&
               base_emotion == cores3_v6::EmotionId::kNeutral;
    }

    cores3_v6::Rgb8 ComputeTargetColor() const {
        if (theme == cores3_v6::Theme::kWhite) {
            return cores3_v6::kColorWhite;
        }
        if (theme == cores3_v6::Theme::kCyan) {
            return cores3_v6::kColorCyan;
        }
        return cores3_v6::TintedColorFor(control.activity_phase, curr_emotion);
    }

    void TransitionEmotion(cores3_v6::EmotionId next_emo, bool snap) {
        if (snap) {
            prev_emotion = next_emo;
            curr_emotion = next_emo;
            morph_progress = 1.0f;
            expr_time_sec = 0.0f;
        } else if (next_emo != curr_emotion) {
            prev_emotion = curr_emotion;
            curr_emotion = next_emo;
            morph_progress = 0.0f;
            expr_time_sec = 0.0f;
            if (next_emo == cores3_v6::EmotionId::kSurprised ||
                next_emo == cores3_v6::EmotionId::kShocked) {
                anticipation_rem_sec = 0.024f;
            }
        }
        const cores3_v6::Rgb8 new_target_color = ComputeTargetColor();
        if (snap || theme != cores3_v6::Theme::kTinted) {
            color_from = new_target_color;
            color_to = new_target_color;
            curr_color = new_target_color;
            color_progress = 1.0f;
        } else if (new_target_color != color_to) {
            color_from = curr_color;
            color_to = new_target_color;
            color_progress = 0.0f;
        }
    }
};

V6FaceRendererAdapter::V6FaceRendererAdapter(cores3_v6::Theme initial_theme) {
    static_assert(sizeof(Impl) <= sizeof(storage_), "Increase storage_ size for V6 Impl");
    static_assert(alignof(Impl) <= 16, "Alignment exceeded");
    impl_ = new (storage_) Impl();
    impl_->theme = initial_theme;
    impl_->curr_color = impl_->ComputeTargetColor();
    impl_->color_from = impl_->curr_color;
    impl_->color_to = impl_->curr_color;
}

V6FaceRendererAdapter::~V6FaceRendererAdapter() {
    if (impl_ != nullptr) {
        impl_->~Impl();
        impl_ = nullptr;
    }
}

bool V6FaceRendererAdapter::ApplyControl(const FaceControlInput& input) {
    const bool first_apply = !impl_->has_applied;
    const bool was_pure_idle = !first_apply && impl_->IsPureIdle();

    impl_->control = input;
    impl_->control.look_x =
        std::isfinite(input.look_x) ? std::clamp(input.look_x, -1.0f, 1.0f) : 0.0f;
    impl_->control.look_y =
        std::isfinite(input.look_y) ? std::clamp(input.look_y, -1.0f, 1.0f) : 0.0f;
    impl_->control.speech_rms =
        std::isfinite(input.speech_rms) ? std::clamp(input.speech_rms, 0.0f, 1.0f) : 0.0f;

    bool recognized = false;
    const char* canonical = ResolveEmotionCanonical(input.EmotionView(), &recognized);
    const char* effective_emotion = canonical;
    if (impl_->IsStopped()) {
        effective_emotion = "neutral";
    } else if (impl_->control.activity_phase == ActivityPhase::kThinking) {
        effective_emotion = "thinking";
    } else if (impl_->control.activity_phase == ActivityPhase::kSleepy) {
        effective_emotion = "sleepy";
    }

    const cores3_v6::EmotionId next_base_emo = cores3_v6::EmotionFromCanonical(effective_emotion);
    const ActivityPhase next_phase = impl_->control.activity_phase;

    impl_->has_applied = true;
    impl_->base_emotion = next_base_emo;

    // Preserve active idle-show transitions when callers (e.g. CoreS3FaceCanvas)
    // re-apply an unchanged pure-idle FaceControlInput every frame.
    if (first_apply || !was_pure_idle || !impl_->IsPureIdle()) {
        impl_->TransitionEmotion(next_base_emo, first_apply);
    }

    if (!first_apply && next_phase != impl_->prev_phase &&
        next_phase == ActivityPhase::kConnecting) {
        impl_->anticipation_rem_sec = 0.024f;
    }

    // Hitstop trigger on edge interaction events (kPetSwipe / kProximity)
    const bool new_interaction =
        (input.interaction_event != InteractionEvent::kNone) &&
        ((input.interaction_seq != 0 && input.interaction_seq != impl_->last_interaction_seq) ||
         (input.interaction_seq == 0 && input.interaction_event != impl_->last_interaction_event));
    if (!first_apply && !impl_->IsStopped() && new_interaction &&
        (input.interaction_event == InteractionEvent::kPetSwipe ||
         input.interaction_event == InteractionEvent::kProximity)) {
        impl_->hitstop_rem_sec = 0.070f;
    }
    impl_->last_interaction_seq = input.interaction_seq;
    impl_->last_interaction_event = input.interaction_event;
    impl_->prev_phase = next_phase;

    const bool allow_rms = !impl_->IsStopped() &&
                           impl_->control.activity_phase != ActivityPhase::kThinking &&
                           impl_->control.mouth_rms_enabled;
    impl_->target_speech_rms = allow_rms ? impl_->control.speech_rms : 0.0f;
    return recognized;
}

FaceRect V6FaceRendererAdapter::StepAndRender(uint32_t dt_ms, uint16_t* fb, int width, int height,
                                              BodyMotionDirective* out_body) {
    const uint32_t clamped_dt_ms = std::min<uint32_t>(dt_ms, 100u);
    const float dt = static_cast<float>(clamped_dt_ms) * 0.001f;

    const IdleAutonomyOutput autonomy_out = impl_->autonomy.Step(impl_->control, clamped_dt_ms);
    if (out_body != nullptr) {
        *out_body = autonomy_out.body;
    }

    const bool stopped = impl_->IsStopped();
    if (stopped) {
        impl_->target_speech_rms = 0.0f;
        impl_->speech_env = 0.0f;
        impl_->look_x = 0.0f;
        impl_->look_y = 0.0f;
        impl_->look_vx = 0.0f;
        impl_->look_vy = 0.0f;
        impl_->mouth_follow_x = 0.0f;
        impl_->mouth_follow_y = 0.0f;
        impl_->extras_follow_x = 0.0f;
        impl_->extras_follow_y = 0.0f;
        impl_->hitstop_rem_sec = 0.0f;
        impl_->anticipation_rem_sec = 0.0f;
        impl_->prev_emotion = cores3_v6::EmotionId::kNeutral;
        impl_->curr_emotion = cores3_v6::EmotionId::kNeutral;
        impl_->morph_progress = 1.0f;
        impl_->curr_color = impl_->ComputeTargetColor();
        impl_->color_from = impl_->curr_color;
        impl_->color_to = impl_->curr_color;
        impl_->color_progress = 1.0f;
    } else {
        const cores3_v6::EmotionId target_emo =
            (autonomy_out.idle_show_emotion != nullptr)
                ? cores3_v6::EmotionFromCanonical(autonomy_out.idle_show_emotion)
                : impl_->base_emotion;
        if (target_emo != impl_->curr_emotion) {
            impl_->TransitionEmotion(target_emo, !impl_->has_applied);
        }

        // Hitstop pauses cyclic phase briefly to accentuate interaction peaks while RMS still tracks
        float anim_dt = dt;
        if (impl_->hitstop_rem_sec > 0.0f) {
            const float consume = std::min(dt, impl_->hitstop_rem_sec);
            impl_->hitstop_rem_sec -= consume;
            anim_dt = std::max(0.0f, dt - consume);
        }
        impl_->elapsed_sec += anim_dt;
        impl_->expr_time_sec += anim_dt;
        if (impl_->control.activity_phase == ActivityPhase::kListening ||
            impl_->control.activity_phase == ActivityPhase::kConnecting) {
            impl_->listen_pulse_phase =
                std::fmod(impl_->listen_pulse_phase + anim_dt * 4.5f, cores3_v6::kTwoPi);
        }

        constexpr float kMorphDurationSec = 0.22f;
        if (impl_->morph_progress < 1.0f) {
            impl_->morph_progress = cores3_v6::Clamp01(impl_->morph_progress + dt / kMorphDurationSec);
        }
        if (impl_->color_progress < 1.0f) {
            impl_->color_progress = cores3_v6::Clamp01(impl_->color_progress + dt / kMorphDurationSec);
            const float ce = cores3_v6::EaseOutCubic(impl_->color_progress);
            impl_->curr_color = cores3_v6::Rgb8{
                static_cast<uint8_t>(std::round(cores3_v6::Lerp(
                    static_cast<float>(impl_->color_from.r), static_cast<float>(impl_->color_to.r), ce))),
                static_cast<uint8_t>(std::round(cores3_v6::Lerp(
                    static_cast<float>(impl_->color_from.g), static_cast<float>(impl_->color_to.g), ce))),
                static_cast<uint8_t>(std::round(cores3_v6::Lerp(
                    static_cast<float>(impl_->color_from.b), static_cast<float>(impl_->color_to.b), ce))),
            };
        }

        // L7 overshoot & settle spring for LookAt / saccade gaze
        const float target_lx = impl_->control.look_active ? impl_->control.look_x : autonomy_out.gaze_x;
        const float target_ly = impl_->control.look_active ? impl_->control.look_y : autonomy_out.gaze_y;
        if (dt > 0.0f) {
            // Sub-step spring at <= 8ms to remain unconditionally stable for any dt <= 100ms
            constexpr float kOmega = 20.0f;
            constexpr float kZeta = 0.68f;  // slight ~5% overshoot then smooth settle
            float rem = dt;
            while (rem > 0.0f) {
                const float h = std::min(rem, 0.008f);
                const float ax = kOmega * kOmega * (target_lx - impl_->look_x) - 2.0f * kZeta * kOmega * impl_->look_vx;
                const float ay = kOmega * kOmega * (target_ly - impl_->look_y) - 2.0f * kZeta * kOmega * impl_->look_vy;
                impl_->look_vx += ax * h;
                impl_->look_vy += ay * h;
                impl_->look_x += impl_->look_vx * h;
                impl_->look_y += impl_->look_vy * h;
                rem -= h;
            }
            impl_->look_x = std::clamp(impl_->look_x, -1.25f, 1.25f);
            impl_->look_y = std::clamp(impl_->look_y, -1.25f, 1.25f);
            if (std::fabs(target_lx - impl_->look_x) < 0.001f && std::fabs(impl_->look_vx) < 0.005f) {
                impl_->look_x = target_lx;
                impl_->look_vx = 0.0f;
            }
            if (std::fabs(target_ly - impl_->look_y) < 0.001f && std::fabs(impl_->look_vy) < 0.005f) {
                impl_->look_y = target_ly;
                impl_->look_vy = 0.0f;
            }
        }

        // Asymmetric RMS envelope: Attack tau=35ms, Release tau=90ms
        constexpr float kAttackTauSec = 0.035f;
        constexpr float kReleaseTauSec = 0.090f;
        const float tau = (impl_->target_speech_rms > impl_->speech_env) ? kAttackTauSec : kReleaseTauSec;
        const float alpha = 1.0f - std::exp(-dt / tau);
        impl_->speech_env = cores3_v6::Lerp(impl_->speech_env, impl_->target_speech_rms, alpha);
        if (impl_->target_speech_rms <= 0.0f && impl_->speech_env < 0.005f) {
            impl_->speech_env = 0.0f;
        }

        if (impl_->anticipation_rem_sec > 0.0f) {
            impl_->anticipation_rem_sec = std::max(0.0f, impl_->anticipation_rem_sec - dt);
        }
    }

    // Build current FaceFrame into impl_->curr_frame (zero heap, zero large stack alloc)
    cores3_v6::FaceFrame& frame = impl_->curr_frame;
    const float period = cores3_v6::ExprPeriodSec(impl_->curr_emotion);
    const float t_curr = std::fmod(impl_->expr_time_sec / period, 1.0f);

    if (impl_->morph_progress >= 0.999f || impl_->prev_emotion == impl_->curr_emotion) {
        cores3_v6::EvalExpression(impl_->curr_emotion, t_curr, frame);
    } else {
        const float prev_period = cores3_v6::ExprPeriodSec(impl_->prev_emotion);
        const float t_prev = std::fmod(impl_->elapsed_sec / prev_period, 1.0f);
        cores3_v6::EvalExpression(impl_->prev_emotion, t_prev, impl_->scratch_from);
        cores3_v6::EvalExpression(impl_->curr_emotion, t_curr, impl_->scratch_to);

        const float m = cores3_v6::EaseOutCubic(impl_->morph_progress);
        if (m < 0.5f) {
            frame = impl_->scratch_from;
            cores3_v6::ScaleExtras(frame, 1.0f - m * 2.0f);
        } else {
            frame = impl_->scratch_to;
            cores3_v6::ScaleExtras(frame, (m - 0.5f) * 2.0f);
        }
        frame.emotion = impl_->curr_emotion;
        frame.left = cores3_v6::PoseEye(impl_->scratch_from.left, impl_->scratch_to.left, m);
        frame.right = cores3_v6::PoseEye(impl_->scratch_from.right, impl_->scratch_to.right, m);
        frame.dx = cores3_v6::Lerp(impl_->scratch_from.dx, impl_->scratch_to.dx, m);
        frame.dy = cores3_v6::Lerp(impl_->scratch_from.dy, impl_->scratch_to.dy, m);
        frame.mouth = (m < 0.5f) ? impl_->scratch_from.mouth : impl_->scratch_to.mouth;
        frame.mouth.width = cores3_v6::Lerp(impl_->scratch_from.mouth.width,
                                            impl_->scratch_to.mouth.width, m);
        frame.mouth.open = cores3_v6::Lerp(impl_->scratch_from.mouth.open,
                                           impl_->scratch_to.mouth.open, m);
        frame.mouth.x_offset = cores3_v6::Lerp(impl_->scratch_from.mouth.x_offset,
                                               impl_->scratch_to.mouth.x_offset, m);
        frame.mouth.y_offset = cores3_v6::Lerp(impl_->scratch_from.mouth.y_offset,
                                               impl_->scratch_to.mouth.y_offset, m);
    }

    frame.primary = impl_->curr_color;
    frame.mono_theme = (impl_->theme != cores3_v6::Theme::kTinted);

    // Phase-specific presentation: kListening / kConnecting focus enlargement & pulse,
    // kThinking forced closed mouth, kIdle natural breath & blink.
    if (!stopped) {
        if (impl_->control.activity_phase == ActivityPhase::kListening ||
            impl_->control.activity_phase == ActivityPhase::kConnecting) {
            const float boost = (impl_->control.activity_phase == ActivityPhase::kConnecting) ? 1.14f : 1.10f;
            frame.left = cores3_v6::ScaledEye(frame.left, boost);
            frame.right = cores3_v6::ScaledEye(frame.right, boost);
            frame.listen_pulse = 1.0f;
            frame.listen_pulse_phase = impl_->listen_pulse_phase;
            frame.mouth.open = 0.0f;
        } else if (impl_->control.activity_phase == ActivityPhase::kThinking) {
            frame.mouth.open = 0.0f;
        } else {
            frame.mouth.open = std::max(frame.mouth.open, impl_->speech_env);
        }

        if (impl_->anticipation_rem_sec > 0.0f) {
            frame.left.w *= 1.04f;
            frame.left.h *= 0.92f;
            frame.right.w *= 1.04f;
            frame.right.h *= 0.92f;
        }

        if (autonomy_out.autonomy_active) {
            const float breath = std::sin(autonomy_out.breath_phase * cores3_v6::kTwoPi);
            frame.dy += 1.0f * breath;
            if (autonomy_out.blink_close > 0.0f) {
                const float keep_open = cores3_v6::Clamp01(1.0f - autonomy_out.blink_close);
                frame.left.open *= keep_open;
                frame.right.open *= keep_open;
            }
        }

        // Apply gaze/LookAt offset & subtle perspective
        frame.dx += impl_->look_x * 16.0f;
        frame.dy += impl_->look_y * 10.0f;
        if (std::fabs(impl_->look_x) > 0.005f) {
            frame.left = cores3_v6::ScaledEye(frame.left, 1.0f - 0.04f * impl_->look_x);
            frame.right = cores3_v6::ScaledEye(frame.right, 1.0f + 0.04f * impl_->look_x);
        }

        // L7 secondary motion: mouth & extras trail eye displacement smoothly
        const float target_mx = frame.dx * 0.62f;
        const float target_my = frame.dy * 0.62f;
        const float target_ex = frame.dx * 0.85f;
        const float target_ey = frame.dy * 0.85f;
        if (dt > 0.0f && impl_->has_rendered) {
            const float follow_m = 1.0f - std::exp(-dt * 28.0f);
            const float follow_e = 1.0f - std::exp(-dt * 34.0f);
            impl_->mouth_follow_x = cores3_v6::Lerp(impl_->mouth_follow_x, target_mx, follow_m);
            impl_->mouth_follow_y = cores3_v6::Lerp(impl_->mouth_follow_y, target_my, follow_m);
            impl_->extras_follow_x = cores3_v6::Lerp(impl_->extras_follow_x, target_ex, follow_e);
            impl_->extras_follow_y = cores3_v6::Lerp(impl_->extras_follow_y, target_ey, follow_e);
            if (std::fabs(target_mx - impl_->mouth_follow_x) < 0.02f) {
                impl_->mouth_follow_x = target_mx;
            }
            if (std::fabs(target_my - impl_->mouth_follow_y) < 0.02f) {
                impl_->mouth_follow_y = target_my;
            }
            if (std::fabs(target_ex - impl_->extras_follow_x) < 0.02f) {
                impl_->extras_follow_x = target_ex;
            }
            if (std::fabs(target_ey - impl_->extras_follow_y) < 0.02f) {
                impl_->extras_follow_y = target_ey;
            }
        } else {
            impl_->mouth_follow_x = target_mx;
            impl_->mouth_follow_y = target_my;
            impl_->extras_follow_x = target_ex;
            impl_->extras_follow_y = target_ey;
        }
        frame.mouth_dx = impl_->mouth_follow_x;
        frame.mouth_dy = impl_->mouth_follow_y;
        frame.extras_dx = impl_->extras_follow_x;
        frame.extras_dy = impl_->extras_follow_y;
    }

    // Bake eye dx/dy into eye positions and quantize all render parameters before dirty comparison
    frame.left.x += frame.dx;
    frame.left.y += frame.dy;
    frame.right.x += frame.dx;
    frame.right.y += frame.dy;
    cores3_v6::QuantizeFrame(frame);

    if (fb == nullptr || width <= 0 || height <= 0) {
        return FaceRect{};
    }

    const cores3_v6::Xform xf = cores3_v6::MakeXform(width, height);
    const std::array<cores3_v6::Rect, Impl::kRegCount> curr_rects = {
        cores3_v6::EyeBounds(frame.left, 0.0f, 0.0f, xf).Clamped(width, height),
        cores3_v6::EyeBounds(frame.right, 0.0f, 0.0f, xf).Clamped(width, height),
        cores3_v6::MouthBounds(frame, xf).Clamped(width, height),
        cores3_v6::ExtrasBounds(frame, xf).Clamped(width, height),
    };

    const bool full_reset = impl_->force_full || !impl_->has_rendered ||
                            (impl_->theme != impl_->prev_theme) ||
                            (fb != impl_->prev_fb) || (width != impl_->prev_w) ||
                            (height != impl_->prev_h);
    cores3_v6::Rect dirty{};
    if (full_reset) {
        dirty = {0, 0, width, height};
    } else {
        const cores3_v6::FaceFrame& prev = impl_->prev_frame;
        const bool color_changed = (frame.primary != prev.primary);
        const bool ch_left = color_changed || (frame.left != prev.left) ||
                             (curr_rects[Impl::kRegLeftEye] != impl_->prev_rects[Impl::kRegLeftEye]);
        const bool ch_right = color_changed || (frame.right != prev.right) ||
                              (curr_rects[Impl::kRegRightEye] != impl_->prev_rects[Impl::kRegRightEye]);
        const bool ch_mouth = color_changed || (frame.mouth != prev.mouth) ||
                              (frame.mouth_dx != prev.mouth_dx) || (frame.mouth_dy != prev.mouth_dy) ||
                              (curr_rects[Impl::kRegMouth] != impl_->prev_rects[Impl::kRegMouth]);
        const bool ch_extras = color_changed || !cores3_v6::ExtrasEqual(frame, prev) ||
                               (curr_rects[Impl::kRegExtras] != impl_->prev_rects[Impl::kRegExtras]);
        const bool changed[Impl::kRegCount] = {ch_left, ch_right, ch_mouth, ch_extras};
        for (int i = 0; i < Impl::kRegCount; ++i) {
            if (changed[i]) {
                dirty = cores3_v6::Rect::Unite(
                    dirty, cores3_v6::Rect::Unite(impl_->prev_rects[i], curr_rects[i]));
            }
        }
    }

    if (dirty.IsEmpty()) {
        impl_->has_rendered = true;
        return FaceRect{};
    }

    cores3_v6::Surface surf{fb, width, height, dirty};
    cores3_v6::ClearRect(surf, dirty, 0x0000);

    if (curr_rects[Impl::kRegExtras].Intersects(dirty)) {
        surf.clip = cores3_v6::Rect::Intersect(dirty, curr_rects[Impl::kRegExtras]);
        cores3_v6::DrawExtrasBg(surf, frame, xf);
    }
    if (curr_rects[Impl::kRegLeftEye].Intersects(dirty)) {
        surf.clip = cores3_v6::Rect::Intersect(dirty, curr_rects[Impl::kRegLeftEye]);
        cores3_v6::EyeParams le = frame.left;
        le.x = xf.MapX(le.x);
        le.y = xf.MapY(le.y);
        cores3_v6::DrawEye(surf, le, 1, xf.scale, frame.primary);
    }
    if (curr_rects[Impl::kRegRightEye].Intersects(dirty)) {
        surf.clip = cores3_v6::Rect::Intersect(dirty, curr_rects[Impl::kRegRightEye]);
        cores3_v6::EyeParams re = frame.right;
        re.x = xf.MapX(re.x);
        re.y = xf.MapY(re.y);
        cores3_v6::DrawEye(surf, re, -1, xf.scale, frame.primary);
    }
    if (curr_rects[Impl::kRegExtras].Intersects(dirty)) {
        surf.clip = cores3_v6::Rect::Intersect(dirty, curr_rects[Impl::kRegExtras]);
        cores3_v6::DrawExtrasFg(surf, frame, xf);
    }
    if (curr_rects[Impl::kRegMouth].Intersects(dirty)) {
        surf.clip = cores3_v6::Rect::Intersect(dirty, curr_rects[Impl::kRegMouth]);
        cores3_v6::DrawMouth(surf, frame, xf);
    }

    impl_->force_full = false;
    impl_->has_rendered = true;
    impl_->prev_theme = impl_->theme;
    impl_->prev_fb = fb;
    impl_->prev_w = width;
    impl_->prev_h = height;
    impl_->prev_frame = frame;
    impl_->prev_rects = curr_rects;
    return FaceRect{dirty.x, dirty.y, dirty.w, dirty.h};
}

void V6FaceRendererAdapter::InvalidateAll() {
    impl_->force_full = true;
}

bool V6FaceRendererAdapter::SetTheme(std::string_view theme_name) {
    cores3_v6::Theme parsed = cores3_v6::Theme::kTinted;
    if (cores3_v6::EqualsIgnoreCaseTrimmed(theme_name, "tinted")) {
        parsed = cores3_v6::Theme::kTinted;
    } else if (cores3_v6::EqualsIgnoreCaseTrimmed(theme_name, "white")) {
        parsed = cores3_v6::Theme::kWhite;
    } else if (cores3_v6::EqualsIgnoreCaseTrimmed(theme_name, "cyan")) {
        parsed = cores3_v6::Theme::kCyan;
    } else {
        return false;
    }

    if (parsed != impl_->theme) {
        impl_->theme = parsed;
        const cores3_v6::Rgb8 new_target = impl_->ComputeTargetColor();
        impl_->color_from = new_target;
        impl_->color_to = new_target;
        impl_->curr_color = new_target;
        impl_->color_progress = 1.0f;
        impl_->force_full = true;
    }
    return true;
}

const char* V6FaceRendererAdapter::GetTheme() const {
    return cores3_v6::ThemeName(impl_->theme);
}

uint32_t V6FaceRendererAdapter::PreferredFrameIntervalMs() const {
    return IsSleepyMode() ? 40u : 16u;
}

bool V6FaceRendererAdapter::IsSleepyMode() const {
    return impl_->control.activity_phase == ActivityPhase::kSleepy ||
           (impl_->control.activity_phase == ActivityPhase::kIdle &&
            impl_->base_emotion == cores3_v6::EmotionId::kSleepy);
}

std::unique_ptr<IFaceRenderer> CreateV6FaceRenderer() {
    return std::make_unique<V6FaceRendererAdapter>();
}

std::unique_ptr<IFaceRenderer> CreateDefaultFaceRenderer() {
    return CreateV6FaceRenderer();
}
