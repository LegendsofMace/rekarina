// The guest's local memory, cut to the part a shader reaches.
//
// The translator declares a guest shader's local memory as one Private array of 32-bit words, as long as the shader's
// program header asks for, and indexes it with the guest's byte address shifted right by two. A driver keeps such an
// array in per-thread scratch (local memory) and reserves scratch for the threads that can run at once. One OoT mesh
// shader declares 4 KiB a thread and reaches bytes 112 to 203 of it: the driver's statistics gave it 4,128 bytes of
// local memory a thread, against 1,168 for the next shader (the PIPESTATS lines, REKARINA_PIPESTATS=1), and cutting it
// gave back about 215 MiB of video memory on an RTX 5070 (gfx_shader.c private_shrink_on).
//
// gfx_spv_private_shrink works out the range of every index into such an array from the module itself: constants,
// integer arithmetic, shifts, masks, selects, phis, the GLSL min/max/clamp, bitcasts and copies, and loads of function
// or private variables that are only ever loaded and stored (the union of every value stored and the initializer).
// When every access is one index with a known upper bound and its element pointer is only loaded or stored, the array is
// declared again with that many words (rounded up to four), and the variable moves to the end of the global section
// after its new types. Anything else in the module,
// an index it cannot bound, an initializer other than a null constant or a decoration on the array type, leaves the
// array as it is: the accesses are unchanged and reach only words the shorter array still holds.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    S_SOURCE = 3, S_SOURCE_EXT = 4, S_NAME = 5, S_MEMBER_NAME = 6, S_STRING = 7, S_LINE = 8, S_EXTENSION = 10,
    S_EXT_IMPORT = 11, S_EXT_INST = 12, S_MEMORY_MODEL = 14, S_ENTRY_POINT = 15, S_EXECUTION_MODE = 16, S_CAPABILITY = 17,
    S_TYPE_INT = 21, S_TYPE_FLOAT = 22, S_TYPE_ARRAY = 28, S_TYPE_POINTER = 32, S_CONSTANT = 43, S_CONSTANT_NULL = 46,
    S_FUNCTION = 54, S_VARIABLE = 59, S_LOAD = 61, S_STORE = 62, S_ACCESS = 65, S_ACCESS_IB = 66, S_DECORATE = 71,
    S_MEMBER_DECORATE = 72, S_DECORATION_GROUP = 73, S_GROUP_DECORATE = 74, S_GROUP_MEMBER_DECORATE = 75,
    S_VECTOR_SHUFFLE = 79, S_COMPOSITE_EXTRACT = 81, S_COMPOSITE_INSERT = 82, S_COPY_OBJECT = 83, S_BITCAST = 124,
    S_IADD = 128, S_ISUB = 130, S_IMUL = 132, S_UDIV = 134, S_UMOD = 137, S_SELECT = 169, S_SHR = 194, S_SAR = 195,
    S_SHL = 196, S_OR = 197, S_XOR = 198, S_AND = 199, S_BFU = 202, S_PHI = 245, S_LOOP_MERGE = 246, S_SELECTION_MERGE = 247,
    S_BRANCH_COND = 250, S_SWITCH = 251, S_MODULE_PROCESSED = 330, S_EXECUTION_MODE_ID = 331, S_DECORATE_ID = 332,
    S_DECORATE_STRING = 5632, S_MEMBER_DECORATE_STRING = 5633,
    SC_PRIVATE = 6, SC_FUNCTION = 7,
    G_UMIN = 38, G_SMIN = 39, G_UMAX = 41, G_SMAX = 42, G_UCLAMP = 44, G_SCLAMP = 45,
    MIN_WORDS = 64,   // arrays shorter than this are left alone
    MAX_VARS = 16,
};
#define UNBOUNDED UINT64_MAX
#define U32MAX 0xffffffffull

