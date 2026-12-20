#include "status_led.h"
#include <stdio.h>
#include "driver/rmt_tx.h"

static rmt_channel_handle_t channel;
static rmt_encoder_handle_t encoder;

static void light(uint8_t green, uint8_t blue)
{
    uint8_t grb[] = {green, 0, blue};
    rmt_transmit_config_t config = {0};
    ESP_ERROR_CHECK(rmt_transmit(channel, encoder, grb, sizeof grb, &config));
    ESP_ERROR_CHECK(rmt_tx_wait_all_done(channel, 100));
}

static void blink(void *arg)
{
    bool on = false;
    printf("LED fast 100 ms half-period\n");
    do {
        on = !on;
        light(0, on ? 16 : 0);
    } while (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)));
    printf("LED slow 750 ms half-period\n");
    for (;;) {
        on = !on;
        light(on ? 16 : 0, 0);
        vTaskDelay(pdMS_TO_TICKS(750));
    }
}

TaskHandle_t status_led_start(void)
{
    rmt_tx_channel_config_t config = {
        .gpio_num = GPIO_NUM_48, .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10000000, .mem_block_symbols = 48, .trans_queue_depth = 1,
    };
    // WS2812: 100 ns ticks, GRB most significant bit first.
    rmt_bytes_encoder_config_t bytes = {
        .bit0 = {.level0 = 1, .duration0 = 4, .duration1 = 9},
        .bit1 = {.level0 = 1, .duration0 = 8, .duration1 = 5},
        .flags.msb_first = 1,
    };
    ESP_ERROR_CHECK(rmt_new_tx_channel(&config, &channel));
    ESP_ERROR_CHECK(rmt_new_bytes_encoder(&bytes, &encoder));
    ESP_ERROR_CHECK(rmt_enable(channel));
    for (int i = 1; i <= 3; ++i) {
        light(16, 16);
        printf("LED GPIO48 startup %d/3\n", i);
        vTaskDelay(pdMS_TO_TICKS(250));
        light(0, 0);
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    TaskHandle_t task;
    if (xTaskCreate(blink, "led", 3072, NULL, 2, &task) != pdPASS)
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    return task;
}
