// AMD's FSR 4 models (FSR SDK 2.4, FSR 4.1.2) on cards AMD names none for (vk_ffx.cpp): the Lite model in place.
//
// The upscaler library (amd_fidelityfx_upscaler_vk.dll) holds one provider class per FSR 4 model: FP8 for the RX 9000
// cards, INT8 for RDNA 3 / 3.5, INT8 Navi 2 for the RX 6000 cards and an INT8 Lite one for the smaller chips. AMD's
// loader asks each provider's IsSupported (the third entry of its vtable) in model order and lists FSR 4 with the first
// that says yes; on an NVIDIA or Intel card every one says no, and FSR 3.1 is all it offers. The Lite model's shaders
// are plain Vulkan compute with 16-bit floats, 8-bit integers and integer dot products, which those cards have, so
// where every provider says no, the Lite provider is made to say yes and FSR 4 runs on its model (Longshot found and
// runs the same, gpu/vk/fsr4_models.cpp, GPL-3.0: read for how the library is laid out, nothing of its code is here).
//
// Only one file is touched: the library of FSR SDK 2.4.0 the setup brings (installer/components.py pins its SHA-256),
// whose layout was read. Its SHA-256 is checked, then it is loaded from its own path before AMD's loader asks for it by
// name (the loader then gets this module), pinned for the life of the process and checked again by its file. The
// provider classes are found by their MSVC type descriptors (".?AVffxProvider_FSR4..."), their complete object
// locators and the vtables that point at those; the four vtables must agree in every entry but the third, which differs
// in each (the 4.1.2 shape). Only then is the third entry of each written, in this process's copy, with a function that
// answers as AMD does until the Lite selection is on (vk_ffx_models_lite), then yes for the Lite provider alone. Any
// other file, layout or a module the loader did not take leaves everything as AMD has it.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "sha256.h"
#include "vk_ffx.h"

#ifdef _WIN32
#include <windows.h>

#define KNOWN_SHA "4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7"   // FSR SDK 2.4.0, 4.1.2.4555
#define FILE_NAME "amd_fidelityfx_upscaler_vk.dll"
enum { M_FP8, M_INT8, M_NAVI2, M_LITE, M_N };
static const char *const m_name[M_N] = {"FP8", "INT8", "INT8 Navi 2", "INT8 Lite"};
static const char *const m_class[M_N] = {".?AVffxProvider_FSR4@@", ".?AVffxProvider_FSR4_Int8@@",
                                         ".?AVffxProvider_FSR4_Int8_Navi2@@", ".?AVffxProvider_FSR4Lite_Int8@@"};

typedef bool (*IsSupported)(void *self, void *a, void *b, void *c);
static struct { void **vt; IsSupported orig; int model; } hk[8];
static int nhk, has_lite;
static volatile int lite_on;
static uintptr_t hk_base;

// Every hooked provider's IsSupported: AMD's answer, or with the Lite selection on yes for the Lite provider alone.
// (The x64 calling convention passes the arguments in registers: the three after the object go on as they came.)
static bool answer(void *self, void *a, void *b, void *c) {
    void **vt = self ? *(void ***)self : NULL;
    for (int i = 0; i < nhk; i++)
        if (hk[i].vt == vt) return __atomic_load_n(&lite_on, __ATOMIC_RELAXED) ? hk[i].model == M_LITE : hk[i].orig(self, a, b, c);
    return false;
}

typedef struct { uintptr_t b; size_t n; int code; } Sec;
typedef struct { uintptr_t base; size_t size; Sec s[32]; int ns; } Img;

static int in_code(const Img *im, uint64_t a) {
    for (int i = 0; i < im->ns; i++)
        if (a >= im->s[i].b && a < im->s[i].b + im->s[i].n) return im->s[i].code;
    return 0;
}

