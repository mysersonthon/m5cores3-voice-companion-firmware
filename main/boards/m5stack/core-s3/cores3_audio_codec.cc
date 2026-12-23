#include "cores3_audio_codec.h"

#ifdef ESP_PLATFORM

#include <driver/i2c_master.h>
#include <driver/i2s_tdm.h>
#include <esp_log.h>
#include <algorithm>
#include <array>

#define TAG "CoreS3AudioCodec"

CoreS3AudioCodec::CoreS3AudioCodec(void* i2c_master_handle, int input_sample_rate, int output_sample_rate,
    gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din,
    uint8_t aw88298_addr, uint8_t es7210_addr, bool input_reference,
    CoreS3I2cGuard* i2c_guard)
    : i2c_guard_(i2c_guard) {
    duplex_ = true; // 是否双工
    input_reference_ = input_reference; // 是否使用参考输入，实现回声消除
    input_channels_ = input_reference_ ? 2 : 1; // 输入通道数
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;
    input_gain_ = 30;

    CreateDuplexChannels(mclk, bclk, ws, dout, din);

    // Do initialize of related interface: data_if, ctrl_if and gpio_if
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = rx_handle_,
        .tx_handle = tx_handle_,
    };
    data_if_ = audio_codec_new_i2s_data(&i2s_cfg);
    assert(data_if_ != NULL);

    // Audio Output(Speaker)
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = (i2c_port_t)1,
        .addr = aw88298_addr,
        .bus_handle = i2c_master_handle,
    };
    out_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(out_ctrl_if_ != NULL);

    gpio_if_ = audio_codec_new_gpio();
    assert(gpio_if_ != NULL);

    aw88298_codec_cfg_t aw88298_cfg = {};
    aw88298_cfg.ctrl_if = out_ctrl_if_;
    aw88298_cfg.gpio_if = gpio_if_;
    aw88298_cfg.reset_pin = GPIO_NUM_NC;
    aw88298_cfg.hw_gain.pa_voltage = 5.0;
    aw88298_cfg.hw_gain.codec_dac_voltage = 3.3;
    aw88298_cfg.hw_gain.pa_gain = 1;
    {
        auto bus_lock = LockI2cBus();
        out_codec_if_ = aw88298_codec_new(&aw88298_cfg);
    }
    assert(out_codec_if_ != NULL);

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = out_codec_if_,
        .data_if = data_if_,
    };
    output_dev_ = esp_codec_dev_new(&dev_cfg);
    assert(output_dev_ != NULL);

    const float hw_gain_db = cores3_audio_policy::ComputeAw88298HwGainDb(
        aw88298_cfg.hw_gain.pa_voltage,
        aw88298_cfg.hw_gain.codec_dac_voltage,
        aw88298_cfg.hw_gain.pa_gain);
    const auto safe_curve = cores3_audio_policy::BuildCompensatedVolumeCurve(hw_gain_db);
    std::array<esp_codec_dev_vol_map_t, 5> vol_map{};
    for (size_t i = 0; i < safe_curve.size(); ++i) {
        vol_map[i].vol = safe_curve[i].vol;
        vol_map[i].db_value = safe_curve[i].db_value;
    }
    esp_codec_dev_vol_curve_t vol_curve = {
        .vol_map = vol_map.data(),
        .count = static_cast<int>(vol_map.size()),
    };
    const int curve_ret = esp_codec_dev_set_vol_curve(output_dev_, &vol_curve);
    if (curve_ret != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "esp_codec_dev_set_vol_curve failed: %d", curve_ret);
    }

    // Audio Input(Microphone)
    i2c_cfg.addr = es7210_addr;
    in_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(in_ctrl_if_ != NULL);

    es7210_codec_cfg_t es7210_cfg = {};
    es7210_cfg.ctrl_if = in_ctrl_if_;
    es7210_cfg.mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3;
    {
        auto bus_lock = LockI2cBus();
        in_codec_if_ = es7210_codec_new(&es7210_cfg);
    }
    assert(in_codec_if_ != NULL);

    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
    dev_cfg.codec_if = in_codec_if_;
    input_dev_ = esp_codec_dev_new(&dev_cfg);
    assert(input_dev_ != NULL);

    ESP_LOGI(TAG, "CoreS3AudioCodec initialized (hw_gain=%.2fdB)", hw_gain_db);
}

CoreS3AudioCodec::~CoreS3AudioCodec() {
    auto bus_lock = LockI2cBus();
    if (output_dev_ != nullptr) {
        const int ret = esp_codec_dev_close(output_dev_);
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "esp_codec_dev_close(output) failed: %d", ret);
        }
        esp_codec_dev_delete(output_dev_);
        output_dev_ = nullptr;
    }
    if (input_dev_ != nullptr) {
        const int ret = esp_codec_dev_close(input_dev_);
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "esp_codec_dev_close(input) failed: %d", ret);
        }
        esp_codec_dev_delete(input_dev_);
        input_dev_ = nullptr;
    }

    audio_codec_delete_codec_if(in_codec_if_);
    audio_codec_delete_ctrl_if(in_ctrl_if_);
    audio_codec_delete_codec_if(out_codec_if_);
    audio_codec_delete_ctrl_if(out_ctrl_if_);
    audio_codec_delete_gpio_if(gpio_if_);
    audio_codec_delete_data_if(data_if_);
}

