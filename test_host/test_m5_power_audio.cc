#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "cores3_audio_codec.h"
#include "cores3_board.h"

namespace {

bool ApproxEqual(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

void TestI2cRecoveryPolicy() {
    cores3_i2c::I2cRecoveryConfig cfg;
    cfg.failure_threshold = 3;
    cfg.recovery_cooldown_ms = 2000;
    cfg.backoff_base_ms = 20;
    cfg.backoff_max_ms = 500;

    cores3_i2c::I2cRecoveryPolicy policy(cfg);

    // 1st and 2nd failures do not trigger bus recovery yet.
    assert(!policy.RecordFailure(100));
    assert(!policy.ShouldBackoff(105));
    assert(!policy.RecordFailure(120));
    assert(!policy.ShouldBackoff(125));
    assert(policy.stats().consecutive_failures == 2);
    assert(policy.stats().total_failures == 2);

    // 3rd failure triggers recovery.
    assert(policy.RecordFailure(140));
    policy.MarkRecovered(140);
    assert(policy.stats().recovery_count == 1);
    assert(policy.stats().consecutive_failures == 0);
    assert(!policy.ShouldBackoff(141));

    // Failures inside cooldown window are throttled and enter backoff after threshold.
    assert(!policy.RecordFailure(500));
    assert(!policy.RecordFailure(520));
    assert(!policy.RecordFailure(540));  // throttled because 540 - 140 < 2000
    assert(policy.ShouldThrottleRecovery(540));
    assert(policy.ShouldBackoff(550));
    assert(!policy.ShouldBackoff(700));  // backoff expired (base 20 << 2 = 80ms)

    // Success clears consecutive failures and backoff.
    policy.RecordSuccess();
    assert(policy.stats().consecutive_failures == 0);
    assert(policy.stats().total_successes == 1);
    assert(!policy.ShouldBackoff(550));

    // After cooldown expires (>= 2140ms), 3 consecutive failures trigger recovery again.
    assert(!policy.RecordFailure(2200));
    assert(!policy.RecordFailure(2220));
    assert(policy.RecordFailure(2240));
    policy.MarkRecovered(2240);
    assert(policy.stats().recovery_count == 2);
}

void TestPowerMonitorDecoders() {
    using namespace cores3_power;

    // Register constants must match AXP2101 hardening spec.
    static_assert(kRegIinlim == 0x16 && kValIinlim1500mA == 0x04);
    static_assert(kRegVindpm == 0x15 && kValVindpm4V04 == 0x02);
    static_assert(kRegVsysMin == 0x14);
    static_assert(kRegPwroffEn == 0x22 && kRegDcdcOvpUvpCtl == 0x23 && kRegVsysPwroff == 0x24);

    // 14-bit ADC masks off bits 7:6 of high byte.
    assert(DecodeAdc14Raw(0xFF, 0xFF) == 0x3FFF);
    assert(DecodeAdc14Mv(0x0F, 0xA0) == 4000);
    assert(DecodeAdc14Mv(0xCF, 0xA0) == 4000);

    // Die temperature conversion: 22.0 + (7274 - raw) / 20.0
    float temp_c = 0.0f;
    assert(!DecodeDieTempC(0x00, 0x00, temp_c));  // raw == 0 rejected
    const uint16_t raw_22c = 7274;
    assert(DecodeDieTempC(static_cast<uint8_t>(raw_22c >> 8), static_cast<uint8_t>(raw_22c & 0xFF),
                          temp_c));
    assert(ApproxEqual(temp_c, 22.0f, 0.01f));

    const uint16_t raw_42c = 7274 - 400;
    assert(DecodeDieTempC(static_cast<uint8_t>(raw_42c >> 8), static_cast<uint8_t>(raw_42c & 0xFF),
                          temp_c));
    assert(ApproxEqual(temp_c, 42.0f, 0.01f));

    // PWRON (0x20) & PWROFF (0x21) flag decoding
    assert(DecodePwronFlags(0x00) == "NONE");
    const std::string pwron = DecodePwronFlags(0x15);  // BAT_INSERT | VBUS_IN | PWRON_KEY
    assert(pwron.find("BAT_INSERT") != std::string::npos);
    assert(pwron.find("VBUS_IN") != std::string::npos);
    assert(pwron.find("PWRON_KEY") != std::string::npos);

    assert(DecodePwroffFlags(0x00) == "NONE");
    const std::string pwroff = DecodePwroffFlags(0x88);  // DIE_OTP | VSYS_UVP
    assert(pwroff.find("DIE_OTP") != std::string::npos);
    assert(pwroff.find("VSYS_UVP") != std::string::npos);

    // Reset reason strings and abnormal classification
    assert(std::string(ResetReasonToString(1)) == "POWERON");
    assert(std::string(ResetReasonToString(9)) == "BROWNOUT");
    assert(!IsAbnormalResetOrPoweroff(1, 0x01));  // normal poweron + key off
    assert(IsAbnormalResetOrPoweroff(9, 0x00));   // brownout
    assert(IsAbnormalResetOrPoweroff(1, 0x08));   // VSYS_UVP

    // AXP2101 DLDO1 backlight power-off (brightness==0 clears 0x90 bit7) vs on
    const auto bl_off = ComputeBacklightRegUpdate(0xBF, 0);
    assert((bl_off.ldo_en_value & kBitDldo1En) == 0);
    assert(bl_off.ldo_en_value == 0x3F);
    assert(!bl_off.write_dldo1_voltage);

    const auto bl_dim = ComputeBacklightRegUpdate(0x3F, 10);
    assert((bl_dim.ldo_en_value & kBitDldo1En) == kBitDldo1En);
    assert(bl_dim.ldo_en_value == 0xBF);
    assert(bl_dim.write_dldo1_voltage);
    assert(bl_dim.dldo1_value == static_cast<uint8_t>((10 + 641) >> 5));

    const auto bl_full = ComputeBacklightRegUpdate(0x3F, 100);
    assert((bl_full.ldo_en_value & kBitDldo1En) == kBitDldo1En);
    assert(bl_full.write_dldo1_voltage);
    assert(bl_full.dldo1_value == static_cast<uint8_t>((100 + 641) >> 5));
}

void TestAudioPolicyAndSoftLimiter() {
    using namespace cores3_audio_policy;

    static_assert(kAw88298ValBstCtrl2Transparent == 0x0673);
    static_assert(kAw88298ValHagcCfg1 == 0x323A);
    static_assert(kAw88298ValHagcCfg2 == 0x0030);
    static_assert(kAw88298ValHagcCfg3 == 0x01E0);
    static_assert(kAw88298ValSysCtrl2SafeHagc == 0x00E0);

    assert(ClampVolume(-5) == 0);
    assert(ClampVolume(125) == 100);
    assert(ClampVolume(75) == 75);

    const float hw_gain = ComputeAw88298HwGainDb(5.0f, 3.3f, 1.0f);
    assert(ApproxEqual(hw_gain, -2.609f, 0.01f));

    // Compensated curve minus hw_gain must hit target physical attenuation points.
    assert(ApproxEqual(ComputeCompensatedCurveDb(0, hw_gain), -96.0f, 0.01f));
    assert(ApproxEqual(ComputeCompensatedCurveDb(20, hw_gain) - hw_gain, -36.0f, 0.01f));
    assert(ApproxEqual(ComputeCompensatedCurveDb(50, hw_gain) - hw_gain, -22.0f, 0.01f));
    assert(ApproxEqual(ComputeCompensatedCurveDb(80, hw_gain) - hw_gain, -14.0f, 0.01f));
    assert(ApproxEqual(ComputeCompensatedCurveDb(100, hw_gain) - hw_gain, -10.0f, 0.01f));

    // Volume curve must be strictly non-decreasing across 0..100.
    float prev_db = -100.0f;
    for (int v = 0; v <= 100; ++v) {
        const float db = ComputeCompensatedCurveDb(v, hw_gain);
        assert(db >= prev_db);
        prev_db = db;
    }

    // Soft-limiter preserves signal below threshold and prevents clipping at extremes.
    assert(SoftLimitSample(0) == 0);
    assert(SoftLimitSample(12345) == 12345);
    assert(SoftLimitSample(-12345) == -12345);
    assert(SoftLimitSample(kSoftLimitThreshold) == kSoftLimitThreshold);
    assert(SoftLimitSample(-kSoftLimitThreshold) == -kSoftLimitThreshold);

    const int16_t high_pos = SoftLimitSample(32767);
    const int16_t high_neg = SoftLimitSample(INT16_MIN);
    assert(high_pos > kSoftLimitThreshold && high_pos <= kSoftLimitCeiling);
    assert(high_neg < -kSoftLimitThreshold && high_neg >= -kSoftLimitCeiling);

    std::vector<int16_t> pcm = {-32768, -25000, -1000, 0, 1000, 25000, 32767};
    SoftLimitPcm16(pcm.data(), pcm.size());
    for (size_t i = 1; i < pcm.size(); ++i) {
        assert(pcm[i] >= pcm[i - 1]);
    }
    assert(pcm[2] == -1000 && pcm[3] == 0 && pcm[4] == 1000);
    assert(pcm.front() >= -kSoftLimitCeiling && pcm.back() <= kSoftLimitCeiling);

    // AW88298 telemetry decoding
    assert(ApproxEqual(DecodeAw88298VddVolts(0), 0.0f, 0.001f));
    assert(ApproxEqual(DecodeAw88298VddVolts(1023), 6.025f, 0.001f));
    assert(DecodeAw88298TempC(25) == 25);
    assert(DecodeAw88298TempC(0x03F6) == -10);  // 10-bit two's complement -10

    const uint16_t sysst = (1u << 14) | (1u << 6) | (1u << 1) | (1u << 0);
    const auto telem = DecodeAw88298Telemetry(sysst, 849, 38);
    assert(telem.uvlo);
    assert(telem.clipping);
    assert(telem.over_temp);
    assert(telem.pll_locked);
    assert(!telem.switching);
    assert(ApproxEqual(telem.vdd_volts, 5.000f, 0.01f));
    assert(telem.temp_c == 38);
}

}  // namespace

int main() {
    TestI2cRecoveryPolicy();
    TestPowerMonitorDecoders();
    TestAudioPolicyAndSoftLimiter();
    std::printf("test_m5_power_audio: ALL PASSED\n");
    return 0;
}
