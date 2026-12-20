#include "lab.h"
#include <err.h>
#include <limits.h>
#include <sndfile.h>
#include <time.h>

double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static int compare(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

double median(double *values, int n)
{
    if (!n) return NAN;
    qsort(values, n, sizeof *values, compare);
    return (values[(n - 1) / 2] + values[n / 2]) * 0.5;
}

double *read_wav(const char *path, int *n, int *channels, int *bits)
{
    SF_INFO info = {0};
    SNDFILE *file = sf_open(path, SFM_READ, &info);
    if (!file) errx(1, "%s: %s", path, sf_strerror(NULL));
    int pcm = info.format & SF_FORMAT_SUBMASK;
    *bits = pcm == SF_FORMAT_PCM_U8 ? 8 : pcm == SF_FORMAT_PCM_16 ? 16 :
            pcm == SF_FORMAT_PCM_24 ? 24 : 0;
    if (!*bits || info.samplerate != 48000 || info.frames < 960 || info.frames > INT_MAX / 2)
        errx(1, "%s: 需要至少 20 ms 的 48 kHz 8/16/24 位 PCM 音频", path);
    *n = (int)info.frames;
    *channels = info.channels;
    double *x = malloc((size_t)*n * sizeof *x);
    if (!x) err(1, "malloc");
    if (*channels == 1) {
        if (sf_readf_double(file, x, *n) != *n) errx(1, "%s: 音频不完整", path);
    } else {
        double *block = malloc(1024 * sizeof(double) * *channels);
        if (!block) err(1, "malloc");
        for (int i = 0; i < *n; ) {
            int size = *n - i < 1024 ? *n - i : 1024;
            if (sf_readf_double(file, block, size) != size) errx(1, "%s: 音频不完整", path);
            const double *p = block;
            for (int j = 0; j < size; j++) {
                double sum = 0;
                for (int c = 0; c < *channels; c++) sum += *p++;
                x[i++] = sum / *channels;
            }
        }
        free(block);
    }
    sf_close(file);
    return x;
}

void write_wav(const char *path, const double *x, int n)
{
    SF_INFO info = {.samplerate = 48000, .channels = 1, .format = SF_FORMAT_WAV | SF_FORMAT_PCM_16};
    SNDFILE *file = sf_open(path, SFM_WRITE, &info);
    if (!file) errx(1, "%s: %s", path, sf_strerror(NULL));
    // libsndfile's automatic clipping scales by 32768 instead of 32767.
    short pcm[4096];
    for (int i = 0; i < n; ) {
        int count = n - i < 4096 ? n - i : 4096;
        for (int j = 0; j < count; j++)
            pcm[j] = (short)lrint(fmin(32767, fmax(-32768, x[i++] * 32767)));
        if (sf_writef_short(file, pcm, count) != count) errx(1, "%s: 写入失败", path);
    }
    if (sf_close(file)) errx(1, "%s: 写入失败", path);
}
