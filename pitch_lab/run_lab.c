#include "lab.h"
#include <err.h>
#include <errno.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>

static FILE *report;

static void emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void emit(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    va_start(args, fmt);
    vfprintf(report, fmt, args);
    va_end(args);
}

static void load_notes(Result results[4])
{
    const char *path = "audio/notes_ground_truth.csv";
    FILE *csv = fopen(path, "r");
    if (!csv) err(1, "%s", path);
    char line[512], name[64];
    if (!fgets(line, sizeof line, csv)) errx(1, "%s: 缺少表头", path);
    while (fgets(line, sizeof line, csv)) {
        Note note;
        if (sscanf(line, "%63[^.].wav,%d,%d,%*f,%lf,%*f,%lf,%lf", name, &note.index,
                   &note.midi, &note.offset, &note.start, &note.end) != 6 ||
            note.midi < 0 || note.midi > 127 || !(fabs(note.offset) <= 1200) ||
            !(note.start >= 0 && note.start < note.end && isfinite(note.end)))
            errx(1, "%s: 无效音符: %s", path, line);
        for (int i = 0; i < 4; i++) {
            Result *r = &results[i];
            if (strcmp(r->name, name)) continue;
            if (r->count == 64) errx(1, "%s: %s 音符数超过 64", path, name);
            r->notes[r->count++] = note;
        }
    }
    if (ferror(csv)) err(1, "%s", path);
    fclose(csv);
    for (int i = 0; i < 4; i++)
        if (!results[i].count) errx(1, "%s: 缺少 %s 音符", path, results[i].name);
}

// Score only the steady 40–80% of a note, compensating for varispeed.
static double pitch(Track t, Note note, double rate, double *scratch, double *voiced)
{
    double duration = note.end - note.start;
    double start = (note.start + duration * 0.4) / rate;
    double end = (note.start + duration * 0.8) / rate;
    int total = 0, n = 0;
    for (int i = 0; i < t.n; i++) {
        double time = (10 + 2 * i) / 1000.0;
        if (time < start) continue;
        if (time > end) break;
        total++;
        if (t.f0[i] > 0) scratch[n++] = t.f0[i];
    }
    if (voiced) *voiced = total ? (double)n / total : 0;
    return median(scratch, n);
}

static void noise(Track t)
{
    const int windows[][2] = {{40, 190}, {250, 540}, {6700, 7000}};
    const char *names[] = {"气声s", "吸气", "呼气"};
    for (int j = 0; j < 3; j++) {
        int voiced = 0, frames = 0;
        for (int i = 0; i < t.n; i++) {
            int ms = 10 + 2 * i;
            if (ms < windows[j][0] || ms > windows[j][1]) continue;
            voiced += t.f0[i] > 0;
            frames++;
        }
        emit(" %s %.0f%%", names[j], frames ? 100.0 * voiced / frames : 0);
    }
    emit("\n");
}

static void score(Result *r, double *scratch)
{
    const char *names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    int valid[2] = {0};
    emit("逐音残差 (cents):");
    for (int i = 0; i < r->count; i++) {
        Note note = r->notes[i];
        int target = (int)nearest_scale_note(note.midi + note.offset / 100);
        double hz = 440 * exp2((target - 69) / 12.0);
        emit(" #%d %s%d", note.index, names[(target % 12 + 12) % 12], (int)floor(target / 12.0) - 1);
        for (int j = 0; j < 2; j++) {
            double voiced;
            double f = pitch(j ? r->post : r->pre, note, 1, scratch, &voiced);
            double cents = 1200 * log2(f / hz);
            emit("%s%+.1f", j ? "→" : " ", cents);
            r->voiced[j] += voiced / r->count;
            if (!isfinite(cents)) continue;
            valid[j]++;
            r->mean[j] += fabs(cents);
            r->max[j] = fmax(r->max[j], fabs(cents));
        }
    }
    emit("\n");
    for (int j = 0; j < 2; j++) {
        if (valid[j]) r->mean[j] /= valid[j];
        else r->mean[j] = r->max[j] = NAN;
        emit("修%s 稳态残差: 平均 %.2f cents, 最大 %.2f cents, 稳定段 voiced %.1f%%\n",
             j ? "后" : "前", r->mean[j], r->max[j], r->voiced[j] * 100);
        if (!strcmp(r->name, "breath")) {
            emit("非演唱段误判 voiced:");
            noise(j ? r->post : r->pre);
        }
    }
}

