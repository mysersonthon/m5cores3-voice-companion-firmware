#ifndef CORES3_BOARD_H
#define CORES3_BOARD_H

#include <cstddef>
#include <cstdint>
#include <string>

#ifdef ESP_PLATFORM
#include "backlight.h"
#include <array>
#include <driver/i2c_master.h>
#include <esp_err.h>
#include <mutex>
#endif

namespace cores3_i2c {

struct I2cRecoveryConfig {
    uint32_t failure_threshold = 3;
    int64_t recovery_cooldown_ms = 2000;
    int64_t backoff_base_ms = 20;
    int64_t backoff_max_ms = 500;
};

struct I2cGuardStats {
    uint32_t consecutive_failures = 0;
    uint32_t total_failures = 0;
    uint32_t total_successes = 0;
    uint32_t recovery_count = 0;
    int64_t last_recovery_ms = -1;
    int64_t backoff_until_ms = 0;
};

class I2cRecoveryPolicy {
public:
    explicit I2cRecoveryPolicy(I2cRecoveryConfig config = {}) : config_(config) {}

    bool ShouldBackoff(int64_t now_ms) const {
        return stats_.consecutive_failures >= config_.failure_threshold &&
               now_ms < stats_.backoff_until_ms;
    }

    bool ShouldThrottleRecovery(int64_t now_ms) const {
        return stats_.last_recovery_ms >= 0 &&
               (now_ms - stats_.last_recovery_ms) < config_.recovery_cooldown_ms;
    }

    void RecordSuccess() {
        stats_.consecutive_failures = 0;
        stats_.backoff_until_ms = 0;
        ++stats_.total_successes;
    }

    // Returns true when consecutive failures reach threshold and cooldown permits recovery.
    bool RecordFailure(int64_t now_ms) {
        ++stats_.consecutive_failures;
        ++stats_.total_failures;
        uint32_t shift = stats_.consecutive_failures > 0 ? (stats_.consecutive_failures - 1) : 0;
        if (shift > 5) {
            shift = 5;
        }
        int64_t delay = config_.backoff_base_ms << shift;
        if (delay > config_.backoff_max_ms) {
            delay = config_.backoff_max_ms;
        }
        stats_.backoff_until_ms = now_ms + delay;

        if (stats_.consecutive_failures < config_.failure_threshold) {
            return false;
        }
        return !ShouldThrottleRecovery(now_ms);
    }

    void MarkRecovered(int64_t now_ms) {
        ++stats_.recovery_count;
        stats_.last_recovery_ms = now_ms;
        stats_.consecutive_failures = 0;
        stats_.backoff_until_ms = 0;
    }

    const I2cGuardStats& stats() const { return stats_; }

    void Reset() { stats_ = {}; }

private:
    I2cRecoveryConfig config_;
    I2cGuardStats stats_{};
};

}  // namespace cores3_i2c

