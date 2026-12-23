#include "audio_service.h"
#include "turn_cue_table.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <algorithm>
#include <cstring>

#define RATE_CVT_CFG(_src_rate, _dest_rate, _channel)                                        \
    (esp_ae_rate_cvt_cfg_t) {                                                                \
        .src_rate = (uint32_t)(_src_rate), .dest_rate = (uint32_t)(_dest_rate),              \
        .channel = (uint8_t)(_channel), .bits_per_sample = ESP_AUDIO_BIT16, .complexity = 2, \
        .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,                                        \
    }

#define OPUS_DEC_CFG(_sample_rate, _frame_duration_ms)                                     \
    (esp_opus_dec_cfg_t) {                                                                 \
        .sample_rate = (uint32_t)(_sample_rate), .channel = ESP_AUDIO_MONO,                \
        .frame_duration =                                                                  \
            (esp_opus_dec_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(_frame_duration_ms), \
        .self_delimited = false,                                                           \
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
#include "engines/afe_audio_engine.h"
#else
#include "engines/lite_audio_engine.h"
#endif

#define TAG "AudioService"

namespace {
constexpr EventBits_t kAudioInputActiveBits = AS_EVENT_AUDIO_TESTING_RUNNING |
                                              AS_EVENT_WAKE_WORD_RUNNING |
                                              AS_EVENT_AUDIO_PROCESSOR_RUNNING |
                                              AS_EVENT_MEETING_RECORDING;
}  // namespace

AudioService::AudioService() { event_group_ = xEventGroupCreate(); }

AudioService::~AudioService() {
    if (opus_codec_task_stack_ != nullptr) {
        heap_caps_free(opus_codec_task_stack_);
        opus_codec_task_stack_ = nullptr;
    }
    if (opus_codec_task_buffer_ != nullptr) {
        heap_caps_free(opus_codec_task_buffer_);
        opus_codec_task_buffer_ = nullptr;
    }
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
    if (opus_encoder_ != nullptr) {
        esp_opus_enc_close(opus_encoder_);
    }
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
    }
    if (input_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(input_resampler_);
    }
    if (output_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(output_resampler_);
    }
}

void AudioService::Initialize(AudioCodec* codec) {
    codec_ = codec;
    codec_->Start();

    esp_opus_dec_cfg_t opus_dec_cfg =
        OPUS_DEC_CFG(codec->output_sample_rate(), OPUS_FRAME_DURATION_MS);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
    } else {
        decoder_sample_rate_ = codec->output_sample_rate();
        decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        decoder_frame_size_ = decoder_sample_rate_ / 1000 * OPUS_FRAME_DURATION_MS;
    }
    if (!ConfigureOpusEncoder(false)) {
        ESP_LOGE(TAG, "Failed to create audio encoder");
    }

    if (codec->input_sample_rate() != 16000) {
        esp_ae_rate_cvt_cfg_t input_resampler_cfg = RATE_CVT_CFG(
            codec->input_sample_rate(), ESP_AUDIO_SAMPLE_RATE_16K, codec->input_channels());
        auto resampler_ret = esp_ae_rate_cvt_open(&input_resampler_cfg, &input_resampler_);
        if (input_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create input resampler, error code: %d", resampler_ret);
        }
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
    audio_engine_ = std::make_unique<AfeAudioEngine>();
#else
    audio_engine_ = std::make_unique<LiteAudioEngine>();
#endif
    audio_engine_->OnOutput([this](std::vector<int16_t>&& data) {
        PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(data));
    });
    audio_engine_->OnVadStateChange([this](bool speaking) {
        voice_detected_ = speaking;
        if (callbacks_.on_vad_change) {
            callbacks_.on_vad_change(speaking);
        }
    });
    audio_engine_->OnWakeWordDetected([this](const std::string& wake_word) {
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
        if (callbacks_.on_wake_word_detected) {
            callbacks_.on_wake_word_detected(wake_word);
        }
    });

    esp_timer_create_args_t audio_power_timer_args = {
        .callback =
            [](void* arg) {
                AudioService* audio_service = (AudioService*)arg;
                audio_service->CheckAndUpdateAudioPowerState();
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "audio_power_timer",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&audio_power_timer_args, &audio_power_timer_);
}

void AudioService::Start() {
    service_stopped_.store(false);
    xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
                                           AS_EVENT_AUDIO_PROCESSOR_RUNNING |
                                           AS_EVENT_MEETING_RECORDING |
                                           AS_EVENT_AUDIO_INPUT_STOP_REQUEST);

    esp_timer_start_periodic(audio_power_timer_, 1000000);

#if CONFIG_USE_AUDIO_PROCESSOR
    /* Start the audio input task */
    xTaskCreatePinnedToCore(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioInputTask();
            vTaskDelete(NULL);
        },
        "audio_input", 2048 * 4, this, 8, &audio_input_task_handle_, 0);

    /* Start the audio output task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioOutputTask();
            vTaskDelete(NULL);
        },
        "audio_output", 2048 * 2, this, 4, &audio_output_task_handle_);
#else
    /* Start the audio input task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioInputTask();
            vTaskDelete(NULL);
        },
        "audio_input", 2048 * 2, this, 8, &audio_input_task_handle_);

    /* Start the audio output task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioOutputTask();
            vTaskDelete(NULL);
        },
        "audio_output", 2048, this, 4, &audio_output_task_handle_);
#endif

    /* Start the opus codec task (priority 5 > audio_output 4 to prevent playback starvation) */
    opus_codec_task_handle_ = nullptr;
    if (opus_codec_task_stack_ == nullptr) {
        opus_codec_task_stack_ = static_cast<StackType_t*>(
            heap_caps_malloc(kOpusCodecTaskStackSize, MALLOC_CAP_SPIRAM));
    }
    if (opus_codec_task_buffer_ == nullptr) {
        opus_codec_task_buffer_ =
            static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
    }
    if (opus_codec_task_stack_ != nullptr && opus_codec_task_buffer_ != nullptr) {
        opus_codec_task_handle_ = xTaskCreateStatic(
            [](void* arg) {
                AudioService* audio_service = (AudioService*)arg;
                audio_service->OpusCodecTask();
                audio_service->opus_codec_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "opus_codec", kOpusCodecTaskStackSize, this, 5,
            opus_codec_task_stack_, opus_codec_task_buffer_);
        if (opus_codec_task_handle_ != nullptr) {
            ESP_LOGI(TAG, "Opus codec task stack allocated in PSRAM (%u bytes)",
                     static_cast<unsigned>(kOpusCodecTaskStackSize));
        } else {
            ESP_LOGW(TAG, "xTaskCreateStatic failed for opus_codec, falling back to internal SRAM");
        }
    } else {
        ESP_LOGW(TAG, "PSRAM stack alloc failed for opus_codec, falling back to internal SRAM");
    }

    if (opus_codec_task_handle_ == nullptr) {
        if (opus_codec_task_stack_ != nullptr) {
            heap_caps_free(opus_codec_task_stack_);
            opus_codec_task_stack_ = nullptr;
        }
        if (opus_codec_task_buffer_ != nullptr) {
            heap_caps_free(opus_codec_task_buffer_);
            opus_codec_task_buffer_ = nullptr;
        }
        xTaskCreate(
            [](void* arg) {
                AudioService* audio_service = (AudioService*)arg;
                audio_service->OpusCodecTask();
                audio_service->opus_codec_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "opus_codec", kOpusCodecTaskStackSize, this, 5, &opus_codec_task_handle_);
    }
}

void AudioService::Stop() {
    esp_timer_stop(audio_power_timer_);
    service_stopped_.store(true);
    xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
                                         AS_EVENT_AUDIO_PROCESSOR_RUNNING |
                                         AS_EVENT_MEETING_RECORDING);

    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        ++playback_generation_;
        playback_generation_atomic_.store(playback_generation_, std::memory_order_release);
        last_played_turn_id_ = 0;
        last_played_cue_id_ = 0;
        playback_tracker_.Reset();
        output_rms_level_.store(0.0f, std::memory_order_relaxed);
        audio_encode_queue_.clear();
        audio_decode_queue_.clear();
        audio_playback_queue_.clear();
        audio_testing_queue_.clear();
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

bool AudioService::ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples) {
    if (!codec_->input_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableInput(true);
    }

    if (codec_->input_sample_rate() != sample_rate) {
        data.resize(samples * codec_->input_sample_rate() / sample_rate * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
        if (input_resampler_ != nullptr) {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            uint32_t in_sample_num = data.size() / codec_->input_channels();
            uint32_t output_samples = 0;
            esp_ae_rate_cvt_get_max_out_sample_num(input_resampler_, in_sample_num,
                                                   &output_samples);
            auto resampled = std::vector<int16_t>(output_samples * codec_->input_channels());
            uint32_t actual_output = output_samples;
            esp_ae_rate_cvt_process(input_resampler_, (esp_ae_sample_t)data.data(), in_sample_num,
                                    (esp_ae_sample_t)resampled.data(), &actual_output);
            resampled.resize(actual_output * codec_->input_channels());
            data = std::move(resampled);
        }
    } else {
        data.resize(samples * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
    }

    /* Update the last input time */
    last_input_time_ = std::chrono::steady_clock::now();
    debug_statistics_.input_count++;

#if CONFIG_USE_AUDIO_DEBUGGER
    // 音频调试：发送原始音频数据
    if (audio_debugger_ == nullptr) {
        audio_debugger_ = std::make_unique<AudioDebugger>();
    }
    audio_debugger_->Feed(data);
#endif

    return true;
}

void AudioService::AudioInputTask() {
    while (true) {
        EventBits_t bits = xEventGroupWaitBits(
            event_group_, kAudioInputActiveBits | AS_EVENT_AUDIO_INPUT_STOP_REQUEST, pdFALSE,
            pdFALSE, portMAX_DELAY);

        if (service_stopped_.load()) {
            // ADC continuous mode keeps its hardware mutex from start until stop,
            // so the input task that started it must also stop it before exiting.
            if (codec_->input_enabled()) {
                codec_->EnableInput(false);
            }
            break;
        }

        if (bits & AS_EVENT_AUDIO_INPUT_STOP_REQUEST) {
            xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);

            // Recheck the active state in this task. Audio capture may have been
            // enabled after the timer posted the stop request.
            bits = xEventGroupGetBits(event_group_);
            if ((bits & kAudioInputActiveBits) == 0) {
                if (codec_->input_enabled()) {
                    codec_->EnableInput(false);
                }
                // Do not process the stale active bits returned by waitBits().
                continue;
            }
        }

        if (audio_input_need_warmup_.exchange(false)) {
            vTaskDelay(pdMS_TO_TICKS(120));
            continue;
        }

        /* Dedicated meeting recorder capture path (16kHz mono 60ms, decoupled from AFE/WebSocket) */
        if (bits & AS_EVENT_MEETING_RECORDING) {
            meeting_input_in_flight_.store(true);
            std::vector<int16_t> data;
            int samples = OPUS_FRAME_DURATION_MS * 16000 / 1000;
            bool read_ok = ReadAudioData(data, 16000, samples);
            if (read_ok) {
                if (codec_->input_channels() == 2) {
                    auto mono_data = std::vector<int16_t>(data.size() / 2);
                    for (size_t i = 0, j = 0; i < mono_data.size(); ++i, j += 2) {
                        mono_data[i] = data[j];
                    }
                    data = std::move(mono_data);
                }
                // Apply safe 3x linear gain (~+9.5 dB) with clamping for raw ES7210 meeting PCM.
                for (int16_t& s : data) {
                    int32_t boosted = static_cast<int32_t>(s) * 3;
                    if (boosted > 32767) {
                        boosted = 32767;
                    } else if (boosted < -32768) {
                        boosted = -32768;
                    }
                    s = static_cast<int16_t>(boosted);
                }
                int enc_frame_size = 0;
                {
                    std::lock_guard<std::mutex> enc_lock(encoder_mutex_);
                    enc_frame_size = encoder_frame_size_;
                }
                std::vector<std::vector<int16_t>> frames_to_encode;
                {
                    std::lock_guard<std::mutex> lock(meeting_pcm_mutex_);
                    meeting_pcm_accum_.insert(meeting_pcm_accum_.end(), data.begin(), data.end());
                    const size_t frame_samples =
                        static_cast<size_t>(enc_frame_size > 0 ? enc_frame_size : samples);
                    while (meeting_pcm_accum_.size() >= frame_samples) {
                        frames_to_encode.emplace_back(meeting_pcm_accum_.begin(),
                                                      meeting_pcm_accum_.begin() + frame_samples);
                        meeting_pcm_accum_.erase(meeting_pcm_accum_.begin(),
                                                 meeting_pcm_accum_.begin() + frame_samples);
                    }
                }
                for (auto& frame : frames_to_encode) {
                    PushTaskToEncodeQueue(kAudioTaskTypeEncodeToMeetingRecorder, std::move(frame));
                }
            }
            meeting_input_in_flight_.store(false);
            if (read_ok) {
                continue;
            }
        }

        /* Used for audio testing in NetworkConfiguring mode by clicking the BOOT button */
        if (bits & AS_EVENT_AUDIO_TESTING_RUNNING) {
            bool testing_queue_full = false;
            {
                std::lock_guard<std::mutex> lock(audio_queue_mutex_);
                testing_queue_full = audio_testing_queue_.full();
            }
            if (testing_queue_full) {
                ESP_LOGW(TAG, "Audio testing queue is full, stopping audio testing");
                EnableAudioTesting(false);
                continue;
            }
            std::vector<int16_t> data;
            int samples = OPUS_FRAME_DURATION_MS * 16000 / 1000;
            if (ReadAudioData(data, 16000, samples)) {
                // If input channels is 2, we need to fetch the left channel data
                if (codec_->input_channels() == 2) {
                    auto mono_data = std::vector<int16_t>(data.size() / 2);
                    for (size_t i = 0, j = 0; i < mono_data.size(); ++i, j += 2) {
                        mono_data[i] = data[j];
                    }
                    data = std::move(mono_data);
                }
                PushTaskToEncodeQueue(kAudioTaskTypeEncodeToTestingQueue, std::move(data));
                continue;
            }
        }

        /* Feed the selected audio engine */
        if (bits & (AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING)) {
            int samples = 160;  // 10ms
            std::vector<int16_t> data;
            if (ReadAudioData(data, 16000, samples)) {
                audio_engine_->Feed(std::move(data));
                continue;
            }
        }

        // Read timeout/error should not terminate the input task.
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGW(TAG, "Audio input task stopped");
}

void AudioService::AudioOutputTask() {
    std::vector<int16_t> sub_pcm;
    sub_pcm.reserve(480);

    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(
            lock, [this]() { return !audio_playback_queue_.empty() || service_stopped_.load(); });
        if (service_stopped_.load()) {
            output_rms_level_.store(0.0f, std::memory_order_relaxed);
            break;
        }
        if (playback_prebuffering_ && audio_playback_queue_.size() < 2) {
            const int prebuffer_ms = codec_->output_enabled() ? 80 : 40;
            const uint32_t wait_gen = playback_generation_;
            audio_queue_cv_.wait_for(
                lock, std::chrono::milliseconds(prebuffer_ms), [this, wait_gen]() {
                    return service_stopped_.load() || wait_gen != playback_generation_ ||
                           audio_playback_queue_.size() >= 2;
                });
            if (service_stopped_.load()) {
                output_rms_level_.store(0.0f, std::memory_order_relaxed);
                break;
            }
            if (audio_playback_queue_.empty()) {
                continue;
            }
        }
        playback_prebuffering_ = false;

        auto task = std::move(audio_playback_queue_.front());
        audio_playback_queue_.pop_front();
        const uint32_t task_gen = playback_generation_;
        bool is_first_turn_frame = false;
        bool is_new_cue = false;
        playback_tracker_.Advance(task.turn_id, task.cue_id, is_first_turn_frame, is_new_cue);
        last_played_turn_id_ = playback_tracker_.last_turn_id();
        last_played_cue_id_ = playback_tracker_.last_cue_id();
        output_in_flight_ = true;
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (playback_generation_atomic_.load(std::memory_order_acquire) == task_gen) {
            if (!codec_->output_enabled()) {
                output_rms_level_.store(0.0f, std::memory_order_relaxed);
                esp_timer_stop(audio_power_timer_);
                esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
                codec_->EnableOutput(true);
            }

            if (playback_generation_atomic_.load(std::memory_order_acquire) == task_gen) {
                if (task.playback_id != 0 && callbacks_.on_playback_progress) {
                    callbacks_.on_playback_progress(task.playback_id, task.media_position_ms);
                }
                if (is_first_turn_frame && callbacks_.on_first_audio_frame_played) {
                    callbacks_.on_first_audio_frame_played(task.turn_id, task.cue_id);
                }
                if (is_new_cue && callbacks_.on_cue_activated) {
                    callbacks_.on_cue_activated(task.turn_id, task.cue_id);
                }

                const size_t sub_samples =
                    static_cast<size_t>(std::max(1, codec_->output_sample_rate() / 50));
                for (size_t offset = 0; offset < task.pcm.size(); offset += sub_samples) {
                    if (service_stopped_.load() ||
                        playback_generation_atomic_.load(std::memory_order_acquire) != task_gen) {
                        output_rms_level_.store(0.0f, std::memory_order_relaxed);
                        break;
                    }
                    const size_t chunk = std::min(sub_samples, task.pcm.size() - offset);
                    sub_pcm.assign(task.pcm.begin() + offset, task.pcm.begin() + offset + chunk);
                    output_rms_level_.store(ComputeNormalizedRms(sub_pcm.data(), sub_pcm.size()),
                                            std::memory_order_relaxed);
                    codec_->OutputData(sub_pcm);
                }
            } else {
                output_rms_level_.store(0.0f, std::memory_order_relaxed);
            }
        } else {
            output_rms_level_.store(0.0f, std::memory_order_relaxed);
        }

        /* Update the last output time */
        last_output_time_ = std::chrono::steady_clock::now();
        debug_statistics_.playback_count++;

        bool notify_drained = false;
        lock.lock();
#if CONFIG_USE_SERVER_AEC
        /* Record the timestamp for server AEC */
        if (task.timestamp > 0) {
            if (timestamp_queue_.full()) {
                timestamp_queue_.pop_front();
            }
            timestamp_queue_.push_back(task.timestamp);
        }
#endif
        output_in_flight_ = false;
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (notify_drained && callbacks_.on_playback_drained) {
            callbacks_.on_playback_drained();
        }
    }

    ESP_LOGW(TAG, "Audio output task stopped");
}

void AudioService::OpusCodecTask() {
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() {
            return service_stopped_.load() || !audio_encode_queue_.empty() ||
                   (!audio_decode_queue_.empty() &&
                    audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE);
        });
        if (service_stopped_.load()) {
            break;
        }

        /* Decode the audio from decode queue */
        if (!audio_decode_queue_.empty() &&
            audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE) {
            auto packet = std::move(audio_decode_queue_.front());
            audio_decode_queue_.pop_front();
            decode_in_flight_ = true;
            const uint32_t generation = playback_generation_;
            audio_queue_cv_.notify_all();
            lock.unlock();

            AudioTask task;
            task.type = kAudioTaskTypeDecodeToPlaybackQueue;
            task.timestamp = packet->timestamp;
            task.playback_id = packet->playback_id;
            task.media_position_ms = packet->media_position_ms;
            task.turn_id = packet->turn_id;
            task.cue_id = packet->cue_id;
            task.is_end_of_turn = packet->is_end_of_turn;

            SetDecodeSampleRate(packet->sample_rate, packet->frame_duration);
            bool decoded = false;
            if (opus_decoder_ != nullptr) {
                task.pcm.resize(decoder_frame_size_);
                esp_audio_dec_in_raw_t raw = {
                    .buffer = (uint8_t*)(packet->payload.data()),
                    .len = (uint32_t)(packet->payload.size()),
                    .consumed = 0,
                    .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
                };
                esp_audio_dec_out_frame_t out_frame = {
                    .buffer = (uint8_t*)(task.pcm.data()),
                    .len = (uint32_t)(task.pcm.size() * sizeof(int16_t)),
                    .decoded_size = 0,
                };
                esp_audio_dec_info_t dec_info = {};
                std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
                auto ret = esp_opus_dec_decode(opus_decoder_, &raw, &out_frame, &dec_info);
                decoder_lock.unlock();
                if (ret == ESP_AUDIO_ERR_OK) {
                    task.pcm.resize(out_frame.decoded_size / sizeof(int16_t));
                    if (decoder_sample_rate_ != codec_->output_sample_rate() &&
                        output_resampler_ != nullptr) {
                        uint32_t target_size = 0;
                        esp_ae_rate_cvt_get_max_out_sample_num(output_resampler_, task.pcm.size(),
                                                               &target_size);
                        std::vector<int16_t> resampled(target_size);
                        uint32_t actual_output = target_size;
                        esp_ae_rate_cvt_process(output_resampler_, (esp_ae_sample_t)task.pcm.data(),
                                                task.pcm.size(), (esp_ae_sample_t)resampled.data(),
                                                &actual_output);
                        resampled.resize(actual_output);
                        task.pcm = std::move(resampled);
                    }
                    decoded = true;
                } else {
                    ESP_LOGE(TAG, "Failed to decode audio after resize, error code: %d", ret);
                }
            } else {
                ESP_LOGE(TAG, "Audio decoder is not configured");
            }

            lock.lock();
            if (decoded && generation == playback_generation_ && !service_stopped_.load()) {
                audio_playback_queue_.push_back(std::move(task));
            }
            decode_in_flight_ = false;
            debug_statistics_.decode_count++;
            const bool notify_drained = MarkPlaybackDrainedLocked();
            audio_queue_cv_.notify_all();
            lock.unlock();
            if (notify_drained && callbacks_.on_playback_drained) {
                callbacks_.on_playback_drained();
            }
            lock.lock();
        }
        /* Encode the audio to send queue */
        if (!audio_encode_queue_.empty()) {
            auto task = std::move(audio_encode_queue_.front());
            audio_encode_queue_.pop_front();
            encode_in_flight_ = true;
            audio_queue_cv_.notify_all();
            lock.unlock();

            auto packet = std::make_unique<AudioStreamPacket>();
            packet->frame_duration = OPUS_FRAME_DURATION_MS;
            packet->sample_rate = 16000;
            packet->timestamp = task.timestamp;

            std::unique_lock<std::mutex> encoder_lock(encoder_mutex_);
            if (opus_encoder_ != nullptr && task.pcm.size() == static_cast<size_t>(encoder_frame_size_)) {
                packet->payload.resize(encoder_outbuf_size_);
                esp_audio_enc_in_frame_t in = {
                    .buffer = (uint8_t*)(task.pcm.data()),
                    .len = (uint32_t)(encoder_frame_size_ * sizeof(int16_t)),
                };
                esp_audio_enc_out_frame_t out = {
                    .buffer = packet->payload.data(),
                    .len = (uint32_t)encoder_outbuf_size_,
                    .encoded_bytes = 0,
                };
                auto ret = esp_opus_enc_process(opus_encoder_, &in, &out);
                encoder_lock.unlock();
                if (ret == ESP_AUDIO_ERR_OK) {
                    packet->payload.resize(out.encoded_bytes);

                    if (task.type == kAudioTaskTypeEncodeToMeetingRecorder) {
                        MeetingOpusCallback cb;
                        {
                            std::lock_guard<std::mutex> cb_lock(meeting_cb_mutex_);
                            cb = meeting_opus_callback_;
                        }
                        if (cb && out.encoded_bytes > 0) {
                            cb(packet->payload.data(), out.encoded_bytes, OPUS_FRAME_DURATION_MS);
                        }
                    } else if (task.type == kAudioTaskTypeEncodeToSendQueue) {
                        {
                            std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                            /* Never let a full send queue stall encoding: stale realtime
                             * audio is useless to the server, so drop the oldest packet. */
                            if (audio_send_queue_.size() >= MAX_SEND_PACKETS_IN_QUEUE) {
                                audio_send_queue_.pop_front();
                            }
                            audio_send_queue_.push_back(std::move(packet));
                        }
                        if (callbacks_.on_send_queue_available) {
                            callbacks_.on_send_queue_available();
                        }
                    } else if (task.type == kAudioTaskTypeEncodeToTestingQueue) {
                        bool testing_queue_full = false;
                        {
                            std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                            testing_queue_full = !audio_testing_queue_.push_back(std::move(packet));
                        }
                        if (testing_queue_full && callbacks_.on_audio_testing_queue_full) {
                            callbacks_.on_audio_testing_queue_full();
                        }
                    }
                    debug_statistics_.encode_count++;
                } else {
                    ESP_LOGE(TAG, "Failed to encode audio, error code: %d", ret);
                }
            } else {
                encoder_lock.unlock();
                ESP_LOGE(TAG,
                         "Failed to encode audio: encoder not configured or invalid frame size "
                         "(got %u, expected %u)",
                         task.pcm.size(), encoder_frame_size_);
            }
            lock.lock();
            encode_in_flight_ = false;
            audio_queue_cv_.notify_all();
        }
    }

    ESP_LOGW(TAG, "Opus codec task stopped");
}

