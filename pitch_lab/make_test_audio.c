#define _POSIX_C_SOURCE 200809L
#include "lab.h"
#include <assert.h>
#include <complex.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

enum { RATE = 48000, MAX_NOTES = 12 };
enum { CLEAN, DRY, WIDE, BREATH };
static const double pi = 3.14159265358979323846;
static const char *const names[] = {"clean", "dry", "wide", "breath"};

typedef struct { int midi; double beats; } Step;
typedef struct {
    const char *name, *label;
    int bpm, count;
    Step melody[MAX_NOTES];
} Song;

static const Song songs[] = {
    {"scale", "声乐音阶 C D E F G F E D C", 100, 9,
     {{48,1}, {50,1}, {52,1}, {53,1}, {55,1}, {53,1}, {52,1}, {50,1}, {48,2}}},
    {"yesterday", "Yesterday Once More 第一句（When I was young, I'd listen to the radio）", 80, 12,
     {{53,.5}, {53,.5}, {55,.5}, {57,1}, {60,1}, {60,.5}, {57,.5}, {60,.5}, {57,.5},
      {62,.5}, {60,.5}, {57,2}}}
};

typedef struct { double lo, hi; } Range;
typedef struct {
    const char *name, *label;
    int octave;
    double formants[5][2], lowpass, aspiration, open;
    Range rate, long_depth, short_depth, scoop;
} Voice;

static const Voice voices[] = {
    {"baritone", "男中音", 0, {{680,95}, {1060,115}, {2420,155}, {3300,185}, {4350,225}},
     6200, .06, .58, {4.6,5.4}, {20,32}, {5,12}, {22,40}},
    {"male", "男声", 0, {{700,90}, {1100,110}, {2500,150}, {3400,180}, {4500,220}},
     7000, .08, .60, {4.9,5.8}, {22,36}, {6,14}, {25,45}},
    {"female", "女声（流行风格）", 12, {{850,100}, {1250,120}, {2850,160}, {3900,190}, {4950,230}},
     8500, .11, .64, {5.2,6.0}, {18,32}, {5,12}, {20,38}}
};

static double hz(double midi) { return 440 * exp2((midi - 69) / 12); }
static double amplitude(double db) { return pow(10, db / 20); }
static double smoothstep(double x) { return x * x * (3 - 2 * x); }
static double rise(double x) { return x >= 1 ? 1 : .5 - .5 * cos(pi * x); }

// NumPy SeedSequence + PCG64: keep the same note offsets for a given seed.
typedef __uint128_t U128;
typedef struct { U128 state, increment; } Rng;

static uint64_t next64(Rng *rng) {
    const U128 multiplier = ((U128)0x2360ed051fc65da4ULL << 64) | 0x4385df649fccf645ULL;
    rng->state = rng->state * multiplier + rng->increment;
    uint64_t x = (uint64_t)(rng->state >> 64) ^ (uint64_t)rng->state;
    unsigned rot = rng->state >> 122;
    return (x >> rot) | (x << ((-rot) & 63));
}

static uint32_t seed_hash(uint32_t x, uint32_t *key, uint32_t factor) {
    x ^= *key;
    *key *= factor;
    x *= *key;
    return x ^ (x >> 16);
}

static Rng seeded(U128 seed) {
    uint32_t pool[4], key = 0x43b0d7e5;
    for (int i = 0; i < 4; i++)
        pool[i] = seed_hash(seed >> (32 * i), &key, 0x931e8875);
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            if (i == j) continue;
            uint32_t h = seed_hash(pool[i], &key, 0x931e8875);
            uint32_t x = 0xca01f9dd * pool[j] - 0x4973f715 * h;
            pool[j] = x ^ (x >> 16);
        }
    }
    key = 0x8b51f9dd;
    uint64_t words[4] = {0};
    for (int i = 0; i < 8; i++)
        words[i / 2] |= (uint64_t)seed_hash(pool[i % 4], &key, 0x58f38ded) << (32 * (i % 2));
    U128 state = ((U128)words[0] << 64) | words[1];
    U128 sequence = ((U128)words[2] << 64) | words[3];
    U128 increment = (sequence << 1) | 1;
    Rng rng = {state + increment, increment};
    next64(&rng);
    return rng;
}