std::unique_lock<std::recursive_mutex> CoreS3AudioCodec::LockI2cBus() {
    if (i2c_guard_ != nullptr) {
        return i2c_guard_->LockBus();
    }
    return {};
}

void CoreS3AudioCodec::ApplyAw88298SafetyConfigLocked() {
    if (output_dev_ == nullptr) {
        return;
    }
    using namespace cores3_audio_policy;
    struct RegWrite {
        uint8_t reg;
        uint16_t val;
    };
    const std::array<RegWrite, 5> kSafeRegs = {{
        {kAw88298RegBstCtrl2, kAw88298ValBstCtrl2Transparent},
        {kAw88298RegHagcCfg1, kAw88298ValHagcCfg1},
        {kAw88298RegHagcCfg2, kAw88298ValHagcCfg2},
        {kAw88298RegHagcCfg3, kAw88298ValHagcCfg3},
        {kAw88298RegSysCtrl2, kAw88298ValSysCtrl2SafeHagc},
    }};
    for (const auto& entry : kSafeRegs) {
        const int ret = esp_codec_dev_write_reg(output_dev_, entry.reg, entry.val);
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "AW88298 write reg 0x%02X=0x%04X failed: %d",
                     entry.reg, entry.val, ret);
        }
    }
}

void CoreS3AudioCodec::CreateDuplexChannels(gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din) {
    assert(input_sample_rate_ == output_sample_rate_);

    ESP_LOGI(TAG, "Audio IOs: mclk: %d, bclk: %d, ws: %d, dout: %d, din: %d", mclk, bclk, ws, dout, din);

    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM,
        .dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle_, &rx_handle_));

    // Match the four 16-bit RX slots on the shared BCLK and WS.
    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)output_sample_rate_,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_32BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_STD_SLOT_BOTH,
            .ws_width = I2S_DATA_BIT_WIDTH_32BIT,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false
        },
        .gpio_cfg = {
            .mclk = mclk,
            .bclk = bclk,
            .ws = ws,
            .dout = dout,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false
            }
        }
    };

    i2s_tdm_config_t tdm_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)input_sample_rate_,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            .bclk_div = 8,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = i2s_tdm_slot_mask_t(I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
            .ws_width = I2S_TDM_AUTO_WS_WIDTH,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = false,
            .big_endian = false,
            .bit_order_lsb = false,
            .skip_mask = false,
            .total_slot = I2S_TDM_AUTO_SLOT_NUM
        },
        .gpio_cfg = {
            .mclk = mclk,
            .bclk = bclk,
            .ws = ws,
            .dout = I2S_GPIO_UNUSED,
            .din = din,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false
            }
        }
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_tdm_mode(rx_handle_, &tdm_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_handle_));
    ESP_LOGI(TAG, "Duplex channels created");
}

void CoreS3AudioCodec::SetOutputVolume(int volume) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const int clamped = cores3_audio_policy::ClampVolume(volume);
    if (output_enabled_ && output_dev_ != nullptr) {
        auto bus_lock = LockI2cBus();
        const int target_vol = transient_muted_ ? 0 : clamped;
        const int ret = esp_codec_dev_set_out_vol(output_dev_, target_vol);
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "esp_codec_dev_set_out_vol(%d) failed: %d", target_vol, ret);
        }
    }
    AudioCodec::SetOutputVolume(clamped);
}

void CoreS3AudioCodec::EnableInput(bool enable) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (enable == input_enabled_) {
        return;
    }
    auto bus_lock = LockI2cBus();
    if (enable) {
        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16,
            .channel = 4,
            .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0),
            .sample_rate = (uint32_t)output_sample_rate_,
            .mclk_multiple = 0,
        };
        if (input_reference_) {
            fs.channel_mask |= ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1);
        }
        int ret = esp_codec_dev_open(input_dev_, &fs);
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "esp_codec_dev_open(input) failed: %d", ret);
            return;
        }
        ret = esp_codec_dev_set_in_channel_gain(input_dev_, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0), input_gain_);
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "esp_codec_dev_set_in_channel_gain failed: %d", ret);
        }
    } else {
        const int ret = esp_codec_dev_close(input_dev_);
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "esp_codec_dev_close(input) failed: %d", ret);
        }
    }
    AudioCodec::EnableInput(enable);
}