void AudioService::SetDecodeSampleRate(int sample_rate, int frame_duration) {
    if (decoder_sample_rate_ == sample_rate && decoder_duration_ms_ == frame_duration) {
        return;
    }
    std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
        opus_decoder_ = nullptr;
    }
    decoder_lock.unlock();
    esp_opus_dec_cfg_t opus_dec_cfg = OPUS_DEC_CFG(sample_rate, frame_duration);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
        return;
    }
    decoder_sample_rate_ = sample_rate;
    decoder_duration_ms_ = frame_duration;
    decoder_frame_size_ = decoder_sample_rate_ / 1000 * frame_duration;

    auto codec = Board::GetInstance().GetAudioCodec();
    if (decoder_sample_rate_ != codec->output_sample_rate()) {
        ESP_LOGI(TAG, "Resampling audio from %d to %d", decoder_sample_rate_,
                 codec->output_sample_rate());
        if (output_resampler_ != nullptr) {
            esp_ae_rate_cvt_close(output_resampler_);
            output_resampler_ = nullptr;
        }
        esp_ae_rate_cvt_cfg_t output_resampler_cfg =
            RATE_CVT_CFG(decoder_sample_rate_, codec->output_sample_rate(), ESP_AUDIO_MONO);
        auto resampler_ret = esp_ae_rate_cvt_open(&output_resampler_cfg, &output_resampler_);
        if (output_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create output resampler, error code: %d", resampler_ret);
        }
    }
}

