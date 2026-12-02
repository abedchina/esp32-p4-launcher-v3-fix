/*
 * ES8311 codec + I2S0 (NS4150 amplifier on BOARD_AUDIO_PA), configured once at BOARD_AUDIO_RATE (16-bit stereo) and
 * never reconfigured. Full duplex: TX = speaker (the PA is switched by
 * esp_codec_dev), RX = the board's microphone on the ES8311 ADC. The ADC sends
 * the mic in the left slot; the right slot stays empty (no DAC reference).
 * RX runs all the time on the TX clock; bsp_mic_flush() drops stale DMA data
 * before a reader starts.
 */
#include "board_internal.h"
#include "board_pins.h"

#include "esp_log.h"
#include "esp_check.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "audio";

#define MCLK_MULTIPLE 256
#define MIC_DEFAULT_DB 30
#define MIC_CHUNK      240              /* stereo frames per I2S read (5 ms at 48 kHz) */

static i2s_chan_handle_t s_tx, s_rx;
static esp_codec_dev_handle_t s_codec;
static bool s_mic;
static int16_t s_mic_buf[MIC_CHUNK * 2];

esp_err_t bsp_audio_init(void)
{
    if (s_codec) return ESP_OK;
    i2c_master_bus_handle_t bus = board_i2c_bus();
    if (!bus) return ESP_ERR_INVALID_STATE;
    if (i2c_master_probe(bus, ES8311_CODEC_DEFAULT_ADDR >> 1, 50) != ESP_OK) {
        ESP_LOGW(TAG, "ES8311 not found on I2C");
        return ESP_ERR_NOT_FOUND;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;         /* underrun plays silence, not the last buffer */
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 480;       /* 10 ms per descriptor at 48 kHz */
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, &s_rx), TAG, "i2s channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(BOARD_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_I2S_MCLK,
            .bclk = BOARD_I2S_BCLK,
            .ws   = BOARD_I2S_WS,
            .dout = BOARD_I2S_DOUT,
            .din  = BOARD_I2S_DIN,
        },
    };
    std_cfg.clk_cfg.mclk_multiple = MCLK_MULTIPLE;
    esp_err_t err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_rx, &std_cfg);
    if (err == ESP_OK) err = i2s_channel_enable(s_tx);
    if (err == ESP_OK) err = i2s_channel_enable(s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S init failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_tx);
        i2s_del_channel(s_rx);
        s_tx = s_rx = NULL;
        return err;
    }

    audio_codec_i2c_cfg_t i2c_cfg = { .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = bus };
    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_NUM_0, .tx_handle = s_tx, .rx_handle = s_rx };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    es8311_codec_cfg_t es_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = BOARD_AUDIO_PA,
        .use_mclk = true,
        .no_dac_ref = true,             /* right ADC slot empty, not the speaker signal */
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 },
        .mclk_div = MCLK_MULTIPLE,
    };
    const audio_codec_if_t *codec_if = ctrl_if && data_if && gpio_if ? es8311_codec_new(&es_cfg) : NULL;
    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
        .codec_if = codec_if,
        .data_if = data_if,
    };
    s_codec = codec_if ? esp_codec_dev_new(&dev_cfg) : NULL;
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .channel_mask = 0x03,
        .sample_rate = BOARD_AUDIO_RATE,
    };
    if (!s_codec || esp_codec_dev_open(s_codec, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "ES8311 setup failed");
        return ESP_FAIL;
    }
    esp_codec_dev_set_out_vol(s_codec, 60);
    s_mic = esp_codec_dev_set_in_gain(s_codec, MIC_DEFAULT_DB) == ESP_CODEC_DEV_OK;

    board_set_cap(BSP_CAP_AUDIO);
    ESP_LOGI(TAG, "ES8311 ready, %d Hz 16-bit stereo, mic %s", BOARD_AUDIO_RATE, s_mic ? "on" : "off");
    return ESP_OK;
}

int bsp_audio_rate(void)
{
    return BOARD_AUDIO_RATE;
}

size_t bsp_audio_write(const int16_t *stereo, size_t frames, uint32_t timeout_ms)
{
    if (!s_codec) return 0;
    size_t written = 0;
    i2s_channel_write(s_tx, stereo, frames * 4, &written, pdMS_TO_TICKS(timeout_ms));
    return written / 4;
}

void bsp_audio_volume(int percent)
{
    if (!s_codec) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    esp_codec_dev_set_out_vol(s_codec, percent);
}

bool bsp_mic_present(void)
{
    return s_mic;
}

/* One reader at a time (the AUDI service serialises them). */
size_t bsp_mic_read(int16_t *mono, size_t frames, uint32_t timeout_ms)
{
    if (!s_mic || !mono) return 0;
    TickType_t start = xTaskGetTickCount(), limit = pdMS_TO_TICKS(timeout_ms);
    size_t done = 0;
    while (done < frames) {
        size_t want = frames - done < MIC_CHUNK ? frames - done : MIC_CHUNK;
        TickType_t waited = xTaskGetTickCount() - start;
        if (waited > limit) break;
        size_t got = 0;
        i2s_channel_read(s_rx, s_mic_buf, want * 4, &got, limit - waited);
        got /= 4;
        for (size_t i = 0; i < got; i++) mono[done + i] = s_mic_buf[i * 2];     /* left slot */
        done += got;
        if (got < want) break;              /* timed out */
    }
    return done;
}

void bsp_mic_flush(void)
{
    if (!s_mic) return;
    size_t got;
    do {
        got = 0;
        i2s_channel_read(s_rx, s_mic_buf, sizeof(s_mic_buf), &got, 0);
    } while (got == sizeof(s_mic_buf));
}

void bsp_mic_gain(int db)
{
    if (!s_mic) return;
    if (db < 0) db = 0;
    if (db > 42) db = 42;
    esp_codec_dev_set_in_gain(s_codec, (float)db);
}
