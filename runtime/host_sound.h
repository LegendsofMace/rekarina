// Sounds of our own over the game's output (host_sound.c): short clips the port plays itself, such as the game's own
// notification sounds for the achievements, mixed into the device sink by audio_mixer.c.
#ifndef HOST_SOUND_H
#define HOST_SOUND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// A clip: interleaved 16-bit stereo at rate. Made once and kept for the session (the mixer reads it while it plays).
typedef struct { int16_t *pcm; int frames, rate; } HostClip;

// The clip of a BWAV file (the game's stream sound: DSP-ADPCM or 16-bit PCM channels, a mono one played on both
// sides): 1 and *out filled, 0 when the bytes are not one. Any thread.
int host_clip_bwav(const uint8_t *data, size_t n, HostClip *out);
// Starts clip at gain (1 = as recorded) beside the ones playing; 0 when every slot is busy. Any thread, never blocks.
int host_sound_play(const HostClip *clip, float gain);
// The render thread of audio_mixer.c: adds what plays over the next frames to stereo (interleaved, 2 x frames) at the
// output's rate; 0 when nothing plays (stereo untouched).
int host_sound_mix(float *stereo, int frames, int rate);

#ifdef __cplusplus
}
#endif
#endif
