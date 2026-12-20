#include "../src/music.h"
#include "../src/path.h"
#include "../src/wire.h"
#include <assert.h>
#include <math.h>

static int16_t pcm[MUSIC_SAMPLES];
static float x[BLOCK];

static float render(void)
{
    for (int i = 0; i < BLOCK; i++) x[i] = 0.95f; // mic must never leak through
    path_process(x);
    for (int i = 0; i < BLOCK; i++) assert(fabsf(x[i]) <= 0.0625f);
    return x[BLOCK-1];
}

int main(void)
{
    for (int i = 0; i < MUSIC_SAMPLES; i++) pcm[i] = 16384;
    path_command('P');
    for (int i = 0; i < 3; i++) {
        music_push(pcm, 253+i);
        assert(render() == 0);
    }
    for (int i = 0; i < 20; i++) {
        music_push(pcm, i);
        for (int j = 0; j < 5; j++) render();
        if (i == 4) {
            assert(x[BLOCK-1] == 0.03125f);
            path_volume(50);
        }
        if (i == 8) {
            assert(x[BLOCK-1] == 0.0078125f);
            path_volume(0);
        }
        if (i >= 12) assert(x[BLOCK-1] == 0);
    }
    assert(!music_drops() && !music_underruns());
    music_push(pcm, 21);
    assert(music_drops() == 1);
    for (int i = 0; i < 50; i++) render();
    assert(music_underruns() == 1 && x[BLOCK-1] == 0);
    for (int i = 0; i < 10; i++) music_push(pcm, 22+i);
    assert(music_drops() == 3);
    path_command('M');
    path_volume(100);
    assert(render() == 0);
    path_command('P');
    for (int i = 0; i < 25; i++) assert(render() == 0);
    path_command('R');
    assert(path_meter(0).mode == 'B');
}