void AudioService::PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm) {
    if (type == kAudioTaskTypeEncodeToSendQueue &&
        voice_send_suppressed_.load(std::memory_order_acquire)) {
        return;
    }
    AudioTask task;
    task.type = type;
    task.pcm = std::move(pcm);

    uint32_t dropped_total = 0;
    {
        /* Push the task to the encode queue */
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);

        /* If the task is to send queue, we need to set the timestamp */
        if (type == kAudioTaskTypeEncodeToSendQueue && !timestamp_queue_.empty()) {
            task.timestamp = timestamp_queue_.front();
            timestamp_queue_.pop_front();
        }

        /* Microphone audio is realtime, so drop the oldest frame instead of blocking.
         * Blocking here would stall the audio engine task (AFE fetch) and deadlock the
         * whole input pipeline when the send queue stops being drained (e.g. network
         * congestion or a failed UDP send). */
        if (audio_encode_queue_.size() >= MAX_ENCODE_TASKS_IN_QUEUE) {
            audio_encode_queue_.pop_front();
            dropped_total = ++debug_statistics_.encode_drop_count;
        }
        audio_encode_queue_.push_back(std::move(task));
        audio_queue_cv_.notify_all();
    }

    /* Log outside the lock (UART writes are slow and would starve the codec task),
     * at most once per second. */
    if (dropped_total > 0) {
        int64_t now = esp_timer_get_time();
        if (now - last_encode_drop_log_time_ >= 1000000) {
            last_encode_drop_log_time_ = now;
            ESP_LOGW(TAG, "Encode queue is full, dropping oldest frame (dropped %lu so far)",
                     (unsigned long)dropped_total);
        }
    }
}

