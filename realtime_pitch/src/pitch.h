#pragma once

// One mono stream, normalized to ±1. Each call processes exactly 2 ms in place.
enum { RATE = 48000, BLOCK = 96, DELAY = 528 };
typedef struct {
    float hz, target_hz, cents, rms;
    int filter_us, yin_us, correct_us, shift_us;
    int cancelled;
} PitchInfo;
void pitch_reset(void);
PitchInfo pitch_process(float samples[BLOCK]);
