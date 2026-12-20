#include "path.h"
#include "protect.h"
#include "acoustic.h"
#include "music.h"
#include <math.h>
#include <string.h>

// 0.0625 is the peak ceiling used by the speaker self-test, not an SPL limit.
#define CEILING 0.0625f
static float reference[BLOCK], dry[PATH_DELAY], aligned[BLOCK], pending[BLOCK];
static float pending_limit = 1;
static unsigned hold;
static unsigned pos;
static Meter meter = {.mode = 'M', .gain_db = 9, .reason = 1, .volume = 100};
static float volume = 1;
static float history[6];

void path_volume(unsigned percent)
{
    if (percent <= 100) meter.volume = (int)percent;
}

// Three samples of lookahead distinguish an isolated discontinuity from
// a sustained attack. Never hide raw overload or clipping from protection.
static void repair(float *x)
{
    float a = history[0], b = history[1], c = history[2];
    float d = history[3], e = history[4], f = history[5];
    for (int i = 0; i < BLOCK; i++) {
        float next = x[i];
        float delta = d - 0.5f * (c + e);
        if (fabsf(delta) > 0.012f) {
            float slope = fabsf(c - b) + fabsf(e - c) + fabsf(f - e)
                        + fabsf(b - a) + fabsf(next - f);
            if (fabsf(delta) > 2 * slope) {
                d = 0.5f * (c + e);
                meter.repaired++;
            }
        }
        x[i] = d;
        a = b; b = c; c = d; d = e; e = f; f = next;
    }
    history[0] = a; history[1] = b; history[2] = c;
    history[3] = d; history[4] = e; history[5] = f;
}
static float target = 2.818383f, level, limit = 1, last_out, previous_peak;
static float xx, yy, xy, mean, block_peak;
static unsigned frames, settling, overload, recovery, loud_input;
static int safety_lock;
static int ready;

static void mute(int reason)
{
    meter.mode = 'M';
    if (reason > 1) {
        meter.trips++;
        safety_lock = reason;
        if (meter.gain_db > 3) path_command('3');
    }
    meter.reason = safety_lock ? safety_lock : reason;
    level = 0;
    memset(pending, 0, sizeof pending);
    memset(history, 0, sizeof history);
    limit = pending_limit = 1;
    hold = overload = loud_input = recovery = 0;
}

void path_command(char cmd)
{
    if (cmd == 'M') { mute(1); return; }
    if (cmd == 'X') { mute(4); return; }
    if (meter.mode == 'T') return;
    if (cmd == 'P' && meter.mode != 'P') {
        mute(1);
        pitch_reset();
        music_reset();
        meter.mode = 'P';
        volume = 0;
        settling = 0;
    } else if (cmd >= '0' && cmd <= '9') {
        if (safety_lock && cmd > '3') return;
        meter.gain_db = cmd - '0';
        target = powf(10, meter.gain_db / 20.0f);
    } else if (cmd == 'T' && meter.mode == 'M') {
        // Run only after an explicit mute. No live mic route during the test.
        acoustic_start();
        ready = 0;
        settling = 0;
        meter.mode = 'T';
        meter.reason = 0;
    } else if (cmd == 'R' && (meter.mode == 'M' || meter.mode == 'P')) {
        if (meter.mode == 'P') {
            music_reset();
            if (safety_lock) { mute(1); return; }
        }
        safety_lock = 0;
        meter.mode = 'B';
        meter.reason = 0;
        settling = 40;
    } else if ((cmd == 'A' || cmd == 'B') && meter.mode != 'M' && cmd != meter.mode) {
        // Fade the old path down before changing it: no phase-sensitive sum.
        recovery = (unsigned)cmd;
    }
}

static void read_input(float samples[BLOCK])
{
    block_peak = 0;
    for (int i = 0; i < BLOCK; ++i) {
        float v = samples[i];
        if (fabsf(v) >= 0.9999f) meter.clips++;
        block_peak = fmaxf(block_peak, fabsf(v));
        mean += 0.001f * (v - mean);
        v -= mean;
        aligned[i] = dry[pos];
        dry[pos] = v;
        pos = (pos + 1) % PATH_DELAY;
        meter.mic += v * v;
        xx += aligned[i] * aligned[i];
    }
    meter.peak = fmaxf(meter.peak, block_peak);
    frames += BLOCK;
}

