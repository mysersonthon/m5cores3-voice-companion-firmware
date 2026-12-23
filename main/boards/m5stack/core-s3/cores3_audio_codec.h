#ifndef CORES3_AUDIO_CODEC_H
#define CORES3_AUDIO_CODEC_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#ifdef ESP_PLATFORM
#include "audio_codec.h"
#include "cores3_board.h"

#include <esp_codec_dev.h>
#include <esp_codec_dev_defaults.h>

#include <mutex>
#endif

namespace cores3_audio_policy {

// AW88298 hardware protection register addresses & hardened values
inline constexpr uint8_t kAw88298RegSysSt = 0x01;
inline constexpr uint8_t kAw88298RegSysCtrl2 = 0x05;
inline constexpr uint8_t kAw88298RegHagcCfg1 = 0x09;
inline constexpr uint8_t kAw88298RegHagcCfg2 = 0x0A;
inline constexpr uint8_t kAw88298RegHagcCfg3 = 0x0B;
inline constexpr uint8_t kAw88298RegVdd = 0x12;
inline constexpr uint8_t kAw88298RegTemp = 0x13;
inline constexpr uint8_t kAw88298RegBstCtrl2 = 0x61;

// BST_MODE=000 (Transparent mode, boost disabled)
inline constexpr uint16_t kAw88298ValBstCtrl2Transparent = 0x0673;
// Release=0x32 / Attack=0x3A moderate power limiting threshold
inline constexpr uint16_t kAw88298ValHagcCfg1 = 0x323A;
// Attack time
inline constexpr uint16_t kAw88298ValHagcCfg2 = 0x0030;
// Release time
inline constexpr uint16_t kAw88298ValHagcCfg3 = 0x01E0;
// RMSE=1, HAGCE=1, HDCCE=1, HMUTE=0, BST_IPEAK=0000 (1.5A peak current limit)
inline constexpr uint16_t kAw88298ValSysCtrl2SafeHagc = 0x00E0;

// Soft-limiter thresholds for PCM16 playback protection
inline constexpr int32_t kSoftLimitThreshold = 22938;  // ~0.70 full-scale
inline constexpr int32_t kSoftLimitCeiling = 29163;    // ~0.89 full-scale

struct VolumeCurvePoint {
    int vol;
    float db_value;
};

struct Aw88298Telemetry {
    uint16_t sysst_raw = 0;
    bool pll_locked = false;
    bool over_temp = false;
    bool clks_stable = false;
    bool clipping = false;
    bool switching = false;
    bool boost_ok = false;
    bool uvlo = false;
    float vdd_volts = 0.0f;
    int16_t temp_c = 0;
};

inline int ClampVolume(int volume) {
    return std::clamp(volume, 0, 100);
}

inline float ComputeAw88298HwGainDb(float pa_voltage = 5.0f, float codec_dac_voltage = 3.3f,
                                     float pa_gain = 1.0f) {
    if (pa_voltage <= 0.0f) {
        pa_voltage = 5.0f;
    }
    if (codec_dac_voltage <= 0.0f) {
        codec_dac_voltage = 3.3f;
    }
    return 20.0f * std::log10(codec_dac_voltage / pa_voltage) + pa_gain;
}

inline constexpr std::array<VolumeCurvePoint, 5> kSafeTargetPhysicalCurve = {{
    {0, -96.0f},
    {20, -36.0f},
    {50, -22.0f},
    {80, -14.0f},
    {100, -10.0f},
}};

inline float InterpolateCurveDb(const std::array<VolumeCurvePoint, 5>& curve, int volume) {
    const int v = ClampVolume(volume);
    if (v == 0) {
        return -96.0f;
    }
    if (v >= curve.back().vol) {
        return curve.back().db_value;
    }
    for (size_t i = 0; i + 1 < curve.size(); ++i) {
        if (v < curve[i + 1].vol) {
            const float span = static_cast<float>(curve[i + 1].vol - curve[i].vol);
            if (span <= 0.0f) {
                return curve[i].db_value;
            }
            const float ratio = (curve[i + 1].db_value - curve[i].db_value) / span;
            return curve[i].db_value + static_cast<float>(v - curve[i].vol) * ratio;
        }
    }
    return curve.back().db_value;
}

inline float ComputeSafeTargetPhysicalDb(int volume) {
    return InterpolateCurveDb(kSafeTargetPhysicalCurve, volume);
}

// Build esp_codec_dev volume curve compensated for aw88298's internal `volume -= hw_gain`.
inline std::array<VolumeCurvePoint, 5> BuildCompensatedVolumeCurve(float hw_gain_db) {
    std::array<VolumeCurvePoint, 5> curve = kSafeTargetPhysicalCurve;
    for (size_t i = 1; i < curve.size(); ++i) {
        curve[i].db_value = std::clamp(curve[i].db_value + hw_gain_db, -96.0f, 0.0f);
    }
    return curve;
}

inline float ComputeCompensatedCurveDb(int volume, float hw_gain_db) {
    return InterpolateCurveDb(BuildCompensatedVolumeCurve(hw_gain_db), volume);
}

inline int16_t SoftLimitSample(int16_t sample) {
    const int32_t abs_s =
        (sample == INT16_MIN) ? 32768 : (sample < 0 ? -static_cast<int32_t>(sample) : sample);
    if (abs_s <= kSoftLimitThreshold) {
        return sample;
    }
    constexpr int32_t kHeadroom = kSoftLimitCeiling - kSoftLimitThreshold;
    const int32_t excess = abs_s - kSoftLimitThreshold;
    const int32_t compressed =
        kSoftLimitThreshold +
        static_cast<int32_t>((static_cast<int64_t>(excess) * kHeadroom) / (excess + kHeadroom));
    const int32_t limited = (sample < 0) ? -compressed : compressed;
    return static_cast<int16_t>(std::clamp<int32_t>(limited, -kSoftLimitCeiling, kSoftLimitCeiling));
}

inline void SoftLimitPcm16(int16_t* data, size_t samples) {
    if (data == nullptr) {
        return;
    }
    for (size_t i = 0; i < samples; ++i) {
        data[i] = SoftLimitSample(data[i]);
    }
}

inline float DecodeAw88298VddVolts(uint16_t raw_reg) {
    const uint16_t raw10 = static_cast<uint16_t>(raw_reg & 0x03FFu);
    return static_cast<float>(raw10) / 1023.0f * 6.025f;
}

inline int16_t DecodeAw88298TempC(uint16_t raw_reg) {
    const uint16_t raw10 = static_cast<uint16_t>(raw_reg & 0x03FFu);
    if (raw10 & 0x0200u) {
        return static_cast<int16_t>(raw10 | 0xFC00u);
    }
    return static_cast<int16_t>(raw10);
}

inline Aw88298Telemetry DecodeAw88298Telemetry(uint16_t sysst_raw, uint16_t vdd_raw,
                                              uint16_t temp_raw) {
    Aw88298Telemetry t{};
    t.sysst_raw = sysst_raw;
    t.pll_locked = (sysst_raw & (1u << 0)) != 0;
    t.over_temp = (sysst_raw & (1u << 1)) != 0;
    t.clks_stable = (sysst_raw & (1u << 4)) != 0;
    t.clipping = (sysst_raw & (1u << 6)) != 0;
    t.switching = (sysst_raw & (1u << 8)) != 0;
    t.boost_ok = (sysst_raw & (1u << 9)) != 0;
    t.uvlo = (sysst_raw & (1u << 14)) != 0;
    t.vdd_volts = DecodeAw88298VddVolts(vdd_raw);
    t.temp_c = DecodeAw88298TempC(temp_raw);
    return t;
}

}  // namespace cores3_audio_policy

