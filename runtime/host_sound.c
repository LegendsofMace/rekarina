// Sounds of our own over the game's output: a few slots of short clips that audio_mixer.c adds to the device sink, so
// they follow the port's volume and its background mute, and play under the game's own sound.
//
// The slots are handed over without a lock: the player fills a free slot (its clip, its gain, from the start) and
// marks it ready; the render thread plays a ready slot and frees it at its end. A clip's samples are kept by its maker
// for the session, so the render thread never allocates or frees.
//
// BWAV, the game's stream sound file: a 0x10-byte header ("BWAV", the byte order mark, a version, a CRC, a prefetch
// flag, the channel count at +0x0e), then 0x4c bytes per channel: +0x00 the codec (0 16-bit PCM, 1 DSP-ADPCM), +0x04
// the sample rate, +0x0c the sample count, +0x10 the ADPCM coefficients (16 of 16 bits), +0x34 the offset of the
// channel's data in the file. DSP-ADPCM: frames of 8 bytes, a header byte (the coefficient pair in the high nibble, the
// scale's exponent in the low one) and 14 samples of 4 bits.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "host_sound.h"

static uint16_t u16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32le(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static int16_t clamp16(int v) { return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }

static int bwav_channel(const uint8_t *d, size_t n, int ch, int frames, int16_t *out, int stride) {
    const uint8_t *info = d + 0x10 + 0x4c * (size_t)ch;
    int codec = u16le(info);
    uint32_t at = u32le(info + 0x34);
    if (codec == 0) {
        if ((size_t)at + 2ull * (size_t)frames > n) return 0;
        for (int i = 0; i < frames; i++) out[(size_t)i * stride] = (int16_t)u16le(d + at + 2 * (size_t)i);
        return 1;
    }
    if (codec != 1 || (size_t)at + ((size_t)frames + 13) / 14 * 8 > n) return 0;
    int16_t coef[16];
    for (int k = 0; k < 16; k++) coef[k] = (int16_t)u16le(info + 0x10 + 2 * k);
    int h1 = 0, h2 = 0;
    const uint8_t *p = d + at;
    for (int i = 0; i < frames; p += 8) {
        int scale = 1 << (p[0] & 15), pair = (p[0] >> 4) & 7;
        int c1 = coef[2 * pair], c2 = coef[2 * pair + 1];
        for (int k = 0; k < 14 && i < frames; k++, i++) {
            int nib = (p[1 + k / 2] >> (k & 1 ? 0 : 4)) & 15;
            if (nib >= 8) nib -= 16;
            int s = clamp16((((nib * scale) << 11) + 1024 + c1 * h1 + c2 * h2) >> 11);
            h2 = h1, h1 = s;
            out[(size_t)i * stride] = (int16_t)s;
        }
    }
    return 1;
}

int host_clip_bwav(const uint8_t *d, size_t n, HostClip *out) {
    if (n < 0x10 || memcmp(d, "BWAV", 4)) return 0;
    int nch = u16le(d + 0x0e);
    if (nch < 1 || nch > 8 || 0x10 + 0x4c * (size_t)nch > n) return 0;
    int frames = 0x7fffffff, rate = (int)u32le(d + 0x10 + 4);
    for (int c = 0; c < nch; c++) {
        int f = (int)u32le(d + 0x10 + 0x4c * (size_t)c + 0x0c);
        if (f < frames) frames = f;
    }
    if (frames <= 0 || frames > 48000 * 30 || rate < 8000 || rate > 96000) return 0;
    int16_t *pcm = calloc((size_t)frames * 2, sizeof *pcm);
    if (!pcm) return 0;
    int ok = bwav_channel(d, n, 0, frames, pcm, 2) && bwav_channel(d, n, nch > 1 ? 1 : 0, frames, pcm + 1, 2);
    if (!ok) return free(pcm), 0;
    out->pcm = pcm, out->frames = frames, out->rate = rate;
    return 1;
}

// ---- the slots
enum { SLOTS = 4, FREE = 0, READY = 1, PLAYING = 2, CLAIMED = 3 };
typedef struct {
    _Atomic int state;
    const HostClip *clip;
    float gain;
    double pos;   // in the clip's frames (the render thread's)
} Slot;
static Slot slots[SLOTS];

int host_sound_play(const HostClip *clip, float gain) {
    if (!clip || !clip->pcm || clip->frames <= 0) return 0;
    for (int i = 0; i < SLOTS; i++) {
        int expect = FREE;
        if (!atomic_compare_exchange_strong(&slots[i].state, &expect, CLAIMED)) continue;
        slots[i].clip = clip, slots[i].gain = gain, slots[i].pos = 0;
        atomic_store_explicit(&slots[i].state, READY, memory_order_release);
        return 1;
    }
    return 0;
}

int host_sound_mix(float *stereo, int frames, int rate) {
    int any = 0;
    for (int i = 0; i < SLOTS; i++) {
        Slot *s = &slots[i];
        int st = atomic_load_explicit(&s->state, memory_order_acquire);
        if (st != READY && st != PLAYING) continue;
        if (st == READY) atomic_store_explicit(&s->state, PLAYING, memory_order_relaxed);
        const HostClip *c = s->clip;
        double step = (double)c->rate / (rate > 0 ? rate : 48000);
        float g = s->gain / 32768.0f;
        int k = 0;
        for (; k < frames; k++, s->pos += step) {
            int a = (int)s->pos;
            if (a + 1 >= c->frames) break;
            float t = (float)(s->pos - a);   // linear between the two samples round the position
            const int16_t *p = c->pcm + 2 * (size_t)a;
            stereo[2 * k] += g * ((float)p[0] + t * (float)(p[2] - p[0]));
            stereo[2 * k + 1] += g * ((float)p[1] + t * (float)(p[3] - p[1]));
        }
        any = 1;
        if (k < frames) atomic_store_explicit(&s->state, FREE, memory_order_release);   // the clip's end
    }
    return any;
}
