#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <CoreAudio/CoreAudio.h>
#include <IOKit/serial/ioss.h>
#include <libkern/OSByteOrder.h>
#include <pa_mac_core.h>
#include <soxr.h>
#include <zlib.h>

enum { INPUT_RATE = 48000, RATE = 32000, FRAMES = INPUT_RATE / 100, SAMPLES = RATE / 100 };

typedef struct {
    char sync[4];
    uint16_t pcm[SAMPLES];
    uint32_t crc;
} Packet;
_Static_assert(sizeof(Packet) == 648, "ESP32 expects PCM! + 640 PCM bytes + CRC32");

static volatile sig_atomic_t stopped;

static void stop(int sig)
{
    stopped = sig;
}

static int64_t now_ms(void)
{
    return clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000;
}

static int open_port(const char *path)
{
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        perror(path);
        return -1;
    }
    struct termios tty;
    if (flock(fd, LOCK_EX | LOCK_NB) || tcgetattr(fd, &tty)) goto error;
    cfmakeraw(&tty);
    tty.c_cflag = CS8 | CLOCAL | CREAD;
    tty.c_cc[VMIN] = 1;
    tty.c_cc[VTIME] = 0;
    speed_t baud = 1000000;
    int lines = TIOCM_DTR | TIOCM_RTS;
    // macOS needs IOSSIOSPEED after tcsetattr for nonstandard baud rates.
    if (cfsetspeed(&tty, B9600) || tcsetattr(fd, TCSANOW, &tty) ||
        ioctl(fd, IOSSIOSPEED, &baud) || ioctl(fd, TIOCMBIC, &lines) ||
        tcflush(fd, TCIFLUSH)) goto error;
    return fd;
error:
    perror(path);
    close(fd);
    return -1;
}

static int wait_port(int fd, short event, int timeout)
{
    struct pollfd p = { .fd = fd, .events = event };
    int result = poll(&p, 1, timeout);
    if (result > 0 && !(p.revents & event)) {
        errno = EIO;
        return -1;
    }
    return result;
}

// Keep partial lines between reads; never block audio waiting for a newline.
static int read_ack(int fd, bool show)
{
    static char line[256];
    static size_t used;
    char data[512];
    ssize_t n = read(fd, data, sizeof data);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n <= 0) {
        if (n == 0) errno = EIO;
        return -1;
    }
    int seen = 0;
    for (ssize_t i = 0; i < n; ++i) {
        if (data[i] == '\n') {
            line[used] = '\0';
            if (strncmp(line, "ESP-AUDIO", 9) == 0) {
                seen = 1;
                if (show) puts(line);
            }
            used = 0;
        } else if (data[i] != '\r' && used < sizeof line - 1) {
            line[used++] = data[i];
        }
    }
    return seen;
}

static int handshake(int fd)
{
    int64_t deadline = now_ms() + 5000;
    while (!stopped) {
        int remaining = (int)(deadline - now_ms());
        int ready = remaining > 0 ? wait_port(fd, POLLIN, remaining) : 0;
        if (!ready) {
            fputs("没有收到 ESP32 音箱握手\n", stderr);
            return 1;
        }
        if (ready < 0 || (ready = read_ack(fd, false)) < 0) {
            if (!stopped) perror("ESP32 read");
            return 1;
        }
        if (ready) return 0;
    }
    return 1;
}

static int send_packet(int fd, const float *samples)
{
    Packet packet = { .sync = {'P', 'C', 'M', '!'} };
    for (int i = 0; i < SAMPLES; ++i) {
        float x = fmaxf(-1, fminf(1, samples[i]));
        packet.pcm[i] = OSSwapHostToLittleInt16((uint16_t)(int16_t)(x * 32767));
    }
    uint32_t crc = (uint32_t)crc32(0, (const Bytef *)packet.pcm, sizeof packet.pcm);
    packet.crc = OSSwapHostToLittleInt32(crc);

    int64_t deadline = now_ms() + 1000;
    size_t sent = 0;
    while (sent < sizeof packet && !stopped) {
        ssize_t n = write(fd, (const char *)&packet + sent, sizeof packet - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno != EAGAIN && errno != EINTR) return -1;
        int remaining = (int)(deadline - now_ms());
        int ready = remaining > 0 ? wait_port(fd, POLLOUT, remaining) : 0;
        if (ready == 0) errno = ETIMEDOUT;
        if (ready <= 0) return -1;
    }
    return 0;
}

static int audio_error(PaError error)
{
    fprintf(stderr, "BlackHole 2ch: %s\n", Pa_GetErrorText(error));
    return 1;
}

