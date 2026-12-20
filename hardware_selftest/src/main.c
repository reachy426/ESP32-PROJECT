#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include "esp_check.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "status_led.h"

enum { RATE = 16000, FRAMES = 160, PER_SEC = RATE / FRAMES, SETTLE = 20 };
static i2s_chan_handle_t mic, speaker;
static int32_t rx[FRAMES][2], tx[FRAMES][2];
static int32_t delay_line[14][FRAMES]; // 140 ms plus six 10 ms TX DMA buffers

static esp_err_t start_audio(void)
{
    i2s_chan_config_t in = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    i2s_chan_config_t out = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    in.dma_frame_num = out.dma_frame_num = FRAMES;
    out.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&in, NULL, &mic), "audio", "RX");
    ESP_RETURN_ON_ERROR(i2s_new_channel(&out, &speaker, NULL), "audio", "TX");
    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = { .mclk = I2S_GPIO_UNUSED, .bclk = GPIO_NUM_6, .ws = GPIO_NUM_5,
                      .dout = I2S_GPIO_UNUSED, .din = GPIO_NUM_17 },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(mic, &cfg), "audio", "INMP441");
    ESP_RETURN_ON_ERROR(gpio_pulldown_en(GPIO_NUM_17), "audio", "SD pull-down");
    cfg.gpio_cfg.bclk = GPIO_NUM_15;
    cfg.gpio_cfg.ws = GPIO_NUM_16;
    cfg.gpio_cfg.dout = GPIO_NUM_7;
    cfg.gpio_cfg.din = I2S_GPIO_UNUSED;
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(speaker, &cfg), "audio", "MAX98357A");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(speaker), "audio", "enable TX");
    return i2s_channel_enable(mic);
}

static esp_err_t transfer(void)
{
    size_t n;
    ESP_RETURN_ON_ERROR(i2s_channel_write(speaker, tx, sizeof tx, &n, 300), "audio", "write");
    if (n != sizeof tx) return ESP_ERR_INVALID_SIZE;
    ESP_RETURN_ON_ERROR(i2s_channel_read(mic, rx, sizeof rx, &n, 300), "audio", "read");
    return n == sizeof rx ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

static float dbfs(float amplitude)
{
    return 20 * log10f(amplitude / 8388608.0f);
}

// Goertzel, ten complete 1 kHz cycles per block.
static float tone_power(void)
{
    const float c = 2 * cosf(2 * M_PI * 1000 / RATE);
    float a = 0, b = 0;
    for (int i = 0; i < FRAMES; ++i) {
        float next = (rx[i][0] >> 8) + c * a - b;
        b = a;
        a = next;
    }
    return 2 * (a*a + b*b - c*a*b) / (FRAMES * FRAMES);
}

static esp_err_t run_tests(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash;
    ESP_RETURN_ON_ERROR(esp_flash_get_size(NULL, &flash), "system", "flash");
    printf("[1/4] %s rev %d.%02d, %d cores, %d MHz, IDF %s, flash=%lu MiB, PSRAM=%zu MiB, free heap=%lu B\n",
           CONFIG_IDF_TARGET, chip.revision / 100, chip.revision % 100, chip.cores,
           CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, esp_get_idf_version(), (unsigned long)(flash >> 20),
           esp_psram_get_size() >> 20, (unsigned long)esp_get_free_heap_size());
    ESP_RETURN_ON_ERROR(start_audio(), "audio", "start");
    float noise = 0, tone = 0;
    for (int b = -SETTLE; b < SETTLE; ++b) {
        ESP_RETURN_ON_ERROR(transfer(), "audio", "background");
        if (b >= 0) noise += tone_power();
    }
    noise = sqrtf(noise / SETTLE);

    printf("[2/4] speaker 1000 Hz, 3 s\n");
    for (int i = 0; i < FRAMES; ++i)
        tx[i][0] = tx[i][1] = (int32_t)(134217728 * sinf(2 * M_PI * 1000 * i / RATE));
    int64_t start = esp_timer_get_time();
    for (int b = 0; b < 3 * PER_SEC; ++b) {
        ESP_RETURN_ON_ERROR(transfer(), "audio", "speaker");
        if (b >= SETTLE) tone += tone_power();
    }
    tone = sqrtf(tone / (3 * PER_SEC - SETTLE));
    bool heard = tone > 4 * fmaxf(noise, 16);
    memset(tx, 0, sizeof tx);
    printf("speaker %lld ms, 1kHz background=%.1f tone=%.1f dBFS %s\n",
           (esp_timer_get_time() - start) / 1000, dbfs(noise), dbfs(tone), heard ? "PASS" : "FAIL");
    for (int b = 0; b < SETTLE; ++b)
        ESP_RETURN_ON_ERROR(transfer(), "audio", "drain");

    printf("[3/4] microphone 3 s, speak now\n");
    int64_t sum = 0, squares = 0;
    int peak = 0, clipped = 0;
    start = esp_timer_get_time();
    for (int b = 0; b < 3 * PER_SEC; ++b) {
        ESP_RETURN_ON_ERROR(transfer(), "audio", "record");
        for (int i = 0; i < FRAMES; ++i) {
            int x = rx[i][0] >> 8;
            sum += x;
            squares += (int64_t)x * x;
            if (abs(x) > peak) peak = abs(x);
            if (abs(x) >= 8388607) ++clipped;
        }
    }
    double mean = (double)sum / (3 * RATE);
    float rms = sqrt(fmax(0, (double)squares / (3 * RATE) - mean * mean));
    bool recorded = rms > 0 && !clipped;
    printf("mic %lld ms, %d samples, AC RMS=%.1f dBFS peak=%.1f dBFS clipped=%d %s\n",
           (esp_timer_get_time() - start) / 1000, 3 * RATE, dbfs(rms), dbfs(peak), clipped,
           recorded ? "PASS" : "FAIL");

    printf("[4/4] live echo 5 s, speak now\n");
    start = esp_timer_get_time();
    int active = 0;
    for (int b = 0; b < 5 * PER_SEC; ++b) {
        int32_t *slot = delay_line[b % 14];
        for (int i = 0; i < FRAMES; ++i) {
            int32_t y = slot[i] / 2;
            if (y > 134217728) y = 134217728;
            if (y < -134217728) y = -134217728;
            tx[i][0] = tx[i][1] = y;
            if (y) ++active;
        }
        ESP_RETURN_ON_ERROR(transfer(), "audio", "echo");
        for (int i = 0; i < FRAMES; ++i) slot[i] = rx[i][0];
    }
    int64_t elapsed = esp_timer_get_time() - start;
    memset(tx, 0, sizeof tx);
    for (int b = 0; b < SETTLE; ++b)
        ESP_RETURN_ON_ERROR(transfer(), "audio", "silence");
    printf("echo %lld ms, %d frames, nonzero=%d %s\n",
           elapsed / 1000, 5 * RATE, active, active ? "PASS" : "FAIL");
    return heard && recorded && active ? ESP_OK : ESP_FAIL;
}

void app_main(void)
{
    TaskHandle_t led = status_led_start();
    esp_err_t err = run_tests();
    if (speaker) i2s_channel_disable(speaker);
    if (mic) i2s_channel_disable(mic);
    xTaskNotifyGive(led);
    printf("SELFTEST %s\n", esp_err_to_name(err));
}
