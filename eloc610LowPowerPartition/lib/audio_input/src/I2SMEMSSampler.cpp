/**
 * @file I2SMEMSSampler.cpp
 * @author The Authors
 * @brief
 * @version 0.1
 * @date 2025-01-08
 *
 * @copyright Copyright (c) 2025
 *
 */

#include "I2SMEMSSampler.h"
#include "soc/i2s_reg.h"
// esp_rtc_get_time_us() — DFS-immune time base for the rate meter. Declared in esp_hw_support's
// include/soc/esp32/rtc.h, which is on the include path as "esp32/rtc.h" (NOT "soc/rtc.h", which
// is the unrelated soc-component rtc_clk API). Target-specific, but so is the rest of this build.
#include "esp32/rtc.h"
#include "esp_err.h"
#include "esp_log.h"

static const char *TAG = "I2SMEMSSampler";


I2SMEMSSampler::I2SMEMSSampler() {
    inference = {};
    i2s_samples_to_read = I2S_DEFAULT_SAMPLE_RATE;  // Reasonable default
}

void I2SMEMSSampler::init(i2s_port_t _i2s_port, const i2s_pin_config_t &_i2s_pins_config, i2s_config_t _i2s_config, int _volume2_pwr) {
    ESP_LOGV(TAG, "Func: %s", __func__);

    i2s_port = _i2s_port;
    i2s_pins_config = _i2s_pins_config;
    i2s_config = _i2s_config;
    volume2_pwr = _volume2_pwr;

    i2s_sampling_rate = _i2s_config.sample_rate;
    writer = nullptr;

    /**
     * While the read task waits for the wav writer the DMA ring keeps filling. The driver queues
     * dma_buf_count - 1 full buffers and drops the oldest beyond that; leave two more for the
     * buffer the hardware is filling and a 100 Hz tick of overshoot. 151 ms at 44.1 kHz, 416 ms
     * at 16 kHz.
     */
    const int spareBuffers = _i2s_config.dma_buf_count - 3;
    const uint32_t budgetMs = ((i2s_sampling_rate > 0) && (spareBuffers > 0)) ?
        static_cast<uint32_t>((static_cast<uint64_t>(spareBuffers) * _i2s_config.dma_buf_len * 1000) /
                              i2s_sampling_rate) : 0;
    writer_wait_budget = pdMS_TO_TICKS(budgetMs);

    if (1) {
        ESP_LOGI(TAG, "i2s_port = %d", i2s_port);
        ESP_LOGI(TAG, "i2s_sampling_rate = %d", i2s_sampling_rate);
        ESP_LOGI(TAG, "volume2_pwr = %d", volume2_pwr);
        
        #ifdef I2S_PUI_DMM_4026_B_I2S_R
            ESP_LOGI(TAG, "Microphone: PUI DMM-4026-B-I2S-R (18-bit precision in 24-bit word)");
            #ifdef I2S_DMM_4026_ENABLE_DC_FILTER
                ESP_LOGI(TAG, "DC offset filter enabled, alpha = %.6f", DC_FILTER_ALPHA);
            #else
                ESP_LOGI(TAG, "DC offset filter disabled");
            #endif
        #elif defined(I2S_TDK_INVENSENSE_ICS_43434)
            ESP_LOGI(TAG, "Microphone: TDK InvenSense ICS-43434 (24-bit full precision)");
        #else
            ESP_LOGI(TAG, "Microphone: Unknown/Generic configuration");
        #endif
    }
}

bool I2SMEMSSampler::configureI2S() {
    ESP_ERROR_CHECK(i2s_set_pin(i2s_port , &i2s_pins_config));
    return ESP_OK;
}

