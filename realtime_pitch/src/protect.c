#include "protect.h"
#include <math.h>
#include <string.h>

enum { FRAME = 4 * BLOCK, RING = 2048, LAGS = 1152, SCAN = 32 };
_Static_assert(LAGS + BLOCK <= RING && LAGS % SCAN == 0, "echo history");
static const float tau = 6.283185307f;
static float mic[FRAME], out[FRAME], mean;
static int fill;

static struct {
    float minimum, rms, cut;
    int frames, tonal;
} noise;

// Minimum of twenty 8 ms RMS windows. Follow quieter rooms quickly but
// don't learn a singer's level as the noise floor during a long phrase.
static void ambient(float rms, int tonal)
{
    noise.tonal = tonal;
    if (tonal) return;
    if (!noise.frames || rms < noise.minimum) noise.minimum = rms;
    if (++noise.frames < 20) return;
    noise.frames = 0;
    float estimate = noise.minimum * 1.06f;
    if (noise.rms > 0 && estimate > noise.rms)
        estimate = fminf(estimate, noise.rms * 1.06f + 1e-6f);
    noise.rms = estimate;
}

static struct {
    unsigned head;
    int scan, best, delay;
    float peak, runner, weight;
} echo = {.delay = -1};
static float playback[RING];

// Spread a 24 ms delay search over 72 ms. Pre-emphasis makes the direct
// arrival easier to distinguish from repeated pitch cycles. Reject ambiguous
// peaks instead of trying to cancel a periodic voice with its delayed self.
static int search_echo(const float *x)
{
    float d[BLOCK / 3], xx = 0;
    for (int i = 0; i < BLOCK / 3; i++) {
        d[i] = x[3*i + 1] - 0.94f * x[3*i];
        xx += d[i] * d[i];
    }
    if (xx > 1e-9f) {
        int end = echo.scan + SCAN;
        if (echo.head < (unsigned)end) end = (int)echo.head + 1;
        for (int lag = echo.scan; lag < end; lag++) {
            unsigned pos = echo.head - lag;
            float xy = 0, yy = 0;
            for (int i = 0; i < BLOCK / 3; i++, pos += 3) {
                float y = playback[(pos + 1) & (RING - 1)] - 0.94f * playback[pos & (RING - 1)];
                xy += d[i] * y;
                yy += y * y;
            }
            if (yy < 1e-9f || xy * xy < 0.35f * xx * yy) continue;
            float score = xy * xy / (xx * yy);
            if (score > echo.peak) {
                if (lag - echo.best > 6) echo.runner = echo.peak;
                echo.peak = score;
                echo.best = lag;
            } else if (lag - echo.best > 6 && score > echo.runner) {
                echo.runner = score;
            }
        }
    }
    echo.scan += SCAN;
    if (echo.scan < LAGS) return echo.delay;
    int delay = echo.peak > 0.55f && echo.runner < 0.85f * echo.peak ? echo.best : -1;
    echo.scan = 0;
    echo.peak = echo.runner = 0;
    return delay;
}

static void clean(float *x, const float *ac, const float *ref, float power, int voiced)
{
    for (int i = 0; i < BLOCK; i++) playback[(echo.head + i) & (RING - 1)] = ref[i];
    int delay = search_echo(ac);
    unsigned pos = echo.head - echo.delay;
    float weight = 0;
    if (!noise.tonal && echo.delay >= 0 && echo.delay == delay) {
        // Check all 96 samples independently of the search. Freeze subtraction
        // on double-talk, weak playback or an implausible acoustic transfer.
        float xy = 0, yy = 0;
        for (int i = 0; i < BLOCK; i++) {
            float y = playback[(pos + i) & (RING - 1)];
            xy += ac[i] * y;
            yy += y * y;
        }
        if (yy > 1e-7f && xy * xy > 0.72f * power * yy && fabsf(xy) < 1.5f * yy)
            weight = echo.weight + 0.25f * (0.65f * xy / yy - echo.weight);
    }
    // At most 4 dB downward expansion, fully open by 2.5x noise RMS.
    float rms = sqrtf(power / BLOCK);
    float floor = noise.tonal ? 0 : fminf(noise.rms, 0.003f);
    float want = !voiced && floor > 0 ? 0.37f * fminf(1, fmaxf(0, (2.5f - rms / floor) / 1.25f)) : 0;
    float cut = want < noise.cut ? want : noise.cut + 0.015f * (want - noise.cut);
    if (cut || noise.cut || weight || echo.weight) {
        for (int i = 0; i < BLOCK; i++) {
            float t = (i + 1.0f) / BLOCK;
            float w = echo.weight + t * (weight - echo.weight);
            float y = playback[(pos + i) & (RING - 1)];
            x[i] = (x[i] - w * y) * (1 - noise.cut - t * (cut - noise.cut));
        }
    }
    noise.cut = cut;
    echo.weight = weight;
    echo.delay = delay;
    echo.head += BLOCK;
}

static struct {
    float candidate, low, previous;
    int rises, loud, danger, trip;
    float hz, wet, target, b, a1, a2, x1, x2, y1, y2;
    int hold;
} guard;

// Hysteretic crossings nominate a frequency. A single Goertzel bin then
// checks how much of BOTH the mic and actual playback it explains.
static float crossing(int i)
{
    return i - mic[i] / (mic[i] - mic[i - 1]);
}