typedef struct {
    const uint32_t *w;
    uint64_t n;
    uint32_t bound, glsl;
    uint64_t *def;     // per id: the word position of the instruction that defines it, 0 for none
    uint32_t *other;   // per id: appearances other than a load's or a store's pointer or an access chain's base
    uint32_t *chain;   // per id: appearances as an access chain's base
    uint64_t *stores;  // the word position of every OpStore
    uint32_t nstores;
    uint64_t *lo, *hi; // per id: the value's range once known (hi UNBOUNDED: not known)
    uint8_t *st;       // per id: 0 not asked, 1 being worked out, 2 known
} Sp;

static void range(Sp *p, uint32_t id, int depth, uint64_t *lo, uint64_t *hi);

static int known(uint64_t hi) { return hi <= U32MAX; }

static uint64_t mask_above(uint64_t x) {   // the smallest 2^k - 1 that is >= x
    uint64_t m = 0;
    while (m < x) m = m << 1 | 1;
    return m;
}

// A load of a variable that is only loaded and stored: the union of every stored value and the initializer.
static void var_range(Sp *p, uint32_t v, int depth, uint64_t *lo, uint64_t *hi) {
    *lo = 0, *hi = UNBOUNDED;
    if (v >= p->bound || !p->def[v]) return;
    const uint32_t *d = p->w + p->def[v];
    uint32_t len = d[0] >> 16;
    if ((d[0] & 0xffff) != S_VARIABLE || len < 4 || (d[3] != SC_FUNCTION && d[3] != SC_PRIVATE) || p->other[v] || p->chain[v])
        return;
    uint64_t r0 = UNBOUNDED, r1 = 0, a0, a1;
    int any = 0;
    if (len >= 5) {   // the initializer
        range(p, d[4], depth + 1, &a0, &a1);
        if (!known(a1)) return;
        r0 = a0 < r0 ? a0 : r0, r1 = a1 > r1 ? a1 : r1, any = 1;
    }
    for (uint32_t s = 0; s < p->nstores; s++) {
        const uint32_t *x = p->w + p->stores[s];
        if (x[1] != v) continue;
        range(p, x[2], depth + 1, &a0, &a1);
        if (!known(a1)) return;
        r0 = a0 < r0 ? a0 : r0, r1 = a1 > r1 ? a1 : r1, any = 1;
    }
    if (any) *lo = r0, *hi = r1;   // never stored nor initialized: undefined, left unbounded
}

