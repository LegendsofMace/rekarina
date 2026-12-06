// The translator's global memory load helper with a one-page cache (REKARINA_GMEM_CACHE).
//
// A guest shader reads global memory through a helper the translator emits once per module: the guest address (two
// 32-bit halves, lo and hi) goes through a two-level table in a storage buffer (a 2 MiB level indexed by hi and lo >> 21,
// and for split ranges a 4 KiB level indexed by lo >> 12), then the entry's four words give the range's end and the
// offset to the host address, and the word is loaded through a buffer device address. That is up to four dependent
// loads before the one the shader asked for. The light-grid kernel a8c46fdd1c615026 calls it 208 times (each 16-byte
// guest load becomes four 32-bit calls at +0, +4, +8 and +12), and on RTX 20 and 30 cards the inlined kernel runs about
// twenty times slower than on an RTX 50 (Shoh_Gamer's GPU_PASSTIME, 2026-12-04).
//
// spv_gmem_cache rewrites the helper's body with a cache per invocation, in Private variables: the last call's hi and
// lo >> 12 and the entry's four words. A call on the same 4 KiB page as the last one skips the table walk and the entry's
// loads and only does the range check and the final load. The table is ours and read only while a kernel runs (no guest
// store reaches it), and the entry depends on hi and lo >> 12 alone, so every call returns the same word as before, bit
// for bit. The helper is matched exactly, by its sequence of instructions and the constants they use; any other body,
// a module of SPIR-V 1.4 or later (whose entry point would have to list the new variables) or a decoration this does not
// know on the helper leaves the module as it is.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    O_NAME = 5, O_TYPE_INT = 21, O_TYPE_POINTER = 32, O_CONSTANT = 43, O_FUNCTION = 54, O_FUNCTION_PARAMETER = 55,
    O_FUNCTION_END = 56, O_VARIABLE = 59, O_LOAD = 61, O_STORE = 62, O_ACCESS = 65, O_DECORATE = 71,
    O_COMPOSITE_CONSTRUCT = 80, O_CONVERT_U_TO_PTR = 120, O_BITCAST = 124, O_IADD = 128, O_IMUL = 132,
    O_LOGICAL_OR = 166, O_LOGICAL_AND = 167, O_SELECT = 169, O_IEQUAL = 170, O_INOTEQUAL = 171, O_ULESS = 176,
    O_SHR = 194, O_SHL = 196, O_OR = 197, O_AND = 199, O_PHI = 245, O_SELECTION_MERGE = 247, O_LABEL = 248,
    O_BRANCH = 249, O_BRANCH_COND = 250, O_RETURN_VALUE = 254, O_DECORATE_ID = 332, O_DECORATE_STRING = 5632,
    SC_PRIVATE = 6,
    MAX_HELPERS = 4,
};

// The helper's body as the translator emits it (the light-grid kernel's %70, 2026-12-05): its opcodes from the first
// label to the function's end, and the constants its operands name, in order (an access chain's first index, the
// selects' and the return's zeros included).
static const uint16_t kOps[] = {
    248, 59,  59,  59,  59,  59,  61,  124, 176, 61,  196, 61,  194, 197, 199, 128, 65,  61,  124, 169, 62,  61,
    62,  61,  194, 171, 247, 250, 248, 61,  199, 132, 61,  194, 199, 128, 128, 65,  61,  124, 62,  249, 248, 61,
    132, 62,  61,  128, 65,  61,  124, 62,  61,  124, 61,  124, 176, 61,  61,  124, 170, 61,  124, 61,  128, 65,
    61,  176, 167, 166, 247, 250, 248, 61,  61,  128, 65,  61,  124, 128, 62,  61,  124, 61,  61,  128, 65,  61,
    124, 128, 61,  124, 61,  124, 176, 169, 128, 124, 80,  124, 120, 61,  124, 254, 248, 254};
static const uint32_t kConsts[] = {0x100, 0xb,   0x15, 0x7ffff, 0x10000, 0, 0, 0x1f, 0, 0x7fffffff, 0x200, 0xc, 0x1ff, 0x90000,
                                   0,     0x8,   0x3,  0,       0x2,     0, 0x4, 0,  0x5, 0,        0x1,   0,   0};