static float frequency(float rms)
{
    int first = 0, last = 0, count = 0, armed = 0;
    for (int i = 1; i < FRAME; i++) {
        if (mic[i - 1] < -0.5f * rms) armed = 1;
        if (armed && mic[i] >= 0) {
            if (!count++) first = i;
            last = i;
            armed = 0;
        }
    }
    if (count < 2) return 0;
    return (count - 1) * (float)RATE / (crossing(last) - crossing(first));
}

static float bin_power(const float *x, float c)
{
    float a = 0, b = 0;
    for (int i = 0; i < FRAME; i++) {
        float v = x[i] + c * a - b;
        b = a;
        a = v;
    }
    return (2.0f / (FRAME * FRAME)) * (a*a + b*b - c*a*b);
}

static void listen(float gain, int voiced)
{
    float xx = 0, yy = 0;
    for (int i = 0; i < FRAME; i++) {
        xx += mic[i] * mic[i];
        yy += out[i] * out[i];
    }
    xx /= FRAME;
    yy /= FRAME;
    float rms = sqrtf(xx);
    float hz = frequency(rms);
    float c = 2 * cosf(tau * hz / RATE);
    int tonal = hz >= 180 && hz < 16000 && bin_power(mic, c) > 0.76f * xx;
    // Low notes do not always fit two zero crossings in the 8 ms guard window.
    ambient(rms, tonal || voiced);
    int linked = tonal && yy > 1e-7f && bin_power(out, c) > 0.4f * yy;
    float bandwidth = fmaxf(36, hz / 30);
    int same = tonal && fabsf(hz - guard.candidate) < 0.5f * bandwidth;
    if (!same || xx < 0.8f * guard.previous) {
        guard.low = xx;
        guard.rises = 0;
    } else if (xx > 1.04f * guard.previous) {
        if (guard.rises < 10) guard.rises++;
    } else if (guard.rises) guard.rises--;
    guard.previous = xx;
    guard.candidate = tonal ? hz : 0;

    // In the vocal range insist on repeated growth, not just a steady vowel.
    // Above it also catch a loud loop already held flat by the output limiter.
    float drive = rms * gain;
    int high = hz > 1100;
    int rising = guard.rises >= (high ? 2 : 4) && xx > (high ? 2.5f : 6) * guard.low;
    int loud = linked && drive > 0.025f && yy > 0.000064f;
    if (!same || !loud || !high) guard.loud = 0;
    else if (guard.loud < 10) guard.loud++;
    int locked = guard.hz && fabsf(hz - guard.hz) < 0.5f * bandwidth;
    int risk = linked && drive > 0.005f && (rising || guard.loud >= 10 || locked);
    if (risk) {
        if (!locked) {
            guard.x1 = guard.x2 = guard.y1 = guard.y2 = 0;
            guard.wet = guard.target = 0;
        } else hz = guard.hz + 0.25f * (hz - guard.hz);
        guard.hz = hz;
        float alpha = (tau * 0.5f / RATE) * bandwidth;
        float norm = 1 / (1 + alpha);
        guard.b = alpha * norm;
        guard.a1 = 2 * cosf(tau * hz / RATE) * norm;
        guard.a2 = (alpha - 1) * norm;
        guard.hold = 125; // one second after the last credible return
        guard.target = guard.target < 0.6f ? 0.68f : guard.target < 0.85f ? 0.90f : 0.97f;
    } else if (guard.hold) guard.hold--;
    if (risk && loud) {
        if (!guard.trip && ++guard.danger >= 15) guard.trip = 1;
    } else if (guard.danger) guard.danger--;
}

static void notch(float *x)
{
    if (!guard.hz) return;
    if (!guard.hold) guard.target = fmaxf(0, guard.target - 0.0015f);
    for (int i = 0; i < BLOCK; i++) {
        // Subtract just the resonant band, ramping the mix over the block.
        float y = guard.b * (x[i] - guard.x2) + guard.a1 * guard.y1 + guard.a2 * guard.y2;
        guard.x2 = guard.x1;
        guard.x1 = x[i];
        guard.y2 = guard.y1;
        guard.y1 = y;
        x[i] -= y * (guard.wet + (guard.target - guard.wet) * ((i + 1.0f) / BLOCK));
    }
    guard.wet = guard.target;
    if (!guard.wet) guard.hz = 0;
}

void protect_input(float x[BLOCK], const float reference[BLOCK], int mode, float gain, int voiced)
{
    if (mode != 1 && (echo.head || echo.scan)) {
        memset(&echo, 0, sizeof echo);
        echo.delay = -1;
        noise.cut = 0;
    }
    if (mode == 2) {
        memset(&guard, 0, sizeof guard);
        noise.tonal = 0;
        fill = 0;
        return;
    }
    float power = 0;
    float *ac = mic + fill;
    for (int i = 0; i < BLOCK; i++) {
        mean += 0.005f * (x[i] - mean);
        ac[i] = x[i] - mean;
        power += ac[i] * ac[i];
    }
    memcpy(out + fill, reference, BLOCK * sizeof *out);
    fill += BLOCK;
    if (fill == FRAME) {
        listen(gain, voiced);
        fill = 0;
    }
    if (mode == 1) clean(x, ac, reference, power, voiced);
    notch(x);
}

float protect_noise(void) { return noise.rms; }
float protect_reduction(void) { return guard.wet ? -20 * log10f(1 - guard.wet) : 0; }
float protect_frequency(void) { return guard.hz; }
int protect_trip(void) { return guard.trip; }