static double uniform(Rng *rng, double lo, double hi) {
    return lo + (hi - lo) * ((next64(rng) >> 11) * 0x1p-53);
}

static double sample_range(Rng *rng, Range r) { return uniform(rng, r.lo, r.hi); }

// Equal-area layers for the 256-strip normal ziggurat.
static double width[256], density[256];
static void init_normal(void) {
    double r = 3.6541528853610088;
    width[255] = r;
    density[255] = exp(-.5 * r * r);
    double area = r * density[255] + sqrt(pi / 2) * erfc(r / sqrt(2));
    width[0] = area / density[255];
    density[0] = 1;
    for (int i = 254; i >= 1; i--) {
        density[i] = density[i + 1] + area / width[i + 1];
        width[i] = sqrt(-2 * log(density[i]));
    }
}

static double normal(Rng *rng) {
    for (;;) {
        uint64_t bits = next64(rng), mag = (bits >> 9) & 0xfffffffffffffULL;
        int i = bits & 255;
        double x = mag * 0x1p-52 * width[i];
        if (i == 0 && x >= width[255]) {
            double dx, y;
            do {
                dx = -log1p(-uniform(rng, 0, 1)) / width[255];
                y = -log1p(-uniform(rng, 0, 1));
            } while (2 * y <= dx * dx);
            return (mag & 256 ? -1 : 1) * (width[255] + dx);
        }
        if (i == 0 || (i > 1 && x < width[i - 1]) ||
            uniform(rng, density[i], density[i - 1]) < exp(-.5 * x * x))
            return bits & 256 ? -x : x;
    }
}

typedef struct { double b0, b1, b2, a1, a2; } Biquad;

static void filter(double *x, int n, Biquad b, int step, double initial) {
    double z1 = (1 - b.b0) * initial, z2 = (b.b2 - b.a2) * initial;
    int j = step > 0 ? 0 : n - 1;
    for (int i = 0; i < n; i++, j += step) {
        double y = b.b0 * x[j] + z1;
        z1 = b.b1 * x[j] - b.a1 * y + z2;
        z2 = b.b2 * x[j] - b.a2 * y;
        x[j] = y;
    }
}

static Biquad butter(double freq, int highpass) {
    double k = tan(pi * freq / RATE), d = 1 + sqrt(2) * k + k * k;
    double b = (highpass ? 1 : k * k) / d;
    return (Biquad){b, highpass ? -2 * b : 2 * b, b, 2 * (k * k - 1) / d,
                     (1 - sqrt(2) * k + k * k) / d};
}

static double mean(const double *x, int n) {
    double sum = 0;
    for (int i = 0; i < n; i++) sum += x[i];
    return sum / n;
}

static void scale(double *x, int n, double gain) {
    for (int i = 0; i < n; i++) x[i] *= gain;
}

static void unit_std(double *x, int n) {
    double avg = mean(x, n), sum = 0;
    for (int i = 0; i < n; i++) {
        double d = x[i] - avg;
        sum += d * d;
    }
    scale(x, n, 1 / (sqrt(sum / n) + 1e-12));
}

static void drift_noise(Rng *rng, double *x, int n) {
    // Odd extension by nine samples at both ends, then zero-phase low-pass.
    for (int i = 0; i < n; i++) x[i] = normal(rng);
    for (int i = 1; i <= 9; i++) {
        x[-i] = 2 * x[0] - x[i];
        x[n - 1 + i] = 2 * x[n - 1] - x[n - 1 - i];
    }
    Biquad low = butter(.7, 0);
    filter(x - 9, n + 18, low, 1, x[-9]);
    filter(x - 9, n + 18, low, -1, x[n + 8]);
    unit_std(x, n);
}

