// Constant buffer words scaled in a shader module.
//
// The translator declares each guest constant buffer N a shader reads as a Uniform block named "<stage>_c<N>" holding
// one array of vec4<f32>, and reads word W of it through an access chain [0, W / 4, W % 4] to the float, or through
// [0, W / 4] to the vector and then a composite extract of component W % 4. gfx_spv_scale_words finds every such read of
// the listed words with constant indices and multiplies the value read by the word's factor: the load (or the extract)
// is given a new result id and an OpFMul by a new float constant takes the old id, so every use of the value sees the
// scaled one without being rewritten. The game's memory and the buffer the GPU reads are left as they are; only this
// module reads its words scaled. Reads through a computed index or of another type are left alone (and not counted).
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "gfx.h"

enum {
    O_NAME = 5, O_TYPE_FLOAT = 22, O_CONSTANT = 43, O_FUNCTION = 54, O_VARIABLE = 59, O_LOAD = 61, O_ACCESS = 65,
    O_ACCESS_IB = 66, O_COMPOSITE_EXTRACT = 81, O_FMUL = 133,
    SC_UNIFORM = 2,
    MAX_PICKS = 64,
};

typedef struct {
    uint32_t id;    // a constant buffer variable, an access chain into it or a vector loaded through one
    int32_t vec;    // the vec4's index in the buffer
    int32_t comp;   // the component (0-3), -1 for the whole vector
} Ref;

static int ends_with_cbuf(const uint32_t *w, uint32_t nwords, int cbuf) {
    char name[64];
    uint32_t len = nwords * 4 < sizeof name - 1 ? nwords * 4 : (uint32_t)sizeof name - 1;
    memcpy(name, w, len);
    name[len] = 0;
    size_t n = strnlen(name, len);
    char want[8];
    int k = 0;
    want[k++] = '_', want[k++] = 'c';
    if (cbuf >= 10) want[k++] = (char)('0' + cbuf / 10);
    want[k++] = (char)('0' + cbuf % 10);
    want[k] = 0;
    return n >= (size_t)k && !memcmp(name + n - k, want, (size_t)k);
}

static int find_ref(const Ref *r, int n, uint32_t id) {
    for (int i = 0; i < n; i++)
        if (r[i].id == id) return i;
    return -1;
}

static int word_pick(const GfxSpvWord *list, int n, int word) {
    for (int i = 0; i < n; i++)
        if (list[i].word == word) return i;
    return -1;
}

int gfx_spv_scale_words(uint32_t **words, uint64_t *nwords, int cbuf, const GfxSpvWord *list, int nlist) {
    const uint32_t *w = *words;
    uint64_t n = *nwords;
    if (n < 5 || w[0] != 0x07230203 || nlist <= 0 || nlist > 16) return 0;
    uint32_t bound = w[3];
    // constant buffer variables by name, int constants for the indices, the float type
    uint32_t *val = calloc(bound, sizeof *val);
    uint8_t *isconst = calloc(bound, 1), *named = calloc(bound, 1);
    Ref refs[256];
    int nref = 0;
    uint64_t picks[MAX_PICKS];   // word position of each load or extract to scale
    int pick_of[MAX_PICKS], npick = 0;
    uint32_t f32 = 0;
    uint64_t first_fn = 0;
    if (!val || !isconst || !named) goto out;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) goto out;
        const uint32_t *a = w + i + 1;
        if (op == O_NAME && len >= 3 && a[0] < bound && ends_with_cbuf(a + 1, len - 2, cbuf)) named[a[0]] = 1;
        else if (op == O_TYPE_FLOAT && len == 3 && a[1] == 32 && !f32) f32 = a[0];
        else if (op == O_CONSTANT && len == 4 && a[1] < bound) val[a[1]] = a[2], isconst[a[1]] = 1;
        else if (op == O_FUNCTION && !first_fn) first_fn = i;
        else if (op == O_VARIABLE && len >= 4 && a[1] < bound && a[2] == SC_UNIFORM && named[a[1]] && nref < 256)
            refs[nref++] = (Ref){a[1], -1, -1};
        i += len;
    }
    if (!f32 || !first_fn || !nref) goto out;
    // reads: chains into the variables, loads of the chains, extracts of the loaded vectors
    for (uint64_t i = first_fn; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        if ((op == O_ACCESS || op == O_ACCESS_IB) && len >= 5) {
            int b = find_ref(refs, nref, a[2]);
            if (b >= 0 && refs[b].vec < 0 && refs[b].comp < 0 && (len == 6 || len == 7)) {
                int ok = 1;
                for (uint32_t k = 3; k < len - 1; k++) ok &= a[k] < bound && isconst[a[k]];
                if (ok && val[a[3]] == 0 && nref < 256)
                    refs[nref++] = (Ref){a[1], (int32_t)val[a[4]], len == 7 ? (int32_t)(val[a[5]] & 3) : -1};
            }
        } else if (op == O_LOAD && len >= 4) {
            int c = find_ref(refs, nref, a[2]);
            if (c >= 0 && refs[c].vec >= 0) {
                if (refs[c].comp >= 0) {
                    int k = word_pick(list, nlist, refs[c].vec * 4 + refs[c].comp);
                    if (k >= 0 && a[0] == f32 && npick < MAX_PICKS) picks[npick] = i, pick_of[npick++] = k;
                } else if (nref < 256) {
                    refs[nref++] = (Ref){a[1], refs[c].vec, -2};   // a loaded vector
                }
            }
        } else if (op == O_COMPOSITE_EXTRACT && len == 5) {
            int c = find_ref(refs, nref, a[2]);
            if (c >= 0 && refs[c].comp == -2 && a[3] < 4) {
                int k = word_pick(list, nlist, refs[c].vec * 4 + (int)a[3]);
                if (k >= 0 && a[0] == f32 && npick < MAX_PICKS) picks[npick] = i, pick_of[npick++] = k;
            }
        }
        i += len;
    }
    if (!npick) goto out;
    {
        // one float constant per listed word; then the module again with each pick renamed and multiplied
        uint32_t cid[16];
        uint64_t extra = (uint64_t)nlist * 4 + (uint64_t)npick * 5;
        uint32_t *o = malloc((n + extra) * 4);
        if (!o) goto out;
        uint64_t m = 0, p = 0;
        memcpy(o, w, 5 * 4), m = 5;
        uint32_t next = bound;
        for (uint64_t i = 5; i < n;) {
            uint32_t len = w[i] >> 16;
            if (i == first_fn)
                for (int k = 0; k < nlist; k++) {
                    float f = list[k].factor;
                    uint32_t bits;
                    memcpy(&bits, &f, 4);
                    cid[k] = next++;
                    o[m++] = 4u << 16 | O_CONSTANT, o[m++] = f32, o[m++] = cid[k], o[m++] = bits;
                }
            memcpy(o + m, w + i, (size_t)len * 4);
            if (p < (uint64_t)npick && picks[p] == i) {
                uint32_t old = o[m + 2], tmp = next++;
                o[m + 2] = tmp;
                m += len;
                o[m++] = 5u << 16 | O_FMUL, o[m++] = f32, o[m++] = old, o[m++] = tmp, o[m++] = cid[pick_of[p]];
                p++;
            } else {
                m += len;
            }
            i += len;
        }
        o[3] = next;
        free(*words);
        *words = o, *nwords = m;
    }
out:
    free(val), free(isconst), free(named);
    return npick;
}
