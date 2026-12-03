// runtime/simd_fp.h vnan (a vector op's NaN lanes made ARM's) against the lane-by-lane rule it replaced for the
// two-operand ops: every lane whose host result is NaN gets fix() of its operands, flushed under FPCR.FZ. Edge and
// random operands, both precisions, FPCR.DN and FZ on and off. Built and run by tests/vnan_check.py; prints the first
// mismatches and exits 1 on any.
#include <stdio.h>
#include <string.h>

#include "simd.h"

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t next(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
}

static const uint32_t E32[] = {0, 0x80000000u, 0x00000001u, 0x807fffffu, 0x00800000u, 0x80800000u, 0x3f800000u,
                               0xbf800000u, 0x7f7fffffu, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u,
                               0x7f800001u, 0xff800001u, 0x7fbfffffu, 0x7fc00001u, 0xffffffffu, 0x7fe12345u,
                               0x7f912345u, 0xff912345u, 0x40490fdbu};
static const uint64_t E64[] = {0, 0x8000000000000000ull, 1, 0x800fffffffffffffull, 0x0010000000000000ull,
                               0x3ff0000000000000ull, 0xbff0000000000000ull, 0x7fefffffffffffffull,
                               0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull,
                               0xfff8000000000000ull, 0x7ff0000000000001ull, 0xfff0000000000001ull,
                               0x7ff7ffffffffffffull, 0x7ff8000000000001ull, 0xffffffffffffffffull,
                               0x7ffc0123456789abull, 0x7ff40123456789abull, 0x400921fb54442d18ull};
#define N32 (sizeof E32 / sizeof E32[0])
#define N64 (sizeof E64 / sizeof E64[0])

static uint32_t pick32(void) {
    uint64_t k = next();
    if (k % 3) return E32[(k >> 8) % N32];
    return (uint32_t)(k >> 16);
}
static uint64_t pick64(void) {
    uint64_t k = next();
    if (k % 3) return E64[(k >> 8) % N64];
    return next();
}

static int fails;
static long changed;   // lanes the rule changed: the check compares something
static const int OPS[] = {FOP_ADD, FOP_SUB, FOP_MUL, FOP_DIV, FOP_NMUL, FOP_ABD};

static vf32 ref_s(Cpu *c, int op, vf32 a, vf32 b, vf32 d, vf32 r) {
    int fz = (c->fpcr & FPCR_FZ) != 0;
    for (int i = 0; i < 4; i++)
        if (r[i] != r[i]) r[i] = fz ? fix_s(c, op, flush_s(a[i]), flush_s(b[i]), flush_s(d[i])) : fix_s(c, op, a[i], b[i], d[i]);
    return r;
}
static vf64 ref_d(Cpu *c, int op, vf64 a, vf64 b, vf64 d, vf64 r) {
    int fz = (c->fpcr & FPCR_FZ) != 0;
    for (int i = 0; i < 2; i++)
        if (r[i] != r[i]) r[i] = fz ? fix_d(c, op, flush_d(a[i]), flush_d(b[i]), flush_d(d[i])) : fix_d(c, op, a[i], b[i], d[i]);
    return r;
}

static vf32 calc_s(int op, vf32 a, vf32 b) {
    switch (op) {
    case FOP_ADD: return a + b;
    case FOP_SUB: return a - b;
    case FOP_MUL: return a * b;
    case FOP_DIV: return a / b;
    case FOP_NMUL: return -(a * b);
    default: return __builtin_elementwise_abs(a - b);
    }
}
static vf64 calc_d(int op, vf64 a, vf64 b) {
    switch (op) {
    case FOP_ADD: return a + b;
    case FOP_SUB: return a - b;
    case FOP_MUL: return a * b;
    case FOP_DIV: return a / b;
    case FOP_NMUL: return -(a * b);
    default: return __builtin_elementwise_abs(a - b);
    }
}

int main(void) {
    static Cpu cpu;
    Cpu *c = &cpu;
    long n = 0;
    for (int f = 0; f < 4; f++) {
        c->fpcr = (f & 1 ? FPCR_DN : 0) | (f & 2 ? FPCR_FZ : 0);
        _mm_setcsr(f & 2 ? (_mm_getcsr() | 0x8040u) : (_mm_getcsr() & ~0x8040u));   // FTZ|DAZ = FPCR.FZ, as in game code
        for (int k = 0; k < 400000; k++) {
            int op = OPS[next() % 6];
            vu32 ua, ub, ud;
            for (int i = 0; i < 4; i++) ua[i] = pick32(), ub[i] = pick32(), ud[i] = pick32();
            vf32 a = (vf32)ua, b = (vf32)ub, d = (vf32)ud, r = calc_s(op, a, b);
            vu32 got = (vu32)vnan_s(c, op, a, b, d, r), want = (vu32)ref_s(c, op, a, b, d, r);
            for (int i = 0; i < 4; i++) changed += want[i] != ((vu32)r)[i];
            for (int i = 0; i < 4; i++)
                if (got[i] != want[i] && fails++ < 20)
                    printf("s op %d fpcr %llx a %08x b %08x: got %08x want %08x\n", op, (unsigned long long)c->fpcr,
                           ua[i], ub[i], got[i], want[i]);
            vu64 xa, xb, xd;
            for (int i = 0; i < 2; i++) xa[i] = pick64(), xb[i] = pick64(), xd[i] = pick64();
            vf64 a2 = (vf64)xa, b2 = (vf64)xb, d2 = (vf64)xd, r2 = calc_d(op, a2, b2);
            vu64 got2 = (vu64)vnan_d(c, op, a2, b2, d2, r2), want2 = (vu64)ref_d(c, op, a2, b2, d2, r2);
            for (int i = 0; i < 2; i++) changed += want2[i] != ((vu64)r2)[i];
            for (int i = 0; i < 2; i++)
                if (got2[i] != want2[i] && fails++ < 20)
                    printf("d op %d fpcr %llx a %016llx b %016llx: got %016llx want %016llx\n", op,
                           (unsigned long long)c->fpcr, (unsigned long long)xa[i], (unsigned long long)xb[i],
                           (unsigned long long)got2[i], (unsigned long long)want2[i]);
            n++;
        }
    }
    printf("%ld vector pairs, %ld lanes changed by the rule, %d mismatches\n", n, changed, fails);
    return fails != 0 || changed == 0;
}