enum { N_OPS = sizeof kOps / sizeof *kOps, N_CONSTS = sizeof kConsts / sizeof *kConsts };

typedef struct {
    uint32_t fn, body, end;           // word indices: OpFunction, the body's first label, OpFunctionEnd
    uint32_t p_lo, p_hi;              // the parameters: pointers to lo and hi
    uint32_t s32, u32, bool_t, uptr, table, c0, v2u, u64, psb;   // types and ids the new body names
    uint32_t mem[4], n_mem;           // the final load's memory operands
} Helper;

// 1 when the instruction names a constant in operand k (the template's rule: result type and id left out, the merges'
// and branches' literals, a load's memory operands and a variable's initializer are not counted)
static int counted(uint32_t op, uint32_t k, uint32_t wc) {
    if (op == O_VARIABLE || op == O_LABEL || op == O_SELECTION_MERGE || op == O_BRANCH_COND || op == O_BRANCH) return 0;
    if (op == O_STORE || op == O_RETURN_VALUE) return k >= 1 && k < (op == O_STORE ? 3u : wc);
    if (op == O_LOAD) return k == 3;
    return k >= 3 && k < wc;
}

// The helper starting at fn (an OpFunction), filled into h: 1 when its body is the template's.
static int match(const uint32_t *w, uint64_t words, uint32_t fn, const uint32_t *cval, const uint8_t *is_const,
                 uint32_t bound, Helper *h) {
    memset(h, 0, sizeof *h);
    h->fn = fn;
    uint32_t i = fn + (w[fn] >> 16), np = 0;
    while (i < words && (w[i] & 0xffff) == O_FUNCTION_PARAMETER) {
        if (np < 2) (np ? &h->p_hi : &h->p_lo)[0] = w[i + 2];
        np++, i += w[i] >> 16;
    }
    if (np != 2) return 0;
    h->body = i, h->s32 = w[fn + 1];
    uint32_t n = 0, nc = 0, ac = 0;
    for (; i < words; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > words) return 0;
        if (op == O_FUNCTION_END) break;
        if (n >= N_OPS || op != kOps[n]) return 0;
        for (uint32_t k = 1; k < wc; k++)
            if (counted(op, k, wc) && w[i + k] < bound && is_const[w[i + k]]) {
                if (nc >= N_CONSTS || cval[w[i + k]] != kConsts[nc]) return 0;
                nc++;
            }
        switch (op) {
        case O_ACCESS:   // all six into one table, with the same result type and first index
            if (wc != 6) return 0;
            if (!ac++) h->uptr = w[i + 1], h->table = w[i + 3], h->c0 = w[i + 4];
            else if (w[i + 1] != h->uptr || w[i + 3] != h->table || w[i + 4] != h->c0) return 0;
            break;
        case O_LOAD:
            if (n == 17) h->u32 = w[i + 1];   // the first table load
            if (wc > 4) {   // the final load through the device address
                if (wc - 4 > 4) return 0;
                h->n_mem = wc - 4;
                memcpy(h->mem, w + i + 4, (wc - 4) * 4);
            }
            break;
        case O_ULESS:
            h->bool_t = w[i + 1];
            break;
        case O_COMPOSITE_CONSTRUCT:
            h->v2u = w[i + 1];
            break;
        case O_CONVERT_U_TO_PTR:
            h->psb = w[i + 1];
            break;
        case O_BITCAST:
            if (n + 1 < N_OPS && kOps[n + 1] == O_CONVERT_U_TO_PTR) h->u64 = w[i + 1];
            break;
        }
        n++;
    }
    if (n != N_OPS || nc != N_CONSTS || ac != 6 || i >= words || !h->u32 || !h->bool_t || !h->v2u || !h->psb || !h->u64)
        return 0;
    h->end = i;
    return 1;
}

typedef struct {
    uint32_t *w;
    uint64_t n, cap;
    int bad;
} Out;

static void put(Out *o, const uint32_t *v, uint32_t n) {
    if (o->bad) return;
    if (o->n + n > o->cap) {
        uint64_t c = o->cap * 2 + n + 256;
        uint32_t *p = realloc(o->w, c * 4);
        if (!p) {
            o->bad = 1;
            return;
        }
        o->w = p, o->cap = c;
    }
    memcpy(o->w + o->n, v, n * 4);
    o->n += n;
}

