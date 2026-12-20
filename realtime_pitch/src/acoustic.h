#pragma once
#include "pitch.h"

// Call on the audio thread. Only start on explicit request. Send out unchanged
// to the speaker, with no monitor mix, gain or nonlinear processing.
void acoustic_start(void);
int acoustic_block(const float mic[BLOCK], float out[BLOCK]); // 1 running, 0 silent/done

// Number of completed bands copied. Absolute mic/speaker dB and H2+H3 THD %;
// NAN means insufficient signal, clipping or unresolved harmonics.
int acoustic_results(float *hz, float *db, float *thd, int capacity);
// Total forward gain in dB, not gain to add. NAN until all bands are valid.
float acoustic_gbf(void);