static int img_open(Img *im, uintptr_t base) {
    memset(im, 0, sizeof *im);
    if (*(const uint16_t *)base != 0x5A4D) return 0;
    uintptr_t pe = base + *(const uint32_t *)(base + 0x3C);
    if (*(const uint32_t *)pe != 0x4550 || *(const uint16_t *)(pe + 4) != 0x8664 || *(const uint16_t *)(pe + 24) != 0x20B)
        return 0;
    unsigned nsec = *(const uint16_t *)(pe + 6), opt = *(const uint16_t *)(pe + 20);
    im->base = base, im->size = *(const uint32_t *)(pe + 24 + 56);   // SizeOfImage
    const uint8_t *sh = (const uint8_t *)(pe + 24 + opt);
    for (unsigned i = 0; i < nsec && im->ns < 32; i++, sh += 40) {
        uint32_t vsize = *(const uint32_t *)(sh + 8), va = *(const uint32_t *)(sh + 12), ch = *(const uint32_t *)(sh + 36);
        if (!vsize || va + (uint64_t)vsize > im->size) continue;
        im->s[im->ns++] = (Sec){base + va, vsize, (ch & 0x20000020u) != 0};   // code, or executable
    }
    return im->ns > 0;
}

// The providers' vtables, by model; the number found (0 with a reason when the layout is not the one known).
static int scan(const Img *im, void ***vt, const char **why) {
    uint32_t td[M_N] = {0}, col[M_N] = {0};
    for (int i = 0; i < im->ns; i++) {   // the type descriptors: {vftable, spare 0, name}
        if (im->s[i].code) continue;
        const uint8_t *p = (const uint8_t *)im->s[i].b;
        size_t n = im->s[i].n;
        for (size_t k = 16; k + 24 < n; k++) {
            if (p[k] != '.' || p[k + 1] != '?' || memcmp(p + k, ".?AVffxProvider_FSR4", 20)) continue;
            for (int m = 0; m < M_N; m++) {
                size_t l = strlen(m_class[m]) + 1;
                if (k + l <= n && !memcmp(p + k, m_class[m], l) && *(const uint64_t *)(p + k - 8) == 0 &&
                    *(const uint64_t *)(p + k - 16) != 0)
                    td[m] = (uint32_t)(im->s[i].b + k - 16 - im->base);
            }
        }
    }
    for (int m = 0; m < M_N; m++)
        if (!td[m]) return *why = "a provider class is missing", 0;
    for (int i = 0; i < im->ns; i++) {   // the complete object locators: {1, 0, cd offset, type descriptor, class, self}
        if (im->s[i].code) continue;
        for (size_t k = 0; k + 24 <= im->s[i].n; k += 4) {
            const uint32_t *w = (const uint32_t *)(im->s[i].b + k);
            if (w[0] != 1 || w[1] != 0 || w[5] != (uint32_t)(im->s[i].b + k - im->base)) continue;
            for (int m = 0; m < M_N; m++)
                if (w[3] == td[m]) col[m] = w[5];
        }
    }
    for (int m = 0; m < M_N; m++)
        if (!col[m]) return *why = "a provider's object locator is missing", 0;
    int found = 0;
    for (int m = 0; m < M_N; m++) {   // the vtables: the locator right before the first entry
        vt[m] = NULL;
        for (int i = 0; i < im->ns && !vt[m]; i++) {
            if (im->s[i].code) continue;
            for (size_t k = 0; k + 8 * 9 <= im->s[i].n; k += 8)
                if (*(const uint64_t *)(im->s[i].b + k) == im->base + col[m]) {
                    void **v = (void **)(im->s[i].b + k + 8);
                    int ok = 1;
                    for (int e = 0; e < 8 && ok; e++) ok = in_code(im, (uint64_t)(uintptr_t)v[e]);
                    if (ok) { vt[m] = v; break; }
                }
        }
        found += vt[m] != NULL;
    }
    if (found != M_N) return *why = "a provider's vtable is missing", 0;
    for (int m = 1; m < M_N; m++)   // the 4.1.2 shape: every entry the same but the third, which is each one's own
        for (int e = 0; e < 8; e++)
            if (e == 2 ? vt[m][2] == vt[0][2] : vt[m][e] != vt[0][e]) return *why = "the providers' vtables are not laid out as in 4.1.2", 0;
    return found;
}

