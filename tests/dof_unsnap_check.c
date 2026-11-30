// Checks runtime/dof_unsnap.h on DOF first-pass modules from a shader cache (game-derived: they stay outside the
// repository; give their paths). For each module: spliced or the reason it is not, the new ids defined before their first
// use, and, on the first pass ShortFuse's splice knew by its ids (FNV-1a 0xb6454cc9e443d55a), the same words as that
// splice. --out <dir> writes each spliced module as <dir>/<name>.unsnap.spv. Without modules it only says so.
//   clang -std=gnu11 -O1 -I runtime tests/dof_unsnap_check.c -o dof_unsnap_check && ./dof_unsnap_check a.spv b.spv
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dof_unsnap.h"

static uint64_t fnv(const uint32_t *w, uint64_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    const uint8_t *b = (const uint8_t *)w;
    for (uint64_t i = 0; i < n * 4; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

// ShortFuse's splice of that one shader (runtime/gfx_shader.c gfx_shader_dof before the shape search), its ids as he
// wrote them.
static uint32_t *reference(const uint32_t *w, uint64_t n, uint64_t *out_n) {
    uint32_t *code = malloc((n + 51) * sizeof *code);
    memcpy(code, w, 5 * sizeof *code);
    uint32_t dx = code[3]++, dy = code[3]++, delta = code[3]++;
    unsigned out = 5, taps = 0;
    for (uint64_t i = 5; i < n;) {
        const uint32_t *op = &w[i];
        uint32_t len = op[0] >> 16, uv = 0;
        if ((op[0] & 0xffff) == 87 && len >= 5 && (op[2] == 210 || op[2] == 436 || op[2] == 444 || op[2] == 452)) {
            if (!taps) {
                uint32_t x = code[3]++, y = code[3]++;
                const uint32_t offset[] = {(8u << 16) | 12, 4, x, 168, 50, 174, 167, 161,
                                           (8u << 16) | 12, 4, y, 168, 50, 190, 167, 183,
                                           (5u << 16) | 131, 4, dx, x, 175,
                                           (5u << 16) | 131, 4, dy, y, 191,
                                           (5u << 16) | 80, 195, delta, dx, dy};
                memcpy(code + out, offset, sizeof offset);
                out += sizeof offset / sizeof *offset;
            }
            uv = code[3]++;
            const uint32_t add[] = {(5u << 16) | 129, 195, uv, op[4], delta};
            memcpy(code + out, add, sizeof add);
            out += sizeof add / sizeof *add;
            ++taps;
        }
        memcpy(code + out, op, len * sizeof *code);
        if (uv) code[out + 4] = uv;
        out += len;
        i += len;
    }
    *out_n = out;
    return code;
}

// every id from the old bound up is defined once, before any instruction reads it
static const char *new_ids_ok(const uint32_t *w, uint64_t n, uint32_t old_bound) {
    static char bad[96];
    uint32_t bound = w[3];
    uint64_t *at = calloc(bound, sizeof *at);
    for (uint64_t i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op == 12 || op == 80 || op == 129 || op == 131) && len >= 3 && w[i + 2] >= old_bound) {
            if (w[i + 2] >= bound || at[w[i + 2]]) {
                snprintf(bad, sizeof bad, "id %u defined twice or over the bound", w[i + 2]);
                return free(at), bad;
            }
            at[w[i + 2]] = i;
        }
    }
    for (uint64_t i = 5; i < n; i += w[i] >> 16) {
        uint32_t len = w[i] >> 16;
        for (uint32_t k = 3; k < len; k++)
            if (w[i + k] >= old_bound && w[i + k] < bound && (!at[w[i + k]] || at[w[i + k]] > i) &&
                !((w[i] & 0xffff) == 12 && k == 4)) {   // an ExtInst's instruction number is no id
                snprintf(bad, sizeof bad, "id %u read at word %llu before its definition", w[i + k], (unsigned long long)i);
                return free(at), bad;
            }
    }
    free(at);
    return NULL;
}

int main(int argc, char **argv) {
    const char *outdir = NULL;
    int failed = 0, files = 0;
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "--out") && a + 1 < argc) {
            outdir = argv[++a];
            continue;
        }
        FILE *f = fopen(argv[a], "rb");
        if (!f) {
            printf("%s: cannot open\n", argv[a]);
            failed = 1;
            continue;
        }
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint32_t *w = malloc((size_t)size);
        uint64_t n = fread(w, 1, (size_t)size, f) / 4;
        fclose(f);
        files++;
        uint32_t *out;
        uint64_t out_n;
        char why[128] = "";
        const char *name = strrchr(argv[a], '/') ? strrchr(argv[a], '/') + 1 : argv[a];
        if (!dof_unsnap(w, n, &out, &out_n, why, sizeof why)) {
            printf("%s (fs %016llx): not spliced: %s\n", name, (unsigned long long)fnv(w, n), why);
            free(w);
            continue;
        }
        const char *bad = new_ids_ok(out, out_n, w[3]);
        int same = -1;
        if (fnv(w, n) == 0xb6454cc9e443d55aull) {
            uint64_t ref_n;
            uint32_t *ref = reference(w, n, &ref_n);
            same = ref_n == out_n && !memcmp(ref, out, out_n * 4);
            free(ref);
        }
        printf("%s (fs %016llx): spliced, %llu words, %u new ids%s%s%s\n", name, (unsigned long long)fnv(w, n),
               (unsigned long long)out_n, out[3] - w[3], bad ? ": " : "", bad ? bad : "",
               same < 0 ? "" : same ? ", the same words as ShortFuse's splice" : ", NOT the words of ShortFuse's splice");
        failed |= bad != NULL || same == 0;
        if (outdir) {
            char path[1024];
            snprintf(path, sizeof path, "%s/%s.unsnap.spv", outdir, name);
            FILE *o = fopen(path, "wb");
            if (o) fwrite(out, 4, (size_t)out_n, o), fclose(o);
        }
        free(out);
        free(w);
    }
    if (!files) printf("dof_unsnap_check: no modules given (they come from a player's shader cache)\n");
    else printf("dof_unsnap_check: %s\n", failed ? "FAILED" : "passed");
    return failed;
}