PitchInfo path_process(float samples[BLOCK])
{
    int playing = meter.mode == 'P';
    if (playing) memset(samples, 0, BLOCK * sizeof(float));
    read_input(samples);
    // Catch near-full-scale mic overload before the delayed block can play.
    if (meter.mode != 'M' && block_peak >= 0.80f) {
        if (++loud_input >= 3) mute(3);
    } else loud_input = 0;
    int muted = meter.mode == 'M', test = meter.mode == 'T';
    if (muted || test) recovery = 0;
    static int voice_hold;
    if (muted || test || playing) voice_hold = 0;
    else repair(samples);
    protect_input(samples, reference, (muted || test || playing) ? 2 : meter.mode == 'B', target, voice_hold);
    PitchInfo info = {0};
    if (playing) {
        music_render(samples);
    } else if (test) {
        if (!acoustic_block(samples, reference)) {
            ready = 1;
            mute(1);
        }
        memcpy(samples, reference, sizeof reference);
    } else if (muted) {
        memset(samples, 0, sizeof reference);
    } else {
        float bypass[BLOCK];
        static float a_delay[DELAY];
        static float previous, hp;
        static unsigned p;
        for (int i = 0; i < BLOCK; i++) {
            bypass[i] = a_delay[p];
            // Same DC blocker as B, so A/B does not change bass response.
            hp = samples[i] - previous + 0.98958f * hp;
            previous = samples[i];
            a_delay[p] = hp;
            p = (p + 1) % DELAY;
        }
        info = pitch_process(samples);
        if (info.hz) voice_hold = 15;
        else if (voice_hold) voice_hold--;
        if (meter.mode == 'A') memcpy(samples, bypass, sizeof bypass);
        if (protect_trip()) mute(2);
        float peak = 0;
        for (int i = 0; i < BLOCK; i++) peak = fmaxf(peak, fabsf(samples[i]));
        float desired = (settling || recovery || meter.mode == 'M') ? 0 : target;
        if (settling) settling--;
        float next = level + fmaxf(-0.5f, fminf(0.035f, desired - level));
        float predicted = peak * fmaxf(level, next);
        float safe = predicted > CEILING ? CEILING / predicted : 1;
        // Both endpoints of the ramp must be safe for the block being played.
        // Hold through low notes; release in dB so deep limiting doesn't pump.
        float bound = fminf(pending_limit, safe);
        float end = limit;
        if (bound <= limit && bound < 1) {
            end = bound;
            hold = 6;
        } else if (hold) hold--;
        else end = fminf(bound, limit * 1.008f);
        if (limit < 1 || end < 1) meter.limited++;
        float deepest = fminf(limit, end);
        if (deepest < meter.limiter || !meter.limiter) meter.limiter = deepest;
        for (int i = 0; i < BLOCK; i++) {
            float t = (i + 1.0f) / BLOCK;
            float input = samples[i] * (level + (next - level) * t);
            samples[i] = pending[i] * (limit + (end - limit) * t);
            pending[i] = input;
        }
        limit = end;
        pending_limit = safe;
        if (predicted > CEILING * 8) overload++;
        else overload = 0;
        if (overload >= 50) mute(3);
        level = next;
        if (recovery && !level && meter.mode != 'M') {
            meter.mode = (char)recovery;
            recovery = 0;
            settling = 6;
        }
    }
    if (meter.mode == 'M') {
        level = 0;
        memset(samples, 0, sizeof reference);
        pitch_reset();
    }
    float out_peak = 0;
    int transient = 0;
    // Post-limiter volume: neither mic gain nor the safety threshold changes.
    float goal = meter.volume * 0.01f;
    goal *= goal;
    float end_volume = muted ? goal : volume + fmaxf(-0.1f, fminf(0.05f, goal - volume));
    for (int i = 0; i < BLOCK; i++) {
        float y = samples[i];
        if (!test) y *= volume + (end_volume - volume) * ((i + 1.0f) / BLOCK);
        if (!isfinite(y)) { mute(3); y = 0; }
        if (meter.mode == 'M') y = 0;
        samples[i] = reference[i] = fmaxf(-CEILING, fminf(CEILING, y));
        y = samples[i];
        if (fabsf(y - last_out) > 0.04f && previous_peak < 0.01f) transient = 1;
        last_out = y;
        out_peak = fmaxf(out_peak, fabsf(y));
        yy += y * y;
        xy += aligned[i] * y;
    }
    volume = end_volume;
    previous_peak = out_peak;
    meter.pops += transient;
    meter.out_peak = fmaxf(meter.out_peak, out_peak);
    meter.feedback = fmaxf(meter.feedback, protect_reduction());
    if (protect_frequency() > 0) meter.frequency = protect_frequency();
    if (meter.mode == 'B' && info.cancelled) meter.cancellation++;
    return info;
}

Meter path_meter(int reset)
{
    Meter out = meter;
    if (!reset) return out;
    out.noise = protect_noise();
    out.mic = sqrtf(meter.mic / frames);
    out.output = sqrtf(yy / frames);
    out.correlation = xx > 1e-8f && yy > 1e-8f ? xy / sqrtf(xx * yy) : NAN;
    if (!out.limiter) out.limiter = 1;
    meter.mic = meter.peak = meter.out_peak = meter.feedback = meter.frequency = 0;
    meter.limiter = 1;
    xx = yy = xy = 0;
    frames = 0;
    return out;
}

int path_sweep(Sweep *result)
{
    if (!ready) return 0;
    ready = 0;
    result->count = acoustic_results(result->hz, result->db, result->thd, 12);
    result->gbf = acoustic_gbf();
    return 1;
}