namespace cores3_power {

inline constexpr uint8_t kAxp2101Addr = 0x34;

// Status & ADC registers
inline constexpr uint8_t kRegSysStatus0 = 0x00;
inline constexpr uint8_t kRegSysStatus1 = 0x01;
inline constexpr uint8_t kRegPowerOffCtl = 0x10;
inline constexpr uint8_t kRegPwronStatus = 0x20;
inline constexpr uint8_t kRegPwroffStatus = 0x21;
inline constexpr uint8_t kRegPwroffEn = 0x22;
inline constexpr uint8_t kRegDcdcOvpUvpCtl = 0x23;
inline constexpr uint8_t kRegVsysPwroff = 0x24;
inline constexpr uint8_t kRegAdcEn = 0x30;
inline constexpr uint8_t kRegVbatH = 0x34;
inline constexpr uint8_t kRegVbatL = 0x35;
inline constexpr uint8_t kRegVbusH = 0x38;
inline constexpr uint8_t kRegVbusL = 0x39;
inline constexpr uint8_t kRegVsysH = 0x3A;
inline constexpr uint8_t kRegVsysL = 0x3B;
inline constexpr uint8_t kRegTdieH = 0x3C;
inline constexpr uint8_t kRegTdieL = 0x3D;
inline constexpr uint8_t kRegBatPct = 0xA4;

// Hardened input/system power limits (preserve chip-default VSYS_MIN 0x14 read-only)
inline constexpr uint8_t kRegVsysMin = 0x14;
inline constexpr uint8_t kRegVindpm = 0x15;
inline constexpr uint8_t kValVindpm4V04 = 0x02;
inline constexpr uint8_t kRegIinlim = 0x16;
inline constexpr uint8_t kValIinlim1500mA = 0x04;

// Preserved CoreS3 board rail & ADC registers
inline constexpr uint8_t kRegChargeLed = 0x69;
inline constexpr uint8_t kValChargeLedDefault = 0b00110101;
inline constexpr uint8_t kRegAldoEn = 0x90;
inline constexpr uint8_t kValAldoEnMask = 0b10110100;
inline constexpr uint8_t kValAldoEnAll = 0xBF;
inline constexpr uint8_t kRegAldo3 = 0x94;
inline constexpr uint8_t kValAldo3Default = 33 - 5;
inline constexpr uint8_t kRegAldo4 = 0x95;
inline constexpr uint8_t kValAldo4Default = 33 - 5;
inline constexpr uint8_t kRegBldo2 = 0x97;
inline constexpr uint8_t kValBldo2Default = 0b11110 - 2;
inline constexpr uint8_t kRegDldo1 = 0x99;
inline constexpr uint8_t kValDldo1Default = 0b11110 - 5;
inline constexpr uint8_t kBitDldo1En = 0x80;
inline constexpr uint8_t kValAdcAllEn = 0b111111;

struct BacklightRegUpdate {
    uint8_t ldo_en_value = 0;
    uint8_t dldo1_value = 0;
    bool write_dldo1_voltage = false;
};

inline BacklightRegUpdate ComputeBacklightRegUpdate(uint8_t current_ldo_en, uint8_t brightness) {
    BacklightRegUpdate out{};
    if (brightness == 0) {
        out.ldo_en_value = static_cast<uint8_t>(current_ldo_en & static_cast<uint8_t>(~kBitDldo1En));
        out.write_dldo1_voltage = false;
    } else {
        out.ldo_en_value = static_cast<uint8_t>(current_ldo_en | kBitDldo1En);
        out.dldo1_value = static_cast<uint8_t>((static_cast<unsigned>(brightness) + 641u) >> 5);
        out.write_dldo1_voltage = true;
    }
    return out;
}

struct PowerSnapshot {
    int vbat_mv = -1;
    int vbus_mv = -1;
    int vsys_mv = -1;
    float tdie_c = 0.0f;
    bool tdie_valid = false;
    int battery_pct = -1;
    bool vbus_in = false;
    bool battery_present = false;
    bool charging = false;
    bool discharging = false;
};

struct PowerBlackboxReport {
    int reset_reason = 0;
    uint8_t pwron_status = 0;
    uint8_t pwroff_status = 0;
    bool pwron_valid = false;
    bool pwroff_valid = false;
    PowerSnapshot initial{};
    uint8_t iinlim_reg = 0;
    uint8_t vindpm_reg = 0;
    uint8_t vsys_min_reg = 0;
    uint8_t pwroff_en_reg = 0;
    uint8_t dcdc_ovp_uvp_reg = 0;
    uint8_t vsys_pwroff_reg = 0;
    bool pmic_diag_valid = false;
    bool hardened_ok = false;
};

uint16_t DecodeAdc14Raw(uint8_t high_byte, uint8_t low_byte);
int DecodeAdc14Mv(uint8_t high_byte, uint8_t low_byte);
bool DecodeDieTempC(uint8_t high_byte, uint8_t low_byte, float& out_celsius);
std::string DecodePwronFlags(uint8_t pwron);
std::string DecodePwroffFlags(uint8_t pwroff);
const char* ResetReasonToString(int reset_reason_code);
bool IsAbnormalResetOrPoweroff(int reset_reason_code, uint8_t pwroff_status);

}  // namespace cores3_power

#ifdef ESP_PLATFORM

// Lightweight I2C1 bus guard shared with CoreS3AudioCodec (and stackchan).
// LockBus() is kept inline so stackchan compiles without linking cores3_board.cc.
class CoreS3I2cGuard {
public:
    explicit CoreS3I2cGuard(i2c_master_bus_handle_t i2c_bus,
                            uint32_t default_scl_hz = 400000,
                            int timeout_ms = 100,
                            cores3_i2c::I2cRecoveryConfig recovery_cfg = {});
    ~CoreS3I2cGuard();

    CoreS3I2cGuard(const CoreS3I2cGuard&) = delete;
    CoreS3I2cGuard& operator=(const CoreS3I2cGuard&) = delete;

