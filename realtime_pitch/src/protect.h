#pragma once
#include "pitch.h"

// Audio thread only, before pitch processing. Reference is the previous block
// actually sent to the speaker. A (0) and B (1) share the howling guard;
// only B reduces echo and noise. Mute/test (2) disarms and clears the trip.
void protect_input(float x[BLOCK], const float reference[BLOCK], int mode, float gain, int voiced);
float protect_noise(void);      // estimated ambient RMS, linear
float protect_reduction(void);  // notch depth at its center, positive dB
float protect_frequency(void);  // notch center in Hz, zero when inactive
int protect_trip(void);         // caller must latch mute
