#import "Music.h"
#include <CoreAudio/CoreAudio.h>
#include <pa_mac_core.h>
#include <string.h>

static OSStatus outputDevice(AudioDeviceID *device, BOOL set) {
    const AudioObjectPropertyAddress address = {
        kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = sizeof *device;
    return set
        ? AudioObjectSetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, size, device)
        : AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, device);
}

static PaError openBlackHole(PaStream **stream) {
    PaDeviceIndex count = Pa_GetDeviceCount();
    if (count < 0) return count;
    for (PaDeviceIndex i = 0; i < count; ++i) {
        const PaDeviceInfo *device = Pa_GetDeviceInfo(i);
        if (!device || device->maxInputChannels != 2 || device->maxOutputChannels != 2 ||
            strcmp(device->name, "BlackHole 2ch")) continue;
        PaStreamParameters input = {
            .device = i, .channelCount = 2, .sampleFormat = paInt16,
            .suggestedLatency = device->defaultHighInputLatency
        };
        return Pa_OpenStream(stream, &input, NULL, 48000, MUSIC_SAMPLES, paDitherOff, NULL, NULL);
    }
    return paInvalidDevice;
}

@implementation Music {
    PaStream *_stream;
    AudioDeviceID _blackHole, _previous;
}

- (NSString *)start {
    if (_stream) return nil;
    PaError status = Pa_Initialize();
    if (status == paNoError) {
        PaStream *stream;
        status = openBlackHole(&stream);
        if (status == paNoError) {
            _stream = stream;
            _blackHole = PaMacCore_GetStreamInputDevice(stream);
            status = _blackHole ? Pa_StartStream(stream) : paInvalidDevice;
        } else {
            Pa_Terminate();
        }
    }
    NSString *error;
    AudioDeviceID current;
    if (status == paInvalidDevice) {
        error = @"BlackHole 2ch 不可用，请检查虚拟音频设备。";
    } else if (status != paNoError) {
        error = [NSString stringWithFormat:@"无法启动 BlackHole 2ch：%s", Pa_GetErrorText(status)];
    } else if (outputDevice(&current, NO) || !current) {
        error = @"无法获取 Mac 当前的声音输出设备。";
    } else {
        if (current == _blackHole) return nil;
        _previous = current;
        if (!outputDevice(&_blackHole, YES)) return nil;
        error = @"无法将 Mac 声音输出切换到 BlackHole 2ch。";
    }
    [self stop];
    return error;
}

- (void)stop {
    if (!_stream) return;
    if (_previous) {
        // Leave a manual output selection alone.
        AudioDeviceID current;
        OSStatus status = outputDevice(&current, NO);
        if (!status && current == _blackHole) status = outputDevice(&_previous, YES);
        if (status) NSLog(@"无法恢复 Mac 声音输出，请在系统设置中选择输出设备（%d）。", (int)status);
        _previous = kAudioObjectUnknown;
    }
    Pa_CloseStream(_stream);
    _stream = NULL;
    Pa_Terminate();
}

- (int)read:(int16_t *)samples {
    if (!_stream || Pa_IsStreamActive(_stream) != 1) return -1;
    long available = Pa_GetStreamReadAvailable(_stream);
    if (available < 0) return -1;
    if (available < MUSIC_SAMPLES) return 0;
    int16_t stereo[MUSIC_SAMPLES][2];
    PaError status = Pa_ReadStream(_stream, stereo, MUSIC_SAMPLES);
    if (status != paNoError && status != paInputOverflowed) return -1;
    for (int i = 0; i < MUSIC_SAMPLES; ++i)
        samples[i] = (stereo[i][0] + stereo[i][1]) / 2;
    return 1;
}

- (void)dealloc {
    [self stop];
}
@end