static int bridge(int fd, PaStream *stream, soxr_t converter)
{
    float stereo[FRAMES][2], mono[FRAMES], samples[SAMPLES];
    size_t pending = 0;
    int64_t last_ack = now_ms();
    while (!stopped) {
        PaError status = Pa_ReadStream(stream, stereo, FRAMES);
        if (status == paInputOverflowed) puts("BlackHole input overflow");
        else if (status != paNoError) return audio_error(status);
        for (int i = 0; i < FRAMES; ++i) mono[i] = (stereo[i][0] + stereo[i][1]) * 0.5f;

        // Drain complete packets from soxr, keeping the tail for the next read.
        size_t input = FRAMES;
        while (!stopped) {
            size_t produced;
            soxr_error_t error = soxr_process(converter, mono, input, NULL,
                                              samples + pending, SAMPLES - pending, &produced);
            if (error) {
                fprintf(stderr, "soxr: %s\n", error);
                return 1;
            }
            pending += produced;
            if (pending < SAMPLES) break;
            if (send_packet(fd, samples)) {
                if (!stopped) perror("ESP32 write");
                return 1;
            }
            pending = 0;
            input = 0;
        }
        int ack = read_ack(fd, true);
        if (ack < 0) {
            perror("ESP32 read");
            return 1;
        }
        if (ack) last_ack = now_ms();
        else if (now_ms() - last_ack > 4000) {
            fputs("ESP32 未响应，请检查 USB 连接\n", stderr);
            return 1;
        }
    }
    return 0;
}

static int output(AudioDeviceID *id, bool set)
{
    const AudioObjectPropertyAddress address = {
        kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = sizeof *id;
    OSStatus status = set
        ? AudioObjectSetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, size, id)
        : AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, id);
    if (status) fprintf(stderr, "CoreAudio output error: %d\n", (int)status);
    return status != 0;
}

static int route(int fd, PaStream *stream, soxr_t converter)
{
    // A PortAudio device index is not a CoreAudio AudioDeviceID.
    AudioDeviceID blackhole = PaMacCore_GetStreamInputDevice(stream), previous, current;
    if (blackhole == kAudioObjectUnknown) {
        fputs("BlackHole 2ch 不可用\n", stderr);
        return 1;
    }
    if (output(&previous, false) || stopped) return 1;
    int result = output(&blackhole, true);
    if (!result) {
        puts("Mac → BlackHole 2ch → ESP32 已连接，按 Ctrl+C 停止");
        result = bridge(fd, stream, converter);
    }
    // Don't undo a manual output selection made while playing.
    if (output(&current, false)) return 1;
    if (current == blackhole && previous != current && output(&previous, true)) return 1;
    return result;
}

static int play(int fd)
{
    PaDeviceIndex count = Pa_GetDeviceCount();
    if (count < 0) return audio_error(count);
    PaStreamParameters input = { .device = paNoDevice, .channelCount = 2, .sampleFormat = paFloat32 };
    for (PaDeviceIndex i = 0; i < count; ++i) {
        const PaDeviceInfo *device = Pa_GetDeviceInfo(i);
        if (device && device->maxInputChannels >= 2 && !strcmp(device->name, "BlackHole 2ch")) {
            input.device = i;
            input.suggestedLatency = device->defaultHighInputLatency;
            break;
        }
    }
    if (input.device == paNoDevice) {
        fputs("BlackHole 2ch 不可用\n", stderr);
        return 1;
    }
    PaStream *stream;
    PaError status = Pa_OpenStream(&stream, &input, NULL, INPUT_RATE, FRAMES, paNoFlag, NULL, NULL);
    if (status != paNoError) return audio_error(status);
    int result = 1;
    soxr_quality_spec_t quality = soxr_quality_spec(SOXR_LQ, 0);
    soxr_error_t error;
    soxr_t converter = soxr_create(INPUT_RATE, RATE, 1, &error, NULL, &quality, NULL);
    if (!converter) {
        fprintf(stderr, "soxr: %s\n", error);
    } else {
        status = Pa_StartStream(stream);
        result = status == paNoError ? route(fd, stream, converter) : audio_error(status);
        soxr_delete(converter);
    }
    Pa_CloseStream(stream);
    return result;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s /dev/cu.usbserial-...\n", argv[0]);
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction action = { .sa_handler = stop };
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    sigaction(SIGPIPE, &action, NULL);

    int fd = open_port(argv[1]);
    if (fd < 0) return 1;
    int result = handshake(fd);
    if (!result && !stopped) {
        PaError status = Pa_Initialize();
        if (status == paNoError) {
            result = play(fd);
            Pa_Terminate();
        } else {
            result = audio_error(status);
        }
    }
    close(fd);
    return stopped ? 0 : result;
}