#ifdef ESP_PLATFORM

class CoreS3AudioCodec : public AudioCodec {
private:
    const audio_codec_data_if_t* data_if_ = nullptr;
    const audio_codec_ctrl_if_t* out_ctrl_if_ = nullptr;
    const audio_codec_if_t* out_codec_if_ = nullptr;
    const audio_codec_ctrl_if_t* in_ctrl_if_ = nullptr;
    const audio_codec_if_t* in_codec_if_ = nullptr;
    const audio_codec_gpio_if_t* gpio_if_ = nullptr;

    esp_codec_dev_handle_t output_dev_ = nullptr;
    esp_codec_dev_handle_t input_dev_ = nullptr;
    CoreS3I2cGuard* i2c_guard_ = nullptr;
    std::mutex state_mutex_;
    bool transient_muted_ = false;

    std::unique_lock<std::recursive_mutex> LockI2cBus();
    void ApplyAw88298SafetyConfigLocked();
    void CreateDuplexChannels(gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din);

    virtual int Read(int16_t* dest, int samples) override;
    virtual int Write(const int16_t* data, int samples) override;

public:
    CoreS3AudioCodec(void* i2c_master_handle, int input_sample_rate, int output_sample_rate,
        gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din,
        uint8_t aw88298_addr, uint8_t es7210_addr, bool input_reference,
        CoreS3I2cGuard* i2c_guard = nullptr);
    virtual ~CoreS3AudioCodec();

    virtual void SetOutputVolume(int volume) override;
    virtual void EnableInput(bool enable) override;
    virtual void EnableOutput(bool enable) override;

    void SetTransientMute(bool muted);
    bool IsTransientMuted();
    bool ReadPowerTelemetry(cores3_audio_policy::Aw88298Telemetry& out);
};

#endif  // ESP_PLATFORM

#endif  // CORES3_AUDIO_CODEC_H
