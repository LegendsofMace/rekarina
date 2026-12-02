// Driver-backed memory of the platform layer (plat_mem_back / plat_mem_unback, runtime/platform/linux.c), checked with
// a memfd mapping standing in for a GPU driver's: the kernel's write protection does not apply to it either way
// (a shared file mapping is covered by userfaultfd, so the dirty bits are what answers here as in a driver's case).
// No game files, no GPU:
//   clang -O1 tests/mem_backed_check.c runtime/platform/linux.c runtime/platform/common.c -Iruntime/platform \
//       $(pkg-config --cflags --libs sdl3) -lpthread -ldl -o build/mem_backed_check && build/mem_backed_check
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "platform.h"

#define BASE 0x2000000000ull
#define N (64ull << 20)
#define PG 4096ull

static int fails;
static uint64_t B = 16;   // pages per dirty block (REKARINA_DIRTY_BLOCK_KB / 4, as linux.c bk_block_init)
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int mfd = -1;
static volatile int placed_calls, released_calls;

static int place(void *ctx) {
    (void)ctx;
    placed_calls++;
    mfd = memfd_create("backed", 0);
    if (mfd < 0 || ftruncate(mfd, N)) return 0;
    void *t = mmap(NULL, N, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (t == MAP_FAILED) return 0;
    memcpy(t, (void *)(uintptr_t)BASE, N);
    munmap(t, N);
    return mmap((void *)(uintptr_t)BASE, N, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, mfd, 0) != MAP_FAILED;
}

static int release(void *ctx) {
    (void)ctx;
    released_calls++;
    // the driver's unmap with the reserve bit: the range stays, inaccessible
    int ok = mmap((void *)(uintptr_t)BASE, N, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != MAP_FAILED;
    close(mfd);
    return ok;
}

static uint64_t written(uint64_t *pages, int reset) { return plat_mem_written(BASE, N, pages, 16384, reset); }

static volatile int stop;
static volatile uint64_t wcount[8];
static void *writer(void *arg) {
    int id = (int)(intptr_t)arg;
    volatile uint64_t *w = (volatile uint64_t *)(uintptr_t)(BASE + (32ull << 20) + id * PG);   // one page each
    uint64_t v = 0;
    while (!stop) *w = ++v, wcount[id] = v;
    return NULL;
}

int main(void) {
    const char *bk = getenv("REKARINA_DIRTY_BLOCK_KB");
    if (bk && *bk) { long kb = strtol(bk, NULL, 0); B = 1; while (B * 2 <= (uint64_t)(kb < 4 ? 4 : kb) / 4) B *= 2; }
    if (!plat_mem_reserve(BASE, N, 1) || !plat_mem_commit(BASE, N)) { printf("cannot reserve\n"); return 2; }
    uint64_t *pages = malloc(16384 * sizeof *pages);
    plat_mem_dirty_hot(0, 60);   // the exact reports below count on every reset closing; hot blocks are checked after them
    if (plat_mem_written(BASE, PG, pages, 1, 0) == UINT64_MAX) {   // no asynchronous write protection (a container, an old kernel)
        printf("mem_backed_check: skipped, this kernel or sandbox has no userfaultfd write protection\n");
        return 0;
    }
    uint8_t *m = (uint8_t *)(uintptr_t)BASE;
    for (uint64_t i = 0; i < N; i += PG) m[i] = (uint8_t)(i / PG * 7 + 1), m[i + PG - 1] = 0x5a;
    uint64_t n = written(pages, 1);   // consume what the fills wrote
    CHECK(n != UINT64_MAX && n == N / PG, "before: %llu pages written, expected %llu", (unsigned long long)n, (unsigned long long)(N / PG));
    m[9 * PG] = 0x11;   // written, and still unreported when the range is backed
    CHECK(plat_mem_back(BASE, N, place, NULL) == 1, "plat_mem_back failed");
    CHECK(placed_calls == 1, "place ran %d times", placed_calls);
    int bad = 0;
    for (uint64_t i = 0; i < N; i += PG) bad += i == 9 * PG ? m[i] != 0x11 : m[i] != (uint8_t)(i / PG * 7 + 1), bad += m[i + PG - 1] != 0x5a;
    CHECK(!bad, "%d bytes changed by the swap", bad);
    n = written(pages, 0);
    CHECK(n == B && pages[0] == BASE + (9 & ~(B - 1)) * PG, "after backing: %llu dirty pages (first %#llx), expected page 9's block", (unsigned long long)n, n ? (unsigned long long)pages[0] : 0ull);
    n = written(pages, 1);
    n = written(pages, 1);
    CHECK(n == 0, "after a reset: %llu pages", (unsigned long long)n);
    m[5 * PG] = 1;
    m[5 * PG + 1] = 2;
    m[700 * PG] = 3;
    n = written(pages, 1);
    CHECK(n == 2 * B && pages[0] == BASE + (5 & ~(B - 1)) * PG && pages[B] == BASE + (700 & ~(B - 1)) * PG, "two writes: %llu pages", (unsigned long long)n);
    m[5 * PG] = 4;   // closed again by the reset: faults, is marked, opens
    n = written(pages, 1);
    CHECK(n == B && pages[0] == BASE + (5 & ~(B - 1)) * PG, "write after reset: %llu pages", (unsigned long long)n);
    // memory.c's protections compose: read-only, then writable again
    CHECK(plat_mem_protect(BASE + 20 * PG, 4 * PG, PLAT_PROT_READ), "protect read");
    CHECK(plat_mem_state(BASE + 20 * PG, BASE + 24 * PG, &(uint64_t){0}) == PLAT_PROT_READ, "state read");
    CHECK(plat_mem_protect(BASE + 20 * PG, 4 * PG, PLAT_PROT_RW), "protect rw");
    m[21 * PG] = 9;
    n = written(pages, 1);
    CHECK(n == B && pages[0] == BASE + (21 & ~(B - 1)) * PG, "composed protection: %llu pages", (unsigned long long)n);
    // hot blocks: a block written before every reset stays open from its third reset in a row and is reported at the
    // next 60 checks without a fault, then closed; one written before every other reset never turns hot
    {
        PlatDirtyStats st;
        plat_mem_dirty_hot(3, 60);
        plat_mem_dirty_stats(&st);
        const uint64_t hb = BASE + (3000 & ~(B - 1)) * PG;
        for (int r = 0; r < 3; r++) {
            m[3000 * PG] = (uint8_t)r;
            n = written(pages, 1);
            CHECK(n == B && pages[0] == hb, "hot, write %d: %llu pages", r, (unsigned long long)n);
        }
        plat_mem_dirty_stats(&st);
        CHECK(st.faults == 3 && st.heated_pages == B, "hot: %llu faults, %llu pages turned hot",
              (unsigned long long)st.faults, (unsigned long long)st.heated_pages);
        int short_reports = 0;
        for (int r = 0; r < 59; r++) {
            if (r % 3 == 0) m[3000 * PG + 8 + r] = (uint8_t)r;   // writes into the open block, some checks without any
            n = written(pages, 1);
            short_reports += n != B || pages[0] != hb;
        }
        plat_mem_dirty_stats(&st);
        CHECK(!short_reports && st.faults == 0 && st.kept_pages == 59 * B, "kept open: %d short reports, %llu faults, "
              "%llu pages kept", short_reports, (unsigned long long)st.faults, (unsigned long long)st.kept_pages);
        CHECK(m[3000 * PG + 8 + 57] == 57, "a write into the open block was lost");
        n = written(pages, 1);   // its 60th check: reported, then closed
        CHECK(n == B && pages[0] == hb, "last kept check: %llu pages", (unsigned long long)n);
        n = written(pages, 1);
        CHECK(n == 0, "a hot block stayed open after its 60 checks: %llu pages", (unsigned long long)n);
        m[3000 * PG] = 7;
        n = written(pages, 1);
        plat_mem_dirty_stats(&st);
        CHECK(n == B && st.faults == 1 && st.heated_pages == 0, "closed again: %llu pages, %llu faults",
              (unsigned long long)n, (unsigned long long)st.faults);
        n = written(pages, 1);
        int wrong = 0;
        for (int r = 0; r < 12; r++) {
            if (r % 2 == 0) m[5000 * PG] = (uint8_t)r;
            n = written(pages, 1);
            wrong += n != (r % 2 == 0 ? B : 0);
        }
        plat_mem_dirty_stats(&st);
        CHECK(!wrong && st.heated_pages == 0 && st.faults == 6, "every other reset: %d wrong, %llu turned hot, %llu faults",
              wrong, (unsigned long long)st.heated_pages, (unsigned long long)st.faults);
        // cold pages (vk_texture.c: the storage of a texture the GPU draws into): a hot block made cold is reported at
        // the next check and closed by it; written before every reset from then on it faults each time and never turns
        // hot again
        const uint64_t cb = BASE + (7000 & ~(B - 1)) * PG;
        for (int r = 0; r < 4; r++) {   // hot from its third reset, kept open at the fourth
            m[7000 * PG] = (uint8_t)r;
            n = written(pages, 1);
        }
        plat_mem_dirty_stats(&st);
        CHECK(st.heated_pages == B, "cold: the block did not turn hot first (%llu pages)", (unsigned long long)st.heated_pages);
        plat_mem_dirty_cold(cb, B * PG);
        plat_mem_dirty_stats(&st);
        CHECK(st.cooled_pages == B, "cold: %llu hot pages made cold", (unsigned long long)st.cooled_pages);
        n = written(pages, 1);
        CHECK(n == B && pages[0] == cb, "cold: the check after the mark reported %llu pages", (unsigned long long)n);
        n = written(pages, 1);
        CHECK(n == 0, "cold: a cold block stayed open (%llu pages reported)", (unsigned long long)n);
        wrong = 0;
        for (int r = 0; r < 6; r++) {
            m[7000 * PG + 16] = (uint8_t)r;
            n = written(pages, 1);
            wrong += n != B;
        }
        plat_mem_dirty_stats(&st);
        CHECK(!wrong && st.heated_pages == 0 && st.faults == 6 && st.kept_pages == 0, "cold, written before every reset: "
              "%d wrong, %llu turned hot, %llu faults, %llu kept", wrong, (unsigned long long)st.heated_pages,
              (unsigned long long)st.faults, (unsigned long long)st.kept_pages);
        CHECK(m[7000 * PG + 16] == 5, "cold: a write was lost");
    }
    // no write is lost across a swap: four threads count into their own pages while the range is unbacked and backed
    PlatThread *t[4];
    for (int i = 0; i < 4; i++) t[i] = NULL;
    extern int pthread_create(void *, const void *, void *(*)(void *), void *);
    unsigned long th[4];
    for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, writer, (void *)(intptr_t)i);
    for (int round = 0; round < 20; round++) {
        CHECK(plat_mem_unback(BASE, N, release, NULL) == 1, "unback %d", round);
        usleep(2000);
        CHECK(plat_mem_back(BASE, N, place, NULL) == 1, "back %d", round);
        usleep(2000);
    }
    stop = 1;
    extern int pthread_join(unsigned long, void **);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    for (int i = 0; i < 4; i++) {
        uint64_t seen = *(volatile uint64_t *)(uintptr_t)(BASE + (32ull << 20) + i * PG);
        CHECK(seen == wcount[i], "writer %d: memory holds %llu, it wrote %llu", i, (unsigned long long)seen, (unsigned long long)wcount[i]);
    }
    n = written(pages, 1);
    CHECK(n >= 1 && n <= (5 + 4) * B, "after the swaps: %llu dirty pages", (unsigned long long)n);
    {   // the cold mark outlives unback and back
        PlatDirtyStats st;
        plat_mem_dirty_stats(&st);
        for (int r = 0; r < 4; r++) {
            m[7000 * PG] = (uint8_t)(r + 1);
            n = written(pages, 1);
        }
        plat_mem_dirty_stats(&st);
        CHECK(st.heated_pages == 0 && st.faults == 4, "cold after the swaps: %llu turned hot, %llu faults",
              (unsigned long long)st.heated_pages, (unsigned long long)st.faults);
    }
    // give it back: bytes kept, only the pages written since are reported
    CHECK(plat_mem_unback(BASE, N, release, NULL) == 1, "final unback");
    bad = 0;
    for (uint64_t i = 64 * PG; i < 200 * PG; i += PG) bad += m[i] != (uint8_t)(i / PG * 7 + 1);
    CHECK(!bad, "%d bytes changed on the way back", bad);
    n = written(pages, 1);
    CHECK(n != UINT64_MAX && n <= 16 * B, "after unback: %llu pages written", (unsigned long long)n);
    m[40 * PG] = 1;
    n = written(pages, 1);
    CHECK(n == 1 && pages[0] == BASE + 40 * PG, "kernel watch again: %llu pages", (unsigned long long)n);
    CHECK(plat_mem_unback(BASE, N, release, NULL) == 0, "unback of an unbacked range succeeded");
    printf(fails ? "mem_backed_check: %d FAILED\n" : "mem_backed_check: ok\n", fails);
    return fails != 0;
}