    esp_err_t ReadReg(uint8_t addr_7bit, uint8_t reg, uint8_t* value,
                      uint32_t scl_hz = 0, bool allow_backoff = false);
    esp_err_t ReadRegs(uint8_t addr_7bit, uint8_t reg, uint8_t* buffer, size_t length,
                       uint32_t scl_hz = 0, bool allow_backoff = false);
    esp_err_t WriteReg(uint8_t addr_7bit, uint8_t reg, uint8_t value, uint32_t scl_hz = 0);
    esp_err_t WriteRegs(uint8_t addr_7bit, uint8_t reg, const uint8_t* buffer, size_t length,
                        uint32_t scl_hz = 0);
    esp_err_t TransmitReceive(uint8_t addr_7bit, const uint8_t* tx, size_t tx_len,
                              uint8_t* rx, size_t rx_len,
                              uint32_t scl_hz = 0, bool allow_backoff = false);
    esp_err_t Transmit(uint8_t addr_7bit, const uint8_t* tx, size_t tx_len, uint32_t scl_hz = 0);
    esp_err_t Probe(uint8_t addr_7bit, int timeout_ms = 50);
    esp_err_t RecoverBus(const char* reason);

    std::unique_lock<std::recursive_mutex> LockBus() {
        return std::unique_lock<std::recursive_mutex>(mutex_);
    }
    cores3_i2c::I2cGuardStats GetStats() const;
    i2c_master_bus_handle_t bus_handle() const { return i2c_bus_; }

private:
    struct DeviceSlot {
        uint8_t addr = 0;
        uint32_t scl_hz = 0;
        i2c_master_dev_handle_t handle = nullptr;
    };

    esp_err_t EnsureDeviceLocked(uint8_t addr_7bit, uint32_t scl_hz, i2c_master_dev_handle_t* out);
    void HandleResultLocked(esp_err_t err, uint8_t addr_7bit, const char* op);

    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    uint32_t default_scl_hz_ = 400000;
    int timeout_ms_ = 100;
    mutable std::recursive_mutex mutex_;
    cores3_i2c::I2cRecoveryPolicy policy_;
    std::array<DeviceSlot, 16> devices_{};
    size_t device_count_ = 0;
    int64_t last_error_log_ms_ = 0;
};

class CoreS3PowerMonitor {
public:
    static void LogBlackboxReport(const cores3_power::PowerBlackboxReport& report);

    static cores3_power::PowerBlackboxReport InitAndHarden(
        CoreS3I2cGuard* guard, uint8_t addr = cores3_power::kAxp2101Addr);

    static bool ReadSnapshot(CoreS3I2cGuard* guard, cores3_power::PowerSnapshot& out,
                             uint8_t addr = cores3_power::kAxp2101Addr);
};

class CoreS3Pmic {
public:
    CoreS3Pmic(CoreS3I2cGuard* i2c_guard, uint8_t addr = cores3_power::kAxp2101Addr);

    void SetBrightness(uint8_t brightness);
    bool IsVbusIn();
    bool IsBatteryPresent();
    bool IsCharging();
    bool IsDischarging();
    bool IsChargingDone();
    int GetBatteryLevel();
    bool GetTemperature(float& celsius);
    void PowerOff();
    const cores3_power::PowerBlackboxReport& blackbox_report() const { return blackbox_report_; }

private:
    int GetBatteryCurrentDirection();

    CoreS3I2cGuard* i2c_guard_ = nullptr;
    uint8_t addr_ = cores3_power::kAxp2101Addr;
    int last_battery_level_ = -1;
    cores3_power::PowerBlackboxReport blackbox_report_{};
};

class CoreS3Backlight : public Backlight {
public:
    explicit CoreS3Backlight(CoreS3Pmic* pmic) : pmic_(pmic) {}

    void SetBrightnessImpl(uint8_t brightness) override;

private:
    CoreS3Pmic* pmic_ = nullptr;
};

class CoreS3Aw9523 {
public:
    CoreS3Aw9523(CoreS3I2cGuard* i2c_guard, uint8_t addr = 0x58);

    void ResetAw88298();
    void ResetIli9342();

private:
    CoreS3I2cGuard* i2c_guard_ = nullptr;
    uint8_t addr_ = 0x58;
};

class CoreS3Ft6336 {
public:
    struct TouchPoint {
        int num = 0;
        int x = -1;
        int y = -1;
    };

    CoreS3Ft6336(CoreS3I2cGuard* i2c_guard, uint8_t addr = 0x38);

    void UpdateTouchPoint();
    const TouchPoint& GetTouchPoint() const { return tp_; }

private:
    CoreS3I2cGuard* i2c_guard_ = nullptr;
    uint8_t addr_ = 0x38;
    uint8_t read_buffer_[6] = {};
    TouchPoint tp_{};
};

#endif  // ESP_PLATFORM

#endif  // CORES3_BOARD_H