static void band_noise(Rng *rng, double *x, int n, double lo, double hi) {
    for (int i = 0; i < n; i++) x[i] = normal(rng);
    // Transform the second-order Butterworth prototype to two bandpass sections.
    double a = tan(pi * lo / RATE), b = tan(pi * hi / RATE);
    double complex p = (b - a) * (-1 + I) / sqrt(8);
    double complex root = csqrt(p * p - a * b);
    for (int sign = -1; sign <= 1; sign += 2) {
        double complex s = p + sign * root;
        double complex z = (1 + s) / (1 - s);
        Biquad section = {1, -2 * sign, 1, -2 * creal(z), creal(z * conj(z))};
        filter(x, n, section, 1, 0);
    }
    unit_std(x, n);
}

typedef struct {
    int midi;
    double start, end, center, depth, gain, glide, glide_start, dip, sigma;
    double cents[4];
} Event;

typedef struct { double rate, phase, scoop, tau, attack, release; } Phrase;

static Phrase make_performance(Event *events, const Song *song, const Voice *v, U128 seed) {
    Rng rng = seeded(seed);
    double t = .60;
    for (int i = 0; i < song->count; i++) {
        Event *e = &events[i];
        Step note = song->melody[i];
        e->midi = note.midi + v->octave;
        e->start = t;
        t += note.beats * (60.0 / song->bpm);
        e->end = t;
        e->center = .5 * (e->start + t);
        e->depth = sample_range(&rng, note.beats >= 1.5 ? v->long_depth : v->short_depth);
        double arch = .82 + .18 * sin(pi * i / (song->count - 1));
        e->gain = arch * amplitude(uniform(&rng, -.8, .8));
        e->glide = uniform(&rng, .050, .095);
        e->glide_start = t - uniform(&rng, .25, .45) * e->glide;
        e->dip = uniform(&rng, .03, .08);
        e->sigma = uniform(&rng, .025, .040);
    }
    Phrase phrase;
    phrase.rate = sample_range(&rng, v->rate);
    phrase.phase = uniform(&rng, 0, 2 * pi);
    phrase.scoop = sample_range(&rng, v->scoop);
    phrase.tau = uniform(&rng, .025, .040);
    phrase.attack = uniform(&rng, .030, .050);
    phrase.release = uniform(&rng, .080, .120);
    for (int track = DRY; track <= WIDE; track++) {
        rng = seeded(seed + 11 * track);
        for (int i = 0; i < song->count; i++)
            events[i].cents[track] = track == DRY ? uniform(&rng, 20, 35) : uniform(&rng, 60, 90);
        // choice([-1, 1]) consumes the low then high 32-bit half of each draw.
        uint64_t pair = 0;
        for (int i = 0; i < song->count; i++) {
            if (!(i % 2)) pair = next64(&rng);
            if (!(pair & 0x80000000)) events[i].cents[track] *= -1;
            pair >>= 32;
        }
    }
    return phrase;
}

static void expression(const Event *ev, int count, Phrase p, double *mod, double *env, int n) {
    double start = ev[0].start, end = ev[count - 1].end;
    int j = 0;
    for (int i = 0; i < n; i++) {
        double t = (double)i / RATE, local = t - start;
        mod[i] *= 3;
        env[i] = 0;
        if (local < 0 || t > end) continue;
        while (j + 1 < count && t > ev[j + 1].center) j++;
        const Event *a = &ev[j], *b = j + 1 < count ? a + 1 : a;
        double u = t <= a->center || a == b ? 0 : (t - a->center) / (b->center - a->center);
        double depth = a->depth + u * (b->depth - a->depth);
        double gain = a->gain + u * (b->gain - a->gain);
        mod[i] += depth * rise(local / .20) * sin(2 * pi * p.rate * local + p.phase)
                  - p.scoop * exp(-local / p.tau);
        env[i] = gain * rise(local / p.attack) * rise((end - t) / p.release);
    }
    for (int k = 0; k + 1 < count; k++) {
        const Event *e = &ev[k];
        int first = (int)((e->end - 9 * e->sigma) * RATE);
        int last = (int)((e->end + 9 * e->sigma) * RATE);
        for (int i = first; i <= last; i++) {
            double d = ((double)i / RATE - e->end) / e->sigma;
            env[i] *= 1 - e->dip * exp(-.5 * d * d);
        }
    }
}