static void range(Sp *p, uint32_t id, int depth, uint64_t *lo, uint64_t *hi) {
    *lo = 0, *hi = UNBOUNDED;
    if (id >= p->bound || depth > 48) return;
    if (p->st[id] == 2) {
        *lo = p->lo[id], *hi = p->hi[id];
        return;
    }
    if (p->st[id] == 1) return;   // a cycle, as a loop's counter makes: not bounded here
    p->st[id] = 1;
    uint64_t r0 = 0, r1 = UNBOUNDED, a0, a1, b0, b1;
    const uint32_t *w = p->def[id] ? p->w + p->def[id] : NULL;
    uint32_t op = w ? w[0] & 0xffff : 0, len = w ? w[0] >> 16 : 0;
    if (op == S_CONSTANT_NULL && len == 3) r0 = r1 = 0;   // a function variable's initializer: zero
    switch (len >= 4 ? op : 0) {
    case S_CONSTANT:
        if (len == 4) r0 = r1 = w[3];
        break;
    case S_COPY_OBJECT:
    case S_BITCAST:
        range(p, w[3], depth + 1, &r0, &r1);
        break;
    case S_LOAD:
        var_range(p, w[3], depth + 1, &r0, &r1);
        break;
    case S_IADD:
    case S_ISUB:
    case S_IMUL:
    case S_UDIV:
    case S_UMOD:
    case S_SHL:
    case S_SHR:
    case S_SAR:
    case S_AND:
    case S_OR:
    case S_XOR:
        if (len != 5) break;
        range(p, w[3], depth + 1, &a0, &a1);
        range(p, w[4], depth + 1, &b0, &b1);
        if (op == S_AND) {   // either side bounds it
            uint64_t m = a1 < b1 ? a1 : b1;
            if (known(m)) r0 = 0, r1 = m;
            break;
        }
        if (op == S_UMOD && known(b1) && b0 > 0) {
            r0 = 0, r1 = b1 - 1;
            if (known(a1) && a1 < r1) r1 = a1;
            break;
        }
        if (!known(a1) || !known(b1)) break;
        if (op == S_IADD && a1 + b1 <= U32MAX) r0 = a0 + b0, r1 = a1 + b1;
        if (op == S_ISUB && a0 >= b1) r0 = a0 - b1, r1 = a1 - b0;
        if (op == S_IMUL && (!a1 || !b1 || a1 <= U32MAX / b1)) r0 = a0 * b0, r1 = a1 * b1;
        if (op == S_UDIV && b0 > 0) r0 = a0 / b1, r1 = a1 / b0;
        if (op == S_SHL && b1 < 32 && (a1 << b1) <= U32MAX) r0 = a0 << b0, r1 = a1 << b1;
        if ((op == S_SHR || (op == S_SAR && a1 <= 0x7fffffffull)) && b1 < 32) r0 = a0 >> b1, r1 = a1 >> b0;
        if (op == S_OR || op == S_XOR) r0 = 0, r1 = mask_above(a1 > b1 ? a1 : b1);
        break;
    case S_SELECT:
        if (len != 6) break;
        range(p, w[4], depth + 1, &a0, &a1);
        range(p, w[5], depth + 1, &b0, &b1);
        if (known(a1) && known(b1)) r0 = a0 < b0 ? a0 : b0, r1 = a1 > b1 ? a1 : b1;
        break;
    case S_PHI: {
        uint64_t q0 = UNBOUNDED, q1 = 0;
        uint32_t i = 3;
        for (; i + 1 < len; i += 2) {
            range(p, w[i], depth + 1, &a0, &a1);
            if (!known(a1)) break;
            q0 = a0 < q0 ? a0 : q0, q1 = a1 > q1 ? a1 : q1;
        }
        if (i + 1 >= len && len > 3) r0 = q0, r1 = q1;
        break;
    }
    case S_BFU:   // OpBitFieldUExtract: base, offset, count
        if (len != 6) break;
        range(p, w[5], depth + 1, &b0, &b1);
        if (b1 < 32) r0 = 0, r1 = (1ull << b1) - 1;
        break;
    case S_EXT_INST:   // GLSL.std.450 min, max and clamp
        if (len < 7 || w[3] != p->glsl || !p->glsl) break;
        range(p, w[5], depth + 1, &a0, &a1);
        range(p, w[6], depth + 1, &b0, &b1);
        if ((w[4] == G_SMIN || w[4] == G_SMAX || w[4] == G_SCLAMP) && (a1 > 0x7fffffffull || b1 > 0x7fffffffull)) break;
        if (len == 7 && (w[4] == G_UMIN || w[4] == G_SMIN)) {
            uint64_t m = a1 < b1 ? a1 : b1;
            if (known(m)) r0 = a0 < b0 ? a0 : b0, r1 = m;
        } else if (len == 7 && (w[4] == G_UMAX || w[4] == G_SMAX)) {
            if (known(a1) && known(b1)) r0 = a0 > b0 ? a0 : b0, r1 = a1 > b1 ? a1 : b1;
        } else if (len == 8 && (w[4] == G_UCLAMP || w[4] == G_SCLAMP)) {   // min(max(x, lo), hi): at most hi's bound
            uint64_t c0, c1;
            range(p, w[7], depth + 1, &c0, &c1);
            if (known(c1) && (w[4] == G_UCLAMP || c1 <= 0x7fffffffull)) r0 = 0, r1 = c1;
        }
        break;
    default:
        break;
    }
    if (!known(r1)) r0 = 0, r1 = UNBOUNDED;
    p->lo[id] = r0, p->hi[id] = r1, p->st[id] = 2;
    *lo = r0, *hi = r1;
}

