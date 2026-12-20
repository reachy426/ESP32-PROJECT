#include "lab.h"
#include <ctype.h>
#include <string.h>

enum { WIN = 320, HOP = 32, RATE = 16000, MIN_LAG = 16, MAX_LAG = 160 };

typedef struct {
    double hz, aper, rms, midi;
    int voiced;
} Frame;

static void *allocate(size_t count, size_t size)
{
    void *p = calloc(count, size);
    if (!p && count) {
        perror("pitch analysis");
        exit(EXIT_FAILURE);
    }
    return p;
}

// scipy.signal.decimate(q=3, ftype="fir", zero_phase=False): causal
// 61-tap Hamming-windowed sinc, normalized to unity DC gain.
double *decimate(const double *x, int n)
{
    const double pi = acos(-1.0);
    double taps[61], sum = 0;
    for (int j = 0; j <= 60; ++j) {
        double a = pi * (j - 30) / 3;
        taps[j] = (j == 30 ? 1 : sin(a) / a) * (0.54 - 0.46 * cos(pi * j / 30));
        sum += taps[j];
    }
    for (int j = 0; j <= 60; ++j) taps[j] /= sum;

    int length = n / 3 + (n % 3 != 0);
    double *y = allocate(length, sizeof *y);
    for (int i = 0; i < length; ++i) {
        int end = 3 * i;
        double value = 0;
        for (int j = 0; j <= 60 && j <= end; ++j)
            value += taps[j] * x[end - j];
        y[i] = value;
    }
    return y;
}

static Frame yin(const double *x)
{
    double power = 0;
    for (int j = 0; j < WIN; ++j) power += x[j] * x[j];
    Frame f = {.rms = sqrt(power / WIN), .aper = 1};
    if (f.rms < 1e-8) return f;

    // Stop as soon as the first sub-threshold trough and its right neighbor are known.
    double cmnd[MAX_LAG + 1] = {1}, total = 0;
    int best = MIN_LAG;
    for (int lag = 1; lag <= MAX_LAG; ++lag) {
        double d = 0;
#ifdef __clang__
#pragma clang loop vectorize(enable)
#endif
        for (int j = 0; j < WIN - MAX_LAG; ++j) {
            double diff = x[j] - x[j + lag];
            d += diff * diff;
        }
        total += d;
        cmnd[lag] = d * lag / (total + 1e-12);
        if (lag <= MIN_LAG) continue;
        if (cmnd[lag - 1] < 0.15 && cmnd[lag] >= cmnd[lag - 1]) break;
        if (cmnd[lag] < cmnd[best]) best = lag;
    }
    f.aper = cmnd[best];
    if (f.aper > 0.15) return f;
    double period = best;
    if (best < MAX_LAG) {
        double left = cmnd[best - 1], right = cmnd[best + 1];
        double curvature = left - 2 * f.aper + right;
        if (fabs(curvature) > 1e-12)
            period += fmax(-0.5, fmin(0.5, 0.5 * (left - right) / curvature));
    }
    f.hz = RATE / period;
    return f;
}

static double midi(double hz)
{
    return 69 + 12 * log2(hz / 440);
}

static void postprocess(Frame *frames, double *f0, int n)
{
    int state = 0, run = 0, last = -1;
    for (int i = 0; i < n; ++i) {
        Frame *f = &frames[i];
        int want = f->hz > 0 && f->aper < 1 && f->rms > 0.01;
        if (want == state) run = 0;
        else if (++run == 2) {
            state = want;
            run = 0;
        }
        f->voiced = state;
        if (f->hz > 0) last = i;
        if (!state) continue;

        // The first missing period remains voiced until the second frame confirms it.
        double hz = f->hz;
        if (!hz) {
            int next = i + 1;
            while (next < n && !frames[next].hz) ++next;
            hz = frames[last].hz;
            if (next < n) hz += (frames[next].hz - hz) * (i - last) / (next - last);
        }
        f->midi = midi(hz);
    }

    for (int i = 0; i < n; ++i) {
        if (!frames[i].voiced) continue;
        double window[5];
        int count = 0;
        for (int j = i > 2 ? i - 2 : 0; j <= i + 2 && j < n; ++j)
            if (frames[j].voiced) window[count++] = frames[j].midi;
        double pitch = median(window, count);
        f0[i] = 440 * exp2((pitch - 69) / 12);
        if (i && f0[i - 1] && frames[i].aper >= frames[i - 1].aper &&
            fabs(midi(f0[i]) - midi(f0[i - 1])) > 3)
            f0[i] = f0[i - 1];
    }
}