static double peak(const double *x, int n) {
    double max = 0;
    for (int i = 0; i < n; i++) max = fmax(max, fabs(x[i]));
    return max;
}

static double active_rms(const double *x, const double *gate, int n, double threshold) {
    double sum = 0;
    int count = 0;
    for (int i = 0; i < n; i++) {
        if (fabs(gate[i]) > threshold) {
            sum += x[i] * x[i];
            count++;
        }
    }
    return sqrt(sum / count) + 1e-12;
}

static double glottal_flow(double phase, double open) {
    double up = open * 2 / 3;
    if (phase < up) return smoothstep(phase / up);
    if (phase >= open) return 0;
    double x = (phase - up) / (open / 3);
    return 1 - x * x;
}

static void synthesize(double *y, int n, const Event *ev, int count, int track, const Voice *v,
                       const double *mod, const double *env, const double *asp) {
    double pitches[MAX_NOTES];
    for (int i = 0; i < count; i++) pitches[i] = ev[i].midi + ev[i].cents[track] / 100;
    double phase = 0, prev = 0;
    int j = 0;
    for (int i = 0; i < n; i++) {
        double t = (double)i / RATE;
        if (j + 1 < count && t > ev[j].glide_start + ev[j].glide) j++;
        double midi = pitches[j];
        if (j + 1 < count && t >= ev[j].glide_start) {
            double u = (t - ev[j].glide_start) / ev[j].glide;
            midi += (pitches[j + 1] - midi) * smoothstep(u);
        }
        phase += hz(midi + mod[i] / 100) / RATE;
        double flow = glottal_flow(phase - floor(phase), v->open);
        y[i] = i ? (flow - prev) * RATE : 0;
        prev = flow;
    }
    double rms = active_rms(y, env, n, 1e-4);
    for (int i = 0; i < n; i++) y[i] = y[i] / rms + asp[i];
    for (int k = 0; k < 5; k++) {
        double theta = 2 * pi * v->formants[k][0] / RATE;
        double r = exp(-pi * v->formants[k][1] / RATE);
        double gain = (1 - r) * hypot(1 - r * cos(2 * theta), r * sin(2 * theta));
        Biquad resonator = {gain, 0, 0, -2 * r * cos(theta), r * r};
        filter(y, n, resonator, 1, 0);
    }
    filter(y, n, butter(v->lowpass, 0), 1, 0);
    for (int i = 0; i < n; i++) y[i] *= env[i];
    filter(y, n, butter(60, 1), 1, 0);
    double dc = mean(y, n);
    for (int i = 0; i < n; i++) y[i] -= dc;
    double pk = peak(y, n);
    rms = active_rms(y, y, n, .02 * (pk + 1e-12));
    scale(y, n, fmin(amplitude(-18) / rms, amplitude(-2) / pk));
}

static int first_sample(double t) {
    int i = (int)(t * RATE);
    return i + ((double)i / RATE < t);
}

static void shaped_noise(Rng *rng, double *y, double *noise, double lo, double hi,
                         double start, double end, double db, double attack, double release) {
    int first = first_sample(start), n = first_sample(end) - first;
    band_noise(rng, noise, n, lo, hi);
    double sum = 0;
    for (int i = 0; i < n; i++) {
        double t = ((double)(first + i) / RATE - start) / (end - start);
        noise[i] *= rise(t / attack) * rise((1 - t) / release);
        sum += noise[i] * noise[i];
    }
    double gain = amplitude(db) / (sqrt(sum / n) + 1e-12);
    for (int i = 0; i < n; i++) y[first + i] += noise[i] * gain;
}

