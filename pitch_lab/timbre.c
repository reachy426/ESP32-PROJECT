#include "lab.h"
#define ACCELERATE_NEW_LAPACK
#include <Accelerate/Accelerate.h>
#include <err.h>
#include <string.h>

enum { ORDER = 12, FRAME = 480, STEP = 160, FFT_LOG = 14, FFT_N = 1 << FFT_LOG };

static double energy(const double *x, int n)
{
    double power;
    vDSP_measqvD(x, 1, &power, n);
    return power;
}

// Roots of the LPC polynomial are eigenvalues of its companion matrix.
static int formants(const double *frame, double peaks[3])
{
    double r[ORDER + 1], a[ORDER + 1] = {1};
    for (int i = 0; i <= ORDER; i++)
        vDSP_dotprD(frame, 1, frame + i, 1, &r[i], FRAME - i);
    double e = r[0];
    for (int k = 1; k <= ORDER && e > 1e-12; k++) {
        double acc = 0, prev[ORDER + 1];
        memcpy(prev, a, sizeof a);
        for (int j = 0; j < k; j++) acc += a[j] * r[k - j];
        a[k] = -acc / e;
        for (int j = 1; j < k; j++) a[j] += a[k] * prev[k - j];
        e *= 1 - a[k] * a[k];
    }
    double matrix[ORDER * ORDER] = {0}, re[ORDER], im[ORDER], work[ORDER * 8];
    for (int j = 0; j < ORDER; j++) {
        matrix[j * ORDER] = -a[j + 1];
        if (j + 1 < ORDER) matrix[j * ORDER + j + 1] = 1;
    }
    int n = ORDER, one = 1, size = ORDER * 8, info;
    double unused;
    dgeev_("N", "N", &n, matrix, &n, re, im, &unused, &one, &unused, &one, work, &size, &info);
    if (info) return 0;
    int count = 0;
    for (int i = 0; i < ORDER; i++) {
        if (im[i] <= 0.05) continue;
        double hz = atan2(im[i], re[i]) * 8000 / M_PI;
        double bw = -8000 / M_PI * log(hypot(re[i], im[i]) + 1e-12);
        if (hz <= 200 || hz >= 4500 || bw >= 500) continue;
        int j = count;
        while (j && peaks[j - 1] > hz) {
            if (j < 3) peaks[j] = peaks[j - 1];
            j--;
        }
        if (j < 3) peaks[j] = hz;
        if (count < 3) count++;
    }
    return count == 3;
}

static double centroid(const double *x, int n)
{
    // Accumulate power first, then weight frequencies by RMS magnitude.
    FFTSetupD fft = vDSP_create_fftsetupD(FFT_LOG, kFFTRadix2);
    double *buf = calloc(4 * FFT_N, sizeof *buf);
    if (!fft || !buf) errx(1, "FFT allocation failed");
    double *window = buf, *power = buf + FFT_N;
    DSPDoubleSplitComplex z = {buf + 2 * FFT_N, buf + 3 * FFT_N};
    for (int j = 0; j < FFT_N; j++) window[j] = 0.5 - 0.5 * cos(2 * M_PI * j / (FFT_N - 1));
    int len = n < FFT_N ? n : FFT_N;
    for (int i = 0; i + len <= n; i += FFT_N / 4) {
        if (energy(x + i, len) * len < 0.0004 * FFT_N) continue;
        vDSP_vmulD(x + i, 1, window, 1, z.realp, 1, len);
        memset(z.imagp, 0, FFT_N * sizeof(double));
        vDSP_fft_zipD(fft, &z, 1, FFT_LOG, FFT_FORWARD);
        for (int j = 0; j <= FFT_N / 2; j++)
            power[j] += z.realp[j] * z.realp[j] + z.imagp[j] * z.imagp[j];
    }
    double total = 0, weighted = 0;
    for (int j = 0; j <= FFT_N / 2; j++) {
        double mag = sqrt(power[j]);
        total += mag;
        weighted += j * mag;
    }
    free(buf);
    vDSP_destroy_fftsetupD(fft);
    return total ? weighted / total * 48000 / FFT_N : NAN;
}

void timbre(const double *x, int n, double out[4])
{
    double *raw = decimate(x, n);
    int length = (n + 2) / 3, capacity = length / STEP + 1, count = 0;
    double *values = malloc(3 * sizeof(double) * capacity);
    if (!values) err(1, "malloc");
    double win[FRAME], frame[FRAME], peaks[3];
    for (int j = 0; j < FRAME; j++) win[j] = 0.54 - 0.46 * cos(2 * M_PI * j / (FRAME - 1));
    for (int i = 0; i + FRAME < length; i += STEP) {
        if (energy(raw + i, FRAME) < 0.0004) continue;
        for (int j = 0; j < FRAME; j++) {
            int k = i + j;
            frame[j] = (raw[k] - (k ? 0.97 * raw[k - 1] : 0)) * win[j];
        }
        if (!formants(frame, peaks)) continue;
        for (int j = 0; j < 3; j++) values[j * capacity + count] = peaks[j];
        count++;
    }
    for (int j = 0; j < 3; j++) out[j] = median(values + j * capacity, count);
    free(values);
    free(raw);
    out[3] = centroid(x, n);
}
