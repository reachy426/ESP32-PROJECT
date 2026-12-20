#pragma once
#include <stdint.h>

enum { LINK_BAUD = 1500000, MUSIC_SAMPLES = 480 };
// Both endpoints are little-endian. CRC32 covers this header and optional PCM.
typedef struct { uint8_t magic[2]; uint8_t kind, value; } WireHeader;
typedef struct {
    WireHeader header;
    int16_t pcm[MUSIC_SAMPLES];
    uint32_t crc;
} MusicPacket;
_Static_assert(sizeof(MusicPacket) == 968, "wire layout");