static void ins(Out *o, uint32_t op, uint32_t n, const uint32_t *args) {
    uint32_t head = (n + 1) << 16 | op;
    put(o, &head, 1);
    put(o, args, n);
}
#define I(o, op, ...) ins(o, op, sizeof((uint32_t[]){__VA_ARGS__}) / 4, (uint32_t[]){__VA_ARGS__})

// The constants and variables one helper's new body names.
typedef struct {
    uint32_t c[17];      // int: 12 11 21 524287 65536 0 31 0x7fffffff 512 511 589824 8 2 3 4 5 -1
    uint32_t cu[3];      // uint: 256 1 0
    uint32_t v[6];       // Private: hi, page (int), the entry's words 2 to 5 (uint)
} Ids;
static const uint32_t kInt[17] = {12, 11, 21, 524287, 65536, 0, 31, 0x7fffffff, 512, 511, 589824, 8, 2, 3, 4, 5, 0xffffffffu};
enum { C12, C11, C21, C7FFFF, C10000, C0, C31, C7FFFFFFF, C512, C511, C90000, C8, C2, C3, C4, C5, CM1 };

static void body(Out *o, const Helper *h, const Ids *d, uint32_t *next) {
    uint32_t id = *next;
#define N (id++)
    const uint32_t S = h->s32, U = h->u32, B = h->bool_t;
    const uint32_t L0 = N, Lmiss = N, Ll2 = N, Lw = N, Lm = N, Lld = N, Lout = N;
    const uint32_t lo = N, hi = N, pg = N, chi = N, cpg = N, e1b = N, e2b = N, hit = N;
    I(o, O_LABEL, L0);
    I(o, O_LOAD, S, lo, h->p_lo);
    I(o, O_LOAD, S, hi, h->p_hi);
    I(o, O_SHR, S, pg, lo, d->c[C12]);
    I(o, O_LOAD, S, chi, d->v[0]);
    I(o, O_LOAD, S, cpg, d->v[1]);
    I(o, O_IEQUAL, B, e1b, hi, chi);
    I(o, O_IEQUAL, B, e2b, pg, cpg);
    I(o, O_LOGICAL_AND, B, hit, e1b, e2b);
    I(o, O_SELECTION_MERGE, Lm, 0);
    I(o, O_BRANCH_COND, hit, Lm, Lmiss);
    // the miss: the table walk as the translator wrote it, and the entry's words into the cache
    const uint32_t hiu = N, ok = N, a = N, b = N, c = N, dd = N, i1 = N, p1 = N, v1 = N, l1 = N, e1 = N, top = N, two = N;
    I(o, O_LABEL, Lmiss);
    I(o, O_BITCAST, U, hiu, hi);
    I(o, O_ULESS, B, ok, hiu, d->cu[0]);
    I(o, O_SHL, S, a, hi, d->c[C11]);
    I(o, O_SHR, S, b, lo, d->c[C21]);
    I(o, O_OR, S, c, a, b);
    I(o, O_AND, S, dd, c, d->c[C7FFFF]);
    I(o, O_IADD, S, i1, dd, d->c[C10000]);
    I(o, O_ACCESS, h->uptr, p1, h->table, h->c0, i1);
    I(o, O_LOAD, U, v1, p1);
    I(o, O_BITCAST, S, l1, v1);
    I(o, O_SELECT, S, e1, ok, l1, d->c[C0]);
    I(o, O_SHR, S, top, e1, d->c[C31]);
    I(o, O_INOTEQUAL, B, two, top, d->c[C0]);
    I(o, O_SELECTION_MERGE, Lw, 0);
    I(o, O_BRANCH_COND, two, Ll2, Lw);
    const uint32_t m = N, mm = N, qq = N, r = N, i2 = N, p2 = N, v2 = N, e2 = N;
    I(o, O_LABEL, Ll2);
    I(o, O_AND, S, m, e1, d->c[C7FFFFFFF]);
    I(o, O_IMUL, S, mm, m, d->c[C512]);
    I(o, O_AND, S, qq, pg, d->c[C511]);
    I(o, O_IADD, S, r, mm, qq);
    I(o, O_IADD, S, i2, r, d->c[C90000]);
    I(o, O_ACCESS, h->uptr, p2, h->table, h->c0, i2);
    I(o, O_LOAD, U, v2, p2);
    I(o, O_BITCAST, S, e2, v2);
    I(o, O_BRANCH, Lw);
    const uint32_t e = N, base = N;
    I(o, O_LABEL, Lw);
    I(o, O_PHI, S, e, e1, Lmiss, e2, Ll2);
    I(o, O_IMUL, S, base, e, d->c[C8]);
    uint32_t wv[4];
    for (int k = 0; k < 4; k++) {
        const uint32_t j = N, q = N;
        wv[k] = N;
        I(o, O_IADD, S, j, base, d->c[C2 + k]);
        I(o, O_ACCESS, h->uptr, q, h->table, h->c0, j);
        I(o, O_LOAD, U, wv[k], q);
    }
    I(o, O_STORE, d->v[0], hi);
    I(o, O_STORE, d->v[1], pg);
    for (int k = 0; k < 4; k++) I(o, O_STORE, d->v[2 + k], wv[k]);
    I(o, O_BRANCH, Lm);
    // both: the range check and the load, with the cached words
    const uint32_t x2 = N, x3 = N, x4 = N, x5 = N, hu = N, lu = N, lt = N, eq = N, lt2 = N, an = N, in = N;
    I(o, O_LABEL, Lm);
    I(o, O_LOAD, U, x2, d->v[2]);
    I(o, O_LOAD, U, x3, d->v[3]);
    I(o, O_LOAD, U, x4, d->v[4]);
    I(o, O_LOAD, U, x5, d->v[5]);
    I(o, O_BITCAST, U, hu, hi);
    I(o, O_BITCAST, U, lu, lo);
    I(o, O_ULESS, B, lt, hu, x3);
    I(o, O_IEQUAL, B, eq, hu, x3);
    I(o, O_ULESS, B, lt2, lu, x2);
    I(o, O_LOGICAL_AND, B, an, eq, lt2);
    I(o, O_LOGICAL_OR, B, in, lt, an);
    I(o, O_SELECTION_MERGE, Lout, 0);
    I(o, O_BRANCH_COND, in, Lld, Lout);
    const uint32_t alo = N, ah0 = N, cy = N, cyi = N, ahi = N, vv = N, u64 = N, ptr = N, val = N, res = N;
    I(o, O_LABEL, Lld);
    I(o, O_IADD, U, alo, lu, x4);
    I(o, O_IADD, U, ah0, hu, x5);
    I(o, O_ULESS, B, cy, alo, lu);
    I(o, O_SELECT, U, cyi, cy, d->cu[1], d->cu[2]);
    I(o, O_IADD, U, ahi, ah0, cyi);
    I(o, O_COMPOSITE_CONSTRUCT, h->v2u, vv, alo, ahi);
    I(o, O_BITCAST, h->u64, u64, vv);
    I(o, O_CONVERT_U_TO_PTR, h->psb, ptr, u64);
    {
        uint32_t lw[7] = {U, val, ptr};
        memcpy(lw + 3, h->mem, h->n_mem * 4);
        ins(o, O_LOAD, 3 + h->n_mem, lw);
    }
    I(o, O_BITCAST, S, res, val);
    I(o, O_RETURN_VALUE, res);
    I(o, O_LABEL, Lout);
    I(o, O_RETURN_VALUE, d->c[C0]);
#undef N
    *next = id;
}

