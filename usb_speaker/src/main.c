#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/i2s_std.h"
#include "driver/uart.h"
#include "esp_rom_crc.h"

enum { RATE = 32000, SAMPLES = RATE / 100, PORT = UART_NUM_0 };
static const uint8_t sync_word[] = {'P', 'C', 'M', '!'};
static int16_t stereo[SAMPLES][2];
static struct {
    int16_t pcm[SAMPLES];
    uint32_t crc;
} packet;

static void report(int count, int bad, int peak)
{
    char line[80];
    int len = snprintf(line, sizeof line, "ESP-AUDIO packets=%d crc_errors=%d peak=%d\n", count, bad, peak);
    uart_write_bytes(PORT, line, len);
}

void app_main(void)
{
    uart_config_t serial = {
        .baud_rate = 1000000, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1, .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_param_config(PORT, &serial));
    ESP_ERROR_CHECK(uart_set_pin(PORT, GPIO_NUM_43, GPIO_NUM_44, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(uart_driver_install(PORT, 16384, 0, 0, NULL, 0));
    i2s_chan_handle_t speaker;
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    channel.auto_clear = true;
    channel.dma_frame_num = SAMPLES;
    ESP_ERROR_CHECK(i2s_new_channel(&channel, &speaker, NULL));
    i2s_std_config_t audio = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = { .mclk = I2S_GPIO_UNUSED, .bclk = GPIO_NUM_15, .ws = GPIO_NUM_16,
                      .dout = GPIO_NUM_7, .din = I2S_GPIO_UNUSED },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(speaker, &audio));
    ESP_ERROR_CHECK(i2s_channel_enable(speaker));
    int count = 0, bad = 0, peak = 0, matched = 0;
    for (;;) {
        uint8_t byte;
        if (uart_read_bytes(PORT, &byte, 1, pdMS_TO_TICKS(500)) != 1) {
            report(count, bad, peak);
            matched = 0;
            continue;
        }
        matched = byte == sync_word[matched] ? matched + 1 : (byte == sync_word[0]);
        if (matched != sizeof sync_word) continue;
        matched = 0;
        if (uart_read_bytes(PORT, &packet, sizeof packet, pdMS_TO_TICKS(100)) != sizeof packet ||
            esp_rom_crc32_le(0, (uint8_t *)packet.pcm, sizeof packet.pcm) != packet.crc) {
            ++bad;
            continue;
        }
        for (int i = 0; i < SAMPLES; ++i) {
            int sample = packet.pcm[i];
            if (abs(sample) > peak) peak = abs(sample);
            stereo[i][0] = stereo[i][1] = sample;
        }
        size_t written;
        ESP_ERROR_CHECK(i2s_channel_write(speaker, stereo, sizeof stereo, &written, portMAX_DELAY));
        if (++count % 100 == 0) {
            report(count, bad, peak);
            peak = 0;
        }
    }
}
