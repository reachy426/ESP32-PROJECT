#include "pitch.h"
#include "path.h"
#include "music.h"
#include "wire.h"
#include "esp_rom_crc.h"
#include <math.h>
#include <stdio.h>
#include <stdarg.h>
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static i2s_chan_handle_t mic, speaker;
static int32_t stereo[BLOCK][2];
static float mono[BLOCK];
static QueueHandle_t monitor;
static QueueHandle_t frames;

enum { POINTS = 320, DELAY_16K = PATH_DELAY / 3, DMA_COUNT = 3, BLOCK_US = BLOCK * 1000000 / RATE };
typedef struct {
    unsigned token;
    int64_t rx;
} Sync;
static QueueHandle_t requests;
static QueueHandle_t commands, sweeps;
static volatile unsigned lost_rx, lost_tx;

static bool dma_overflow(i2s_chan_handle_t channel, i2s_event_data_t *event, void *ctx)
{
    if (channel == mic) lost_rx++;
    else lost_tx++;
    return false;
}
static volatile unsigned rx_eof, tx_eof;

// With one read/write per descriptor, the just-freed TX buffer starts playing
// again after the other descriptors. Use the DMA phase, not the write call alone.
static bool dma_time(i2s_chan_handle_t chan, i2s_event_data_t *event, void *ctx)
{
    *(volatile unsigned *)ctx = (unsigned)esp_timer_get_time();
    return false;
}

static void sync_task(void *arg)
{
    static MusicPacket packet;
    WireHeader *h = &packet.header;
    for (;;) {
        uint8_t byte;
        if (uart_read_bytes(UART_NUM_0, &byte, 1, portMAX_DELAY) != 1 || byte != 'P') continue;
        h->magic[0] = byte;
        if (uart_read_bytes(UART_NUM_0, (uint8_t *)h + 1, 3, pdMS_TO_TICKS(20)) != 3 ||
            h->magic[1] != 'M') continue;
        size_t len = h->kind == 'P' ? sizeof packet.pcm : 0;
        uint32_t crc;
        if ((len && uart_read_bytes(UART_NUM_0, packet.pcm, len, pdMS_TO_TICKS(25)) != len) ||
            uart_read_bytes(UART_NUM_0, &crc, sizeof crc, pdMS_TO_TICKS(20)) != sizeof crc ||
            esp_rom_crc32_le(0, (const uint8_t *)&packet, sizeof *h + len) != crc) continue;
        if (h->kind == 'P') {
            music_push(packet.pcm, h->value);
        } else if (h->kind == 'S') {
            Sync sync = {h->value, esp_timer_get_time()};
            xQueueOverwrite(requests, &sync);
        } else if (h->kind == 'C' || h->kind == 'V') {
            if (h->kind == 'C' && h->value == 'M') {
                xQueueReset(commands);
                xQueueSendToFront(commands, h, 0);
            } else xQueueSend(commands, h, 0);
        }
    }
}
typedef struct {
    unsigned sequence;
    int64_t end_us;
    int filter, yin, correct, shift, io, tx;
    Meter meter;
    unsigned late, worst, rx_lost, tx_lost;
    float in[POINTS], out[POINTS];
} Frame;
static Frame capture, received;
static float delay[DELAY_16K];
static unsigned cursor;

// Compare the same source window before and after the voice path.
static void capture_input(int base)
{
    for (int i = 0; i < BLOCK; i += 3) {
        capture.in[base + i / 3] = delay[cursor];
        delay[cursor] = (mono[i] + mono[i + 1] + mono[i + 2]) / 3;
        cursor = (cursor + 1) % DELAY_16K;
    }
}

// Independent YIN measurement on Core 0, never fed into the audio path.
static float measure(const float *x)
{
    float sum = 0, power = 0;
    for (int i = 0; i < POINTS; i++) {
        sum += x[i];
        power += x[i] * x[i];
    }
    if (power - sum * sum / POINTS < POINTS * 1e-6f) return 0;
    float total = 0, left = 1, prev = 1;
    for (int lag = 1; lag <= POINTS / 2; lag++) {
        float d = 0;
        for (int i = 0; i < POINTS / 2; i++) {
            float v = x[i] - x[i + lag];
            d += v * v;
        }
        total += d;
        float val = lag * d / (total + 1e-14f);
        if (lag > 16 && prev < 0.15f && val >= prev) {
            float curve = left - 2 * prev + val;
            float dx = curve > 1e-8f ? 0.5f * (left - val) / curve : 0;
            return 16000 / (lag - 1 + fmaxf(-0.5f, fminf(0.5f, dx)));
        }
        left = prev;
        prev = val;
    }
    return prev < 0.15f ? 100 : 0;
}

typedef struct {
    PitchInfo pitch;
    float peak_rms;
    int active, worst_us, late;
} Stats;

