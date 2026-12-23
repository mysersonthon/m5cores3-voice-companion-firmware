#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include "audio/turn_cue_table.h"
#include "cores3_expression_port.h"

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kW = 320;
constexpr int kH = 240;

struct MouthMetrics {
    int height_px = 0;
    int area_px = 0;
    int luma_sum = 0;
};

int PixelLuma(uint16_t px) {
    const int r = ((px >> 11) & 0x1F) * 255 / 31;
    const int g = ((px >> 5) & 0x3F) * 255 / 63;
    const int b = (px & 0x1F) * 255 / 31;
    return r + g + b;
}

MouthMetrics MeasureMouth(const std::vector<uint16_t>& fb) {
    MouthMetrics m{};
    int min_y = kH;
    int max_y = -1;
    for (int y = 148; y < 196; ++y) {
        const uint16_t px_mid = fb[static_cast<size_t>(y) * kW + (kW / 2)];
        if (px_mid != 0) {
            min_y = std::min(min_y, y);
            max_y = std::max(max_y, y);
        }
        for (int x = 110; x < 210; ++x) {
            const uint16_t px = fb[static_cast<size_t>(y) * kW + x];
            if (px != 0) {
                ++m.area_px;
                m.luma_sum += PixelLuma(px);
            }
        }
    }
    if (max_y >= min_y) {
        m.height_px = max_y - min_y + 1;
    }
    return m;
}

std::unique_ptr<IFaceRenderer> MakeSpeakingV6Renderer(float speech_rms) {
    auto renderer = CreateV6FaceRenderer();
    FaceControlInput ctrl{};
    ctrl.activity_phase = ActivityPhase::kSpeaking;
    ctrl.SetEmotion("neutral");
    ctrl.mouth_rms_enabled = true;
    ctrl.speech_rms = speech_rms;
    assert(renderer->ApplyControl(ctrl));
    return renderer;
}

void ApplySpeakingRms(IFaceRenderer& renderer, float speech_rms) {
    FaceControlInput ctrl{};
    ctrl.activity_phase = ActivityPhase::kSpeaking;
    ctrl.SetEmotion("neutral");
    ctrl.mouth_rms_enabled = true;
    ctrl.speech_rms = speech_rms;
    assert(renderer.ApplyControl(ctrl));
}

// M5-RMS-01: Zero PCM frames & 90ms warmup silence produce 0.0f RMS and closed mouth.
void TestRmsSilenceAndZeroMouth() {
    assert(ComputeNormalizedRms(nullptr, 0) == 0.0f);

    const std::vector<int16_t> zeros(480, 0);
    assert(ComputeNormalizedRms(zeros.data(), zeros.size()) == 0.0f);

    auto renderer = MakeSpeakingV6Renderer(0.0f);
    std::vector<uint16_t> fb(kW * kH, 0);
    for (int i = 0; i < 10; ++i) {
        renderer->StepAndRender(20, fb.data(), kW, kH, nullptr);
    }
    const MouthMetrics m = MeasureMouth(fb);
    // Resting closed V6 mechanical bar height is ~5px (<= 7px with AA).
    assert(m.height_px >= 4 && m.height_px <= 7);
}

// M5-RMS-02: 1kHz sine at 0.5*32768 amplitude (480 samples @ 24kHz) > 0.5f RMS and smooth attack.
void TestRmsSineAndAttackEnvelope() {
    constexpr size_t kSamples = 480;
    constexpr double kSampleRate = 24000.0;
    constexpr double kFreqHz = 1000.0;
    constexpr double kAmp = 0.5 * 32768.0;

    std::vector<int16_t> sine(kSamples, 0);
    for (size_t i = 0; i < kSamples; ++i) {
        const double phase = 2.0 * kPi * kFreqHz * static_cast<double>(i) / kSampleRate;
        sine[i] = static_cast<int16_t>(std::llround(kAmp * std::sin(phase)));
    }

    const float rms = ComputeNormalizedRms(sine.data(), sine.size());
    assert(rms > 0.5f && rms <= 1.0f);

    auto renderer = MakeSpeakingV6Renderer(0.0f);
    std::vector<uint16_t> fb(kW * kH, 0);
    renderer->StepAndRender(20, fb.data(), kW, kH, nullptr);
    const MouthMetrics rest = MeasureMouth(fb);

    ApplySpeakingRms(*renderer, rms);

    // Attack tau = 35ms: after 20ms, mouth opens smoothly but has not jumped instantly to target.
    renderer->StepAndRender(20, fb.data(), kW, kH, nullptr);
    const MouthMetrics m1 = MeasureMouth(fb);
    assert(m1.luma_sum > rest.luma_sum);
    assert(m1.height_px > rest.height_px);

    renderer->StepAndRender(20, fb.data(), kW, kH, nullptr);
    const MouthMetrics m2 = MeasureMouth(fb);
    assert(m2.luma_sum > m1.luma_sum);

    MouthMetrics m6{};
    for (int i = 0; i < 4; ++i) {
        renderer->StepAndRender(20, fb.data(), kW, kH, nullptr);
        m6 = MeasureMouth(fb);
    }
    assert(m6.luma_sum > m2.luma_sum);
    assert(m1.luma_sum < m6.luma_sum);
    assert(m6.height_px >= rest.height_px + 9);
}

