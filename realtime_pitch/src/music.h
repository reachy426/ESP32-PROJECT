#pragma once
#include <stdint.h>

// Serial task: one complete, validated MUSIC_SAMPLES packet per call.
void music_push(const int16_t *samples, uint8_t seq);

// Audio task: reset on either mode transition. Counters survive resets.
void music_reset(void);
void music_render(float *out); // BLOCK mono samples, peak <= 0.0625
unsigned music_drops(void);
unsigned music_underruns(void);