bool AudioService::PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait) {
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    const uint32_t generation = playback_generation_;
    if (audio_decode_queue_.size() >= MAX_DECODE_PACKETS_IN_QUEUE) {
        if (wait) {
            audio_queue_cv_.wait(lock, [this, generation]() {
                return service_stopped_.load() || generation != playback_generation_ ||
                       audio_decode_queue_.size() < MAX_DECODE_PACKETS_IN_QUEUE;
            });
        } else {
            return false;
        }
    }
    if (service_stopped_.load() || generation != playback_generation_) {
        return false;
    }
    playback_drained_notified_ = false;
    audio_decode_queue_.push_back(std::move(packet));
    audio_queue_cv_.notify_all();
    return true;
}

std::unique_ptr<AudioStreamPacket> AudioService::PopPacketFromSendQueue() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (audio_send_queue_.empty()) {
        return nullptr;
    }
    auto packet = std::move(audio_send_queue_.front());
    audio_send_queue_.pop_front();
    audio_queue_cv_.notify_all();
    return packet;
}

void AudioService::EncodeWakeWord() {
    if (audio_engine_) {
        audio_engine_->EncodeWakeWordData();
    }
}

const std::string& AudioService::GetLastWakeWord() const {
    static const std::string empty;
    return audio_engine_ ? audio_engine_->GetLastDetectedWakeWord() : empty;
}