// M5-RMS-03: Returning RMS to 0.0f smoothly decays mouth via 90ms release filter back to closed bar.
void TestRmsReleaseEnvelope() {
    auto renderer = MakeSpeakingV6Renderer(0.0f);
    std::vector<uint16_t> fb(kW * kH, 0);
    renderer->StepAndRender(20, fb.data(), kW, kH, nullptr);
    const MouthMetrics rest = MeasureMouth(fb);

    ApplySpeakingRms(*renderer, 0.8f);
    MouthMetrics peak{};
    for (int i = 0; i < 8; ++i) {
        renderer->StepAndRender(20, fb.data(), kW, kH, nullptr);
        peak = MeasureMouth(fb);
    }
    assert(peak.height_px >= rest.height_px + 10);
    assert(peak.luma_sum > rest.luma_sum);

    ApplySpeakingRms(*renderer, 0.0f);
    int prev_luma = peak.luma_sum;
    MouthMetrics after_200ms{};
    for (int i = 0; i < 10; ++i) {
        renderer->StepAndRender(20, fb.data(), kW, kH, nullptr);
        after_200ms = MeasureMouth(fb);
        assert(after_200ms.luma_sum < prev_luma);
        prev_luma = after_200ms.luma_sum;
    }
    // After 200ms of 90ms release, mouth excess energy should have decayed by > 85%.
    const int peak_excess = peak.luma_sum - rest.luma_sum;
    const int rem_excess_200ms = after_200ms.luma_sum - rest.luma_sum;
    assert(rem_excess_200ms * 100 < peak_excess * 15);

    MouthMetrics after_400ms{};
    for (int i = 0; i < 10; ++i) {
        renderer->StepAndRender(20, fb.data(), kW, kH, nullptr);
        after_400ms = MeasureMouth(fb);
    }
    assert(after_400ms.height_px <= rest.height_px + 1);
    const int rem_excess_400ms = after_400ms.luma_sum - rest.luma_sum;
    assert(rem_excess_400ms * 100 < peak_excess * 5);
}

// M5-CUE-01: TurnCueTable activates each (turn_id, cue_id) strictly once on first audio frame.
void TestTurnCueTableConsumeOnceAndOrder() {
    TurnCueTable table;
    assert(table.Upsert({1, 1, "第一句", "happy", {}, 0}));
    assert(table.Upsert({1, 2, "第二句", "sad", {}, 0}));

    // Frame 1 of (1, 1) -> returns happy
    auto c1 = table.ConsumeIfNew(1, 1);
    assert(c1.has_value());
    assert(c1->emotion == "happy");
    assert(c1->text == "第一句");

    // Frames 2..3 of (1, 1) -> nullopt
    assert(!table.ConsumeIfNew(1, 1).has_value());
    assert(!table.ConsumeIfNew(1, 1).has_value());

    // Frame 4 switches to (1, 2) -> returns sad
    auto c2 = table.ConsumeIfNew(1, 2);
    assert(c2.has_value());
    assert(c2->emotion == "sad");
    assert(c2->text == "第二句");

    // Frame 5 of (1, 2) -> nullopt
    assert(!table.ConsumeIfNew(1, 2).has_value());
}

// M5-CUE-02: AbortUpTo(1) discards late Upsert/Consume for turn_id <= 1 while allowing turn 2.
void TestTurnCueTableAbortUpTo() {
    TurnCueTable table;
    assert(table.Upsert({1, 1, "old", "happy", {}, 0}));
    table.AbortUpTo(1);

    assert(!table.ConsumeIfNew(1, 1).has_value());
    assert(!table.Upsert({1, 3, "late", "angry", {}, 0}));
    assert(!table.ConsumeIfNew(1, 3).has_value());

    assert(table.Upsert({2, 1, "fresh", "neutral", {}, 0}));
    auto c_new = table.ConsumeIfNew(2, 1);
    assert(c_new.has_value());
    assert(c_new->emotion == "neutral");
}

}  // namespace

int main() {
    TestRmsSilenceAndZeroMouth();
    TestRmsSineAndAttackEnvelope();
    TestRmsReleaseEnvelope();
    TestTurnCueTableConsumeOnceAndOrder();
    TestTurnCueTableAbortUpTo();
    std::printf("test_m5_audio_sync: ALL PASSED\n");
    return 0;
}
