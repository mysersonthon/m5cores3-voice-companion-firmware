#ifndef CORES3_V6_FACE_H
#define CORES3_V6_FACE_H

#include <cstdint>
#include <memory>
#include <string_view>

#include "cores3_expression_port.h"

namespace cores3_v6 {

enum class Theme : uint8_t {
    kTinted = 0,
    kWhite = 1,
    kCyan = 2,
};

enum class EmotionId : uint8_t {
    kNeutral = 0,
    kHappy,
    kLaughing,
    kFunny,
    kSad,
    kAngry,
    kCrying,
    kLoving,
    kEmbarrassed,
    kSurprised,
    kShocked,
    kThinking,
    kWinking,
    kCool,
    kRelaxed,
    kDelicious,
    kKissy,
    kConfident,
    kSleepy,
    kSilly,
    kConfused,
    kCount
};

struct V6RenderScratch;

}  // namespace cores3_v6

// Pure C++23 V6 face engine adapter implementing IFaceRenderer with zero ESP-IDF/LVGL
// dependencies and zero dynamic heap allocation on the 60fps StepAndRender() hot path.
class V6FaceRendererAdapter final : public IFaceRenderer {
public:
    explicit V6FaceRendererAdapter(cores3_v6::Theme initial_theme = cores3_v6::Theme::kTinted);
    ~V6FaceRendererAdapter() override;

    V6FaceRendererAdapter(const V6FaceRendererAdapter&) = delete;
    V6FaceRendererAdapter& operator=(const V6FaceRendererAdapter&) = delete;

    const char* Name() const override { return "v6"; }
    bool ApplyControl(const FaceControlInput& input) override;
    FaceRect StepAndRender(uint32_t dt_ms, uint16_t* fb, int width, int height,
                           BodyMotionDirective* out_body = nullptr) override;
    void InvalidateAll() override;
    bool SetTheme(std::string_view theme_name) override;
    const char* GetTheme() const override;
    const char* SupportedThemesCsv() const override { return "tinted,white,cyan"; }
    uint32_t PreferredFrameIntervalMs() const override;
    bool IsSleepyMode() const override;

private:
    struct Impl;
    // Fixed inline storage avoids heap allocation during StepAndRender while keeping header lean.
    alignas(16) uint8_t storage_[4096]{};
    Impl* impl_ = nullptr;
};

#endif  // CORES3_V6_FACE_H
