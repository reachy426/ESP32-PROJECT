#include "acoustic.h"
#include <math.h>
#include <string.h>

// Integer cycles in each 100 ms window, with H3 below Nyquist.
static const int tones[] = {120, 180, 250, 400, 630, 1000, 1400, 2000, 2800, 4000, 5600, 7200};
static const float peak = 0.014f, tau = 6.283185307f;
enum {
    BANDS = sizeof tones / sizeof tones[0], WINDOW = RATE / (10 * BLOCK),
    ON = 2 * WINDOW, MEASURE = 4 * WINDOW, READINGS = 3,
    OFF = MEASURE + READINGS * WINDOW, END = OFF + WINDOW, FADE = RATE / 50
};
_Static_assert(RATE == 10 * WINDOW * BLOCK, "need whole blocks per window");

typedef struct { float re, im; } Bin;
static struct {
    int active, completed, block, clipped;
    float step_sin, step_cos, db[BANDS], thd[BANDS];
    Bin bins[1 + READINGS][3]; // ambient, then steady-state measurements
} s;

void acoustic_start(void)
{
    memset(&s, 0, sizeof s);
    s.active = 1;
}

static float power(Bin b)
{
    return b.re * b.re + b.im * b.im;
}

static void finish_band(void)
{
    int band = s.completed;
    s.db[band] = s.thd[band] = NAN;
    if (s.clipped) return;

    float signal[3], noise[3];
    for (int h = 0; h < 3; h++) {
        Bin mean = {0};
        for (int i = 1; i <= READINGS; i++) {
            mean.re += s.bins[i][h].re / READINGS;
            mean.im += s.bins[i][h].im / READINGS;
        }
        float scatter = 0;
        for (int i = 1; i <= READINGS; i++) {
            Bin b = s.bins[i][h];
            scatter += power((Bin){b.re - mean.re, b.im - mean.im});
        }
        // Reject both pre-existing tones and unstable returns. Use twice the
        // standard error of the coherent mean as the in-test noise amplitude.
        signal[h] = power(mean);
        noise[h] = fmaxf(power(s.bins[0][h]), 4 * scatter / (READINGS * (READINGS - 1)));
    }
    float scale = 2.0f / (WINDOW * BLOCK);
    float amplitude = sqrtf(signal[0]) * scale;
    if (amplitude < 1e-5f || signal[0] <= 16 * noise[0]) return;
    s.db[band] = 20 * log10f(amplitude / peak);
    float harmonics = signal[1] + signal[2];
    if (harmonics > 4 * (noise[1] + noise[2]))
        s.thd[band] = 100 * sqrtf(harmonics / signal[0]);
}

int acoustic_block(const float mic[BLOCK], float out[BLOCK])
{
    if (!s.active) {
        memset(out, 0, BLOCK * sizeof *out);
        return 0;
    }
    int b = s.block, hz = tones[s.completed];
    if (b == 0) {
        s.clipped = 0;
        memset(s.bins, 0, sizeof s.bins);
        s.step_sin = sinf(tau * hz / RATE);
        s.step_cos = cosf(tau * hz / RATE);
    }
    // 100 ms quiet + 100 ms ambient. Allow 180 ms after fade-in for
    // transport and settling, then measure for 300 ms. Fade out and drain.
    Bin *bins = NULL;
    if (b >= WINDOW && b < ON) bins = s.bins[0];
    if (b >= MEASURE && b < OFF) bins = s.bins[1 + (b - MEASURE) / WINDOW];
    int t = (b - ON) * BLOCK;
    if (!bins && (t < 0 || t >= (OFF - ON) * BLOCK + FADE)) {
        memset(out, 0, BLOCK * sizeof *out);
    } else {
        // Re-anchor the oscillator every block to prevent phase/amplitude drift.
        float phase = tau * ((b * hz) % (RATE / BLOCK)) / (RATE / BLOCK);
        float sn = sinf(phase), cs = cosf(phase);
        for (int i = 0; i < BLOCK; i++, t++) {
            if (bins) {
                float x = mic[i];
                if (!(fabsf(x) < 0.999f)) s.clipped = 1;
                float c2 = cs * cs - sn * sn, s2 = 2 * cs * sn;
                bins[0].re += x * cs;
                bins[0].im += x * sn;
                bins[1].re += x * c2;
                bins[1].im += x * s2;
                bins[2].re += x * (c2 * cs - s2 * sn);
                bins[2].im += x * (s2 * cs + c2 * sn);
            }
            float gain = peak;
            int edge = t < FADE ? t : (OFF - ON) * BLOCK + FADE - 1 - t;
            if (edge < FADE) {
                float u = edge > 0 ? (float)edge / (FADE - 1) : 0;
                gain *= u * u * (3 - 2 * u);
            }
            out[i] = gain * sn;
            float next = sn * s.step_cos + cs * s.step_sin;
            cs = cs * s.step_cos - sn * s.step_sin;
            sn = next;
        }
    }
    if (++s.block == END) {
        finish_band();
        s.block = 0;
        s.active = ++s.completed < BANDS;
    }
    return s.active;
}

int acoustic_results(float *hz, float *db, float *thd, int capacity)
{
    int i = 0;
    for (; i < s.completed && i < capacity; i++) {
        hz[i] = tones[i];
        db[i] = s.db[i];
        thd[i] = s.thd[i];
    }
    return i;
}

float acoustic_gbf(void)
{
    if (s.completed != BANDS) return NAN;
    float worst = -INFINITY;
    for (int i = 0; i < BANDS; i++) {
        if (!isfinite(s.db[i])) return NAN;
        worst = fmaxf(worst, s.db[i]);
    }
    // Sparse tones miss narrow resonances. Keep 6 dB in reserve; this is
    // an open-loop estimate, not a safe automatic volume setting.
    return -worst - 6;
}
