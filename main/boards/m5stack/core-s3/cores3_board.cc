#include "cores3_board.h"

#ifdef ESP_PLATFORM
#include "application.h"
#include "config.h"
#include "cores3_audio_codec.h"
#include "cores3_display.h"
#include "cores3_sensors.h"
#include "esp_video.h"
#include "mcp_server.h"
#include "meeting_recorder.h"
#include "power_save_timer.h"
#include "wifi_board.h"

#include <driver/i2c_master.h>
#include <esp_lcd_ili9341.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstring>
#include <vector>
#endif

namespace cores3_power {

namespace {
void AppendFlag(std::string& out, const char* name) {
    if (!out.empty()) {
        out += '|';
    }
    out += name;
}
}  // namespace

uint16_t DecodeAdc14Raw(uint8_t high_byte, uint8_t low_byte) {
    return static_cast<uint16_t>(((high_byte & 0x3F) << 8) | low_byte);
}

int DecodeAdc14Mv(uint8_t high_byte, uint8_t low_byte) {
    return static_cast<int>(DecodeAdc14Raw(high_byte, low_byte));
}

bool DecodeDieTempC(uint8_t high_byte, uint8_t low_byte, float& out_celsius) {
    const uint16_t raw = DecodeAdc14Raw(high_byte, low_byte);
    const float value = 22.0f + (7274.0f - static_cast<float>(raw)) / 20.0f;
    if (raw == 0 || value < -40.0f || value > 125.0f) {
        return false;
    }
    out_celsius = value;
    return true;
}

std::string DecodePwronFlags(uint8_t pwron) {
    std::string out;
    if (pwron & 0x20) AppendFlag(out, "EN_HOLD");
    if (pwron & 0x10) AppendFlag(out, "BAT_INSERT");
    if (pwron & 0x08) AppendFlag(out, "CHG_GT_3V3");
    if (pwron & 0x04) AppendFlag(out, "VBUS_IN");
    if (pwron & 0x02) AppendFlag(out, "IRQ_LOW");
    if (pwron & 0x01) AppendFlag(out, "PWRON_KEY");
    if (out.empty()) {
        out = "NONE";
    }
    return out;
}

std::string DecodePwroffFlags(uint8_t pwroff) {
    std::string out;
    if (pwroff & 0x80) AppendFlag(out, "DIE_OTP");
    if (pwroff & 0x40) AppendFlag(out, "DCDC_OVP");
    if (pwroff & 0x20) AppendFlag(out, "DCDC_UVP");
    if (pwroff & 0x10) AppendFlag(out, "VBUS_OVP");
    if (pwroff & 0x08) AppendFlag(out, "VSYS_UVP");
    if (pwroff & 0x04) AppendFlag(out, "EN_LOW");
    if (pwroff & 0x02) AppendFlag(out, "SW_OFF");
    if (pwroff & 0x01) AppendFlag(out, "KEY_OFF");
    if (out.empty()) {
        out = "NONE";
    }
    return out;
}

const char* ResetReasonToString(int reset_reason_code) {
    switch (reset_reason_code) {
        case 0: return "UNKNOWN";
        case 1: return "POWERON";
        case 2: return "EXT";
        case 3: return "SW";
        case 4: return "PANIC";
        case 5: return "INT_WDT";
        case 6: return "TASK_WDT";
        case 7: return "WDT";
        case 8: return "DEEPSLEEP";
        case 9: return "BROWNOUT";
        case 10: return "SDIO";
        case 11: return "USB";
        case 12: return "JTAG";
        case 13: return "EFUSE";
        case 14: return "PWR_GLITCH";
        case 15: return "CPU_LOCKUP";
        default: return "OTHER";
    }
}

bool IsAbnormalResetOrPoweroff(int reset_reason_code, uint8_t pwroff_status) {
    const bool abnormal_reset =
        reset_reason_code == 4 || reset_reason_code == 5 || reset_reason_code == 6 ||
        reset_reason_code == 7 || reset_reason_code == 9 || reset_reason_code == 14;
    const bool abnormal_pwroff = (pwroff_status & 0xF8) != 0;
    return abnormal_reset || abnormal_pwroff;
}

}  // namespace cores3_power

#ifdef ESP_PLATFORM

namespace {

constexpr const char* kI2cTag = "CoreS3I2cGuard";
constexpr const char* kPowerTag = "CoreS3Power";
constexpr const char* kPeriphTag = "CoreS3Peripherals";
constexpr const char* kBoardTag = "M5StackCoreS3Board";

int64_t NowMs() {
    return esp_timer_get_time() / 1000;
}

bool ReadAdcPairMv(CoreS3I2cGuard* guard, uint8_t addr, uint8_t reg_h, uint8_t reg_l, int& out_mv) {
    uint8_t hi = 0;
    uint8_t lo = 0;
    if (guard->ReadReg(addr, reg_h, &hi) != ESP_OK ||
        guard->ReadReg(addr, reg_l, &lo) != ESP_OK) {
        return false;
    }
    out_mv = cores3_power::DecodeAdc14Mv(hi, lo);
    return true;
}

}  // namespace