static int parse_key(const char *name)
{
    while (isspace((unsigned char)*name)) ++name;
    char *end;
    long number = strtol(name, &end, 10);
    if (end != name) {
        while (isspace((unsigned char)*end)) ++end;
        if (!*end) return (number % 12 + 12) % 12;
    }
    static const int natural[] = {9, 11, 0, 2, 4, 5, 7};
    int letter = toupper((unsigned char)*name);
    if (letter < 'A' || letter > 'G') return -1;
    int pc = natural[letter - 'A'];
    ++name;
    if (*name == '#' || !strncmp(name, "♯", 3)) {
        if (pc == 4 || pc == 11) return -1;
        ++pc;
        name += *name == '#' ? 1 : 3;
    } else if (toupper((unsigned char)*name) == 'B' || !strncmp(name, "♭", 3)) {
        if (pc == 0 || pc == 5) return -1;
        --pc;
        name += (unsigned char)*name < 128 ? 1 : 3;
    }
    while (isspace((unsigned char)*name)) ++name;
    return *name ? -1 : pc;
}

static unsigned scale_mask(void)
{
    static const struct { const char *name, *intervals; } scales[] = {
        {"major", "101011010101"}, {"minor", "101101011010"},
        {"chromatic", "111111111111"}, {"major_pentatonic", "101010010100"},
        {"minor_pentatonic", "100101010010"}
    };
    int key = parse_key(LAB_KEY);
    for (size_t i = 0; key >= 0 && i < sizeof scales / sizeof *scales; ++i) {
        if (strcmp(LAB_SCALE, scales[i].name)) continue;
        unsigned mask = 0;
        for (int j = 0; j < 12; ++j)
            if (scales[i].intervals[j] == '1') mask |= 1u << ((j + key) % 12);
        return mask;
    }
    fprintf(stderr, "Invalid key or scale: %s %s\n", LAB_KEY, LAB_SCALE);
    exit(EXIT_FAILURE);
}

double nearest_scale_note(double pitch)
{
    static unsigned mask;
    if (!mask) mask = scale_mask();
    int lower = (int)floor(pitch), upper = lower + 1;
    while (!(mask & (1u << ((lower % 12 + 12) % 12)))) --lower;
    while (!(mask & (1u << ((upper % 12 + 12) % 12)))) ++upper;
    return upper - pitch < pitch - lower - 1e-12 ? upper : lower;
}

static void correct_pitch(Track *t)
{
    const double trend_alpha = 1 - exp(-0.002 / 0.035);
    const double shift_alpha = 1 - exp(-0.002 / 0.030);
    const double hysteresis = 0.0;
    const int confirm_frames = 1;
    double slow = 0, target = 0, pending = 0, shift = 0;
    int count = 0;
    for (int i = 0; i < t->n; ++i) {
        if (!t->f0[i]) {
            // Keep the trend and target across gaps, but reset the correction.
            shift = 0;
            count = 0;
            continue;
        }
        double pitch = midi(t->f0[i]);
        slow = target ? slow + trend_alpha * (pitch - slow) : pitch;
        double candidate = nearest_scale_note(slow);
        if (!target) target = candidate;
        if (fabs(slow - target) - fabs(slow - candidate) > hysteresis) {
            if (pending != candidate) count = 0;
            pending = candidate;
            if (++count >= confirm_frames) {
                target = candidate;
                count = 0;
            }
        } else count = 0;

        t->target[i] = target;
        double want = fabs(target - slow) < 0.12 ? 0 : target - pitch;
        if (fabs(want) > 2) shift = 0;
        else shift += shift_alpha * (want - shift);
        t->shift[i] = shift;
    }
}

Track analyze(const double *x, int n, int correct)
{
    double start = now_ms();
    double *samples = decimate(x, n);
    int length = n / 3 + (n % 3 != 0);
    Track t = {.n = length < WIN ? 0 : (length - WIN) / HOP + 1};
    t.ms[0] = now_ms() - start;

    start = now_ms();
    Frame *frames = allocate(t.n, sizeof *frames);
    for (int i = 0; i < t.n; ++i) frames[i] = yin(samples + i * HOP);
    free(samples);
    t.ms[1] = now_ms() - start;

    start = now_ms();
    t.f0 = allocate(t.n, sizeof *t.f0);
    postprocess(frames, t.f0, t.n);
    free(frames);
    t.ms[2] = now_ms() - start;

    if (correct) {
        start = now_ms();
        t.shift = allocate(t.n, sizeof *t.shift);
        t.target = allocate(t.n, sizeof *t.target);
        correct_pitch(&t);
        t.ms[3] = now_ms() - start;
    }
    return t;
}