static void start_audio(void)
{
    i2s_chan_config_t in = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    i2s_chan_config_t out = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    in.dma_frame_num = out.dma_frame_num = BLOCK;
    in.dma_desc_num = out.dma_desc_num = DMA_COUNT;
    out.auto_clear = true;
    ESP_ERROR_CHECK(i2s_new_channel(&in, NULL, &mic));
    ESP_ERROR_CHECK(i2s_new_channel(&out, &speaker, NULL));
    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = GPIO_NUM_6, .ws = GPIO_NUM_5,
                     .din = GPIO_NUM_17, .dout = I2S_GPIO_UNUSED},
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(mic, &cfg));
    ESP_ERROR_CHECK(gpio_pulldown_en(GPIO_NUM_17));
    cfg.gpio_cfg.bclk = GPIO_NUM_15;
    cfg.gpio_cfg.ws = GPIO_NUM_16;
    cfg.gpio_cfg.din = I2S_GPIO_UNUSED;
    cfg.gpio_cfg.dout = GPIO_NUM_7;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(speaker, &cfg));
    i2s_event_callbacks_t rx_events = {.on_recv = dma_time, .on_recv_q_ovf = dma_overflow};
    i2s_event_callbacks_t tx_events = {.on_sent = dma_time, .on_send_q_ovf = dma_overflow};
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(mic, &rx_events, (void *)&rx_eof));
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(speaker, &tx_events, (void *)&tx_eof));
    ESP_ERROR_CHECK(i2s_channel_enable(speaker));
    ESP_ERROR_CHECK(i2s_channel_enable(mic));
}

static void audio_task(void *arg)
{
    start_audio();
    Stats stats = {0};
    unsigned streak = 0;
    Sweep sweep;
    for (unsigned block = 1; ; block++) {
        size_t bytes;
        ESP_ERROR_CHECK(i2s_channel_read(mic, stereo, sizeof stereo, &bytes, 100));
        ESP_ERROR_CHECK(bytes == sizeof stereo ? ESP_OK : ESP_ERR_INVALID_SIZE);
        int64_t start = esp_timer_get_time();
        unsigned wake = (unsigned)start - rx_eof;
        for (int i = 0; i < BLOCK; i++) mono[i] = (stereo[i][0] >> 8) / 8388608.0f;
        int base = ((block - 1) % 10) * (BLOCK / 3);
        capture_input(base);
        WireHeader command;
        if (xQueueReceive(commands, &command, 0)) {
            if (command.kind == 'V') path_volume(command.value);
            else path_command(command.value);
        }
        PitchInfo info = path_process(mono);
        if (path_sweep(&sweep)) xQueueOverwrite(sweeps, &sweep);
        for (int i = 0; i < BLOCK; i++)
            stereo[i][0] = stereo[i][1] = (int32_t)(mono[i] * 2147483648.0f);
        for (int i = 0; i < BLOCK; i += 3) {
            capture.out[base + i / 3] = (stereo[i][0] + stereo[i + 1][0] + stereo[i + 2][0])
                                        / (3 * 2147483648.0f);
        }
        ESP_ERROR_CHECK(i2s_channel_write(speaker, stereo, sizeof stereo, &bytes, 100));
        ESP_ERROR_CHECK(bytes == sizeof stereo ? ESP_OK : ESP_ERR_INVALID_SIZE);
        int64_t written = esp_timer_get_time();
        if (base + BLOCK / 3 == POINTS) {
            capture.sequence++;
            capture.meter = path_meter(capture.sequence % 5 == 0);
            if (capture.sequence % 5 == 0) {
                capture.rx_lost = lost_rx;
                capture.tx_lost = lost_tx;
            }
            capture.end_us = start - wake;
            capture.filter = info.filter_us;
            capture.yin = info.yin_us;
            capture.correct = info.correct_us;
            capture.shift = info.shift_us;
            capture.io = (int)(written - capture.end_us) - capture.filter - capture.yin
                         - capture.correct - capture.shift;
            unsigned elapsed = (unsigned)written - tx_eof;
            capture.tx = elapsed < BLOCK_US ? (DMA_COUNT - 1) * BLOCK_US - elapsed : -1;
            xQueueOverwrite(frames, &capture);
        }
        int us = (int)(esp_timer_get_time() - start);
        if (us > stats.worst_us) stats.worst_us = us;
        if (us >= BLOCK_US) {
            stats.late++;
            capture.late++;
            if (++streak == 3) path_command('X');
        } else streak = 0;
        if ((unsigned)us > capture.worst) capture.worst = us;
        if (info.rms > stats.peak_rms) stats.peak_rms = info.rms;
        if (info.target_hz) {
            stats.active++;
            stats.pitch = info;
        }
        if (block % (RATE / BLOCK) == 0) {
            xQueueOverwrite(monitor, &stats);
            stats = (Stats){0};
        }
    }
}