std::vector<std::string> AudioService::GetWakeWords() const {
    return audio_engine_initialized_ ? audio_engine_->GetWakeWords() : std::vector<std::string>{};
}

std::unique_ptr<AudioStreamPacket> AudioService::PopWakeWordPacket() {
    auto packet = std::make_unique<AudioStreamPacket>();
    if (audio_engine_ && audio_engine_->GetWakeWordOpus(packet->payload)) {
        return packet;
    }
    return nullptr;
}

void AudioService::EnableWakeWordDetection(bool enable) {
    ESP_LOGD(TAG, "%s wake word detection", enable ? "Enabling" : "Disabling");
    if (enable) {
        if (!InitializeAudioEngine()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
#if !(CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31)
        auto* lite_engine = static_cast<LiteAudioEngine*>(audio_engine_.get());
        if (!lite_engine->RestoreWakeWordResources()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
#endif
        if (!audio_engine_->HasWakeWord()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        audio_engine_->EnableWakeWordDetection(true);
        xEventGroupSetBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    } else {
        if (audio_engine_initialized_) {
            audio_engine_->EnableWakeWordDetection(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    }
}

void AudioService::ReleaseWakeWordResources() {
#if !(CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31)
    if (!audio_engine_initialized_) {
        return;
    }
    if (xEventGroupGetBits(event_group_) &
        (AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING)) {
        ESP_LOGW(TAG, "Cannot release WakeNet while the audio engine is active");
        return;
    }
    static_cast<LiteAudioEngine*>(audio_engine_.get())->ReleaseWakeWordResources();
#endif
}

void AudioService::EnableVoiceProcessing(bool enable, bool reset_decoder) {
    ESP_LOGD(TAG, "%s voice processing", enable ? "Enabling" : "Disabling");

    if (enable) {
        if (!InitializeAudioEngine()) {
            return;
        }
        if (reset_decoder) {
            ResetDecoder();
        }
        const bool input_enabled = codec_->input_enabled();
        const bool input_already_streaming =
            input_enabled && ((xEventGroupGetBits(event_group_) & kAudioInputActiveBits) != 0);
        // Skip the 120ms codec warmup when mic capture is already enabled (e.g. AFE
        // wake word stayed active during TTS), avoiding a 120ms RX DMA overflow drop.
        audio_input_need_warmup_ = !input_enabled;
        if (!input_already_streaming) {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        ESP_LOGI(TAG, "EnableVoiceProcessing: input_enabled=%d streaming=%d warmup=%d",
                 input_enabled ? 1 : 0, input_already_streaming ? 1 : 0,
                 audio_input_need_warmup_.load() ? 1 : 0);
        audio_engine_->EnableVoiceProcessing(true);
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    } else {
        if (audio_engine_initialized_) {
            audio_engine_->EnableVoiceProcessing(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    }
}

void AudioService::EnableAudioTesting(bool enable) {
    ESP_LOGI(TAG, "%s audio testing", enable ? "Enabling" : "Disabling");
    if (enable) {
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
        /* Copy audio_testing_queue_ to audio_decode_queue_ */
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        audio_decode_queue_.clear();
        audio_decode_queue_.swap(audio_testing_queue_);
        if (!audio_decode_queue_.empty()) {
            playback_drained_notified_ = false;
        }
        audio_queue_cv_.notify_all();
    }
}

bool AudioService::ConfigureOpusEncoder(bool meeting_mode) {
    std::lock_guard<std::mutex> lock(encoder_mutex_);
    if (opus_encoder_ != nullptr) {
        esp_opus_enc_close(opus_encoder_);
        opus_encoder_ = nullptr;
    }

    esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
    if (meeting_mode) {
        opus_enc_cfg.bitrate = 24000;
        opus_enc_cfg.application_mode = ESP_OPUS_ENC_APPLICATION_VOIP;
        opus_enc_cfg.enable_dtx = false;
        opus_enc_cfg.enable_vbr = true;
    }
    auto ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &opus_encoder_);
    if (opus_encoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio encoder (meeting=%d), error code: %d",
                 meeting_mode ? 1 : 0, ret);
        return false;
    }
    encoder_sample_rate_ = 16000;
    encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    esp_opus_enc_get_frame_size(opus_encoder_, &encoder_frame_size_, &encoder_outbuf_size_);
    encoder_frame_size_ = encoder_frame_size_ / sizeof(int16_t);
    ESP_LOGI(TAG, "Configured Opus encoder (meeting=%d, bitrate=%d, dtx=%d, frame_samples=%d)",
             meeting_mode ? 1 : 0, opus_enc_cfg.bitrate, opus_enc_cfg.enable_dtx ? 1 : 0,
             encoder_frame_size_);
    return true;
}

void AudioService::EnableMeetingRecording(bool enable, MeetingOpusCallback callback) {
    if (enable) {
        ESP_LOGI(TAG, "Enabling meeting recording");
        {
            std::lock_guard<std::mutex> lock(meeting_cb_mutex_);
            meeting_opus_callback_ = std::move(callback);
        }
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        {
            std::lock_guard<std::mutex> lock(audio_queue_mutex_);
            audio_encode_queue_.clear();
            audio_send_queue_.clear();
        }
        {
            std::lock_guard<std::mutex> lock(meeting_pcm_mutex_);
            meeting_pcm_accum_.clear();
        }
        ConfigureOpusEncoder(true);
        audio_input_need_warmup_ = !codec_->input_enabled();
        xEventGroupSetBits(event_group_, AS_EVENT_MEETING_RECORDING);
    } else {
        const bool was_running = IsMeetingRecording();
        bool has_callback = false;
        {
            std::lock_guard<std::mutex> lock(meeting_cb_mutex_);
            has_callback = static_cast<bool>(meeting_opus_callback_);
        }
        if (!was_running && !has_callback) {
            return;
        }
        ESP_LOGI(TAG, "Disabling meeting recording (draining tail frames)");
        xEventGroupClearBits(event_group_, AS_EVENT_MEETING_RECORDING);

        // Wait briefly for any in-flight ReadAudioData() cycle to finish appending to meeting_pcm_accum_.
        for (int i = 0; i < 24 && meeting_input_in_flight_.load(); ++i) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }

        // Flush any residual PCM samples as a final zero-padded Opus frame instead of dropping tail audio.
        int enc_frame_size = 0;
        {
            std::lock_guard<std::mutex> enc_lock(encoder_mutex_);
            enc_frame_size = encoder_frame_size_;
        }
        const size_t frame_samples = static_cast<size_t>(
            enc_frame_size > 0 ? enc_frame_size : (OPUS_FRAME_DURATION_MS * 16000 / 1000));
        std::vector<std::vector<int16_t>> tail_frames;
        {
            std::lock_guard<std::mutex> lock(meeting_pcm_mutex_);
            while (meeting_pcm_accum_.size() >= frame_samples) {
                tail_frames.emplace_back(meeting_pcm_accum_.begin(),
                                         meeting_pcm_accum_.begin() + frame_samples);
                meeting_pcm_accum_.erase(meeting_pcm_accum_.begin(),
                                         meeting_pcm_accum_.begin() + frame_samples);
            }
            if (!meeting_pcm_accum_.empty()) {
                std::vector<int16_t> padded(frame_samples, 0);
                std::copy(meeting_pcm_accum_.begin(), meeting_pcm_accum_.end(), padded.begin());
                tail_frames.push_back(std::move(padded));
                meeting_pcm_accum_.clear();
            }
        }
        for (auto& frame : tail_frames) {
            PushTaskToEncodeQueue(kAudioTaskTypeEncodeToMeetingRecorder, std::move(frame));
        }

        // Wait up to 400ms for OpusCodecTask to encode and deliver remaining queued frames.
        {
            std::unique_lock<std::mutex> lock(audio_queue_mutex_);
            audio_queue_cv_.wait_for(lock, std::chrono::milliseconds(400), [this]() {
                return service_stopped_.load() ||
                       (audio_encode_queue_.empty() && !encode_in_flight_);
            });
        }

        {
            std::lock_guard<std::mutex> lock(meeting_cb_mutex_);
            meeting_opus_callback_ = nullptr;
        }
        ConfigureOpusEncoder(false);
    }
}

void AudioService::EnableDeviceAec(bool enable) {
    ESP_LOGI(TAG, "%s device AEC", enable ? "Enabling" : "Disabling");
    device_aec_enabled_ = enable;

    if (audio_engine_initialized_) {
        audio_engine_->EnableDeviceAec(enable);
    } else {
        ESP_LOGI(TAG, "Deferring AEC change until the audio engine is initialized");
    }
}

void AudioService::SetCallbacks(AudioServiceCallbacks& callbacks) { callbacks_ = callbacks; }

void AudioService::PlaySound(const std::string_view& ogg) {
    if (!codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableOutput(true);
    }

    const auto* buf = reinterpret_cast<const uint8_t*>(ogg.data());
    size_t size = ogg.size();

    auto demuxer = std::make_unique<OggDemuxer>();
    demuxer->OnPacket(
        [this](const uint8_t* data, int sample_rate, int frame_duration_ms, size_t size) {
            auto packet = std::make_unique<AudioStreamPacket>();
            packet->sample_rate = sample_rate;
            packet->frame_duration = frame_duration_ms;
            packet->payload.resize(size);
            std::memcpy(packet->payload.data(), data, size);
            PushPacketToDecodeQueue(std::move(packet), true);
        });
    demuxer->Reset();
    demuxer->Process(buf, size);
}

bool AudioService::IsIdle() {
    if (IsMeetingRecording()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return audio_encode_queue_.empty() && IsPlaybackDrainedLocked() && audio_testing_queue_.empty();
}

bool AudioService::IsPlaybackIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return IsPlaybackDrainedLocked();
}

void AudioService::ResetTurnPlaybackTracking() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    last_played_turn_id_ = 0;
    last_played_cue_id_ = 0;
    playback_tracker_.Reset();
}

void AudioService::ResetDecoder() {
    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        ++playback_generation_;
        playback_generation_atomic_.store(playback_generation_, std::memory_order_release);
        last_played_turn_id_ = 0;
        last_played_cue_id_ = 0;
        playback_tracker_.Reset();
        output_rms_level_.store(0.0f, std::memory_order_relaxed);
        std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
        if (opus_decoder_ != nullptr) {
            esp_opus_dec_reset(opus_decoder_);
        }
        decoder_lock.unlock();
        timestamp_queue_.clear();
        audio_decode_queue_.clear();
        audio_playback_queue_.clear();
        audio_testing_queue_.clear();
        playback_prebuffering_ = true;
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

bool AudioService::IsPlaybackDrainedLocked() const {
    return audio_decode_queue_.empty() && audio_playback_queue_.empty() && !decode_in_flight_ &&
           !output_in_flight_;
}

bool AudioService::MarkPlaybackDrainedLocked() {
    if (!IsPlaybackDrainedLocked()) {
        return false;
    }
    output_rms_level_.store(0.0f, std::memory_order_relaxed);
    if (playback_drained_notified_) {
        return false;
    }
    playback_drained_notified_ = true;
    playback_prebuffering_ = true;
    return true;
}

void AudioService::CheckAndUpdateAudioPowerState() {
    auto now = std::chrono::steady_clock::now();
    auto input_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time_).count();
    auto output_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_output_time_).count();
    if (!IsMeetingRecording() && input_elapsed > AUDIO_POWER_TIMEOUT_MS &&
        codec_->input_enabled()) {
        // ADC continuous start/stop must run in the same task. Wake the audio
        // input task instead of closing the codec from the esp_timer task.
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);
    }
    if (output_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->output_enabled()) {
        // Keep TX clock when duplex RX is active; otherwise RX may stall on some boards.
        if (!(codec_->duplex() && codec_->input_enabled())) {
            codec_->EnableOutput(false);
        }
    }
    if (!codec_->input_enabled() && !codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
    }
}

void AudioService::SetModelsList(srmodel_list_t* models_list) {
    if (audio_engine_initialized_ && models_list_ != models_list) {
        ESP_LOGW(TAG, "Ignoring speech model replacement after audio engine initialization");
        return;
    }
    models_list_ = models_list;
}

bool AudioService::IsAfeWakeWord() {
    return audio_engine_initialized_ && audio_engine_->IsAfeWakeWord();
}

void AudioService::GetTaskStackWaterMarks(uint32_t& input_min_bytes, uint32_t& output_min_bytes,
                                          uint32_t& codec_min_bytes) const {
    input_min_bytes = audio_input_task_handle_ != nullptr
                          ? static_cast<uint32_t>(uxTaskGetStackHighWaterMark(audio_input_task_handle_))
                          : 0;
    output_min_bytes = audio_output_task_handle_ != nullptr
                           ? static_cast<uint32_t>(uxTaskGetStackHighWaterMark(audio_output_task_handle_))
                           : 0;
    codec_min_bytes = opus_codec_task_handle_ != nullptr
                          ? static_cast<uint32_t>(uxTaskGetStackHighWaterMark(opus_codec_task_handle_))
                          : 0;
}

bool AudioService::InitializeAudioEngine() {
    if (!audio_engine_) {
        return false;
    }
    if (audio_engine_initialized_) {
        return true;
    }
    if (!audio_engine_->Initialize(codec_, OPUS_FRAME_DURATION_MS, models_list_)) {
        ESP_LOGE(TAG, "Failed to initialize audio engine");
        return false;
    }
    audio_engine_initialized_ = true;
    audio_engine_->EnableDeviceAec(device_aec_enabled_);
    return true;
}