esp_err_t I2SMEMSSampler::install_and_start() {
    auto ret = i2s_driver_install(i2s_port, &i2s_config, 0, NULL);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Func: %s, i2s_driver_install", __func__);
        return ret;
    }

    // set up the I2S configuration
    ret = configureI2S();

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Func: %s, configureI2S", __func__);
        return ret;
    }

    /**
     * Re-apply the clock configuration explicitly.
     *
     * After a duty-cycle deep-sleep wake the peripheral has been observed running with
     * the clock dividers computed by i2s_driver_install() not in effect: BCK then runs
     * straight off the APLL, so the real sample rate is mclk_div * bclk_div too high
     * (2 * 4 = 8x for 16 kHz / 32 bit / 2 slots — measured 128 kHz). Nothing reports an
     * error; it only shows up as permanent sample clipping plus wav/inference buffer
     * overruns, because the mic is then clocked far outside its spec.
     *
     * i2s_set_clk() stops the peripheral, recalculates sclk/mclk_div/bclk_div and writes
     * the divider registers again, which restores the intended rate. Called with exactly
     * the values the driver was installed with, so it is a no-op on a healthy boot.
     */
    i2s_channel_t ch = (i2s_config.channel_format == I2S_CHANNEL_FMT_RIGHT_LEFT) ?
                       I2S_CHANNEL_STEREO : I2S_CHANNEL_MONO;
    esp_err_t clkRet = i2s_set_clk(i2s_port, i2s_config.sample_rate, i2s_config.bits_per_sample, ch);
    if (clkRet != ESP_OK) {
        ESP_LOGE(TAG, "i2s_set_clk failed with %s", esp_err_to_name(clkRet));
    }
    ESP_LOGI(TAG, "I2S clock configured: %.0f Hz (requested %d Hz)",
             i2s_get_clk(i2s_port), i2s_config.sample_rate);

    i2s_installed_and_started = true;

    return ret;
}

esp_err_t I2SMEMSSampler::zero_dma_buffer(i2s_port_t i2sPort) {
    auto ret = i2s_zero_dma_buffer((i2s_port_t) i2sPort);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Func: %s, i2s_zero_dma_buffer", __func__);
    }

    return ret;
}

bool I2SMEMSSampler::register_wavFileWriter(WAVFileWriter *ext_writer) {
    writer = ext_writer;

    if (writer == nullptr) {
        ESP_LOGE(TAG, "register_wavFileWriter() - WAVFileWriter not registered");
        return false;
    } else {
        return true;
    }
}

bool I2SMEMSSampler::deregister_wavFileWriter() {
    if (writer == nullptr) {
        ESP_LOGE(TAG, "deregister_wavFileWriter() - WAVFileWriter not previously registered");
        return false;
    } else {
        writer = nullptr;
        return true;
    }
}

bool I2SMEMSSampler::register_ei_inference(inference_t *ext_inference, int ext_ei_sampling_freq) {
    ESP_LOGV(TAG, "Func: %s", __func__);

    inference = ext_inference;
    ei_sampling_freq = ext_ei_sampling_freq;
    ei_skip_rate = i2s_sampling_rate / ei_sampling_freq;

    ESP_LOGV(TAG, "i2s_sampling_rate = %d, ei_sampling_freq = %d, ei_skip_rate = %d", i2s_sampling_rate, ei_sampling_freq, ei_skip_rate);

    return true;
}

void I2SMEMSSampler::set_raw_tap(i2s_raw_tap_fn_t fn, void *ctx) {
    if (fn != nullptr) {
        raw_tap_ctx.store(ctx);
    }
    raw_tap.store(fn);
}