static void add_breath(double *clean, int n, double *noise, Rng rng, double end) {
    band_noise(&rng, noise, n, 80, 6000);
    double floor_gain = amplitude(-54);
    for (int i = 0; i < n; i++) clean[i] += noise[i] * floor_gain;
    shaped_noise(&rng, clean, noise, 4000, 9000, .02, .21, -32, .08, .25);
    shaped_noise(&rng, clean, noise, 500, 3500, .23, .56, -30, .35, .45);
    double start = end + .03;
    shaped_noise(&rng, clean, noise, 300, 2500, start, start + .40, -34, .25, .55);
    double pk = peak(clean, n);
    if (pk > .85) scale(clean, n, .85 / pk);
}

static void fade_edges(double *x, int n) {
    int k = RATE * 8 / 1000;
    for (int i = 0; i < k; i++) {
        double w = rise((double)i / (k - 1));
        x[i] *= w;
        x[n - 1 - i] *= w;
    }
}

static void csv_name(FILE *f, const char *name) {
    int quote = strpbrk(name, ",\"\r\n") != NULL;
    if (quote) fputc('"', f);
    for (; *name; name++) {
        if (*name == '"') fputc('"', f);
        fputc(*name, f);
    }
    if (quote) fputc('"', f);
}

static void write_csv(const char *path, const Event *ev, int count, char filenames[4][PATH_MAX]) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    fputs("file,note_index,midi,nominal_hz,offset_cents,target_hz,t0_s,t1_s\r\n", f);
    for (int track = CLEAN; track <= BREATH; track++) {
        for (int i = 0; i < count; i++) {
            double nominal = hz(ev[i].midi), cents = ev[i].cents[track];
            csv_name(f, filenames[track]);
            fprintf(f, ",%d,%d,%.2f,%+.1f,%.2f,%.3f,%.3f\r\n", i, ev[i].midi, nominal,
                    cents, nominal * exp2(cents / 1200), ev[i].start, ev[i].end);
        }
    }
    int failed = ferror(f);
    if (fclose(f) || failed) { perror(path); exit(1); }
}

static void make_directory(char *dir) {
    for (char *p = dir + 1; ; p++) {
        if (*p != '/' && *p != '\0') continue;
        char ch = *p;
        *p = '\0';
        if (mkdir(dir, 0777) && errno != EEXIST) { perror(dir); exit(1); }
        *p = ch;
        if (!ch) break;
    }
}

static int usage(FILE *f, const char *program) {
    fprintf(f, "生成'啊'元音演唱测试音频\n用法：%s [选项]\n"
               "  --out DIR        输出目录（默认 audio）\n"
               "  --song SONG      scale（默认）或 yesterday\n"
               "  --voice VOICE    baritone（默认）、male 或 female\n"
               "  --suffix TEXT    文件名后缀，例如 _f\n"
               "  --seed N         非负随机种子（默认 20261219）\n"
               "  -h, --help       显示帮助\n", program);
    return f == stdout ? 0 : 2;
}