static void compare_shifts(const Result *r, const double *x, int n, double *scratch)
{
    double ref[4];
    timbre(x, n, ref);
    emit("\n升 4 个半音对照 | 时长 | 音高变化 | F1 F2 F3 | 谱质心 (Hz)\n");
    emit("原始 clean %.3f s | — | %.1f %.1f %.1f | %.1f\n", n / 48000.0, ref[0], ref[1], ref[2], ref[3]);
    for (int speed = 0; speed <= 1; speed++) {
        int len = n;
        double rate = speed ? exp2(4.0 / 12) : 1;
        double start = now_ms();
        double *y = speed ? resample_shift(x, n, rate, &len) : psola(x, n, &r->pre, 4);
        finalize(y, len);
        double elapsed = now_ms() - start;
        const char *path = speed ? "out/clean_up4_resample.wav" : "out/clean_up4_psola.wav";
        write_wav(path, y, len);
        Track after = analyze(y, len, 0);
        double changes[64], metrics[4];
        int count = 0;
        for (int i = 0; i < r->count; i++) {
            double before = pitch(r->pre, r->notes[i], 1, scratch, NULL);
            double shifted = pitch(after, r->notes[i], rate, scratch, NULL);
            if (before > 0 && shifted > 0) changes[count++] = 1200 * log2(shifted / before);
        }
        timbre(y, len, metrics);
        emit("%s %.3f s (%+.1f%%) | %+.1f cents | %.1f %.1f %.1f | %.1f | 耗时 %.1f ms\n",
             path, len / 48000.0, 100.0 * (len - n) / n, median(changes, count),
             metrics[0], metrics[1], metrics[2], metrics[3], elapsed);
        emit("共振峰变化:");
        for (int i = 0; i < 3; i++) emit(" F%d %+.1f%%", i + 1, 100 * (metrics[i] / ref[i] - 1));
        emit("\n");
        free(after.f0);
        free(y);
    }
}

int main(void)
{
    Result results[4] = {{.name="clean"}, {.name="dry"}, {.name="wide"}, {.name="breath"}};
    load_notes(results);
    if (mkdir("out", 0755) && errno != EEXIST) err(1, "out");
    report = fopen("out/report.txt", "w");
    if (!report) err(1, "out/report.txt");
    emit("修音实验报告 | 48 kHz → 16 kHz | 20 ms 帧 / 2 ms hop | YIN 0.15 | RMS 门限 0.01\n"
         "音阶 " LAB_KEY " " LAB_SCALE "，正中间取低音 | τ 30 ms，死区 12 cents，±2 半音 | TD-PSOLA，清音旁路，80 Hz 高通，−1 dBFS 软限幅\n");
    double avg_ms = 0, avg_speed = 0;
    for (int i = 0; i < 4; i++) {
        Result *r = &results[i];
        char path[128];
        snprintf(path, sizeof path, "audio/%s.wav", r->name);
        int n, channels, bits;
        double start = now_ms();
        double *x = read_wav(path, &n, &channels, &bits);
        double loaded = now_ms();
        r->pre = analyze(x, n, 1);
        double detected = now_ms();
        double *y = psola(x, n, &r->pre, 0);
        finalize(y, n);
        double shifted = now_ms();
        snprintf(path, sizeof path, "out/%s_fixed.wav", r->name);
        write_wav(path, y, n);
        double written = now_ms();
        r->post = analyze(y, n, 0);
        double end = now_ms();
        free(y);
        emit("\n%s.wav | %.2f s | %d ch %d bit 48000 Hz → %s + out/%s_pitch.png\n",
             r->name, n / 48000.0, channels, bits, path, r->name);
        double *scratch = malloc(r->pre.n * sizeof *scratch);
        if (!scratch) err(1, "malloc");
        score(r, scratch);
        double *ms = r->pre.ms;
        double total = end - start, speed = n / (48 * total);
        avg_ms += total / 4;
        avg_speed += speed / 4;
        emit("耗时 (ms): 读入 %.1f 抽取 %.1f YIN %.1f 后处理 %.1f 决策+修正 %.1f PSOLA %.1f 存盘 %.1f 重检 %.1f 合计 %.1f (%.1f×)\n",
             loaded - start, ms[0], ms[1], ms[2], ms[3], shifted - detected, written - shifted, end - written, total, speed);
        if (i == 0) compare_shifts(r, x, n, scratch);
        free(scratch);
        free(x);
    }
    plots(results);
    emit("\n总览: out/v2_before_after_pitch.png 和 out/v2_before_after_summary.png\n"
         "Mac 离线处理平均 %.1f ms，平均实时倍率 %.1f×（不含绘图、评分和升调对照，不代表 ESP32 性能）\n", avg_ms, avg_speed);
    if (ferror(report) || fclose(report)) errx(1, "out/report.txt: 写入失败");
    return 0;
}