// Every appearance of an id in an operand word, sorted into loads' and stores' pointers, access chains' bases and the
// rest. Literal words that can be told apart are skipped; one that cannot only counts as another use, which leaves the
// array alone.
static int count_uses(Sp *p) {
    for (uint64_t i = 5; i < p->n;) {
        const uint32_t *w = p->w + i;
        uint32_t op = w[0] & 0xffff, len = w[0] >> 16, to = len;
        if (!len || i + len > p->n) return 0;
        switch (op) {
        case S_SOURCE: case S_SOURCE_EXT: case S_NAME: case S_MEMBER_NAME: case S_STRING: case S_LINE: case S_EXTENSION:
        case S_EXT_IMPORT: case S_MEMORY_MODEL: case S_ENTRY_POINT: case S_EXECUTION_MODE: case S_CAPABILITY:
        case S_DECORATE: case S_MEMBER_DECORATE: case S_DECORATION_GROUP: case S_GROUP_DECORATE: case S_GROUP_MEMBER_DECORATE:
        case S_LOOP_MERGE: case S_SELECTION_MERGE: case S_BRANCH_COND: case S_SWITCH: case S_MODULE_PROCESSED:
        case S_EXECUTION_MODE_ID: case S_DECORATE_ID: case S_DECORATE_STRING: case S_MEMBER_DECORATE_STRING:
        case S_CONSTANT: case S_FUNCTION:
            to = 0;   // debug names, annotations, modes, merges and branches, literals: no variable is used there
            break;
        case S_COMPOSITE_EXTRACT: to = len < 4 ? len : 4; break;   // the indices after the composite are literals
        case S_COMPOSITE_INSERT: to = len < 5 ? len : 5; break;
        case S_VECTOR_SHUFFLE: to = len < 5 ? len : 5; break;
        default:
            if (op >= 19 && op <= 39) to = 0;   // types
            break;
        }
        if (op == S_STORE && len >= 3) {
            if (p->nstores % 1024 == 0) {
                uint64_t *g = realloc(p->stores, (p->nstores + 1024) * sizeof *g);
                if (!g) return 0;
                p->stores = g;
            }
            p->stores[p->nstores++] = i;
        }
        for (uint32_t j = 1; j < to; j++) {
            uint32_t id = w[j];
            if (id >= p->bound || p->def[id] == i) continue;
            if (op == S_EXT_INST && j == 4) continue;   // the instruction's number
            if ((op == S_LOAD && j == 3) || (op == S_STORE && j == 1)) continue;
            if ((op == S_ACCESS || op == S_ACCESS_IB) && j == 3) p->chain[id]++;
            else p->other[id]++;
        }
        i += len;
    }
    return 1;
}

// Result-id positions: for the instructions this pass reads, the result is word 2 (after the result type), except the
// types', whose result is word 1.
static void note_def(Sp *p, uint64_t i) {
    const uint32_t *w = p->w + i;
    uint32_t op = w[0] & 0xffff, len = w[0] >> 16;
    if (op >= 19 && op <= 39 && len >= 2 && w[1] < p->bound) p->def[w[1]] = i;
    else if (op == S_EXT_IMPORT && len >= 2 && w[1] < p->bound) p->def[w[1]] = i;
    else if (len >= 3 && op != S_STORE && op != S_NAME && op != S_MEMBER_NAME && op != S_DECORATE &&
             op != S_MEMBER_DECORATE && op != S_ENTRY_POINT && op != S_EXECUTION_MODE && op != S_LOOP_MERGE &&
             op != S_SELECTION_MERGE && op != S_BRANCH_COND && op != S_SWITCH && op != S_DECORATE_ID &&
             op != S_DECORATE_STRING && op != S_MEMBER_DECORATE_STRING && op != S_EXECUTION_MODE_ID && op != S_GROUP_DECORATE &&
             op != S_GROUP_MEMBER_DECORATE && op != S_LINE && op != S_SOURCE && op != S_SOURCE_EXT && op != S_CAPABILITY &&
             op != S_EXTENSION && op != S_MEMORY_MODEL && op != 63 /* OpCopyMemory */ && op != 64 /* OpCopyMemorySized */ &&
             w[2] < p->bound && !p->def[w[2]])
        p->def[w[2]] = i;
}