int I2SMEMSSampler::read()
{
    ESP_LOGV(TAG, "Func: %s", __func__);

    #ifdef ENABLE_AUTOMATIC_GAIN_ADJUSTMENT
        // Automatic gain defintions
        #define LAST_GAIN_INCREASE_THD 30   // How often can gain be increased?
        #define SAMPLE_HIGH_COUNT 0.1       // % of samples before gain is decreased
        #define SAMPLE_LOW_COUNT 0.5        // % of samples before gain is increased
        #define SAMPLE_HIGH_LEVEL_THD 0.95  // SAMPLE_HIGH_COUNT reach/ exceed this volume -> decrease gain
        #define SAMPLE_LOW_LEVEL_THD 0.5    // SAMPLE_LOW_COUNT fail to reach/ exceed this volume -> increase gain
    #endif

    /**
     * Flag if there's buffer overruns - for debug purposes
     *
     * @note: The buffers are designed to overrun when with the
     * inference is not running or wav recording is not in progress.
     * It is the responsibility of the consuming task (i.e. inference or
     * wav writer) to cope with this situation.
     *
     * Counted here and logged later by log_pending(), never from this task.
    */
    uint32_t writer_overruns = 0;
    uint32_t writer_waits = 0;
    uint32_t writer_wait_max_ms = 0;
    uint32_t inference_overruns = 0;

    // Count how many times the sample exceeds the 16 bit range
    auto sound_clip_count = 0;

    #ifdef ENABLE_AUTOMATIC_GAIN_ADJUSTMENT
        // How many samples exceed high threshold?
        auto sample_high_count = 0;

        // How many samples exceed low threshold?
        auto sample_low_count = 0;

        // When was the volume last increased?
        static auto last_gain_increase = 0;

        // Used to notification to serial monitor when volume is changed
        bool volume_change = false;
    #endif

    // Allocate a buffer of BYTES sufficient for sample size

    #ifdef I2S_BUFFER_IN_PSRAM
        int32_t *raw_samples = (int32_t *)heap_caps_malloc((sizeof(int32_t) * i2s_samples_to_read), MALLOC_CAP_SPIRAM);
    #else
        // Use MALLOC_CAP_DMA to allocate in DMA-able memory
        // MALLOC_CAP_32BIT to allocate in 32-bit aligned memory
        int32_t *raw_samples = (int32_t *)heap_caps_malloc((sizeof(int32_t) * i2s_samples_to_read), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    #endif

    if (raw_samples == NULL) {
        portENTER_CRITICAL(&pending_mux);
        pending.allocFailures++;
        portEXIT_CRITICAL(&pending_mux);
        // The caller loops straight back into read(): yield, or this task starves core 0
        vTaskDelay(1);
        return 0;
    }

    size_t bytes_read = 0;

    /*
    How often do we need to skip a sample to place into the EI buffer?
    This handles scenario where  EI_CLASSIFIER_FREQUENCY != I2S sample rate
    Will skip packing EI buffer at this rate. e.g:
    if EI_CLASSIFIER_FREQUENCY = 4000Hz & I2S sample rate = 16000Hz > ei_skip_rate = 4
    if EI_CLASSIFIER_FREQUENCY = 8000Hz & I2S sample rate = 16000Hz > ei_skip_rate = 2
    if EI_CLASSIFIER_FREQUENCY = 16000Hz & I2S sample rate = 16000Hz > ei_skip_rate = 1

    TODO: Test what happens when not an even multiple!
    */
    auto skip_current = ei_skip_rate;  // Make sure first sample is saved, then skip if needed

    auto result = i2s_read(i2s_port, raw_samples, sizeof(int32_t) * i2s_samples_to_read, &bytes_read, portMAX_DELAY);

    // Convert the number of bytes into the number of samples
    int samples_read = bytes_read / sizeof(int32_t);
    ESP_LOGV(TAG, "samples_read = %d", samples_read);

    if ((result != ESP_OK) || (bytes_read == 0)) {
        portENTER_CRITICAL(&pending_mux);
        pending.readErrors++;
        portEXIT_CRITICAL(&pending_mux);
    }

    if (bytes_read == 0) {
        // i2s_read() returns at once when the driver is not installed: yield, as above
        vTaskDelay(1);
    } else {
        if (bytes_read < sizeof(int32_t) * i2s_samples_to_read) {
            portENTER_CRITICAL(&pending_mux);
            pending.partialReads++;
            portEXIT_CRITICAL(&pending_mux);
        }

        // Microphone self-test: gets the untouched I2S words, before the volume shift below
        i2s_raw_tap_fn_t tap = raw_tap.load();
        if (tap != nullptr) {
            tap(raw_samples, samples_read, raw_tap_ctx.load());
        }

        #ifdef VISUALIZE_WAVEFORM
            int64_t total_raw_sample = 0;
            int64_t total_shifted_sample_32bit = 0;
            int64_t total_processed_sample_32bit = 0;
            int64_t total_processed_sample_16bit = 0;
        #endif

        /**
         * @note This bit shift = (corrected bit position of sample (loaded with MSB starting at bit 32) -
         *                         increase volume by shifting left (each shift left doubles volume))
         *       15th Nov, allow -ve volume shift, i.e. decrease volume
         */
        auto overall_bit_shift = (32 - I2S_BITS_PER_SAMPLE) - volume2_pwr;
        ESP_LOGV(TAG, "volume2_pwr = %d, overall_bit_shift = %d", volume2_pwr, overall_bit_shift);

        for (auto i = 0; i < samples_read; i++) {
            /**
             * I2S mics seem to be generally 16 or 24 bit, 2's complement, MSB first.
             * This data needs to be shifted right to correct position.
             * e.g. using a raw sample from a 24 bit mic fed into a 32 bit data type as an example:
             *
             * M = Most significant data (MSB), D = data, X = discarded
             *
             * Bit pos:     31 | 30 | 29 | 28 | 27 | 26 | 25 | 24 | 23 | 22 | 21 | 20 | 19 | 18 | 17 | 16 | 15 | 14 | 13 | 12 | 11 | 10 | 9 | 8 | 7 | 6 | 5 | 4 | 3 | 2 | 1 | 0
             * Raw sample:  M    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D   D   X   X   X   X   X   X   X   X
             * Shifted:     0    0    0    0    0    0    0    0    M    D    D    D    D    D    D    D    D    D    D    D    D    D    D   D   D   D   D   D   D   D   D   D   X   X   X   X   X   X   X   X   X
             *                                                                                                                                                                        ^^^^^^^^ DISCARDED ^^^^^^^
             * Note: for esp-idf/ gcc, the sign bit seems to be preserved.
             * But this samples volume is too low, so shift left to increase volume
             *
             * volume2_pwr: 31 | 30 | 29 | 28 | 27 | 26 | 25 | 24 | 23 | 22 | 21 | 20 | 19 | 18 | 17 | 16 | 15 | 14 | 13 | 12 | 11 | 10 | 9 | 8 | 7 | 6 | 5 | 4 | 3 | 2 | 1 | 0
             * Value -1:     0    0    0    0    0    0    0    0    0    M    D    D    D    D    D    D    D    D    D    D    D    D    D   D   D   D   D   D   D   D   D   D   D
             * Value 0:      0    0    0    0    0    0    0    0    M    D    D    D    D    D    D    D    D    D    D    D    D    D    D   D   D   D   D   D   D   D   D   D  ^^^^^^^^ DISCARDED ^^^^^^^
             * Value 1:      0    0    0    0    0    0    0    M    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D   D   D   D   D   D   D   D   D   0
             * Value 2:      0    0    0    0    0    0    M    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D   D   D   D   D   D   D   D   0   0
             * Value 3:      0    0    0    0    0    M    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D   D   D   D   D   D   D   0   0   0
             * Value 4:      0    0    0    0    M    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D    D   D   D   D   D   D   0   0   0   0
             */

            #ifdef VISUALIZE_WAVEFORM
                int32_t shifted_sample = ((raw_samples[i] >> 8));
                int32_t processed_sample_32bit = shifted_sample << volume2_pwr;
                int16_t processed_sample_16bit = processed_sample_32bit;
            #else
                int32_t processed_sample_32bit = raw_samples[i] >> overall_bit_shift;
                int16_t processed_sample_16bit = processed_sample_32bit;
            #endif

            #if defined(I2S_PUI_DMM_4026_B_I2S_R) && defined(I2S_DMM_4026_ENABLE_DC_FILTER)
                // Apply DC offset removal filter for DMM-4026-B-I2S-R
                // Update the DC filter state: f = (newSample * k) + (f * (1-k))
                dc_filter_state = (processed_sample_16bit * DC_FILTER_ALPHA) + (dc_filter_state * (1.0f - DC_FILTER_ALPHA));
                
                // Remove DC offset: AC_output = sample - DC_average
                int16_t original_sample = processed_sample_16bit;
                processed_sample_16bit = processed_sample_16bit - (int16_t)dc_filter_state;
                processed_sample_32bit = processed_sample_16bit;  // Update 32-bit version too
                
                // Debug logging every 16000 samples (1 second at 16kHz)
                dc_filter_sample_count++;
                if (dc_filter_sample_count % 16000 == 0) {
                    ESP_LOGI(TAG, "DC filter: original=%d, dc_offset=%.1f, filtered=%d", 
                             original_sample, dc_filter_state, processed_sample_16bit);
                }
            #endif

            // Have we exceeded the 16 bit range?
            static_assert(sizeof(processed_sample_16bit) == 2, "check datatype of processed_sample_16bit is int16_t");
            static_assert(INT16_MAX == 32767, "INT16_MAX != 32767");
            static_assert(INT16_MIN == -32768, "INT16_MIN != -32768");

            if (processed_sample_32bit < INT16_MIN) {
                processed_sample_16bit = INT16_MIN;
                sound_clip_count++;
            } else if (processed_sample_32bit > INT16_MAX) {
                processed_sample_16bit = INT16_MAX;
                sound_clip_count++;
            }

            #ifdef ENABLE_AUTOMATIC_GAIN_ADJUSTMENT
            if (abs(processed_sample_16bit) > (INT16_MAX * SAMPLE_HIGH_LEVEL_THD)) {
                sample_high_count++;
            } else if (abs(processed_sample_16bit) > (INT16_MAX * SAMPLE_LOW_LEVEL_THD)) {
                sample_low_count++;
            }
            #endif

            if (writer != nullptr) {
                // Store into wav file buffer
                writer->buffers[writer->buf_select][writer->buf_count++] = processed_sample_16bit;

                if (writer->buf_count >= writer->buffer_size_in_samples) {
                    /**
                     * buf_ready still set means the writer has not finished saving the other
                     * buffer, which the swap below hands back to us. Wait for it rather than
                     * overwrite it: the DMA ring holds the audio meanwhile, so an SD write may
                     * take one wav buffer plus writer_wait_budget (~139 + 151 ms at 44.1 kHz)
                     * instead of one wav buffer before audio is lost. Only overwrite after that.
                     */
                    if (writer->wav_recording_in_progress && writer->buf_ready == 1) {
                        uint32_t waitedMs = 0;
                        if (writer_stuck) {
                            // Gave up last time and the writer has not finished a write since
                            // (e.g. a card pulled mid-write): do not hold up the inference feed
                            writer_overruns++;
                        } else if (wait_for_writer(waitedMs)) {
                            writer_waits++;
                            if (waitedMs > writer_wait_max_ms) writer_wait_max_ms = waitedMs;
                        } else {
                            writer_overruns++;
                            writer_stuck = true;
                        }
                    } else {
                        writer_stuck = false;
                    }

                    // Swap buffers and set buf_ready
                    writer->buf_select ^= 1;
                    writer->buf_count = 0;
                    writer->buf_ready = 1;

                    // Note: Trying to write to SD card here causes poor performance

                    // Wake up the write thread
                    if (writer->get_enable_wav_file_write() == true && i2s_TaskHandler != NULL)
                        xTaskNotify(i2s_TaskHandler, (0), eNoAction);
                }
            }

            #ifdef ELOC_AI_ENABLED

            // Check buffer exists (the TFLM build registers nothing when its model failed to load)
            if (inference != nullptr && inference->buffers[inference->buf_select] != nullptr) {
                // Store into edge-impulse buffer taking into requirement to skip if necessary
                if (skip_current >= ei_skip_rate) {
                    ESP_LOGV(TAG, "Saving sample, skip_current = %d", skip_current);

                    inference->buffers[inference->buf_select][inference->buf_count++] = processed_sample_16bit;
                    skip_current = 1;

                    if (inference->buf_count >= inference->n_samples) {
                        inference->buf_select ^= 1;
                        inference->buf_count = 0;

                        // If running inference & buffer overrun => flag
                        if (inference->status_running == true && inference->buf_ready == 1) {
                            inference_overruns++;
                        }

                        inference->buf_ready = 1;
                        // One read of the handle: the AI task clears it when it exits
                        TaskHandle_t aiTask = ei_TaskHandler;
                        if (inference->status_running == true && aiTask != NULL) {
                            ESP_LOGV(TAG, "Notifying inference task");
                            xTaskNotify(aiTask, (0), eNoAction);
                        }
                    }

                } else {
                    ESP_LOGV(TAG, "Not saving sample, skip_current = %d", skip_current);
                    skip_current++;
                }
            }

            #endif  // ELOC_AI_ENABLED

            #ifdef VISUALIZE_WAVEFORM
                total_raw_sample += raw_samples[i];
                total_processed_sample_16bit += processed_sample_16bit;
                total_shifted_sample_32bit += shifted_sample;
                total_processed_sample_32bit += processed_sample_32bit;

                // Print out every 125ms/ 8 times a second
                if (i % (i2s_sampling_rate / 8) == 0) {
                    // printf(">avg_raw_sample:%f\n", float(total_raw_sample/ samples_read));
                    // printf(">avg_shifted_sample:%f\n", float(total_shifted_sample_32bit/ samples_read));
                    // printf(">avg_processed_sample_32bit:%f\n", float(total_processed_sample_32bit/ samples_read));
                    printf(">avg_processed_sample:%f\n", float(total_processed_sample_16bit/ samples_read));
                }
            #endif
        }
    }

    if (0) {
        ESP_LOGI(TAG, "writer->buf_count = %d", writer->buf_count);
        ESP_LOGI(TAG, "writer->buf_select = %d", writer->buf_select);
        ESP_LOGI(TAG, "writer->buf_ready = %d", writer->buf_ready);

        #ifdef ELOC_AI_ENABLED

        ESP_LOGI(TAG, "inference.buf_count = %d", inference->buf_count);
        ESP_LOGI(TAG, "inference.buf_select = %d", inference->buf_select);
        ESP_LOGI(TAG, "inference.buf_ready = %d", inference->buf_ready);

        #endif  // ELOC_AI_ENABLED
    }

    // Hand the counts to log_pending() (main loop). One short critical section per read.
    if ((writer_overruns | writer_waits | inference_overruns | sound_clip_count) != 0) {
        portENTER_CRITICAL(&pending_mux);
        pending.wavOverruns += writer_overruns;
        pending.writerWaits += writer_waits;
        if (writer_wait_max_ms > pending.writerWaitMaxMs) pending.writerWaitMaxMs = writer_wait_max_ms;
        pending.infOverruns += inference_overruns;
        pending.clips += sound_clip_count;
        if (sound_clip_count > 0) pending.clipReads++;
        portEXIT_CRITICAL(&pending_mux);
    }

    // Automatic gain adjustment
    #ifdef ENABLE_AUTOMATIC_GAIN_ADJUSTMENT
    if (sample_high_count > SAMPLE_HIGH_COUNT * samples_read) {
        // TODO(oohehir): check when volume2_pwr is -ve
        if (volume2_pwr > 0) {
            volume2_pwr = volume2_pwr >> 1;
        }
        last_gain_increase = 0;
        volume_change = true;
        ESP_LOGV(TAG, "sample_high_count = %d, decreasing gain to %d", sample_high_count, volume2_pwr);
    } else if (sample_low_count < SAMPLE_LOW_COUNT * samples_read) {
        // Increase gain if not recently increased
        if (last_gain_increase > LAST_GAIN_INCREASE_THD) {
            volume2_pwr = volume2_pwr << 1;
            last_gain_increase = 0;
            volume_change = true;
            ESP_LOGV(TAG, "sample_low_count = %d, increasing gain to %d", sample_low_count, volume2_pwr);
        } else {
            last_gain_increase++;
            ESP_LOGV(TAG, "sample_low_count = %d, last_gain_increase %d", sample_low_count, last_gain_increase);
        }
    }

    // Boundary check
    if (volume2_pwr < -2) {
        volume2_pwr = -2;
    } else if (volume2_pwr > 4) {
        volume2_pwr = 4;
    }

    if (volume_change == true) {
        ESP_LOGI(TAG, "volume2_pwr = %d", volume2_pwr);
    }

    #endif

    #ifdef I2S_BUFFER_IN_PSRAM
        heap_caps_free(raw_samples);
    #else
        free(raw_samples);
    #endif

    return samples_read;
}

bool I2SMEMSSampler::wait_for_writer(uint32_t &waitedMs)
{
    // Written by the wav writer task while this one polls
    volatile int *ready = &writer->buf_ready;
    volatile bool *recording = &writer->wav_recording_in_progress;

    const TickType_t start = xTaskGetTickCount();
    bool notified = false;
    bool done = true;

    while ((*ready == 1) && *recording) {
        /**
         * The writer may be idle with this buffer still unsaved: a swap while it closes one file
         * and opens the next is not notified (get_enable_wav_file_write() is false then), so it
         * would sleep until the next swap. Notify it once it can take it. An extra notification
         * is harmless, the writer re-checks buf_ready. Same guard as the notify in read(), plus
         * "recording": the writer clears that before it deletes itself and cannot run between
         * this check and the notify (same core, lower priority), so the handle is still valid.
         */
        if (!notified && writer->get_enable_wav_file_write() && (i2s_TaskHandler != NULL)) {
            xTaskNotify(i2s_TaskHandler, (0), eNoAction);
            notified = true;
        }
        if ((xTaskGetTickCount() - start) >= writer_wait_budget) {
            done = false;
            break;
        }
        vTaskDelay(1);
    }
    waitedMs = static_cast<uint32_t>((xTaskGetTickCount() - start) * portTICK_PERIOD_MS);
    return done;
}

void I2SMEMSSampler::log_pending()
{
    PendingLog p;
    portENTER_CRITICAL(&pending_mux);
    p = pending;
    pending = {};
    portEXIT_CRITICAL(&pending_mux);

    const int64_t now_us = static_cast<int64_t>(esp_rtc_get_time_us());
    if (clip_log_last_us == 0) {
        clip_log_last_us = now_us;
    }

    if (p.wavOverruns > 0) {
        const uint32_t bufferMs = ((writer != nullptr) && (i2s_sampling_rate > 0)) ?
            static_cast<uint32_t>((writer->buffer_size_in_samples * 1000) / i2s_sampling_rate) : 0;
        ESP_LOGW(TAG, "wav buffer overrun: %u buffer(s), ~%u ms of audio lost", p.wavOverruns, p.wavOverruns * bufferMs);
    }
    if (p.writerWaits > 0) {
        ESP_LOGI(TAG, "Waited for the wav writer (slow SD card write) %u time(s), longest %u ms",
                 p.writerWaits, p.writerWaitMaxMs);
    }
    #ifdef ELOC_AI_ENABLED
    if (p.infOverruns > 0) {
        ESP_LOGW(TAG, "inference buffer overrun: %u buffer(s)", p.infOverruns);
    }
    #endif
    if (p.readErrors > 0) {
        ESP_LOGE(TAG, "Error in I2S read: %u time(s)", p.readErrors);
    }
    if (p.partialReads > 0) {
        ESP_LOGW(TAG, "Partial I2S read: %u time(s)", p.partialReads);
    }
    if (p.allocFailures > 0) {
        ESP_LOGE(TAG, "Could not allocate memory for samples: %u time(s)", p.allocFailures);
    }

    // Throttled to one warning per second: with a broken I2S clock every read clips. Same RTC
    // time base as the rate meter, which DFS cannot skew.
    clip_accum += p.clips;
    clip_reads += p.clipReads;
    if ((clip_accum > 0) && ((now_us - clip_log_last_us) >= 1000000)) {
        ESP_LOGW(TAG, "Audio sample clips occurred %u times in %u reads (last %lld ms)",
                 clip_accum, clip_reads, (now_us - clip_log_last_us) / 1000);
        clip_accum = 0;
        clip_reads = 0;
        clip_log_last_us = now_us;
    }

    // Rate meter (start_read_thread). Several windows can pile up while the main loop is busy:
    // report the worst one if any is out of tolerance, otherwise the newest.
    if (p.rateWindows > 0) {
        // Tolerate 5 %: the window boundaries are not sample-aligned
        const uint32_t tolerance = i2s_sampling_rate / 20;
        const bool low = p.rateMin < (i2s_sampling_rate - tolerance);
        const bool high = p.rateMax > (i2s_sampling_rate + tolerance);
        if (low || high) {
            const uint32_t worst = low ? p.rateMin : p.rateMax;
            ESP_LOGE(TAG, "I2S sample rate wrong: measured %u Hz, configured %u Hz (%.2fx) - audio is unusable",
                     worst, i2s_sampling_rate, static_cast<float>(worst) / static_cast<float>(i2s_sampling_rate));
        } else {
            ESP_LOGI(TAG, "I2S measured sample rate: %u Hz (configured %u Hz)", p.rateLast, i2s_sampling_rate);
        }
    }
}

void I2SMEMSSampler::start_read_thread()
{
    /**
     * Rolling sample-rate meter. A mis-divided I2S clock (see install_and_start()) is
     * invisible in the driver's own logs — it only shows up as clipping and buffer
     * overruns. Measuring how fast samples actually arrive makes it unambiguous, and
     * costs one clock read per buffer.
     *
     * The reference MUST be esp_rtc_get_time_us(), not esp_timer_get_time(). esp_timer is the
     * TG0 LACT counter divided down from APB, so dynamic frequency scaling rescales it on every
     * switch; measured ~41 % fast under the old 10/80 MHz recording profile, which made this
     * meter scream "audio is unusable" at ~11.3 kHz over a 2-day run whose audio was in fact
     * real-time to 0.03 %. The FreeRTOS tick behind ESP_LOGx timestamps is no better (~23 %
     * fast, CCOUNT-derived). esp_rtc_get_time_us() runs off the RTC slow clock, which DFS and
     * light sleep cannot touch — and unlike gettimeofday() it is monotonic, so an app or GPS
     * time-set cannot inject a false rate error. RECORDING_LOW_POWER is fixed 80 MHz now, but
     * keep this on the RTC clock so the meter stays honest if DFS is ever re-enabled.
     *
     * The RTC clock is the internal RC oscillator (CONFIG_ESP32_RTC_CLK_SRC_INT_8MD256),
     * calibrated once at boot, so it drifts ~0.1 % with temperature. That is far inside the
     * 5 % tolerance below and irrelevant for catching an 8x divider fault.
     */
    const int64_t RATE_WINDOW_US = 5000000;
    int64_t window_start_us = static_cast<int64_t>(esp_rtc_get_time_us());
    uint32_t window_samples = 0;

    /**
     * The peripheral starts filling DMA buffers the moment the driver is installed, which
     * is ~300 ms before this task starts draining them (the delay() in the main loop). Those
     * samples arrived before the first window opened, so measuring them makes the first
     * result read ~1 kHz high. Discard window 1 instead of reporting a false rate error.
     */
    bool first_window = true;

    while (enable_read) {
        // A short read is counted as partialReads in read() and reported by log_pending()
        auto samples_read = this->read();

        window_samples += samples_read;
        int64_t elapsed_us = static_cast<int64_t>(esp_rtc_get_time_us()) - window_start_us;

        if (elapsed_us >= RATE_WINDOW_US) {
            if (first_window) {
                first_window = false;
            } else {
                uint32_t measured = static_cast<uint32_t>((static_cast<int64_t>(window_samples) * 1000000LL) / elapsed_us);
                // Judged and logged by log_pending(), from the main loop
                portENTER_CRITICAL(&pending_mux);
                if (pending.rateWindows == 0) {
                    pending.rateMin = measured;
                    pending.rateMax = measured;
                } else {
                    if (measured < pending.rateMin) pending.rateMin = measured;
                    if (measured > pending.rateMax) pending.rateMax = measured;
                }
                pending.rateLast = measured;
                pending.rateWindows++;
                portEXIT_CRITICAL(&pending_mux);
            }

            window_start_us += elapsed_us;
            window_samples = 0;
        }
    }

    vTaskDelete(NULL);
}

void I2SMEMSSampler::start_read_thread_wrapper(void * _this) {
  ((I2SMEMSSampler*)_this)->start_read_thread();
}

int I2SMEMSSampler::start_read_task(int i2s_samples_to_read) {
  // logical right shift divides a number by 2, throwing out any remainders
  // Need to divide by 2 because reading bytes into a int16_t buffer
  this->i2s_samples_to_read = i2s_samples_to_read;

  // Stack 1024 * X - experimentally determined
  int ret = xTaskCreatePinnedToCore(this->start_read_thread_wrapper, "I2S read", 1024 * 4, this, TASK_PRIO_I2S, NULL, TASK_I2S_CORE);

  return ret;
}

esp_err_t I2SMEMSSampler::uninstall() {
    // stop the i2S driver
    auto ret = i2s_driver_uninstall(i2s_port);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Func: %s, i2s_driver_uninstall", __func__);
            }

    i2s_installed_and_started = false;

    return ret;
}

I2SMEMSSampler::~I2SMEMSSampler() {
}
