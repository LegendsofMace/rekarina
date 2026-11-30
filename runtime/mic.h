// The PC's microphone behind the game's audio input streams (ns2_host.c, "audio input"). REKARINA_MIC names the
// recording device: unset or "default" the system's default microphone, "off" silence (the game still gets its
// streams, as from a console in a quiet room), "none" no input device at all (a test of the old way), or the device's
// name as the menu's Microphone row lists it. REKARINA_AUDIO=none (no sound device) also leaves it silent. A device
// opens only while the game listens (between its start and stop of a stream) and closes when it stops.
#pragma once

int mic_capture_open(int rate, int channels, int sample_bytes);   // a capture of that format: a handle, -1 none
void mic_capture_close(int h);
int mic_capture_available(int h);                                 // frames captured and not read yet
int mic_capture_read(int h, void *out, int frames);               // frames copied into out
void mic_capture_drop(int h, int frames);                         // frames thrown away (the oldest first)

// The menu's Microphone row: the PC's recording devices now (names valid until the next call), at most max
int mic_device_names(const char **names, int max);
