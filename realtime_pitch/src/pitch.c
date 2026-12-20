#include "pitch.h"
#include <math.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_timer.h"
static inline unsigned stamp(void) { return (unsigned)esp_timer_get_time(); }
#else
#include <time.h>
static inline unsigned stamp(void) { return (unsigned)((double)clock() * 1e6 / CLOCKS_PER_SEC); }
#endif

enum { RING = 2048, HOP = BLOCK / 3, MAX_LAG = 160, WINDOW = 2 * MAX_LAG };
_Static_assert(DELAY > MAX_LAG * 3 && DELAY + MAX_LAG * 3 + BLOCK < RING, "delay tap outside history");

static struct {
    float audio[RING], history[WINDOW + HOP], diff[MAX_LAG + 1];
    unsigned head, refresh;
    float previous, hp, lp1, lp2;
    float recent[3], trend, note, shift, period, offset, mix;
    int voiced, coast;
} s;

void pitch_reset(void)
{
    memset(&s, 0, sizeof s);
}

// Sliding YIN: update each lag with the 32 entering and leaving pairs.
// Recompute one lag per hop to bound floating-point drift indefinitely.
static float detect(float *rms)
{
    const float *x = s.history + MAX_LAG;
    float power = 0;
    for (int i = HOP; i < MAX_LAG + HOP; i++) power += x[i] * x[i];
    *rms = sqrtf(power / MAX_LAG);
    int refresh = 1 + s.refresh++ % MAX_LAG;
    for (int lag = 1; lag <= MAX_LAG; lag++) {
        const float *y = x - lag;
        float d = s.diff[lag];
        if (lag == refresh) {
            d = 0;
            for (int i = HOP; i < MAX_LAG + HOP; i++) {
                float v = x[i] - y[i];
                d += v * v;
            }
        } else {
            for (int i = 0; i < HOP; i++) {
                float old = x[i] - y[i], next = x[MAX_LAG + i] - y[MAX_LAG + i];
                d += next * next - old * old;
            }
        }
        s.diff[lag] = d > 0 ? d : 0;
    }
    if (*rms < 0.001f) return 0;
    float sum = 0, prev = 1, left = 1;
    for (int lag = 1; lag <= MAX_LAG; lag++) {
        sum += s.diff[lag];
        float v = s.diff[lag] * lag / (sum + 1e-14f);
        if (lag > 16 && prev < 0.15f && v >= prev) {
            float curvature = left - 2 * prev + v;
            float delta = curvature > 1e-8f ? 0.5f * (left - v) / curvature : 0;
            return 16000.0f / (lag - 1 + fmaxf(-0.5f, fminf(delta, 0.5f)));
        }
        left = prev;
        prev = v;
    }
    return prev < 0.15f ? 100.0f : 0;
}

static void correct(PitchInfo *info)
{
    if (!info->hz) {
        s.voiced = 0;
        s.shift = 0;
        return;
    }
    float midi = 69 + 12 * log2f(info->hz / 440);
    s.recent[s.voiced % 3] = midi;
    if (++s.voiced < 3) return;
    float a = s.recent[0], b = s.recent[1], c = s.recent[2];
    midi = fmaxf(fminf(a, b), fminf(fmaxf(a, b), c));
    if (s.voiced == 3 || fabsf(midi - s.trend) > 2) {
        s.trend = midi;
        s.note = ceilf(midi - 0.5f);
        s.shift = 0;
    }
    // Slow target selection preserves vibrato. Ties go to the lower semitone.
    s.trend += 0.05554f * (midi - s.trend);
    // Avoid alternating correction direction at the half-semitone boundary.
    if (fabsf(s.trend - s.note) > 0.58f) s.note = ceilf(s.trend - 0.5f);
    float note = s.note;
    float error = fmaxf(-0.5f, fminf(0.5f, note - s.trend));
    float want = fabsf(error) < 0.12f ? 0 : error;
    s.shift += 0.06449f * (want - s.shift); // 30 ms
    info->target_hz = 440 * exp2f((note - 69) / 12);
    info->cents = 100 * s.shift;
    float period = RATE / (440 * exp2f((midi - 69) / 12));
    if (!s.mix) s.period = period;
    else s.period += 0.25f * (period - s.period);
}

static inline float tap(unsigned pos, float offset)
{
    int i = (int)floorf(offset);
    float frac = offset - i;
    float a = s.audio[(pos + i) & (RING - 1)];
    return a + frac * (s.audio[(pos + i + 1) & (RING - 1)] - a);
}

PitchInfo pitch_process(float samples[BLOCK])
{
    unsigned begin = stamp();
    memmove(s.history, s.history + HOP, WINDOW * sizeof(float));
    for (int i = 0; i < BLOCK; i++) {
        float x = samples[i];
        s.hp = x - s.previous + 0.98958f * s.hp; // DC blocker, 80 Hz
        s.previous = x;
        s.audio[s.head++ & (RING - 1)] = s.hp;
        // Butterworth low-pass at 4 kHz before 3:1 decimation, detection only.
        float y = 0.04949f * s.hp + s.lp1;
        s.lp1 = 0.09898f * s.hp + 1.27963f * y + s.lp2;
        s.lp2 = 0.04949f * s.hp - 0.47759f * y;
        if (i % 3 == 2) s.history[WINDOW + i / 3] = y;
    }
    PitchInfo info = {0};
    unsigned filtered = stamp();
    info.hz = detect(&info.rms);
    unsigned detected = stamp();
    float period = s.period;
    correct(&info);
    unsigned corrected = stamp();
    if (!s.mix) period = s.period;
    float period_step = (s.period - period) / BLOCK;
    float step = exp2f(s.shift / 12) - 1;
    // A zero correction means unity playback rate, not zero phase offset.
    // Crossfading to dry there can cancel a sustained vowel. Coast through
    // brief YIN dropouts, then release on genuinely unvoiced material.
    if (s.voiced >= 3 && (s.mix || fabsf(s.shift) >= 0.005f)) s.coast = 5;
    else if (s.coast) s.coast--;
    int wet = s.coast > 0;
    float component_power = 0, mixed_power = 0;
    for (int i = 0; i < BLOCK; i++) {
        unsigned pos = s.head - BLOCK - DELAY + i;
        float dry = s.audio[pos & (RING - 1)];
        s.mix = wet ? fminf(1, s.mix + 1.0f / 192) : fmaxf(0, s.mix - 1.0f / 192);
        if (s.mix > 0) {
            // Pitch-synchronous overlap-add: taps one local period apart,
            // each reading at the corrected rate. Wrap at zero weight.
            period += period_step;
            s.offset += step;
            while (s.offset >= period) s.offset -= period;
            if (s.offset < 0) s.offset += period;
            float t = s.offset / period;
            float weight = t * t * (3 - 2 * t);
            float a = tap(pos, s.offset), b = tap(pos, s.offset - period);
            float u = (1 - s.mix) * dry, v = s.mix * (1 - weight) * a, w = s.mix * weight * b;
            samples[i] = u + v + w;
            component_power += u * u + v * v + w * w;
            mixed_power += samples[i] * samples[i];
        } else {
            s.offset = 0;
            samples[i] = dry;
        }
    }
    // Detect >6 dB destructive summation in the actual overlapping taps.
    info.cancelled = component_power > BLOCK * 1e-6f && mixed_power < 0.25f * component_power;
    info.filter_us = filtered - begin;
    info.yin_us = detected - filtered;
    info.correct_us = corrected - detected;
    info.shift_us = stamp() - corrected;
    return info;
}
