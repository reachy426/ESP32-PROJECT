#include "lab.h"

enum { RATE = 48000, HOP = 96, HALF_FRAME = 480, FADE = 384 };
static const double pi = 3.14159265358979323846;

static double *buffer(int n) {
    double *p = calloc(n, sizeof *p);
    if (!p && n) {
        perror("pitch shift");
        exit(EXIT_FAILURE);
    }
    return p;
}

static double interpolate(const double *v, int a, int b, double pos) {
    return v[a] + (v[b] - v[a]) * ((pos - a) / (b - a));
}

// Interpolate across bridged unvoiced gaps without modifying the track.
static double at_mark(const Track *t, const double *v, int first, int last, int sample) {
    double pos = (sample - HALF_FRAME) / (double)HOP;
    if (pos <= first) return v[first];
    if (pos >= last) return v[last];
    int a = (int)pos, b = a + 1;
    while (t->f0[a] <= 0) --a;
    while (t->f0[b] <= 0) ++b;
    return interpolate(v, a, b, pos);
}

static int next_mark(const double *x, int n, int end, int m, double period) {
    int width = (int)fmax(8, nearbyint(0.35 * period));
    int lo = (int)fmax(1, floor(0.90 * period));
    int hi = (int)ceil(1.10 * period);
    int a = m - width, b = m + width + 1;
    if (a < 0 || b + hi > n || m + lo > end) return -1;

    double energy = 0;
    for (int i = a; i < b; ++i) energy += x[i] * x[i];
    if (energy <= 1e-12) return -1;
    double norm = sqrt(energy), best = -INFINITY;
    int next = -1;
    for (int lag = lo; lag <= hi; ++lag) {
        double dot = 0, e = 0;
        for (int i = a; i < b; ++i) {
            double y = x[i + lag];
            dot += x[i] * y;
            e += y * y;
        }
        double score = dot / (sqrt(e) * norm + 1e-12);
        if (score > best) {
            best = score;
            next = m + lag;
        }
    }
    return next < end - 1 ? next : -1;
}

static void grain(const double *x, int n, int src, int dst, double period,
                  double *out, double *weight) {
    int h = (int)fmax(4, nearbyint(period));
    int lo = (int)fmax(-h, -fmin(src, dst));
    int hi = (int)fmin(h, n - 1 - fmax(src, dst));
    for (int i = lo; i <= hi; ++i) {
        double w = 0.5 + 0.5 * cos(pi * i / h);
        out[dst + i] += w * x[src + i];
        weight[dst + i] += w;
    }
}

static void region(const double *x, int n, const Track *t, int first, int last,
                   double extra, double *out, double *weight, double *mask) {
    int start = first * HOP;
    int end = (int)fmin(n, last * HOP + 2 * HALF_FRAME);
    if (end - start < 32) return;

    double peak = 0;
    for (int i = start; i < end; ++i) peak = fmax(peak, fabs(x[i]));
    int onset = start;
    while (onset < end && fabs(x[onset]) <= 0.05 * (peak + 1e-12)) ++onset;
    if (onset == end) onset = start;
    double initial = RATE / at_mark(t, t->f0, first, last, onset);
    int stop = (int)fmin(n, onset + fmax(4, nearbyint(initial)));
    int m = onset;
    for (int i = onset + 1; i < stop; ++i)
        if (fabs(x[i]) > fabs(x[m])) m = i;

    // Each output mark lies between the two current analysis marks.
    double period = RATE / at_mark(t, t->f0, first, last, m);
    grain(x, n, m, m, period, out, weight);
    double cycles = 0;
    int target = 1;
    for (int k = 0; k < 200000; ++k) {
        int next = next_mark(x, n, end, m, period);
        if (next < 0) break;
        double next_period = RATE / at_mark(t, t->f0, first, last, next);
        double shift = extra != 0 ? extra : at_mark(t, t->shift, first, last, m);
        double ratio = exp2(shift / 12);
        while (target <= cycles + ratio + 1e-9) {
            double fraction = (target++ - cycles) / ratio;
            if (fraction < 0 || fraction > 1) continue;
            int dst = (int)nearbyint(m + fraction * (next - m));
            int right = next - dst < dst - m;
            grain(x, n, right ? next : m, dst, right ? next_period : period, out, weight);
        }
        cycles += ratio;
        m = next;
        period = next_period;
    }

    int fade = (int)fmin(FADE, (end - start) / 4);
    for (int i = start; i < end; ++i) {
        int d = (int)fmin(i - start, end - 1 - i);
        double mix = d < fade ? 0.5 - 0.5 * cos(pi * d / (fade - 1)) : 1;
        mask[i] = fmax(mask[i], mix);
    }
}

double *psola(const double *x, int n, const Track *track, double extra) {
    double *out = buffer(n), *weight = buffer(n), *mask = buffer(n);
    int i = 0;
    while (i < track->n) {
        if (track->f0[i] <= 0) {
            ++i;
            continue;
        }
        int first = i, last = i++;
        // Merge gaps of up to three frames (6 ms).
        while (i < track->n && i - last <= 4) {
            if (track->f0[i] > 0) last = i;
            ++i;
        }
        region(x, n, track, first, last, extra, out, weight, mask);
    }
    for (i = 0; i < n; ++i) {
        double wet = weight[i] > 1e-4 ? out[i] / fmax(weight[i], 1e-3) : 0;
        double angle = 0.5 * pi * mask[i];
        out[i] = x[i] * cos(angle) + wet * sin(angle);
    }
    free(mask);
    free(weight);
    return out;
}

void finalize(double *x, int n) {
    // Second-order Butterworth high-pass, transposed direct form II.
    double k = tan(pi * 80 / RATE);
    double b = 1 / (1 + sqrt(2) * k + k * k);
    double a1 = 2 * (k * k - 1) * b, a2 = (1 - sqrt(2) * k + k * k) * b;
    double ceiling = pow(10, -1.0 / 20), threshold = 0.8 * ceiling;
    double span = ceiling - threshold, z1 = 0, z2 = 0;
    for (int i = 0; i < n; ++i) {
        double v = b * x[i], y = v + z1;
        z1 = -2 * v - a1 * y + z2;
        z2 = v - a2 * y;
        if (fabs(y) > threshold)
            y = copysign(threshold + span * tanh((fabs(y) - threshold) / span), y);
        x[i] = y;
    }
}

double *resample_shift(const double *x, int n, double ratio, int *out_n) {
    *out_n = n ? (int)fmax(1, nearbyint(n / ratio)) : 0;
    double *out = buffer(*out_n);
    for (int i = 0; i < *out_n; ++i) {
        double pos = i * ratio;
        int j = (int)pos;
        out[i] = j >= n - 1 ? x[n - 1] : interpolate(x, j, j + 1, pos);
    }
    return out;
}