void CoreS3AudioCodec::EnableOutput(bool enable) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (enable == output_enabled_) {
        return;
    }
    if (enable) {
        // Standard I2S uses two 32-bit slots per frame for mono playback.
        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 32,
            .channel = 1,
            .channel_mask = 0,
            .sample_rate = (uint32_t)output_sample_rate_,
            .mclk_multiple = 0,
        };
        const int clamped_vol = cores3_audio_policy::ClampVolume(output_volume_);
        {
            auto bus_lock = LockI2cBus();
            const int open_ret = esp_codec_dev_open(output_dev_, &fs);
            if (open_ret != ESP_CODEC_DEV_OK) {
                ESP_LOGE(TAG, "esp_codec_dev_open(output) failed: %d", open_ret);
                return;
            }
            ApplyAw88298SafetyConfigLocked();
            const int target_vol = transient_muted_ ? 0 : clamped_vol;
            const int vol_ret = esp_codec_dev_set_out_vol(output_dev_, target_vol);
            if (vol_ret != ESP_CODEC_DEV_OK) {
                ESP_LOGW(TAG, "esp_codec_dev_set_out_vol(%d) on enable failed: %d",
                         target_vol, vol_ret);
            }
        }
        output_volume_ = clamped_vol;
        // Warm up AW88298 charge pump / boost with ~90ms of silence so the first syllable is not clipped.
        std::array<int32_t, AUDIO_CODEC_DMA_FRAME_NUM> silence{};
        const int warmup_chunks =
            std::max(1, (output_sample_rate_ * 90 / 1000) / AUDIO_CODEC_DMA_FRAME_NUM);
        for (int i = 0; i < warmup_chunks; ++i) {
            const int wret =
                esp_codec_dev_write(output_dev_, silence.data(), silence.size() * sizeof(int32_t));
            if (wret != ESP_CODEC_DEV_OK) {
                ESP_LOGW(TAG, "Warmup esp_codec_dev_write failed: %d", wret);
                break;
            }
        }
    } else {
        auto bus_lock = LockI2cBus();
        const int close_ret = esp_codec_dev_close(output_dev_);
        if (close_ret != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "esp_codec_dev_close(output) failed: %d", close_ret);
        }
    }
    AudioCodec::EnableOutput(enable);
}

void CoreS3AudioCodec::SetTransientMute(bool muted) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (transient_muted_ == muted) {
        return;
    }
    transient_muted_ = muted;
    if (output_enabled_ && output_dev_ != nullptr) {
        auto bus_lock = LockI2cBus();
        const int target_vol = muted ? 0 : cores3_audio_policy::ClampVolume(output_volume_);
        const int ret = esp_codec_dev_set_out_vol(output_dev_, target_vol);
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "SetTransientMute(%d) vol=%d failed: %d",
                     muted ? 1 : 0, target_vol, ret);
        }
    }
}

bool CoreS3AudioCodec::IsTransientMuted() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return transient_muted_;
}

bool CoreS3AudioCodec::ReadPowerTelemetry(cores3_audio_policy::Aw88298Telemetry& out) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (output_dev_ == nullptr) {
        return false;
    }
    auto bus_lock = LockI2cBus();
    int sysst = 0;
    int vdd = 0;
    int temp = 0;
    using namespace cores3_audio_policy;
    if (esp_codec_dev_read_reg(output_dev_, kAw88298RegSysSt, &sysst) != ESP_CODEC_DEV_OK ||
        esp_codec_dev_read_reg(output_dev_, kAw88298RegVdd, &vdd) != ESP_CODEC_DEV_OK ||
        esp_codec_dev_read_reg(output_dev_, kAw88298RegTemp, &temp) != ESP_CODEC_DEV_OK) {
        return false;
    }
    out = DecodeAw88298Telemetry(static_cast<uint16_t>(sysst),
                                 static_cast<uint16_t>(vdd),
                                 static_cast<uint16_t>(temp));
    return true;
}

int CoreS3AudioCodec::Read(int16_t* dest, int samples) {
    if (!input_enabled_ || dest == nullptr || samples <= 0) {
        if (dest != nullptr && samples > 0) {
            std::fill_n(dest, samples, static_cast<int16_t>(0));
        }
        return 0;
    }
    const int ret = esp_codec_dev_read(input_dev_, (void*)dest, samples * sizeof(int16_t));
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "esp_codec_dev_read failed: %d", ret);
        std::fill_n(dest, samples, static_cast<int16_t>(0));
        return 0;
    }
    return samples;
}

int CoreS3AudioCodec::Write(const int16_t* data, int samples) {
    if (!output_enabled_ || data == nullptr || samples <= 0) {
        return 0;
    }

    bool muted = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        muted = transient_muted_;
    }

    // Put soft-limited signed PCM16 in the high 16 bits without shifting a negative value.
    std::array<int32_t, AUDIO_CODEC_DMA_FRAME_NUM> output;
    int written = 0;
    while (written < samples) {
        const int count = std::min(samples - written, static_cast<int>(output.size()));
        if (muted) {
            std::fill_n(output.data(), count, 0);
        } else {
            for (int i = 0; i < count; ++i) {
                const int16_t limited = cores3_audio_policy::SoftLimitSample(data[written + i]);
                output[i] = static_cast<int32_t>(limited) * 65536;
            }
        }
        const int result = esp_codec_dev_write(output_dev_, output.data(), count * sizeof(int32_t));
        if (result != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "esp_codec_dev_write failed: %d", result);
            break;
        }
        written += count;
    }
    return written;
}

#endif  // ESP_PLATFORM
