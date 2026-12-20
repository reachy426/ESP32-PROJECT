#pragma once

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef LAB_KEY
#define LAB_KEY "C"
#endif
#ifndef LAB_SCALE
#define LAB_SCALE "chromatic"
#endif

// Frame i is centered at 10 + 2*i ms. Unvoiced frames have f0 = 0.
typedef struct {
    int n;
    double *f0, *shift, *target;
    double ms[4]; // decimation, YIN, postprocessing, correction
} Track;

typedef struct {
    int index, midi;
    double offset, start, end; // cents, seconds, seconds
} Note;

typedef struct {
    const char *name;
    Track pre, post;
    Note notes[64];
    int count;
    double mean[2], max[2], voiced[2];
} Result;

// Audio buffers are mono 48 kHz unless decimated. Caller owns returned arrays.
double *read_wav(const char *path, int *n, int *channels, int *bits);
void write_wav(const char *path, const double *x, int n);
double now_ms(void);
double median(double *values, int n);
double *decimate(const double *x, int n);
Track analyze(const double *x, int n, int correct);
double nearest_scale_note(double midi);
double *psola(const double *x, int n, const Track *track, double extra);
void finalize(double *x, int n);
double *resample_shift(const double *x, int n, double ratio, int *out_n);
void timbre(const double *x, int n, double out[4]);
void plots(const Result results[4]);
