// The PC's microphone for the game's audio input (mic.h). The game's option to play its instrument by voice listens
// through two input streams, 16-bit mono at 48 kHz (ns2_host.c); each of them opens its own capture here, an SDL audio
// stream on the recording device REKARINA_MIC names, which converts the device's own format to the stream's. SDL opens
// a physical device once and hands every logical one opened on it the same sound, so the two streams hear the same.
// Nothing opens before the game starts listening; a device that cannot open leaves the stream to its silence.
#include <stdio.h>
#include <string.h>
#include <SDL3/SDL.h>
#include "cfg.h"
#include "host.h"
#include "mic.h"
#include "platform/platform.h"

enum { MIC_MAX = 4 };
static struct {
    SDL_AudioStream *s;
    int frame_bytes;
} cap[MIC_MAX];
static PlatMutex lk = PLAT_MUTEX_INIT;

static int audio_up(void) {
    static int up;
    if (!up) up = SDL_InitSubSystem(SDL_INIT_AUDIO) ? 1 : -1;
    return up > 0;
}

// The device REKARINA_MIC names: 0 for the default (SDL_AUDIO_DEVICE_DEFAULT_RECORDING), -1 for off. A run without a
// sound device (REKARINA_AUDIO=none, audio_mixer.c output_open) records nothing either.
static SDL_AudioDeviceID choice(void) {
    const char *mode = cfg_get("REKARINA_AUDIO");
    if ((mode && !strcmp(mode, "none")) || cfg_get("REKARINA_AUDIO_OFF")) return (SDL_AudioDeviceID)-1;
    const char *want = cfg_get("REKARINA_MIC");
    if (!want || !*want || !strcmp(want, "default")) return SDL_AUDIO_DEVICE_DEFAULT_RECORDING;
    if (!strcmp(want, "off") || !strcmp(want, "none")) return (SDL_AudioDeviceID)-1;
    int n = 0;
    SDL_AudioDeviceID *ids = SDL_GetAudioRecordingDevices(&n), found = 0;
    for (int i = 0; ids && i < n && !found; i++) {
        const char *name = SDL_GetAudioDeviceName(ids[i]);
        if (name && !strcmp(name, want)) found = ids[i];
    }
    SDL_free(ids);
    if (!found) {
        static int said;
        if (!said++) rt_log("microphone: \"%s\" is not among the %d recording devices now: the default one instead", want, n);
        return SDL_AUDIO_DEVICE_DEFAULT_RECORDING;
    }
    return found;
}

int mic_capture_open(int rate, int channels, int sample_bytes) {
    if (!audio_up()) return -1;
    SDL_AudioDeviceID dev = choice();
    if (dev == (SDL_AudioDeviceID)-1) return -1;
    SDL_AudioFormat f = sample_bytes == 1 ? SDL_AUDIO_U8 : sample_bytes == 4 ? SDL_AUDIO_S32 : SDL_AUDIO_S16;
    const SDL_AudioSpec spec = {f, channels, rate};
    SDL_AudioStream *s = SDL_OpenAudioDeviceStream(dev, &spec, NULL, NULL);
    static int fails, opens;   // the game starts and stops listening each time the instrument comes out: a few lines
    if (!s || !SDL_ResumeAudioStreamDevice(s)) {
        if (fails++ < 3) rt_log("microphone: the recording device would not open (%s): the game hears silence", SDL_GetError());
        if (s) SDL_DestroyAudioStream(s);
        return -1;
    }
    plat_mutex_lock(&lk);
    int h = 0;
    while (h < MIC_MAX && cap[h].s) h++;
    if (h < MIC_MAX) cap[h].s = s, cap[h].frame_bytes = sample_bytes * channels;
    plat_mutex_unlock(&lk);
    if (h == MIC_MAX) {
        SDL_DestroyAudioStream(s);
        return -1;
    }
    const char *name = SDL_GetAudioDeviceName(SDL_GetAudioStreamDevice(s));
    if (opens++ < 4)
        rt_log("microphone: listening on \"%s\" (%d Hz, %d channel(s), %d-byte samples)", name ? name : "the default device",
               rate, channels, sample_bytes);
    return h;
}

void mic_capture_close(int h) {
    if (h < 0 || h >= MIC_MAX) return;
    plat_mutex_lock(&lk);
    SDL_AudioStream *s = cap[h].s;
    cap[h].s = NULL;
    plat_mutex_unlock(&lk);
    if (s) SDL_DestroyAudioStream(s);   // closes its logical device: the system's microphone light goes out with the last
}

int mic_capture_available(int h) {
    if (h < 0 || h >= MIC_MAX || !cap[h].s) return 0;
    int b = SDL_GetAudioStreamAvailable(cap[h].s);
    return b > 0 ? b / cap[h].frame_bytes : 0;
}

int mic_capture_read(int h, void *out, int frames) {
    if (h < 0 || h >= MIC_MAX || !cap[h].s || frames <= 0) return 0;
    int b = SDL_GetAudioStreamData(cap[h].s, out, frames * cap[h].frame_bytes);
    return b > 0 ? b / cap[h].frame_bytes : 0;
}

void mic_capture_drop(int h, int frames) {
    uint8_t junk[4096];
    while (frames > 0 && h >= 0 && h < MIC_MAX && cap[h].s) {
        int n = frames * cap[h].frame_bytes < (int)sizeof junk ? frames : (int)sizeof junk / cap[h].frame_bytes;
        int got = mic_capture_read(h, junk, n);
        if (got <= 0) break;
        frames -= got;
    }
}

int mic_device_names(const char **names, int max) {
    static char keep[16][256];
    if (!audio_up() || max <= 0) return 0;
    int n = 0, k = 0;
    SDL_AudioDeviceID *ids = SDL_GetAudioRecordingDevices(&n);
    for (int i = 0; ids && i < n && k < max && k < 16; i++) {
        const char *name = SDL_GetAudioDeviceName(ids[i]);
        if (!name || !*name) continue;
        snprintf(keep[k], sizeof keep[k], "%s", name);
        names[k] = keep[k], k++;
    }
    SDL_free(ids);
    return k;
}