// Returns how many arrays were cut (0: the module is unchanged). *words and *n are replaced by a new module when one
// was; from[k] and to[k] (up to MAX_VARS) give each cut array's old and new length in words.
int gfx_spv_private_shrink(uint32_t **words, uint64_t *nwords, uint32_t *from, uint32_t *to) {
    const uint32_t *w = *words;
    uint64_t n = *nwords, first_fn = 0;
    if (n < 5 || w[0] != 0x07230203u || w[3] >= (1u << 22)) return 0;
    // A quick look first: a Private variable at all? Most modules have none.
    uint32_t cand = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return 0;
        if (op == S_FUNCTION) {
            first_fn = i;
            break;
        }
        if (op == S_VARIABLE && len >= 4 && w[i + 3] == SC_PRIVATE) cand++;
        i += len;
    }
    if (!cand || !first_fn) return 0;
    Sp p = {.w = w, .n = n, .bound = w[3]};
    p.def = calloc(p.bound, sizeof *p.def);
    if (!p.def) return 0;
    for (uint64_t i = 5; i < first_fn; i += w[i] >> 16) note_def(&p, i);
    // The candidates: Private, a pointer to an array of 32-bit scalars, a constant length of at least MIN_WORDS, no
    // decoration on the array type.
    uint32_t var[MAX_VARS], arr[MAX_VARS], elem[MAX_VARS], lent[MAX_VARS], oldlen[MAX_VARS], nullt[MAX_VARS], nv = 0;
    for (uint64_t i = 5; i < first_fn && nv < MAX_VARS; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op != S_VARIABLE || len < 4 || w[i + 3] != SC_PRIVATE || w[i + 1] >= p.bound) continue;
        uint64_t dp = p.def[w[i + 1]];
        if (!dp || (w[dp] & 0xffff) != S_TYPE_POINTER || w[dp + 2] != SC_PRIVATE || w[dp + 3] >= p.bound) continue;
        uint64_t da = p.def[w[dp + 3]];
        if (!da || (w[da] & 0xffff) != S_TYPE_ARRAY || (w[da] >> 16) != 4 || w[da + 2] >= p.bound || w[da + 3] >= p.bound) continue;
        uint64_t de = p.def[w[da + 2]], dl = p.def[w[da + 3]];
        if (!de || ((w[de] & 0xffff) != S_TYPE_INT && (w[de] & 0xffff) != S_TYPE_FLOAT) || w[de + 2] != 32) continue;
        if (!dl || (w[dl] & 0xffff) != S_CONSTANT || (w[dl] >> 16) != 4 || w[dl + 3] < MIN_WORDS) continue;
        nullt[nv] = 0;
        if (len >= 5) {   // an initializer: only a null constant, made again for the new type
            uint64_t di = w[i + 4] < p.bound ? p.def[w[i + 4]] : 0;
            if (!di || (w[di] & 0xffff) != S_CONSTANT_NULL) continue;
            nullt[nv] = 1;
        }
        int decorated = 0;
        for (uint64_t j = 5; j < first_fn && !decorated; j += w[j] >> 16)
            decorated = ((w[j] & 0xffff) == S_DECORATE || (w[j] & 0xffff) == S_DECORATE_ID) && w[j + 1] == w[dp + 3];
        if (decorated) continue;
        var[nv] = w[i + 2], arr[nv] = w[dp + 3], elem[nv] = w[da + 2], lent[nv] = w[dl + 1], oldlen[nv] = w[dl + 3];
        nv++;
    }
    int cut = 0;
    uint32_t newlen[MAX_VARS];
    if (!nv) goto out;
    for (uint64_t i = first_fn; i < n; i += w[i] >> 16) note_def(&p, i);
    p.other = calloc(p.bound, sizeof *p.other), p.chain = calloc(p.bound, sizeof *p.chain);
    p.lo = calloc(p.bound, sizeof *p.lo), p.hi = calloc(p.bound, sizeof *p.hi), p.st = calloc(p.bound, 1);
    if (!p.other || !p.chain || !p.lo || !p.hi || !p.st || !count_uses(&p)) goto out;
    for (uint64_t i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == S_EXT_IMPORT && len >= 3 && !strncmp((const char *)&w[i + 2], "GLSL.std.450", (len - 2) * 4)) p.glsl = w[i + 1];
        if (op == S_FUNCTION) break;
    }
    // Per candidate: every access one index with a known bound.
    uint64_t maxi[MAX_VARS];
    int ok[MAX_VARS];
    for (uint32_t v = 0; v < nv; v++) maxi[v] = 0, ok[v] = !p.other[var[v]] && p.chain[var[v]] > 0;
    for (uint64_t i = first_fn; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op != S_ACCESS && op != S_ACCESS_IB) || len < 4) continue;
        for (uint32_t v = 0; v < nv; v++) {
            if (!ok[v] || w[i + 3] != var[v]) continue;
            uint64_t lo, hi;
            if (len != 5) {
                ok[v] = 0;
                continue;
            }
            // the element's pointer only loaded or stored: no pointer arithmetic goes on from it
            if (w[i + 2] >= p.bound || p.other[w[i + 2]] || p.chain[w[i + 2]]) {
                ok[v] = 0;
                continue;
            }
            range(&p, w[i + 4], 0, &lo, &hi);
            if (!known(hi) || hi >= oldlen[v]) ok[v] = 0;
            else if (hi > maxi[v]) maxi[v] = hi;
        }
    }
    uint32_t nk = 0;
    for (uint32_t v = 0; v < nv; v++) {
        newlen[v] = (uint32_t)((maxi[v] + 1 + 3) & ~3ull);
        if (ok[v] && newlen[v] < oldlen[v]) nk++;
        else ok[v] = 0;
    }
    if (!nk) goto out;
    // The new module: per cut array a length constant, the array type, the pointer type (and a null constant), then the
    // variable with its new pointer type, all where the first function began; the old variable is left out.
    uint32_t next = p.bound, *o = malloc((n + 16 * MAX_VARS) * sizeof *o);
    if (!o) goto out;
    uint64_t k = 0;
    for (uint64_t i = 0; i < 5; i++) o[k++] = w[i];
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16, v = nv;
        if (op == S_VARIABLE && len >= 4)
            for (v = 0; v < nv && !(ok[v] && var[v] == w[i + 2]); v++) {}
        if (i == first_fn)
            for (uint32_t u = 0; u < nv; u++) {
                if (!ok[u]) continue;
                uint32_t lc = next++, at = next++, pt = next++, nul = nullt[u] ? next++ : 0;
                o[k++] = 4u << 16 | S_CONSTANT, o[k++] = lent[u], o[k++] = lc, o[k++] = newlen[u];
                o[k++] = 4u << 16 | S_TYPE_ARRAY, o[k++] = at, o[k++] = elem[u], o[k++] = lc;
                o[k++] = 4u << 16 | S_TYPE_POINTER, o[k++] = pt, o[k++] = SC_PRIVATE, o[k++] = at;
                if (nul) o[k++] = 3u << 16 | S_CONSTANT_NULL, o[k++] = at, o[k++] = nul;
                o[k++] = (nul ? 5u : 4u) << 16 | S_VARIABLE, o[k++] = pt, o[k++] = var[u], o[k++] = SC_PRIVATE;
                if (nul) o[k++] = nul;
                if (cut < MAX_VARS) from[cut] = oldlen[u], to[cut] = newlen[u];
                cut++;
            }
        if (v < nv) {   // moved after its new types
            i += len;
            continue;
        }
        for (uint32_t j = 0; j < len; j++) o[k++] = w[i + j];
        i += len;
    }
    (void)arr;
    o[3] = next;
    free(*words);
    *words = o, *nwords = k;
out:
    free(p.def), free(p.other), free(p.chain), free(p.lo), free(p.hi), free(p.st), free(p.stores);
    return cut;
}