static int sha_file(const char *path, char hex[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    Sha256 s;
    sha256_init(&s);
    static uint8_t buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) sha256_update(&s, buf, n);
    fclose(f);
    uint8_t d[32];
    sha256_final(&s, d);
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", d[i]);
    return 1;
}

int vk_ffx_models_hook(const char *dir) {
    static int done = -1;
    if (done >= 0) return done;
    done = 0;
    char path[MAX_PATH], hex[65] = "";
    snprintf(path, sizeof path, "%s%s", dir, FILE_NAME);
    if (!sha_file(path, hex)) return 0;
    if (strcmp(hex, KNOWN_SHA)) {
        rt_log("ffx: models: %s is not FSR SDK 2.4.0's (SHA-256 %.16s...): AMD's own choice of model", FILE_NAME, hex);
        return 0;
    }
    if (GetModuleHandleA(FILE_NAME)) {
        rt_log("ffx: models: %s was loaded before its file was checked: AMD's own choice of model", FILE_NAME);
        return 0;
    }
    HMODULE m = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    char got[MAX_PATH] = "";
    HMODULE pin = NULL;
    if (!m || !GetModuleFileNameA(m, got, sizeof got) || !sha_file(got, hex) || strcmp(hex, KNOWN_SHA) ||
        !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_PIN, got, &pin) || pin != m) {
        rt_log("ffx: models: %s could not be loaded from the file that was checked: AMD's own choice of model", FILE_NAME);
        if (m) FreeLibrary(m);
        return 0;
    }
    Img im;
    void **vt[M_N];
    const char *why = "not a 64-bit PE image";
    if (!img_open(&im, (uintptr_t)m) || !scan(&im, vt, &why)) {
        rt_log("ffx: models: %s: %s: AMD's own choice of model", FILE_NAME, why);
        return 0;
    }
    DWORD old[M_N];
    int k = 0;
    for (; k < M_N; k++)
        if (!VirtualProtect(&vt[k][2], sizeof(void *), PAGE_READWRITE, &old[k])) break;
    if (k == M_N) {
        for (int i = 0; i < M_N; i++) hk[i].vt = vt[i], hk[i].orig = (IsSupported)vt[i][2], hk[i].model = i;
        __atomic_store_n(&nhk, M_N, __ATOMIC_RELEASE);
        for (int i = 0; i < M_N; i++) vt[i][2] = (void *)answer;
    }
    while (k-- > 0) VirtualProtect(&vt[k][2], sizeof(void *), old[k], &old[k]);
    if (!nhk) {
        rt_log("ffx: models: the providers' entries could not be written: AMD's own choice of model");
        return 0;
    }
    hk_base = (uintptr_t)m, has_lite = 1, done = 1;
    rt_log("ffx: models: %s is FSR SDK 2.4.0's (SHA-256 checked), loaded from beside the loader and pinned; providers %s, "
           "%s, %s, %s answer through the game (AMD's answers unless its Lite model stands in)", FILE_NAME, m_name[0],
           m_name[1], m_name[2], m_name[3]);
    return 1;
}

int vk_ffx_models_check(void) {
    if (!nhk) return 0;
    if ((uintptr_t)GetModuleHandleA(FILE_NAME) == hk_base) return 1;
    has_lite = 0;
    __atomic_store_n(&lite_on, 0, __ATOMIC_RELAXED);
    rt_log("ffx: models: AMD's loader took another copy of %s: AMD's own choice of model", FILE_NAME);
    return 0;
}

int vk_ffx_models_has_lite(void) { return has_lite; }
void vk_ffx_models_lite(int on) { __atomic_store_n(&lite_on, on && has_lite, __ATOMIC_RELAXED); }
#else
int vk_ffx_models_hook(const char *dir) { (void)dir; return 0; }   // (AMD's libraries are Windows ones)
int vk_ffx_models_check(void) { return 0; }
int vk_ffx_models_has_lite(void) { return 0; }
void vk_ffx_models_lite(int on) { (void)on; }
#endif
