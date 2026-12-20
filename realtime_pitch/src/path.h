#pragma once
#include "pitch.h"

enum { PATH_DELAY = DELAY + BLOCK + 3 }; // pitch, limiter, impulse lookahead

// Meter levels are linear until serialized outside the audio task.
typedef struct {
    float mic, peak, output, out_peak, noise, correlation, limiter, feedback, frequency;
    unsigned clips, pops, limited, cancellation, trips;
    char mode;
    int gain_db, reason, volume;
    unsigned repaired;
} Meter;

typedef struct {
    int count;
    float hz[12], db[12], thd[12], gbf;
} Sweep;

void path_command(char command);
void path_volume(unsigned percent);
PitchInfo path_process(float samples[BLOCK]);
Meter path_meter(int reset);
int path_sweep(Sweep *result);