int main(int argc, char **argv) {
    static const struct option options[] = {
        {"out", required_argument, NULL, 'o'}, {"song", required_argument, NULL, 's'},
        {"voice", required_argument, NULL, 'v'}, {"suffix", required_argument, NULL, 'x'},
        {"seed", required_argument, NULL, 'r'}, {"help", no_argument, NULL, 'h'}, {0}
    };
    const Song *song = songs;
    const Voice *voice = voices;
    const char *out = "audio", *suffix = "";
    U128 seed = 20261219;
    int option;
    while ((option = getopt_long(argc, argv, "h", options, NULL)) != -1) {
        switch (option) {
            case 'o': out = *optarg ? optarg : "."; break;
            case 'x': suffix = optarg; break;
            case 's':
                song = NULL;
                for (size_t i = 0; i < sizeof songs / sizeof *songs; i++)
                    if (!strcmp(optarg, songs[i].name)) song = &songs[i];
                if (!song) return usage(stderr, argv[0]);
                break;
            case 'v':
                voice = NULL;
                for (size_t i = 0; i < sizeof voices / sizeof *voices; i++)
                    if (!strcmp(optarg, voices[i].name)) voice = &voices[i];
                if (!voice) return usage(stderr, argv[0]);
                break;
            case 'r': {
                char *end;
                errno = 0;
                seed = strtoull(optarg, &end, 10);
                if (errno || strchr(optarg, '-') || end == optarg || *end) return usage(stderr, argv[0]);
                break;
            }
            case 'h': return usage(stdout, argv[0]);
            default: return usage(stderr, argv[0]);
        }
    }
    if (optind != argc || strchr(suffix, '/')) return usage(stderr, argv[0]);
    char path[PATH_MAX], filenames[4][PATH_MAX];
    if (snprintf(path, sizeof path, "%s/notes_ground_truth%s.csv", out, suffix) >= PATH_MAX) {
        fputs("输出路径过长\n", stderr);
        return 2;
    }
    size_t prefix = strlen(out);
    path[prefix] = '\0';
    make_directory(path);
    path[prefix++] = '/';

    Event events[MAX_NOTES] = {0};
    Phrase phrase = make_performance(events, song, voice, seed);
    double end = events[song->count - 1].end;
    int n = (int)lround((end + .70) * RATE);
    assert(n <= 10 * RATE);
    int lo = events[0].midi, hi = lo;
    for (int i = 1; i < song->count; i++) {
        if (events[i].midi < lo) lo = events[i].midi;
        if (events[i].midi > hi) hi = events[i].midi;
    }
    printf("声线：%s（基频约 %.0f–%.0f Hz）\n", voice->label, hz(lo), hz(hi));
    printf("旋律：%s（%d 个音），速度 %d BPM，总长 %.2f s\n", song->label, song->count,
           song->bpm, (double)n / RATE);

    double *buffer = malloc((5 * n + 18) * sizeof *buffer);
    if (!buffer) { perror("malloc"); return 1; }
    double *mod = buffer + 9, *env = mod + n + 9, *asp = env + n, *clean = asp + n, *work = clean + n;
    init_normal();
    Rng shared = seeded(seed + 100);
    drift_noise(&shared, mod, n);
    expression(events, song->count, phrase, mod, env, n);
    band_noise(&shared, asp, n, 300, 6000);
    scale(asp, n, voice->aspiration / active_rms(asp, env, n, 1e-4));
    for (int k = CLEAN; k <= BREATH; k++) {
        double *y = k == CLEAN || k == BREATH ? clean : work;
        if (k == BREATH) add_breath(y, n, work, seeded(seed + 200), end);
        else synthesize(y, n, events, song->count, k, voice, mod, env, asp);
        fade_edges(y, n);
        snprintf(filenames[k], PATH_MAX, "%s%s.wav", names[k], suffix);
        strcpy(path + prefix, filenames[k]);
        write_wav(path, y, n);
        double pk = peak(y, n) + 1e-12, rms = active_rms(y, y, n, .02 * pk);
        printf("  %-16s  %5.2f s  48 kHz / 16-bit / mono   peak %6.1f dBFS   rms %6.1f dBFS\n",
               filenames[k], (double)n / RATE, 20 * log10(pk), 20 * log10(rms));
    }
    free(buffer);
    for (int k = DRY; k <= WIDE; k++) {
        printf("%-4s 每音偏移(音分): [", names[k]);
        for (int i = 0; i < song->count; i++) printf("%s%+.0f", i ? ", " : "", events[i].cents[k]);
        puts("]");
    }
    snprintf(path + prefix, sizeof path - prefix, "notes_ground_truth%s.csv", suffix);
    write_csv(path, events, song->count, filenames);
    printf("已写入 %s（音符真值表：%s）\n", out, path + prefix);
    return 0;
}