// ---- CoreS3I2cGuard --------------------------------------------------------

CoreS3I2cGuard::CoreS3I2cGuard(i2c_master_bus_handle_t i2c_bus,
                               uint32_t default_scl_hz,
                               int timeout_ms,
                               cores3_i2c::I2cRecoveryConfig recovery_cfg)
    : i2c_bus_(i2c_bus),
      default_scl_hz_(default_scl_hz > 0 ? default_scl_hz : 400000),
      timeout_ms_(timeout_ms > 0 ? timeout_ms : 100),
      policy_(recovery_cfg) {}

CoreS3I2cGuard::~CoreS3I2cGuard() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    for (size_t i = 0; i < device_count_; ++i) {
        if (devices_[i].handle != nullptr) {
            i2c_master_bus_rm_device(devices_[i].handle);
            devices_[i].handle = nullptr;
        }
    }
    device_count_ = 0;
}

cores3_i2c::I2cGuardStats CoreS3I2cGuard::GetStats() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return policy_.stats();
}

esp_err_t CoreS3I2cGuard::EnsureDeviceLocked(uint8_t addr_7bit, uint32_t scl_hz,
                                             i2c_master_dev_handle_t* out) {
    if (i2c_bus_ == nullptr || out == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint32_t target_hz = (scl_hz > 0) ? scl_hz : default_scl_hz_;
    for (size_t i = 0; i < device_count_; ++i) {
        if (devices_[i].addr == addr_7bit) {
            *out = devices_[i].handle;
            return ESP_OK;
        }
    }
    if (device_count_ >= devices_.size()) {
        ESP_LOGE(kI2cTag, "I2C1 device slot table full (addr=0x%02X)", addr_7bit);
        return ESP_ERR_NO_MEM;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr_7bit,
        .scl_speed_hz = target_hz,
        .scl_wait_us = 0,
        .flags = {
            .disable_ack_check = 0,
        },
    };
    i2c_master_dev_handle_t dev_handle = nullptr;
    const esp_err_t ret = i2c_master_bus_add_device(i2c_bus_, &dev_cfg, &dev_handle);
    if (ret != ESP_OK || dev_handle == nullptr) {
        ESP_LOGW(kI2cTag, "Failed to add I2C1 device 0x%02X: %s", addr_7bit, esp_err_to_name(ret));
        return ret != ESP_OK ? ret : ESP_FAIL;
    }
    devices_[device_count_] = DeviceSlot{addr_7bit, target_hz, dev_handle};
    ++device_count_;
    *out = dev_handle;
    return ESP_OK;
}

void CoreS3I2cGuard::HandleResultLocked(esp_err_t err, uint8_t addr_7bit, const char* op) {
    if (err == ESP_OK) {
        policy_.RecordSuccess();
        return;
    }
    const int64_t now_ms = NowMs();
    const bool should_recover = policy_.RecordFailure(now_ms);
    if (now_ms - last_error_log_ms_ >= 1000) {
        last_error_log_ms_ = now_ms;
        const auto& st = policy_.stats();
        ESP_LOGW(kI2cTag, "I2C1 %s addr=0x%02X failed (%s) consec=%lu total=%lu",
                 op, addr_7bit, esp_err_to_name(err),
                 static_cast<unsigned long>(st.consecutive_failures),
                 static_cast<unsigned long>(st.total_failures));
    }
    if (should_recover && i2c_bus_ != nullptr) {
        ESP_LOGW(kI2cTag, "Throttled I2C1 bus recovery triggered after addr=0x%02X %s failures",
                 addr_7bit, op);
        const esp_err_t reset_ret = i2c_master_bus_reset(i2c_bus_);
        policy_.MarkRecovered(now_ms);
        if (reset_ret != ESP_OK) {
            ESP_LOGW(kI2cTag, "i2c_master_bus_reset returned %s", esp_err_to_name(reset_ret));
        }
    }
}

esp_err_t CoreS3I2cGuard::ReadReg(uint8_t addr_7bit, uint8_t reg, uint8_t* value,
                                  uint32_t scl_hz, bool allow_backoff) {
    return ReadRegs(addr_7bit, reg, value, 1, scl_hz, allow_backoff);
}

esp_err_t CoreS3I2cGuard::ReadRegs(uint8_t addr_7bit, uint8_t reg, uint8_t* buffer, size_t length,
                                   uint32_t scl_hz, bool allow_backoff) {
    if (buffer == nullptr || length == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return TransmitReceive(addr_7bit, &reg, 1, buffer, length, scl_hz, allow_backoff);
}

esp_err_t CoreS3I2cGuard::WriteReg(uint8_t addr_7bit, uint8_t reg, uint8_t value, uint32_t scl_hz) {
    uint8_t frame[2] = {reg, value};
    return Transmit(addr_7bit, frame, sizeof(frame), scl_hz);
}

esp_err_t CoreS3I2cGuard::WriteRegs(uint8_t addr_7bit, uint8_t reg, const uint8_t* buffer,
                                    size_t length, uint32_t scl_hz) {
    if (length > 0 && buffer == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t stack_buf[64];
    if (length + 1 <= sizeof(stack_buf)) {
        stack_buf[0] = reg;
        if (length > 0) {
            std::memcpy(stack_buf + 1, buffer, length);
        }
        return Transmit(addr_7bit, stack_buf, length + 1, scl_hz);
    }
    std::vector<uint8_t> heap_buf(length + 1);
    heap_buf[0] = reg;
    std::memcpy(heap_buf.data() + 1, buffer, length);
    return Transmit(addr_7bit, heap_buf.data(), heap_buf.size(), scl_hz);
}

esp_err_t CoreS3I2cGuard::TransmitReceive(uint8_t addr_7bit, const uint8_t* tx, size_t tx_len,
                                          uint8_t* rx, size_t rx_len,
                                          uint32_t scl_hz, bool allow_backoff) {
    if (tx == nullptr || tx_len == 0 || rx == nullptr || rx_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (allow_backoff && policy_.ShouldBackoff(NowMs())) {
        return ESP_ERR_INVALID_STATE;
    }
    i2c_master_dev_handle_t dev = nullptr;
    esp_err_t ret = EnsureDeviceLocked(addr_7bit, scl_hz, &dev);
    if (ret != ESP_OK) {
        HandleResultLocked(ret, addr_7bit, "add_dev");
        return ret;
    }
    ret = i2c_master_transmit_receive(dev, tx, tx_len, rx, rx_len, timeout_ms_);
    HandleResultLocked(ret, addr_7bit, "rx");
    return ret;
}

esp_err_t CoreS3I2cGuard::Transmit(uint8_t addr_7bit, const uint8_t* tx, size_t tx_len,
                                   uint32_t scl_hz) {
    if (tx == nullptr || tx_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    i2c_master_dev_handle_t dev = nullptr;
    esp_err_t ret = EnsureDeviceLocked(addr_7bit, scl_hz, &dev);
    if (ret != ESP_OK) {
        HandleResultLocked(ret, addr_7bit, "add_dev");
        return ret;
    }
    ret = i2c_master_transmit(dev, tx, tx_len, timeout_ms_);
    HandleResultLocked(ret, addr_7bit, "tx");
    return ret;
}

esp_err_t CoreS3I2cGuard::Probe(uint8_t addr_7bit, int timeout_ms) {
    if (i2c_bus_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return i2c_master_probe(i2c_bus_, addr_7bit, timeout_ms);
}

esp_err_t CoreS3I2cGuard::RecoverBus(const char* reason) {
    if (i2c_bus_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const int64_t now_ms = NowMs();
    if (policy_.ShouldThrottleRecovery(now_ms)) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGW(kI2cTag, "Recovering I2C1 bus: %s", reason ? reason : "unspecified");
    const esp_err_t ret = i2c_master_bus_reset(i2c_bus_);
    policy_.MarkRecovered(now_ms);
    return ret;
}

// ---- CoreS3PowerMonitor ----------------------------------------------------

cores3_power::PowerBlackboxReport CoreS3PowerMonitor::InitAndHarden(CoreS3I2cGuard* guard,
                                                                   uint8_t addr) {
    using namespace cores3_power;
    PowerBlackboxReport report{};
    report.reset_reason = static_cast<int>(esp_reset_reason());
    if (guard == nullptr) {
        ESP_LOGE(kPowerTag, "CoreS3I2cGuard is null during PMIC init");
        return report;
    }

    // Step 1: Read latched boot/shutdown blackbox status & PMIC protection config before changes.
    report.pwron_valid = (guard->ReadReg(addr, kRegPwronStatus, &report.pwron_status) == ESP_OK);
    report.pwroff_valid = (guard->ReadReg(addr, kRegPwroffStatus, &report.pwroff_status) == ESP_OK);
    report.pmic_diag_valid =
        (guard->ReadReg(addr, kRegPwroffEn, &report.pwroff_en_reg) == ESP_OK) &&
        (guard->ReadReg(addr, kRegDcdcOvpUvpCtl, &report.dcdc_ovp_uvp_reg) == ESP_OK) &&
        (guard->ReadReg(addr, kRegVsysPwroff, &report.vsys_pwroff_reg) == ESP_OK);

    // Step 2: Harden input current/voltage limits (1500mA IINLIM, 4.04V VINDPM);
    // do not override 0x14 (VSYS_MIN) so AXP2101 keeps chip default without DCDC_OVP trip.
    bool write_ok = true;
    write_ok &= (guard->WriteReg(addr, kRegIinlim, kValIinlim1500mA) == ESP_OK);
    write_ok &= (guard->WriteReg(addr, kRegVindpm, kValVindpm4V04) == ESP_OK);

    // Step 3: Preserve exact CoreS3 rail and ADC configuration.
    uint8_t reg90 = 0;
    if (guard->ReadReg(addr, kRegAldoEn, &reg90) == ESP_OK) {
        reg90 |= kValAldoEnMask;
        write_ok &= (guard->WriteReg(addr, kRegAldoEn, reg90) == ESP_OK);
    } else {
        write_ok = false;
    }
    write_ok &= (guard->WriteReg(addr, kRegDldo1, kValDldo1Default) == ESP_OK);
    write_ok &= (guard->WriteReg(addr, kRegBldo2, kValBldo2Default) == ESP_OK);
    write_ok &= (guard->WriteReg(addr, kRegChargeLed, kValChargeLedDefault) == ESP_OK);
    write_ok &= (guard->WriteReg(addr, kRegAdcEn, kValAdcAllEn) == ESP_OK);
    write_ok &= (guard->WriteReg(addr, kRegAldoEn, kValAldoEnAll) == ESP_OK);
    write_ok &= (guard->WriteReg(addr, kRegAldo3, kValAldo3Default) == ESP_OK);
    write_ok &= (guard->WriteReg(addr, kRegAldo4, kValAldo4Default) == ESP_OK);

    // Verify hardened registers and read back preserved 0x14 chip default.
    const bool rb_ok =
        (guard->ReadReg(addr, kRegIinlim, &report.iinlim_reg) == ESP_OK) &&
        (guard->ReadReg(addr, kRegVindpm, &report.vindpm_reg) == ESP_OK) &&
        (guard->ReadReg(addr, kRegVsysMin, &report.vsys_min_reg) == ESP_OK);
    report.hardened_ok = write_ok && rb_ok &&
                         (report.iinlim_reg == kValIinlim1500mA) &&
                         (report.vindpm_reg == kValVindpm4V04);

    // Give freshly enabled ADC channels a brief window to latch initial samples.
    vTaskDelay(pdMS_TO_TICKS(15));
    ReadSnapshot(guard, report.initial, addr);
    LogBlackboxReport(report);
    return report;
}

void CoreS3PowerMonitor::LogBlackboxReport(const cores3_power::PowerBlackboxReport& report) {
    using namespace cores3_power;
    const std::string pwron_str =
        report.pwron_valid ? DecodePwronFlags(report.pwron_status) : "READ_ERR";
    const std::string pwroff_str =
        report.pwroff_valid ? DecodePwroffFlags(report.pwroff_status) : "READ_ERR";

    if (IsAbnormalResetOrPoweroff(report.reset_reason, report.pwroff_status)) {
        ESP_LOGW(kPowerTag,
                 "BOOT BLACKBOX [ABNORMAL] reset=%s(%d) PWRON=0x%02X(%s) PWROFF=0x%02X(%s) "
                 "VBAT=%dmV VBUS=%dmV VSYS=%dmV TDIE=%.1fC(ok=%d)",
                 ResetReasonToString(report.reset_reason), report.reset_reason,
                 report.pwron_status, pwron_str.c_str(),
                 report.pwroff_status, pwroff_str.c_str(),
                 report.initial.vbat_mv, report.initial.vbus_mv, report.initial.vsys_mv,
                 report.initial.tdie_c, report.initial.tdie_valid ? 1 : 0);
    } else {
        ESP_LOGI(kPowerTag,
                 "BOOT BLACKBOX reset=%s(%d) PWRON=0x%02X(%s) PWROFF=0x%02X(%s) "
                 "VBAT=%dmV VBUS=%dmV VSYS=%dmV TDIE=%.1fC(ok=%d)",
                 ResetReasonToString(report.reset_reason), report.reset_reason,
                 report.pwron_status, pwron_str.c_str(),
                 report.pwroff_status, pwroff_str.c_str(),
                 report.initial.vbat_mv, report.initial.vbus_mv, report.initial.vsys_mv,
                 report.initial.tdie_c, report.initial.tdie_valid ? 1 : 0);
    }
    ESP_LOGI(kPowerTag,
             "AXP2101 power hardening ok=%d (0x16=0x%02X/1500mA, 0x15=0x%02X/4.04V, 0x14=0x%02X/default) "
             "PWROFF_EN(0x22)=0x%02X DCDC_OVP_UVP(0x23)=0x%02X VSYS_PWROFF(0x24)=0x%02X(ok=%d)",
             report.hardened_ok ? 1 : 0,
             report.iinlim_reg, report.vindpm_reg, report.vsys_min_reg,
             report.pwroff_en_reg, report.dcdc_ovp_uvp_reg, report.vsys_pwroff_reg,
             report.pmic_diag_valid ? 1 : 0);
}

bool CoreS3PowerMonitor::ReadSnapshot(CoreS3I2cGuard* guard, cores3_power::PowerSnapshot& out,
                                      uint8_t addr) {
    using namespace cores3_power;
    if (guard == nullptr) {
        return false;
    }
    bool any_ok = false;
    any_ok |= ReadAdcPairMv(guard, addr, kRegVbatH, kRegVbatL, out.vbat_mv);
    any_ok |= ReadAdcPairMv(guard, addr, kRegVbusH, kRegVbusL, out.vbus_mv);
    any_ok |= ReadAdcPairMv(guard, addr, kRegVsysH, kRegVsysL, out.vsys_mv);

    uint8_t th = 0;
    uint8_t tl = 0;
    if (guard->ReadReg(addr, kRegTdieH, &th) == ESP_OK &&
        guard->ReadReg(addr, kRegTdieL, &tl) == ESP_OK) {
        out.tdie_valid = DecodeDieTempC(th, tl, out.tdie_c);
        any_ok = true;
    } else {
        out.tdie_valid = false;
    }

    uint8_t pct = 0;
    if (guard->ReadReg(addr, kRegBatPct, &pct) == ESP_OK) {
        out.battery_pct = static_cast<int>(pct);
        any_ok = true;
    }

    uint8_t sys0 = 0;
    if (guard->ReadReg(addr, kRegSysStatus0, &sys0) == ESP_OK) {
        out.vbus_in = (sys0 & 0x20) != 0;
        out.battery_present = (sys0 & 0x08) != 0;
        any_ok = true;
    }

    uint8_t sys1 = 0;
    if (guard->ReadReg(addr, kRegSysStatus1, &sys1) == ESP_OK) {
        const int dir = (sys1 & 0b01100000) >> 5;
        out.charging = (dir == 1);
        out.discharging = (dir == 2);
        any_ok = true;
    }
    return any_ok;
}

// ---- Board peripherals (PMIC / Backlight / AW9523 / FT6336) ----------------

CoreS3Pmic::CoreS3Pmic(CoreS3I2cGuard* i2c_guard, uint8_t addr)
    : i2c_guard_(i2c_guard), addr_(addr) {
    blackbox_report_ = CoreS3PowerMonitor::InitAndHarden(i2c_guard_, addr_);
}

void CoreS3Pmic::SetBrightness(uint8_t brightness) {
    if (i2c_guard_ == nullptr) {
        return;
    }
    uint8_t ldo_en = cores3_power::kValAldoEnAll;
    if (i2c_guard_->ReadReg(addr_, cores3_power::kRegAldoEn, &ldo_en) != ESP_OK) {
        ldo_en = cores3_power::kValAldoEnAll;
    }
    const auto update = cores3_power::ComputeBacklightRegUpdate(ldo_en, brightness);
    if (update.write_dldo1_voltage) {
        i2c_guard_->WriteReg(addr_, cores3_power::kRegDldo1, update.dldo1_value);
    }
    if (update.ldo_en_value != ldo_en) {
        i2c_guard_->WriteReg(addr_, cores3_power::kRegAldoEn, update.ldo_en_value);
    }
}

bool CoreS3Pmic::IsVbusIn() {
    uint8_t val = 0;
    if (i2c_guard_ == nullptr ||
        i2c_guard_->ReadReg(addr_, cores3_power::kRegSysStatus0, &val) != ESP_OK) {
        return false;
    }
    return (val & 0x20) != 0;
}

bool CoreS3Pmic::IsBatteryPresent() {
    uint8_t val = 0;
    if (i2c_guard_ == nullptr ||
        i2c_guard_->ReadReg(addr_, cores3_power::kRegSysStatus0, &val) != ESP_OK) {
        return false;
    }
    return (val & 0x08) != 0;
}

bool CoreS3Pmic::IsCharging() {
    return GetBatteryCurrentDirection() == 1;
}

bool CoreS3Pmic::IsDischarging() {
    return GetBatteryCurrentDirection() == 2;
}

bool CoreS3Pmic::IsChargingDone() {
    uint8_t val = 0;
    if (i2c_guard_ == nullptr ||
        i2c_guard_->ReadReg(addr_, cores3_power::kRegSysStatus1, &val) != ESP_OK) {
        return false;
    }
    return (val & 0b00000111) == 0b00000100;
}

int CoreS3Pmic::GetBatteryLevel() {
    uint8_t val = 0;
    if (i2c_guard_ == nullptr ||
        i2c_guard_->ReadReg(addr_, cores3_power::kRegBatPct, &val) != ESP_OK) {
        return last_battery_level_;
    }
    last_battery_level_ = static_cast<int>(val);
    return last_battery_level_;
}

bool CoreS3Pmic::GetTemperature(float& celsius) {
    if (i2c_guard_ == nullptr) {
        return false;
    }
    uint8_t high = 0;
    uint8_t low = 0;
    if (i2c_guard_->ReadReg(addr_, cores3_power::kRegTdieH, &high) != ESP_OK ||
        i2c_guard_->ReadReg(addr_, cores3_power::kRegTdieL, &low) != ESP_OK) {
        return false;
    }
    return cores3_power::DecodeDieTempC(high, low, celsius);
}

void CoreS3Pmic::PowerOff() {
    if (i2c_guard_ == nullptr) {
        return;
    }
    uint8_t val = 0;
    if (i2c_guard_->ReadReg(addr_, cores3_power::kRegPowerOffCtl, &val) == ESP_OK) {
        i2c_guard_->WriteReg(addr_, cores3_power::kRegPowerOffCtl, val | 0x01);
    }
}

int CoreS3Pmic::GetBatteryCurrentDirection() {
    uint8_t val = 0;
    if (i2c_guard_ == nullptr ||
        i2c_guard_->ReadReg(addr_, cores3_power::kRegSysStatus1, &val) != ESP_OK) {
        return 0;
    }
    return (val & 0b01100000) >> 5;
}

void CoreS3Backlight::SetBrightnessImpl(uint8_t brightness) {
    (void)brightness;
    if (pmic_ != nullptr) {
        pmic_->SetBrightness(target_brightness_);
    }
    brightness_ = target_brightness_;
}

CoreS3Aw9523::CoreS3Aw9523(CoreS3I2cGuard* i2c_guard, uint8_t addr)
    : i2c_guard_(i2c_guard), addr_(addr) {
    if (i2c_guard_ == nullptr) {
        return;
    }
    i2c_guard_->WriteReg(addr_, 0x02, 0b00000111);  // P0
    i2c_guard_->WriteReg(addr_, 0x03, 0b10001111);  // P1
    i2c_guard_->WriteReg(addr_, 0x04, 0b00011000);  // CONFIG_P0
    i2c_guard_->WriteReg(addr_, 0x05, 0b00001100);  // CONFIG_P1
    i2c_guard_->WriteReg(addr_, 0x11, 0b00010000);  // GCR P0 Push-Pull
    i2c_guard_->WriteReg(addr_, 0x12, 0b11111111);  // LEDMODE_P0
    i2c_guard_->WriteReg(addr_, 0x13, 0b11111111);  // LEDMODE_P1
}

void CoreS3Aw9523::ResetAw88298() {
    ESP_LOGI(kPeriphTag, "Reset AW88298");
    if (i2c_guard_ == nullptr) {
        return;
    }
    i2c_guard_->WriteReg(addr_, 0x02, 0b00000011);
    vTaskDelay(pdMS_TO_TICKS(10));
    i2c_guard_->WriteReg(addr_, 0x02, 0b00000111);
    vTaskDelay(pdMS_TO_TICKS(50));
}

void CoreS3Aw9523::ResetIli9342() {
    ESP_LOGI(kPeriphTag, "Reset ILI9342");
    if (i2c_guard_ == nullptr) {
        return;
    }
    i2c_guard_->WriteReg(addr_, 0x03, 0b10000001);
    vTaskDelay(pdMS_TO_TICKS(20));
    i2c_guard_->WriteReg(addr_, 0x03, 0b10000011);
    vTaskDelay(pdMS_TO_TICKS(10));
}

CoreS3Ft6336::CoreS3Ft6336(CoreS3I2cGuard* i2c_guard, uint8_t addr)
    : i2c_guard_(i2c_guard), addr_(addr) {
    uint8_t chip_id = 0;
    if (i2c_guard_ != nullptr && i2c_guard_->ReadReg(addr_, 0xA3, &chip_id) == ESP_OK) {
        ESP_LOGI(kPeriphTag, "FT6336 chip ID: 0x%02X", chip_id);
    } else {
        ESP_LOGW(kPeriphTag, "FT6336 chip ID read failed (non-fatal)");
    }
}

void CoreS3Ft6336::UpdateTouchPoint() {
    if (i2c_guard_ == nullptr ||
        i2c_guard_->ReadRegs(addr_, 0x02, read_buffer_, sizeof(read_buffer_), 0, true) != ESP_OK) {
        tp_.num = 0;
        tp_.x = -1;
        tp_.y = -1;
        return;
    }
    tp_.num = read_buffer_[0] & 0x0F;
    tp_.x = ((read_buffer_[1] & 0x0F) << 8) | read_buffer_[2];
    tp_.y = ((read_buffer_[3] & 0x0F) << 8) | read_buffer_[4];
}

// ---- M5StackCoreS3Board ----------------------------------------------------

class M5StackCoreS3Board : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    CoreS3I2cGuard* i2c_guard_ = nullptr;
    CoreS3Pmic* pmic_ = nullptr;
    CoreS3Aw9523* aw9523_ = nullptr;
    CoreS3OttoDisplay* display_ = nullptr;
    EspVideo* camera_ = nullptr;
    PowerSaveTimer* power_save_timer_ = nullptr;
    CoreS3SensorHub* sensor_hub_ = nullptr;
    CoreS3AudioCodec* audio_codec_ = nullptr;

    void InitializePowerSaveTimer() {
        power_save_timer_ = new PowerSaveTimer(-1, 60, 300);
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(10);
        });
        power_save_timer_->OnExitSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(false);
            GetBacklight()->RestoreBrightness();
        });
        power_save_timer_->OnShutdownRequest([this]() {
            const auto state = Application::GetInstance().GetDeviceState();
            if (MeetingRecorder::GetInstance().IsActive() ||
                MeetingRecorder::GetInstance().IsPendingStart() ||
                (state != kDeviceStateIdle && state != kDeviceStateUnknown &&
                 state != kDeviceStateWifiConfiguring)) {
                power_save_timer_->WakeUp();
                return;
            }
            pmic_->PowerOff();
        });
        power_save_timer_->SetEnabled(true);
    }

    void InitializeI2c() {
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = (i2c_port_t)1,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        const esp_err_t ret = i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_);
        if (ret != ESP_OK || i2c_bus_ == nullptr) {
            ESP_LOGE(kBoardTag, "i2c_new_master_bus(I2C1) failed: %s", esp_err_to_name(ret));
            return;
        }
        i2c_guard_ = new CoreS3I2cGuard(i2c_bus_);
    }

    void I2cDetect() {
        if (i2c_bus_ == nullptr) {
            return;
        }
        printf("     0  1  2  3  4  5  6  7  8  9  a  b  c  d  e  f\r\n");
        for (int i = 0; i < 128; i += 16) {
            printf("%02x: ", i);
            for (int j = 0; j < 16; j++) {
                fflush(stdout);
                const uint8_t address = static_cast<uint8_t>(i + j);
                const esp_err_t ret = (i2c_guard_ != nullptr)
                    ? i2c_guard_->Probe(address, pdMS_TO_TICKS(200))
                    : i2c_master_probe(i2c_bus_, address, pdMS_TO_TICKS(200));
                if (ret == ESP_OK) {
                    printf("%02x ", address);
                } else if (ret == ESP_ERR_TIMEOUT) {
                    printf("UU ");
                } else {
                    printf("-- ");
                }
            }
            printf("\r\n");
        }
    }

    void InitializeAxp2101() {
        ESP_LOGI(kBoardTag, "Init AXP2101");
        pmic_ = new CoreS3Pmic(i2c_guard_, cores3_power::kAxp2101Addr);
    }

    void InitializeAw9523() {
        ESP_LOGI(kBoardTag, "Init AW9523");
        aw9523_ = new CoreS3Aw9523(i2c_guard_, 0x58);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = GPIO_NUM_37;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = GPIO_NUM_36;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        const esp_err_t ret = spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO);
        if (ret != ESP_OK) {
            ESP_LOGE(kBoardTag, "spi_bus_initialize(SPI3) failed: %s", esp_err_to_name(ret));
        }
    }

    void InitializeIli9342Display() {
        ESP_LOGI(kBoardTag, "Init ILI9342");

        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = GPIO_NUM_3;
        io_config.dc_gpio_num = GPIO_NUM_35;
        io_config.spi_mode = 2;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        const esp_err_t io_ret = esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io);
        if (io_ret != ESP_OK || panel_io == nullptr) {
            ESP_LOGE(kBoardTag, "esp_lcd_new_panel_io_spi failed: %s", esp_err_to_name(io_ret));
            return;
        }

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR;
        panel_config.bits_per_pixel = 16;
        const esp_err_t panel_ret = esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel);
        if (panel_ret != ESP_OK || panel == nullptr) {
            ESP_LOGE(kBoardTag, "esp_lcd_new_panel_ili9341 failed: %s", esp_err_to_name(panel_ret));
            return;
        }

        esp_lcd_panel_reset(panel);
        if (aw9523_ != nullptr) {
            aw9523_->ResetIli9342();
        }

        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, true);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);

        display_ = new CoreS3OttoDisplay(
            panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
            DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
            DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeCamera() {
        static esp_cam_ctlr_dvp_pin_config_t dvp_pin_config = {
            .data_width = CAM_CTLR_DATA_WIDTH_8,
            .data_io = {
                [0] = CAMERA_PIN_D0,
                [1] = CAMERA_PIN_D1,
                [2] = CAMERA_PIN_D2,
                [3] = CAMERA_PIN_D3,
                [4] = CAMERA_PIN_D4,
                [5] = CAMERA_PIN_D5,
                [6] = CAMERA_PIN_D6,
                [7] = CAMERA_PIN_D7,
            },
            .vsync_io = CAMERA_PIN_VSYNC,
            .de_io = CAMERA_PIN_HREF,
            .pclk_io = CAMERA_PIN_PCLK,
            .xclk_io = CAMERA_PIN_XCLK,
        };

        esp_video_init_sccb_config_t sccb_config = {
            .init_sccb = false,
            .i2c_handle = i2c_bus_,
            .freq = 100000,
        };

        esp_video_init_dvp_config_t dvp_config = {
            .sccb_config = sccb_config,
            .reset_pin = CAMERA_PIN_RESET,
            .pwdn_pin = CAMERA_PIN_PWDN,
            .dvp_pin = dvp_pin_config,
            .xclk_freq = XCLK_FREQ_HZ,
        };

        esp_video_init_config_t video_config = {
            .dvp = &dvp_config,
        };

        camera_ = new EspVideo(video_config);
    }

    void InitializeSensorHub() {
        sensor_hub_ = new CoreS3SensorHub();
        sensor_hub_->Start({
            .i2c_guard = i2c_guard_,
            .display = display_,
            .backlight = GetBacklight(),
            .power_save_timer = power_save_timer_,
            .get_audio_codec = [this]() { return audio_codec_; },
            .on_enter_wifi_config = [this]() { EnterWifiConfigMode(); },
        });
    }

    void InitializeTools() {
        const std::string supported_themes =
            (display_ != nullptr) ? display_->GetSupportedThemesCsv() : "tinted,white,cyan";
        const std::string description =
            "Set the M5CoreS3 pet face color theme (supported: " + supported_themes +
            "; default 'tinted' for emotion-tinted colors, 'white', or 'cyan').";
        McpServer::GetInstance().AddTool(
            "self.screen.set_skin",
            description,
            PropertyList({Property("skin", kPropertyTypeString)}),
            [this](const PropertyList& properties) -> ToolResult {
                const std::string& skin = properties["skin"].value<std::string>();
                if (display_ == nullptr || !display_->SetThemeName(skin, true)) {
                    const std::string valid_csv =
                        (display_ != nullptr) ? display_->GetSupportedThemesCsv()
                                              : "tinted,white,cyan";
                    return std::unexpected("Invalid skin; expected one of: " + valid_csv);
                }
                return std::string("Skin set to ") + display_->GetThemeName();
            });
    }

public:
    M5StackCoreS3Board() {
        InitializePowerSaveTimer();
        InitializeI2c();
        InitializeAxp2101();
        InitializeAw9523();
        I2cDetect();
        InitializeSpi();
        InitializeIli9342Display();
        InitializeCamera();
        InitializeSensorHub();
        InitializeTools();
        GetBacklight()->RestoreBrightness();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static CoreS3AudioCodec audio_codec(
            i2c_bus_,
            AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_AW88298_ADDR,
            AUDIO_CODEC_ES7210_ADDR,
            AUDIO_INPUT_REFERENCE,
            i2c_guard_);
        audio_codec_ = &audio_codec;
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Camera* GetCamera() override {
        return camera_;
    }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        static bool blackbox_logged_after_boot = false;
        if (!blackbox_logged_after_boot && pmic_ != nullptr) {
            blackbox_logged_after_boot = true;
            CoreS3PowerMonitor::LogBlackboxReport(pmic_->blackbox_report());
        }
        static int last_discharging = -1;
        charging = pmic_->IsCharging();
        discharging = pmic_->IsDischarging();
        if (discharging != last_discharging) {
            power_save_timer_->SetEnabled(discharging);
            last_discharging = discharging;
        }
        level = pmic_->GetBatteryLevel();
        return true;
    }

    virtual bool IsVbusIn() override {
        return pmic_->IsVbusIn();
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        // Never allow WIFI_PS_MAX_MODEM on CoreS3: it drops AP beacons (red offline badge)
        // and stalls wake connections. On idle (LOW_POWER), map unconditionally to BALANCED
        // (WIFI_PS_MIN_MODEM) regardless of USB VBUS so plugged-in idle stops overheating.
        PowerSaveLevel effective = level;
        if (effective == PowerSaveLevel::LOW_POWER) {
            effective = PowerSaveLevel::BALANCED;
        }
        WifiBoard::SetPowerSaveLevel(effective);
    }

    virtual Backlight* GetBacklight() override {
        static CoreS3Backlight backlight(pmic_);
        return &backlight;
    }
};

DECLARE_BOARD(M5StackCoreS3Board);

#endif  // ESP_PLATFORM