// Measure a deliberately sharp A3 through the same DSP, before enabling I2S.
static float check_pitch(void)
{
    int first = -1, last = 0, cycles = 0;
    float previous = 0;
    for (int b = 0; b < RATE / BLOCK; b++) {
        for (int i = 0; i < BLOCK; i++)
            mono[i] = 0.1f * sinf((2 * 3.14159265f * 225 / RATE) * (b * BLOCK + i));
        pitch_process(mono);
        for (int i = 0; i < BLOCK; i++) {
            if (b >= 150 && previous < 0 && mono[i] >= 0) {
                last = b * BLOCK + i;
                if (first < 0) first = last;
                else cycles++;
            }
            previous = mono[i];
        }
    }
    pitch_reset();
    return cycles ? (float)RATE * cycles / (last - first) : 0;
}

static void send_line(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void send_line(const char *format, ...)
{
    char line[256];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (n > 0 && n < (int)sizeof line) uart_write_bytes(UART_NUM_0, line, n);
}

static float db(float v) { return 20 * log10f(fmaxf(v, 1e-7f)); }

static void send_meter(void)
{
    const Meter *m = &received.meter;
    send_line("Q,%u,%c,%d,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.3f,%.1f,%.1f,%.1f,%u,%u,%u,%u,%u,%u,%u,%u,%u,%d,%u,%u,%u\n",
              received.sequence, m->mode, m->gain_db, m->reason, db(m->mic), db(m->peak),
              db(m->output), db(m->out_peak), db(m->noise), m->correlation, -db(m->limiter),
              m->feedback, m->frequency, m->clips, m->pops, m->limited, m->cancellation,
              m->trips, received.rx_lost, received.tx_lost, received.late, received.worst,
              m->volume, m->repaired, music_drops(), music_underruns());
}

void app_main(void)
{
    float check = check_pitch();
    monitor = xQueueCreate(1, sizeof(Stats));
    frames = xQueueCreate(1, sizeof(Frame));
    requests = xQueueCreate(1, sizeof(Sync));
    commands = xQueueCreate(8, sizeof(WireHeader));
    sweeps = xQueueCreate(1, sizeof(Sweep));
    ESP_ERROR_CHECK(monitor && frames && requests && commands && sweeps ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(uart_set_baudrate(UART_NUM_0, LINK_BAUD));
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 16384, 1024, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_set_rx_full_threshold(UART_NUM_0, 80));
    ESP_ERROR_CHECK(uart_set_rx_timeout(UART_NUM_0, 2));
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(sync_task, "sync", 3072, NULL, 10, NULL, 0)
                    == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    BaseType_t ok = xTaskCreatePinnedToCore(audio_task, "pitch", 6144, NULL, 21, NULL, 1);
    ESP_ERROR_CHECK(ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    Stats stats;
    static Sweep sweep;
    int band = 0;
    while (xQueueReceive(frames, &received, portMAX_DELAY)) {
        bool playing = received.meter.mode == 'P';
        float input = playing ? 0 : measure(received.in), output = measure(received.out);
        Sync sync = {0};
        xQueueReceive(requests, &sync, 0);
        // Echo the probe's reception time separately from transmit time so
        // waiting for the next 20 ms report does not bias clock alignment.
        int64_t sent = esp_timer_get_time();
        send_line("F0,%u,%.2f,%.2f,%lld,%lld,%u,%lld,%d,%d,%d,%d,%d,%d,%d,%d,%c,%d\n",
               received.sequence, input, output, received.end_us, sent, sync.token, sync.rx,
               BLOCK_US, PATH_DELAY * 1000000 / RATE, received.filter, received.yin, received.correct,
               received.shift, received.io, received.tx, received.meter.mode, received.meter.gain_db);
        if (received.sequence % 5 == 0) send_meter();
        if (xQueueReceive(sweeps, &sweep, 0)) band = 0;
        if (band < sweep.count) {
            send_line("BAND,%d,%d,%.1f,%.2f,%.3f,%.2f\n", band, sweep.count,
                      sweep.hz[band], sweep.db[band], sweep.thd[band], sweep.gbf);
            band++;
        }
        if (!xQueueReceive(monitor, &stats, 0)) continue;
        send_line("PITCH 48k test=225->%.2fHz mic=%.1fdBFS voiced=%d/500 f0=%.1f target=%.1f shift=%+.1fc max=%dus late=%d\n",
               check, 20 * log10f(stats.peak_rms + 1e-9f), stats.active, stats.pitch.hz,
               stats.pitch.target_hz, stats.pitch.cents, stats.worst_us, stats.late);
    }
}
