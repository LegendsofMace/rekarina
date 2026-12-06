// The controller's speaker (OoT): kinds of the game's own sounds played on a DualSense's speaker (over its USB cable, or
// over Bluetooth in RenHDrum's reports 0x36), each where the player's row of the Sound page says (the TV alone, the
// controller alone, or both). pad_speaker.c has the whole design. Three threads meet here: the audio render thread
// (audio_mixer.c: which voice plays which kind of sound, and the frame's mono mix of the ones sent to the pad), the pad's
// sound card thread (rumble_rh.c usb_pull: the mix added to the speaker's channels) or over Bluetooth the pad's report
// thread (rumble_rh.c bt_speaker_push), and the gamepad thread (rumble_rh.c rh_extras: the speaker opened while a route
// plays there).
#ifndef PAD_SPEAKER_H
#define PAD_SPEAKER_H

#include <stdint.h>

enum { PAD_SPK_OFF, PAD_SPK_PAD, PAD_SPK_BOTH };   // a route's mode: the TV alone, the controller alone, both

// The sound archives read on a worker, once (audio_mixer_open; later calls do nothing). Any thread.
void pad_speaker_start(void);
// Render thread, once a frame: 1 while the routes are read and the pad's stream takes the speaker's sound. While 0
// every sound stays in the game's own mix.
int pad_speaker_live(void);
// The route of the sound whose samples start at the guest address data (a wave buffer's): 1 and more a kind of sound,
// 0 a sound of no route, -1 when no sound's samples start there (a streamed sound's later buffer, a sound of no
// archive: the voice keeps its route). near: only where a wave's first channel lies (right behind its header); else as
// far back as a later channel's header can be. Render thread.
int pad_speaker_route_of(uint64_t data, int near);
// A route's mode now (PAD_SPK_*). Render thread.
int pad_speaker_mode(int route);
// The frame's sounds for the pad, mono at the mixer's rate, gain applied on top (the player's volume). Render thread.
void pad_speaker_write(const float *mono, int frames, int rate, float gain);
// The pad's stream (rumble_rh.c usb_pull, after its own four channels): the ring added to the speaker's two channels
// (the first two of four). frames x 4 floats.
void pad_speaker_fill(float *out4, int frames);
// Gamepad thread: whether the speaker is wanted (the setting on, some route not Off), and the preamp gain to open it with.
int pad_speaker_wanted(int *gain);
// Gamepad thread: the pad's stream carries the speaker's channels now (1) or no longer (0); pad: its name, for the log.
void pad_speaker_carry(int on, const char *pad);
// 1 while the pad's stream carries the speaker's sound (the Sound page's note). Any thread.
int pad_speaker_playing(void);

#endif
