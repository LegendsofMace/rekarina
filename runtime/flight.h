// REKARINA_FLIGHT=1 flight recorder (flight.c): the last frames' timing and event counts plus a thumbnail each, written to
// disk on F8 or after a slow frame, so a glitch or stutter seen in play can be read after the fact.
#pragma once
#include <stddef.h>
#include <stdint.h>

// The thumbnail size: 320x180, or REKARINA_FLIGHT_THUMB=<w>x<h> (up to 1280x720; read by flight_init) to look at a
// small part of the picture frame by frame, as the water by the drawbridge.
extern uint32_t flight_thumb_w, flight_thumb_h;
#define FLIGHT_THUMB_W flight_thumb_w
#define FLIGHT_THUMB_H flight_thumb_h

extern int flight_on;

// One fixed-Huffman deflate block of src (flight.c): zlib 1 wraps it as a zlib stream (the thumbnails' PNG), 0 leaves
// it raw (report.c's ZIP members). out holds flight_deflate_bound(n) bytes, head 1 << 15 int32_t of scratch.
size_t flight_deflate_bound(size_t n);
size_t flight_deflate(const uint8_t *src, size_t n, uint8_t *out, int32_t *head, int zlib);   // REKARINA_FLIGHT=1, set once by flight_init before the first present

void flight_init(void);   // prof_start calls it
// perf_present, once per present on the render thread: the interval since the previous present, the render thread's
// blocked time per PERF_* kind in this frame, and the running PERF_CNT_* totals.
void flight_frame(uint64_t frame, uint64_t now_ns, uint64_t interval_ns, const uint64_t blocked_ns[],
                  const volatile int64_t counts[]);

// gfx_present.c: the present thread blits every presented frame into a host-visible ring of n thumbnails.
void vk_thumbs_enable(int n);            // before the first present; n slots of FLIGHT_THUMB_W x FLIGHT_THUMB_H
void vk_thumbs_frame(uint64_t frame);    // the present thread names the frame of the vk_present_image call that follows
// Copies frame's thumbnail as RGBA when the ring still holds it complete; 0 when it was never written, is still in
// flight or was overwritten. Takes the present lock for one slot copy (about 20 us); any thread.
int vk_thumbs_read(uint64_t frame, uint8_t *rgba);

// DEBUG-PROBE (vk_dump.c, REKARINA_PASS_PROBE=1): a copy of the per-pass centre texels of the last frames, taken when a
// dump starts; vk_probe_write writes it as TSV and frees it. NULL when the probe is off.
typedef struct VkProbeSnap VkProbeSnap;
VkProbeSnap *vk_probe_snap(void);
void vk_probe_write(VkProbeSnap *s, const char *path);