uint32_t *spv_gmem_cache(const uint32_t *w, uint64_t words, uint64_t *nw, int *helpers) {
    *helpers = 0;
    if (words < 5 || w[0] != 0x07230203u || w[1] > 0x00010300u) return NULL;
    const uint32_t bound = w[3];
    uint32_t *cval = calloc(bound, 4);
    uint8_t *is_const = calloc(bound, 1), *dead = calloc(bound, 1);
    Helper h[MAX_HELPERS];
    int nh = 0;
    uint32_t first_fn = 0, ptr_priv_s = 0, ptr_priv_u = 0, int_signed[2] = {0, 0};
    uint32_t *out_w = NULL;
    if (!cval || !is_const || !dead) goto done;
    for (uint64_t i = 5; i < words;) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > words) goto done;
        if (op == O_CONSTANT && wc == 4 && w[i + 2] < bound) cval[w[i + 2]] = w[i + 3], is_const[w[i + 2]] = 1;
        if (op == O_TYPE_INT && wc == 4 && w[i + 2] == 32) int_signed[w[i + 3] ? 1 : 0] = w[i + 1];
        if (op == O_FUNCTION && !first_fn) first_fn = (uint32_t)i;
        i += wc;
    }
    // constants of another type than 32-bit integers do not count
    for (uint64_t i = 5; i < first_fn; i += w[i] >> 16)
        if ((w[i] & 0xffff) == O_CONSTANT && (w[i + 1] != int_signed[0] && w[i + 1] != int_signed[1]) && w[i + 2] < bound)
            is_const[w[i + 2]] = 0;
    for (uint64_t i = first_fn; i < words && nh < MAX_HELPERS; i += w[i] >> 16)
        if ((w[i] & 0xffff) == O_FUNCTION && w[i + 1] == int_signed[1] &&
            match(w, words, (uint32_t)i, cval, is_const, bound, &h[nh]))
            nh++;
    if (!nh) goto done;
    for (int k = 0; k < nh; k++)   // the old bodies' ids: their names and decorations go
        for (uint32_t i = h[k].body; i < h[k].end; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff;
            uint32_t r = op == O_LABEL ? w[i + 1] : op == O_STORE || op == O_SELECTION_MERGE || op == O_BRANCH ||
                                                            op == O_BRANCH_COND || op == O_RETURN_VALUE ? 0 : w[i + 2];
            if (r && r < bound) dead[r] = 1;
        }
    for (uint64_t i = 5; i < first_fn; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff;
        if (op == O_TYPE_POINTER && w[i + 2] == SC_PRIVATE) {
            if (w[i + 3] == int_signed[1]) ptr_priv_s = w[i + 1];
            if (w[i + 3] == h[0].u32) ptr_priv_u = w[i + 1];
        }
    }
    {
        Out o = {0};
        uint32_t next = bound;
        put(&o, w, 5);
        Ids ids[MAX_HELPERS];
        for (uint64_t i = 5; i < words;) {
            uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
            if (i == first_fn) {   // the new types, constants and variables, before the first function
                if (!ptr_priv_s) ptr_priv_s = next++, I(&o, O_TYPE_POINTER, ptr_priv_s, SC_PRIVATE, h[0].s32);
                if (!ptr_priv_u) ptr_priv_u = next++, I(&o, O_TYPE_POINTER, ptr_priv_u, SC_PRIVATE, h[0].u32);
                for (int k = 0; k < nh; k++) {
                    for (int c = 0; c < 17; c++) ids[k].c[c] = next++, I(&o, O_CONSTANT, h[k].s32, ids[k].c[c], kInt[c]);
                    static const uint32_t kU[3] = {256, 1, 0};
                    for (int c = 0; c < 3; c++) ids[k].cu[c] = next++, I(&o, O_CONSTANT, h[k].u32, ids[k].cu[c], kU[c]);
                    // never hit before the first walk: the page (lo >> 12, under 2^20) starts at -1
                    for (int v = 0; v < 6; v++)
                        ids[k].v[v] = next++, I(&o, O_VARIABLE, v < 2 ? ptr_priv_s : ptr_priv_u, ids[k].v[v], SC_PRIVATE,
                                               v < 2 ? ids[k].c[CM1] : ids[k].cu[2]);
                }
            }
            int k = -1;
            for (int j = 0; j < nh; j++)
                if (i == h[j].body) k = j;
            if (k >= 0) {   // a helper's body: the new one in place of the old
                body(&o, &h[k], &ids[k], &next);
                i = h[k].end;
                continue;
            }
            int drop = (op == O_NAME || op == O_DECORATE || op == O_DECORATE_ID || op == O_DECORATE_STRING) && wc >= 2 &&
                       w[i + 1] < bound && dead[w[i + 1]];
            if (!drop) put(&o, w + i, wc);
            i += wc;
        }
        if (o.bad) {
            free(o.w);
            goto done;
        }
        o.w[3] = next;
        out_w = o.w, *nw = o.n, *helpers = nh;
    }
done:
    free(cval), free(is_const), free(dead);
    return out_w;
}
