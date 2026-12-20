#include "music.h"
#include "pitch.h"
#include "wire.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

enum { SLOTS = 8, PREBUFFER = 4 };
_Static_assert((SLOTS & (SLOTS - 1)) == 0, "ring indexes must survive unsigned wrap");
_Static_assert(MUSIC_SAMPLES == RATE / 100 && BLOCK == RATE / 500, "10 ms packets, 2 ms blocks");

typedef struct {
    int16_t pcm[MUSIC_SAMPLES];
    unsigned generation;
    bool gap;
} Packet;
static Packet queue[SLOTS];
static atomic_uint produced, consumed, generation = 1, drops;

void music_push(const int16_t *samples, uint8_t seq)
{
    static unsigned stream;
    static uint8_t expected;
    static bool overflow;
    unsigned current = generation;
    unsigned missing = stream == current ? (uint8_t)(seq - expected) : 0;
    stream = current;
    expected = seq + 1;

    unsigned w = produced;
    if (w - consumed == SLOTS) {
        drops += missing + 1;
        overflow = true;
        return;
    }
    if (missing) drops += missing;
    Packet *packet = &queue[w % SLOTS];
    memcpy(packet->pcm, samples, sizeof packet->pcm);
    packet->generation = current;
    packet->gap = missing || overflow;
    overflow = false;
    produced = w + 1; // Publish only after the whole packet is visible.
}

typedef struct {
    bool playing;
    unsigned index, gain;
    float fraction, fill_error;
} Playback;
static Playback play;
static atomic_uint underruns;

void music_reset(void)
{
    consumed = produced;
    ++generation; // A copy already in flight may publish after the flush.
    play = (Playback){0};
}

// Filter out packet timing jitter over ~0.5 s. Leave matched clocks at 1:1,
// then slew by at most 0.2% rather than skipping or repeating whole packets.
static float playback_step(unsigned packets)
{
    float fill = packets - (play.index + play.fraction) / MUSIC_SAMPLES;
    float error = fill - (PREBUFFER - 0.5f);
    play.fill_error += 0.004f * (error - play.fill_error);
    float drift = play.fill_error;
    if (drift > 0.5f) drift -= 0.5f;
    else if (drift < -0.5f) drift += 0.5f;
    else return 1.0f;
    if (drift > 1) drift = 1;
    if (drift < -1) drift = -1;
    return 1.0f + drift * 0.002f;
}

void music_render(float *out)
{
    unsigned start = consumed, r = start, w = produced;
    while (r != w && queue[r % SLOTS].generation != generation) ++r;
    if (w - r >= PREBUFFER) play.playing = true;
    unsigned n = 0;
    if (play.playing) {
        float step = playback_step(w - r);
        while (n < BLOCK && r != w) {
            const Packet *packet = &queue[r % SLOTS];
            const Packet *next = &queue[(r + 1) % SLOTS];
            bool edge = r + 1 == w || next->gap;
            do {
                unsigned i = play.index;
                // Ramp down before a gap and back up on the other side.
                if (edge && i >= MUSIC_SAMPLES - BLOCK) {
                    if (play.gain) --play.gain;
                } else if (play.gain < BLOCK) ++play.gain;
                float sample = packet->pcm[i];
                if (play.fraction) {
                    float b = i + 1 < MUSIC_SAMPLES ? packet->pcm[i + 1] : edge ? 0 : next->pcm[0];
                    sample += play.fraction * (b - sample);
                }
                out[n++] = sample * (play.gain * (0.0625f / (32768 * BLOCK)));
                play.fraction += step;
                unsigned advance = (unsigned)play.fraction;
                play.fraction -= advance;
                play.index += advance;
            } while (n < BLOCK && play.index < MUSIC_SAMPLES);
            if (play.index >= MUSIC_SAMPLES) {
                play.index -= MUSIC_SAMPLES;
                ++r;
            }
        }
        if (r == w) {
            ++underruns;
            play = (Playback){0};
        }
    }
    if (r != start) consumed = r;
    while (n < BLOCK) out[n++] = 0;
}

unsigned music_drops(void) { return drops; }
unsigned music_underruns(void) { return underruns; }
