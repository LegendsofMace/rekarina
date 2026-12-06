// The achievements' screen (the menu's Achievements tab) and the toast of an unlock, drawn in the game's own look from
// the game's own art (oot_game_art.c: its pause menu's header band and tab plate, its Settings screen's wood panel and
// caption box, the separator's ornament, the grain of its rows, the "Thread of Time" banner, the item icons, the text
// faces of the menu's language). The owner approved the look on 2026-11-30 from the mockups of design/achievements;
// its rules: values in the middle of their field, equal margins, one grid, the same text set smaller where it does not
// fit (every language), the open tab's plate a flat brown piece whose foot follows the band's slant where it stands.
//
// Sizes are those of a 1080-line screen times the menu's scale (menu.cpp menu_scale); the content keeps the width of a
// 16:9 screen and stands in the middle of a wider one, the band and the dimmed game behind it fill the width. The
// colours of the rows, the amber value, the white cursor and the texts were measured on captures of the game's
// Settings and System screens.
//
// Textures: each ArtImage goes to a Vulkan image of its own with a mip chain (box-filtered on the CPU, in premultiplied
// alpha), one image a frame, the first time the screen or a toast needs them; the menu's Dear ImGui back end draws
// them through descriptor sets of its pool (menu.cpp vk_up sizes it). They are made again after a device loss.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "imgui.h"
#include "backends/imgui_impl_vulkan.h"
#include "ui/achievements_page.h"

extern "C" {
#include "cfg.h"
#include "ui_text.h"
#ifdef GAME_OOT
#include "oot_achievements.h"
#include "oot_game_art.h"
#endif
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void vk_queue_lock(void);
void vk_queue_unlock(void);
}
ImFont *menu_title_font(void);   // menu.cpp

#ifdef GAME_OOT
// ---- the textures
namespace {
struct Tex {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    int w = 0, h = 0;
    bool failed = false;
};
enum { ICON_SLOTS = 24, TAB_PLATE = ART_N };   // the open tab's plate: ART_TAB coloured on the CPU
Tex g_art[ART_N + 1];
Tex g_icon[ICON_SLOTS];
char g_icon_name[ICON_SLOTS][64];
int g_nicon;
VkDevice g_dev = VK_NULL_HANDLE;
VkSampler g_clamp = VK_NULL_HANDLE, g_repeat = VK_NULL_HANDLE;
VkPhysicalDeviceMemoryProperties g_mem;

ImTextureID tid(const Tex &t) { return (ImTextureID)(uint64_t)(uintptr_t)t.set; }

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g_mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

// One mip level down: 2 x 2 boxes averaged in premultiplied alpha (a transparent texel's colour adds nothing).
void half(const uint8_t *src, int w, int h, uint8_t *dst, int dw, int dh) {
    for (int y = 0; y < dh; y++)
        for (int x = 0; x < dw; x++) {
            float c[3] = {0, 0, 0}, a = 0;
            for (int k = 0; k < 4; k++) {
                int sx = x * 2 + (k & 1), sy = y * 2 + (k >> 1);
                if (sx >= w) sx = w - 1;
                if (sy >= h) sy = h - 1;
                const uint8_t *p = src + ((size_t)sy * w + sx) * 4;
                float pa = p[3] / 255.0f;
                for (int i = 0; i < 3; i++) c[i] += p[i] * pa;
                a += pa;
            }
            uint8_t *d = dst + ((size_t)y * dw + x) * 4;
            for (int i = 0; i < 3; i++) d[i] = (uint8_t)(a > 0 ? fminf(255.0f, c[i] / a + 0.5f) : 0);
            d[3] = (uint8_t)(a / 4 * 255.0f + 0.5f);
        }
}

bool samplers(void) {
    if (g_clamp) return true;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 16;
    if (vkCreateSampler(g_dev, &si, nullptr, &g_clamp) != VK_SUCCESS) return false;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    return vkCreateSampler(g_dev, &si, nullptr, &g_repeat) == VK_SUCCESS;
}

void tex_free(Tex &t) {
    if (t.set) ImGui_ImplVulkan_RemoveTexture(t.set);
    if (t.view) vkDestroyImageView(g_dev, t.view, nullptr);
    if (t.img) vkDestroyImage(g_dev, t.img, nullptr);
    if (t.mem) vkFreeMemory(g_dev, t.mem, nullptr);
    t = Tex();
}

// The image with its mips in a device-local image, through a host-visible staging buffer; waits for the copy.
bool upload(const MenuTarget *t, const uint8_t *rgba, int w, int h, Tex &out, bool repeat) {
    out.failed = true;
    if (!rgba || w <= 0 || h <= 0 || !samplers()) return false;
    int levels = 1;
    while (levels < 12 && ((w >> levels) > 0 || (h >> levels) > 0)) levels++;
    size_t total = 0, offs[12];
    for (int k = 0; k < levels; k++) {
        int lw = w >> k > 0 ? w >> k : 1, lh = h >> k > 0 ? h >> k : 1;
        offs[k] = total, total += (size_t)lw * lh * 4;
    }
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory bmem = VK_NULL_HANDLE;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = total, bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkMemoryRequirements req;
    bool ok = vkCreateBuffer(g_dev, &bi, nullptr, &buf) == VK_SUCCESS;
    if (ok) {
        vkGetBufferMemoryRequirements(g_dev, buf, &req);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        ok = ai.memoryTypeIndex != UINT32_MAX && vkAllocateMemory(g_dev, &ai, nullptr, &bmem) == VK_SUCCESS &&
             vkBindBufferMemory(g_dev, buf, bmem, 0) == VK_SUCCESS;
    }
    void *map = nullptr;
    if (ok && vkMapMemory(g_dev, bmem, 0, total, 0, &map) == VK_SUCCESS) {
        uint8_t *m = (uint8_t *)map;
        memcpy(m, rgba, (size_t)w * h * 4);
        for (int k = 1; k < levels; k++) {
            int pw = w >> (k - 1) > 0 ? w >> (k - 1) : 1, ph = h >> (k - 1) > 0 ? h >> (k - 1) : 1;
            int lw = w >> k > 0 ? w >> k : 1, lh = h >> k > 0 ? h >> k : 1;
            half(m + offs[k - 1], pw, ph, m + offs[k], lw, lh);
        }
        vkUnmapMemory(g_dev, bmem);
    } else {
        ok = false;
    }
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D, ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {(uint32_t)w, (uint32_t)h, 1}, ii.mipLevels = (uint32_t)levels, ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT, ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ok = ok && vkCreateImage(g_dev, &ii, nullptr, &out.img) == VK_SUCCESS;
    if (ok) {
        vkGetImageMemoryRequirements(g_dev, out.img, &req);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        ok = ai.memoryTypeIndex != UINT32_MAX && vkAllocateMemory(g_dev, &ai, nullptr, &out.mem) == VK_SUCCESS &&
             vkBindImageMemory(g_dev, out.img, out.mem, 0) == VK_SUCCESS;
    }
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    if (ok) {
        VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, pi.queueFamilyIndex = t->queue_family;
        VkCommandBufferAllocateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        ok = vkCreateCommandPool(g_dev, &pi, nullptr, &pool) == VK_SUCCESS &&
             (ci.commandPool = pool, ci.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, ci.commandBufferCount = 1,
              vkAllocateCommandBuffers(g_dev, &ci, &cb) == VK_SUCCESS) &&
             vkCreateFence(g_dev, &fi, nullptr, &fence) == VK_SUCCESS;
    }
    if (ok) {
        VkCommandBufferBeginInfo bb = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bb);
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = out.img, b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, (uint32_t)levels, 0, 1};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy rg[12] = {};
        for (int k = 0; k < levels; k++) {
            rg[k].bufferOffset = offs[k];
            rg[k].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)k, 0, 1};
            rg[k].imageExtent = {(uint32_t)(w >> k > 0 ? w >> k : 1), (uint32_t)(h >> k > 0 ? h >> k : 1), 1};
        }
        vkCmdCopyBufferToImage(cb, buf, out.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)levels, rg);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        vkEndCommandBuffer(cb);
        VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        sub.commandBufferCount = 1, sub.pCommandBuffers = &cb;
        vk_queue_lock();
        ok = vkQueueSubmit(t->queue, 1, &sub, fence) == VK_SUCCESS;
        vk_queue_unlock();
        ok = ok && vkWaitForFences(g_dev, 1, &fence, VK_TRUE, 2000000000ull) == VK_SUCCESS;
    }
    if (fence) vkDestroyFence(g_dev, fence, nullptr);
    if (pool) vkDestroyCommandPool(g_dev, pool, nullptr);
    if (buf) vkDestroyBuffer(g_dev, buf, nullptr);
    if (bmem) vkFreeMemory(g_dev, bmem, nullptr);
    if (ok) {
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = out.img, vi.viewType = VK_IMAGE_VIEW_TYPE_2D, vi.format = VK_FORMAT_R8G8B8A8_UNORM;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, (uint32_t)levels, 0, 1};
        ok = vkCreateImageView(g_dev, &vi, nullptr, &out.view) == VK_SUCCESS;
    }
    if (ok) ok = (out.set = ImGui_ImplVulkan_AddTexture(repeat ? g_repeat : g_clamp, out.view,
                                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) != VK_NULL_HANDLE;
    if (!ok) {
        tex_free(out);
        out.failed = true;
        rt_log("achievements: a texture of %dx%d could not be made for the menu; the screen draws without it", w, h);
        return false;
    }
    out.w = w, out.h = h, out.failed = false;
    return true;
}

// The open tab's plate from ART_TAB: its inside only (the outer columns hold the transparent edge, whose colour streaks
// when scaled), its grey narrowed and multiplied by the warm brown measured on the game's own plate.
uint8_t *plate_pixels(const ArtImage *a, int *w, int *h) {
    int x0 = 44, x1 = 316, y1 = 130;
    if (!a || !a->rgba || a->w < x1 || a->h < y1) return nullptr;
    *w = x1 - x0, *h = y1;
    uint8_t *p = (uint8_t *)malloc((size_t)*w * *h * 4);
    if (!p) return nullptr;
    static const int tint[3] = {176, 120, 66};
    for (int y = 0; y < *h; y++)
        for (int x = 0; x < *w; x++) {
            const uint8_t *s = a->rgba + ((size_t)y * a->w + x0 + x) * 4;
            uint8_t *d = p + ((size_t)y * *w + x) * 4;
            int g = 62 + s[0] * 50 / 100;
            for (int i = 0; i < 3; i++) d[i] = (uint8_t)(g * tint[i] / 255);
            d[3] = 255;
        }
    return p;
}

// One texture a frame until the set is in; true when every one wanted is there (or cannot be). toast: only the
// banner's three small masks, so a toast during play never waits for the screen's large textures (the header band,
// the panel: a few milliseconds each, paid when the menu opens on the screen).
bool textures(const MenuTarget *t, bool toast) {
    if (game_art_state() != 1) return false;
    if (g_dev != t->device) {
        g_dev = t->device;
        vkGetPhysicalDeviceMemoryProperties(t->phys, &g_mem);
    }
    for (int i = 0; i <= ART_N; i++) {
        if (g_art[i].set || g_art[i].failed) continue;
        if (toast && i != ART_BANNER && i != ART_BANNER_DECO && i != ART_BANNER_SHADOW) continue;
        if (i == TAB_PLATE) {
            int w, h;
            uint8_t *p = plate_pixels(game_art(ART_TAB), &w, &h);
            if (!p) g_art[i].failed = true;
            else upload(t, p, w, h, g_art[i], false), free(p);
        } else {
            const ArtImage *a = game_art(i);
            if (!a || !a->rgba) g_art[i].failed = true;
            else upload(t, a->rgba, a->w, a->h, g_art[i], i == ART_GRAIN);
        }
        return false;
    }
    return true;
}

const Tex *icon_tex(const MenuTarget *t, const char *name) {
    if (!name || game_art_state() == 0) return nullptr;
    for (int i = 0; i < g_nicon; i++)
        if (!strcmp(g_icon_name[i], name)) return g_icon[i].set ? &g_icon[i] : nullptr;
    if (g_nicon >= ICON_SLOTS) return nullptr;
    const ArtImage *a = game_art_icon(name);
    snprintf(g_icon_name[g_nicon], sizeof g_icon_name[0], "%s", name);
    Tex &tx = g_icon[g_nicon++];
    if (!a || !a->rgba) return tx.failed = true, nullptr;
    if (g_dev != t->device) g_dev = t->device, vkGetPhysicalDeviceMemoryProperties(t->phys, &g_mem);
    return upload(t, a->rgba, a->w, a->h, tx, false) ? &tx : nullptr;
}

// ---- the faces
ImFont *g_ftext, *g_ftitle;
bool g_faces_wanted, g_faces_in;
bool g_faces_tried;   // an atlas was made after the game's art was read: its faces are in, or the dump has none
}   // namespace

void ach_page_fonts(ImFontAtlas *fa, float scale, const char *lang) {
    g_ftext = g_ftitle = nullptr, g_faces_in = false;
    bool cjk = lang && (!strcmp(lang, "ja") || !strcmp(lang, "ko") || !strncmp(lang, "zh", 2));
    g_faces_wanted = !cjk;
    if (cjk || game_art_state() == 0) return;
    g_faces_tried = true;
    // Latin-1 and Extended-A, the dashes, quotes and the per mille; Cyrillic
    static const ImWchar latin[] = {0x0020, 0x017F, 0x2010, 0x2027, 0x2030, 0x203A, 0};
    static const ImWchar both[] = {0x0020, 0x017F, 0x0400, 0x04FF, 0x2010, 0x2027, 0x2030, 0x203A, 0};
    static const ImWchar cyr[] = {0x0400, 0x04FF, 0};
    int set = lang && !strcmp(lang, "ru") ? FACES_RUSSIAN : FACES_DEFAULT;
    for (int f = 0; f < FACE_N; f++) {
        size_t n = 0, rn = 0;
        const uint8_t *d = game_art_face(f, set, &n), *rd = game_art_face(f, FACES_RUSSIAN, &rn);
        if (!d) return;
        float px = floorf((f == FACE_TEXT ? 30.0f : 44.0f) * scale);
        ImFontConfig c;
        c.FontDataOwnedByAtlas = false;
        ImFont *font = fa->AddFontFromMemoryTTF((void *)d, (int)n, px, &c, set == FACES_RUSSIAN ? both : latin);
        if (set != FACES_RUSSIAN && rd) {   // the default faces have no Cyrillic: a foe's name in Russian
            ImFontConfig m;
            m.MergeMode = true, m.FontDataOwnedByAtlas = false;
            fa->AddFontFromMemoryTTF((void *)rd, (int)rn, px, &m, cyr);
        }
        (f == FACE_TEXT ? g_ftext : g_ftitle) = font;
    }
    g_faces_in = true;
}

// stale: the game's art came after the atlas was made; once made with it, a missing face never asks again (a dump
// without the face archive would otherwise remake the atlas at every frame outside play)
int g_words_in = -1;   // the atlas was made with the foes' words (1) or before they were read (0)
bool ach_page_fonts_stale(void) {
    return (g_faces_wanted && !g_faces_in && !g_faces_tried && game_art_state() != 0) || (g_words_in == 0 && ach_foe_words());
}

const char *ach_page_foe_words(void) {
    const char *w = ach_foe_words();
    g_words_in = w != nullptr;
    return w;
}

void ach_page_vk_release(void) {
    if (!g_dev) return;
    for (Tex &t : g_art) tex_free(t);
    for (int i = 0; i < g_nicon; i++) tex_free(g_icon[i]);
    g_nicon = 0;
    if (g_clamp) vkDestroySampler(g_dev, g_clamp, nullptr);
    if (g_repeat) vkDestroySampler(g_dev, g_repeat, nullptr);
    g_clamp = g_repeat = VK_NULL_HANDLE;
    g_dev = VK_NULL_HANDLE;
}

namespace {
// ---- drawing at the 1080-line sizes
float S = 1, X0 = 0, W = 1920, H = 1080;   // scale, the 16:9 content's left edge, the screen
inline float U(float v) { return v * S; }
inline ImVec2 P(float x, float y) { return ImVec2(X0 + x * S, y * S); }

const ImU32 WHITE = IM_COL32(246, 242, 232, 255), TEXT = IM_COL32(236, 229, 212, 255), SOFT = IM_COL32(210, 198, 172, 255),
            DIM = IM_COL32(160, 148, 122, 255), GOLDTXT = IM_COL32(233, 205, 142, 255), SALMON = IM_COL32(240, 132, 92, 255),
            RULE = IM_COL32(104, 84, 54, 255), FIELD = IM_COL32(40, 36, 26, 255), FIELD_EDGE = IM_COL32(16, 13, 8, 255),
            ROW_TOP = IM_COL32(122, 92, 52, 255), ROW_BOT = IM_COL32(99, 73, 39, 255), ROW_EDGE = IM_COL32(150, 121, 74, 255),
            AMBER_TOP = IM_COL32(217, 156, 46, 255), AMBER_BOT = IM_COL32(186, 120, 28, 255);
const ImU32 TIER_COL[ACH_STEPS] = {IM_COL32(196, 124, 72, 255), IM_COL32(214, 219, 226, 255), IM_COL32(241, 196, 76, 255),
                                   IM_COL32(122, 214, 236, 255)};
const UiTextId TIER_NAME[ACH_STEPS] = {UI_ACH_BRONZE, UI_ACH_SILVER, UI_ACH_GOLD, UI_ACH_MASTER};

ImFont *face(bool title) { return title ? (g_ftitle ? g_ftitle : menu_title_font()) : (g_ftext ? g_ftext : ImGui::GetFont()); }

// The game's faces hold Latin and Cyrillic alone: text with a letter one lacks (a foe's name in Japanese, Korean or
// Chinese while the menu is in another language) is drawn with the menu's text font, whose system font of the game's
// language holds the foes' words (menu.cpp fonts_up).
ImFont *pick(ImFont *f, const char *s) {
    ImFont *m = ImGui::GetFont();
    if (!f || f == m || !s) return f;
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        unsigned c = *p, n = c < 0x80 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
        c = n == 1 ? c : c & (0x7f >> n);
        for (unsigned k = 1; k < n; k++) {
            if ((p[k] & 0xc0) != 0x80) return f;
            c = c << 6 | (p[k] & 0x3f);
        }
        p += n;
        if (c < 0x80 || c > 0xffff) continue;
        if (!f->FindGlyphNoFallback((ImWchar)c)) return m->FindGlyphNoFallback((ImWchar)c) ? m : f;
    }
    return f;
}

float tw(ImFont *f, float size, const char *s) { return pick(f, s)->CalcTextSizeA(size, FLT_MAX, 0, s).x; }

// The size at which s fits room: size, or smaller down to floor_ratio of it.
float fit(ImFont *f, float size, const char *s, float room, float floor_ratio = 0.75f) {
    float w = tw(f, size, s);
    if (w <= room || w <= 0) return size;
    return fmaxf(size * floor_ratio, floorf(size * room / w));
}

// The top of a line whose visual middle is mid: the middle between the capitals' top (with a third of the small
// letters') and the baseline, as the game centres a label in its row, in Latin and Cyrillic alike.
float line_top(ImFont *f, float size, float mid) {
    float k = size / f->FontSize;
    const ImFontGlyph *gh = f->FindGlyphNoFallback('H'), *gx = f->FindGlyphNoFallback('x');
    float cap = gh ? gh->Y0 * k : f->Ascent * k * 0.3f, xh = gx ? gx->Y0 * k : cap;
    float top = (2 * cap + xh) / 3, base = f->Ascent * k;
    return floorf(mid - (top + base) / 2 + 0.5f);
}

// Text with the game's soft dark shadow, its middle at mid; align 0 left of x, 1 centred on x, 2 right of x.
void text(ImDrawList *dl, ImFont *f, float size, float x, float mid, ImU32 col, const char *s, int align = 0,
          bool shadow = true) {
    f = pick(f, s);
    float w = align ? tw(f, size, s) : 0;
    ImVec2 p(floorf(align == 1 ? x - w / 2 : align == 2 ? x - w : x), line_top(f, size, mid));
    int a = (int)((col >> IM_COL32_A_SHIFT) & 0xff);
    if (shadow) {
        dl->AddText(f, size, ImVec2(p.x + 1, p.y + 2), IM_COL32(16, 9, 2, a * 120 / 255), s);
        dl->AddText(f, size, ImVec2(p.x, p.y + 1), IM_COL32(16, 9, 2, a * 80 / 255), s);
    }
    dl->AddText(f, size, p, col, s);
}

ImU32 alpha(ImU32 c, float a) {
    int ca = (int)((c >> IM_COL32_A_SHIFT) & 0xff);
    return (c & ~IM_COL32_A_MASK) | ((ImU32)(ca * fmaxf(0, fminf(1, a))) << IM_COL32_A_SHIFT);
}

void image(ImDrawList *dl, const Tex &t, ImVec2 a, ImVec2 b, ImU32 col = IM_COL32_WHITE, ImVec2 uv0 = ImVec2(0, 0),
           ImVec2 uv1 = ImVec2(1, 1)) {
    if (t.set) dl->AddImage(tid(t), a, b, uv0, uv1, col);
}

// A nine-slice of t into [a, b): borders of src px in the texture, dst px on the screen.
void nine(ImDrawList *dl, const Tex &t, ImVec2 a, ImVec2 b, float src, float dst) {
    if (!t.set) return;
    float xs[4] = {a.x, a.x + dst, b.x - dst, b.x}, ys[4] = {a.y, a.y + dst, b.y - dst, b.y};
    float us[4] = {0, src / t.w, 1 - src / t.w, 1}, vs[4] = {0, src / t.h, 1 - src / t.h, 1};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            dl->AddImage(tid(t), ImVec2(xs[i], ys[j]), ImVec2(xs[i + 1], ys[j + 1]), ImVec2(us[i], vs[j]), ImVec2(us[i + 1], vs[j + 1]));
}

// The grain of the game's rows over [a, b): its noise texture tiled at its own size, tinted.
void grain(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 col) {
    const Tex &g = g_art[ART_GRAIN];
    if (!g.set) return;
    float cell = U(341);
    dl->AddImage(tid(g), a, b, ImVec2(0, 0), ImVec2((b.x - a.x) / cell, (b.y - a.y) / cell), col);
}

void gradient(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 top, ImU32 bot) { dl->AddRectFilledMultiColor(a, b, top, top, bot, bot); }

void amber(ImDrawList *dl, ImVec2 a, ImVec2 b) {
    gradient(dl, a, b, AMBER_TOP, AMBER_BOT);
    grain(dl, a, b, IM_COL32(120, 70, 10, 64));
}

// A soft round glow: the colour in full up to r0, a third of it at the middle of the fall, nothing at r1 (vertex
// colours over the atlas' white pixel: the game has no soft round gradient of its own to borrow, and stacked discs
// show their edges).
void soft_glow(ImDrawList *dl, ImVec2 c, float r0, float r1, ImU32 col) {
    enum { N = 48 };
    float rm = r0 + (r1 - r0) * 0.45f;
    ImVec4 f = ImGui::ColorConvertU32ToFloat4(col);
    ImU32 mid = ImGui::ColorConvertFloat4ToU32(ImVec4(f.x, f.y, f.z, f.w * 0.33f)), clear = col & ~IM_COL32_A_MASK;
    ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    dl->PrimReserve(N * 15, 1 + 3 * N);
    unsigned base = dl->_VtxCurrentIdx;
    dl->PrimWriteVtx(c, uv, col);
    for (int i = 0; i < N; i++) {
        float t = (float)i / N * 6.2831853f, cs = cosf(t), sn = sinf(t);
        dl->PrimWriteVtx(ImVec2(c.x + cs * r0, c.y + sn * r0), uv, col);
        dl->PrimWriteVtx(ImVec2(c.x + cs * rm, c.y + sn * rm), uv, mid);
        dl->PrimWriteVtx(ImVec2(c.x + cs * r1, c.y + sn * r1), uv, clear);
    }
    for (int i = 0; i < N; i++) {
        unsigned a = base + 1 + 3 * i, b = base + 1 + 3 * ((i + 1) % N);
        const unsigned idx[15] = {base, a, b,  a, a + 1, b + 1,  a, b + 1, b,  a + 1, a + 2, b + 2,  a + 1, b + 2, b + 1};
        for (unsigned v : idx) dl->PrimWriteIdx((ImDrawIdx)v);
    }
}

// A step's diamond: a cream edge round the tier's colour (or a dark one not reached yet), a light facet.
void diamond(ImDrawList *dl, float cx, float cy, float r, int tier, bool glow = false) {
    if (glow && tier >= 0)
        for (int k = 3; k >= 1; k--) {
            float g = r + U(2.0f * k);
            dl->AddQuadFilled(ImVec2(cx, cy - g), ImVec2(cx + g, cy), ImVec2(cx, cy + g), ImVec2(cx - g, cy), alpha(TIER_COL[tier], 0.12f));
        }
    dl->AddQuadFilled(ImVec2(cx, cy - r), ImVec2(cx + r, cy), ImVec2(cx, cy + r), ImVec2(cx - r, cy), IM_COL32(232, 224, 205, 255));
    float ri = r - fmaxf(U(2), r / 5);
    ImU32 in = tier >= 0 ? TIER_COL[tier] : IM_COL32(14, 12, 8, 255);
    dl->AddQuadFilled(ImVec2(cx, cy - ri), ImVec2(cx + ri, cy), ImVec2(cx, cy + ri), ImVec2(cx - ri, cy), in);
    if (tier >= 0) {
        ImVec4 c = ImGui::ColorConvertU32ToFloat4(in);
        ImU32 hi = ImGui::ColorConvertFloat4ToU32(ImVec4(fminf(1, c.x + 0.16f), fminf(1, c.y + 0.16f), fminf(1, c.z + 0.16f), 1));
        dl->AddTriangleFilled(ImVec2(cx, cy - ri), ImVec2(cx - ri, cy), ImVec2(cx - ri / 3, cy - ri / 3), hi);
    }
}

// The game's selection: a white line with a soft white glow round it, a white corner at the top left.
void cursor(ImDrawList *dl, ImVec2 a, ImVec2 b) {
    float r = U(6);
    for (int k = 5; k >= 1; k--) {
        float g = U(3.0f + 2.5f * k);
        dl->AddRect(ImVec2(a.x - g, a.y - g), ImVec2(b.x + g, b.y + g), IM_COL32(255, 255, 255, 18 + 6 * (5 - k)), r + g, 0, U(4));
    }
    dl->AddRect(ImVec2(a.x - U(3), a.y - U(3)), ImVec2(b.x + U(3), b.y + U(3)), IM_COL32(255, 255, 255, 255), r, 0, U(4));
    dl->AddTriangleFilled(ImVec2(a.x + 1, a.y + 1), ImVec2(a.x + U(18), a.y + 1), ImVec2(a.x + 1, a.y + U(18)), IM_COL32(255, 255, 255, 255));
}

// Numbers as the menu's language groups thousands: a space (Russian, French), a point (German and the others of
// Europe), a comma (English and Asia).
void num(char *out, size_t n, int64_t v) {
    const char *lang = menu_text_lang();
    const char *sep = !strcmp(lang, "ru") || !strcmp(lang, "fr") ? "\xc2\xa0"
                      : !strcmp(lang, "en") || !strcmp(lang, "ja") || !strcmp(lang, "ko") || !strncmp(lang, "zh", 2) ? ","
                                                                                                                      : ".";
    char digits[32];
    snprintf(digits, sizeof digits, "%lld", (long long)(v < 0 ? -v : v));
    size_t len = strlen(digits), o = 0;
    if (v < 0 && o + 1 < n) out[o++] = '-';
    for (size_t i = 0; i < len && o + 4 < n; i++) {
        if (i && (len - i) % 3 == 0)
            for (const char *q = sep; *q && o + 1 < n; q++) out[o++] = *q;
        out[o++] = digits[i];
    }
    out[o] = 0;
}

// A stat's value as the screen shows it: hours of play, kilometres, else the count.
void value_text(char *out, size_t n, const AchStat &st, int64_t v, bool unit) {
    char b[48];
    int64_t shown = st.unit == ACH_UNIT_SECONDS ? v / 3600 : st.unit == ACH_UNIT_METRES ? v / 1000 : v;
    num(b, sizeof b, shown);
    if (unit && st.unit == ACH_UNIT_SECONDS) snprintf(out, n, menu_text(UI_ACH_UNIT_H), b);
    else if (unit && st.unit == ACH_UNIT_METRES) snprintf(out, n, menu_text(UI_ACH_UNIT_KM), b);
    else snprintf(out, n, "%s", b);
}

void progress_text(char *out, size_t n, const AchStat &st, int64_t v, int64_t of) {
    char a[48], b[64];
    value_text(a, sizeof a, st, v < 0 ? 0 : v, false);
    value_text(b, sizeof b, st, of, true);
    snprintf(out, n, "%s / %s", a, b);
}

// A date in the menu language's order (UI_ACH_DATE: YYYY, MM, DD).
void date_text(char *out, size_t n, int64_t at) {
    time_t tt = (time_t)at;
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &tt);
#else
    localtime_r(&tt, &tmv);
#endif
    const char *f = menu_text(UI_ACH_DATE);
    size_t o = 0;
    for (; *f && o + 5 < n; f++) {
        if (!strncmp(f, "YYYY", 4)) o += (size_t)snprintf(out + o, n - o, "%04d", tmv.tm_year + 1900), f += 3;
        else if (!strncmp(f, "MM", 2)) o += (size_t)snprintf(out + o, n - o, "%02d", tmv.tm_mon + 1), f += 1;
        else if (!strncmp(f, "DD", 2)) o += (size_t)snprintf(out + o, n - o, "%02d", tmv.tm_mday), f += 1;
        else out[o++] = *f;
    }
    out[o] = 0;
}

// Lines of a paragraph no wider than width, as even as the words allow (no line left with one short word); text of a
// script without spaces breaks where ImGui's wrap does. At most cap lines.
int wrap_lines(ImFont *f, float size, const char *s, float width, const char **starts, const char **ends, int cap) {
    auto greedy = [&](float limit, const char **st, const char **en) {
        int k = 0;
        const char *p = s, *end = s + strlen(s);
        while (p < end && k < cap) {
            while (p < end && *p == ' ') p++;
            if (p >= end) break;
            const char *cut = f->CalcWordWrapPositionA(size / f->FontSize, p, end, limit);
            if (cut <= p) cut = p + 1;
            const char *e = cut;
            while (e > p && e[-1] == ' ') e--;
            st[k] = p, en[k] = e, k++;
            p = cut;
        }
        return k;
    };
    int n = greedy(width, starts, ends);
    const char *ts[16], *te[16];
    for (float limit = width - U(6); n > 1 && n <= 16 && limit > width * 0.55f; limit -= U(6)) {
        int m = greedy(limit, ts, te);
        if (m != n) break;
        memcpy(starts, ts, sizeof(char *) * (size_t)n), memcpy(ends, te, sizeof(char *) * (size_t)n);
    }
    return n;
}

// ---- the screen's state
int g_list;        // 0 the medals, 1 the foes
int g_sel[2];      // the selected row of each list (0: its summary row)
float g_scroll[2]; // its first row shown, in rows (smoothly following the selection)
float g_list_y0, g_list_y1;   // the rows' area this frame

// ---- the header: the pause menu's band with the two lists as its tabs
const float TAB_Y = 46, TAB_GAP = 96, PLATE_PAD = 52, TAB_PX = 32;

int g_cap_click;   // a click on L (-1) or R (1) in the header, for the next frame's input

// A light key cap with the button's letter; true while the pointer is on it.
bool key_cap(ImDrawList *dl, float cx, float cy, const char *s) {
    ImFont *f = face(true);
    float size = U(18), w = fmaxf(U(30), tw(f, size, s) + U(14));
    ImVec2 m = ImGui::GetIO().MousePos;
    bool hot = m.x >= cx - w / 2 - U(6) && m.x < cx + w / 2 + U(6) && m.y >= cy - U(19) && m.y < cy + U(19);
    dl->AddRectFilled(ImVec2(cx - w / 2, cy - U(13)), ImVec2(cx + w / 2, cy + U(13)), IM_COL32(240, 234, 220, 255), U(5));
    text(dl, f, size, cx, cy, IM_COL32(40, 32, 22, 255), s, 1, false);
    return hot;
}

// The band's lower edge at screen x, from the texture's own alpha (oot_game_art.c game_art_band_edge).
float band_edge_y(float x) {
    const int16_t *e = game_art_band_edge();
    const ArtImage *h = game_art(ART_HEADER);
    if (!e || !h) return U(96);
    int tx = (int)(x / W * (float)h->w);
    tx = tx < 0 ? 0 : tx >= h->w ? h->w - 1 : tx;
    return (float)e[tx] * U(337) / (float)h->h;
}

void header(ImDrawList *dl, const AchHints &hints, bool click) {
    image(dl, g_art[ART_HEADER], ImVec2(0, 0), ImVec2(W, U(337)));
    ImFont *f = face(true);
    const char *names[2] = {menu_text(UI_ACH_MEDALS), menu_text(UI_ACH_FOES)};
    float size = U(TAB_PX), w[2] = {tw(f, size, names[0]), tw(f, size, names[1])};
    float total = w[0] + w[1] + U(TAB_GAP), x = (W - total) / 2, cap_off = U(PLATE_PAD + 40 + 15);
    ImGuiIO &io = ImGui::GetIO();
    if (key_cap(dl, x - cap_off, U(TAB_Y), hints.l) && click && io.MouseClicked[0]) g_cap_click = -1;
    // Where L and R lead past the two lists: the menu's tab before this screen beside L on the first list, the one after
    // it beside R on the second (2026-12-01: nothing on the screen said the menu's other tabs were there).
    ImFont *fn = face(false);
    const float nsize = U(24), ngap = U(34);
    const ImU32 ncol = IM_COL32(214, 198, 166, 235);
    char nb[160];
    if (g_list == 0 && hints.prev && hints.prev[0]) {
        snprintf(nb, sizeof nb, "\xe2\x80\xb9 %s", hints.prev);   // a single angle quote
        text(dl, fn, nsize, x - cap_off - ngap, U(TAB_Y), ncol, nb, 2);
    }
    for (int k = 0; k < 2; k++) {
        float px0 = x - U(PLATE_PAD), px1 = x + w[k] + U(PLATE_PAD);
        if (k == g_list && g_art[TAB_PLATE].set) {   // a flat plate, its foot tilted to the band's edge under its sides
            float yl = band_edge_y(px0) + U(9), yr = band_edge_y(px1) + U(9);
            dl->AddImageQuad(tid(g_art[TAB_PLATE]), ImVec2(px0, 0), ImVec2(px1, 0), ImVec2(px1, yr), ImVec2(px0, yl),
                             ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, yr / U(104)), ImVec2(0, yl / U(104)));
            dl->AddLine(ImVec2(px0 + 0.5f, 0), ImVec2(px0 + 0.5f, yl), IM_COL32(120, 88, 54, 255), 1);
            dl->AddLine(ImVec2(px1 - 0.5f, 0), ImVec2(px1 - 0.5f, yr), IM_COL32(120, 88, 54, 255), 1);
        }
        if (click && io.MousePos.x >= px0 && io.MousePos.x < px1 && io.MousePos.y < U(96) && io.MouseClicked[0]) g_list = k;
        text(dl, f, size, x, U(TAB_Y), WHITE, names[k]);
        x += w[k] + U(TAB_GAP);
    }
    if (key_cap(dl, x - U(TAB_GAP) + cap_off, U(TAB_Y), hints.r) && click && io.MouseClicked[0]) g_cap_click = 1;
    if (g_list == 1 && hints.next && hints.next[0]) {
        snprintf(nb, sizeof nb, "%s \xe2\x80\xba", hints.next);
        text(dl, fn, nsize, x - U(TAB_GAP) + cap_off + ngap, U(TAB_Y), ncol, nb);
    }
    // the count, where the pause menu keeps its money counter
    int got = 0, total_n = 0;
    ach_totals(&got, &total_n);
    char a[32], b[40], t[48];
    num(a, sizeof a, got), num(t, sizeof t, total_n), snprintf(b, sizeof b, "/%s", t);
    ImFont *fb = face(true), *fr = face(false);
    float base_mid = U(50), right = W - U(56);
    float wb = tw(fr, U(28), b), wa = tw(fb, U(44), a);
    text(dl, fr, U(28), right - wb, base_mid + U(6), IM_COL32(226, 216, 194, 255), b);
    text(dl, fb, U(44), right - wb - wa - U(2), base_mid, WHITE, a);
    diamond(dl, right - wb - wa - U(30), base_mid, U(15), 2, true);
}

// ---- a row of a list
struct Row {
    const char *name;
    const char *icon;
    const char *value;
    float frac;          // < 0: no gauge
    unsigned tiers;      // bit k: step k reached (stats, the hall); with tiers_n of them
    int tiers_n;
    bool locked, hidden, complete, big, mark;
};

void row(ImDrawList *dl, const MenuTarget *t, float x, float y, float w, float lw, float h, const Row &r, bool selected) {
    ImVec2 a(x, y), b(x + w, y + h);
    gradient(dl, a, b, ROW_TOP, ROW_BOT);
    grain(dl, a, b, IM_COL32(40, 26, 10, 90));
    dl->AddRect(a, b, ROW_EDGE, 0, 0, U(2));
    if (r.locked || r.hidden) dl->AddRectFilled(a, b, IM_COL32(18, 12, 6, 95));
    ImVec2 fa(x + lw, y + U(6)), fb(x + w - U(7), y + h - U(7));
    dl->AddRectFilled(fa, fb, FIELD);
    dl->AddRect(fa, fb, FIELD_EDGE, 0, 0, U(2));
    if (r.complete) amber(dl, ImVec2(fa.x + U(4), fa.y + U(4)), ImVec2(fb.x - U(3), fb.y - U(3)));
    float cy = y + h / 2, in = U(22);
    float nx = x + in;
    if (r.icon && !r.hidden) {
        if (const Tex *it = icon_tex(t, r.icon)) {
            float isz = h - U(r.big ? 24 : 16);
            image(dl, *it, ImVec2(x + U(14), cy - isz / 2), ImVec2(x + U(14) + isz, cy + isz / 2),
                  r.locked ? IM_COL32(30, 22, 13, 235) : IM_COL32_WHITE);
            nx = x + U(14) + isz + U(16);
        }
    }
    float right = x + lw - in;
    float dr = U(r.big ? 13 : 10), step = U(r.big ? 34 : 28);
    if (r.tiers_n > 0) {
        float last = x + lw - in - dr;
        for (int k = 0; k < ACH_STEPS; k++)
            diamond(dl, last - (ACH_STEPS - 1 - k) * step, roundf(cy), dr, k < r.tiers_n ? (r.tiers >> k & 1 ? k : -1) : -1);
        right = last - (ACH_STEPS - 1) * step - dr - U(18);
    }
    if (r.mark) {
        diamond(dl, x + lw - in - U(10), roundf(cy), U(10), 2);
        right = x + lw - in - U(20) - U(18);
    }
    ImFont *f = face(r.big);
    float size = fit(f, U(r.big ? 40 : 30), r.name, right - nx);
    text(dl, f, size, nx, cy, r.locked || r.hidden ? SOFT : WHITE, r.name);
    // the value in the middle of its field; a thin amber gauge under it while the next step is not reached
    float vx = (fa.x + fb.x) / 2, room = fb.x - fa.x - 2 * in;
    ImFont *fv = face(false);
    if (r.big) {
        text(dl, fv, fit(fv, U(36), r.value, room), vx, cy, SALMON, r.value, 1);
    } else if (r.complete) {
        text(dl, fv, fit(fv, U(30), r.value, room), vx, cy, WHITE, r.value, 1);
    } else if (r.frac >= 0) {
        float gy = fb.y - U(15);
        text(dl, fv, fit(fv, U(28), r.value, room), vx, (fa.y + gy) / 2 + U(1), r.locked ? SOFT : WHITE, r.value, 1);
        ImVec2 ga(fa.x + in, gy), gb(fb.x - in, gy + U(6));
        dl->AddRectFilled(ga, gb, IM_COL32(18, 16, 11, 255));
        if (r.frac > 0) amber(dl, ga, ImVec2(ga.x + fmaxf(U(4), (gb.x - ga.x) * fminf(1, r.frac)), gb.y));
    } else {
        text(dl, fv, fit(fv, U(28), r.value, room), vx, cy, r.hidden ? DIM : WHITE, r.value, 1);
    }
    if (selected) cursor(dl, a, b);
}

void separator(ImDrawList *dl, float cx, float y, float w) {
    dl->AddLine(ImVec2(cx - w / 2, y), ImVec2(cx - U(96), y), IM_COL32(98, 76, 46, 255), U(2));
    dl->AddLine(ImVec2(cx + U(96), y), ImVec2(cx + w / 2, y), IM_COL32(98, 76, 46, 255), U(2));
    image(dl, g_art[ART_SWIRL], ImVec2(cx - U(85), y - U(30)), ImVec2(cx + U(86), y + U(30)), IM_COL32(128, 98, 58, 255));
}

// ---- the caption box: its content measured first (draw false), then drawn into the box of that height
const float BOX_X0 = 1176, BOX_X1 = 1840, PAD = 44;
float IN0() { return X0 + U(BOX_X0 + PAD); }
float IN1() { return X0 + U(BOX_X1 - PAD); }

float paragraph(ImDrawList *dl, bool draw, float y, const char *s, float size, ImU32 col, float lh = 0) {
    ImFont *f = pick(face(false), s);
    float width = IN1() - IN0();
    lh = lh > 0 ? lh : floorf(size * 1.42f);
    if (strchr(s, '\n')) {   // the game's own line breaks, kept; the size lowered until the widest line fits
        float sz = size;
        for (const char *p = s; *p;) {
            const char *e = strchr(p, '\n');
            size_t n = e ? (size_t)(e - p) : strlen(p);
            char line[256];
            snprintf(line, sizeof line, "%.*s", (int)(n < sizeof line ? n : sizeof line - 1), p);
            sz = fminf(sz, fit(f, size, line, width, 0.7f));
            p += n + (e ? 1 : 0);
        }
        for (const char *p = s; *p;) {
            const char *e = strchr(p, '\n');
            size_t n = e ? (size_t)(e - p) : strlen(p);
            char line[256];
            snprintf(line, sizeof line, "%.*s", (int)(n < sizeof line ? n : sizeof line - 1), p);
            if (draw) text(dl, f, sz, IN0(), y + lh / 2, col, line);
            y += lh;
            p += n + (e ? 1 : 0);
        }
        return y;
    }
    const char *st[16], *en[16];
    int n = wrap_lines(f, size, s, width, st, en, 16);
    for (int k = 0; k < n; k++) {
        if (draw) {
            char line[512];
            snprintf(line, sizeof line, "%.*s", (int)(en[k] - st[k]), st[k]);
            text(dl, f, size, IN0(), y + lh / 2, col, line);
        }
        y += lh;
    }
    return y;
}

void rule(ImDrawList *dl, bool draw, float y) {
    if (draw) dl->AddLine(ImVec2(IN0(), y), ImVec2(IN1(), y), RULE, U(2));
}

// The steps of a stat or of the hall: diamond, name, threshold (numbers share a right edge), when or how far.
float steps_table(ImDrawList *dl, bool draw, float y, const AchStat &st, int64_t value) {
    ImFont *fb = face(true), *fr = face(false);
    float name_w = 0, num_w = 0;
    char thr[ACH_STEPS][64];
    for (int k = 0; k < st.steps; k++) {
        name_w = fmaxf(name_w, tw(fb, U(28), menu_text(TIER_NAME[k])));
        value_text(thr[k], sizeof thr[k], st, st.threshold[k], true);
        num_w = fmaxf(num_w, tw(fr, U(28), thr[k]));
    }
    float num_right = IN0() + U(44) + name_w + U(24) + num_w;
    for (int k = 0; k < st.steps; k++) {
        float cy = y + U(26);
        bool got = st.got >> k & 1;
        if (draw) {
            diamond(dl, IN0() + U(13), roundf(cy), U(13), got ? k : -1);
            text(dl, fb, U(28), IN0() + U(44), cy, got ? WHITE : SOFT, menu_text(TIER_NAME[k]));
            text(dl, fr, U(28), num_right, cy, got ? WHITE : SOFT, thr[k], 2);
            char when[96], d[48], left[64];
            if (got && st.got_at[k]) date_text(d, sizeof d, st.got_at[k]), snprintf(when, sizeof when, menu_text(UI_ACH_WHEN), d);
            else if (got) when[0] = 0;
            else {
                AchStat one = st;
                value_text(left, sizeof left, one, st.threshold[k] - (value > 0 ? value : 0), true);
                snprintf(when, sizeof when, menu_text(UI_ACH_LEFT), left);
            }
            float room = IN1() - num_right - U(24);
            text(dl, fr, fit(fr, U(25), when, room), IN1(), cy, got ? GOLDTXT : DIM, when, 2);
        }
        y += U(54);
    }
    return y;
}

// The gauge to the next step (or full), its value in the middle.
float gauge(ImDrawList *dl, bool draw, float y, const AchStat &st, int64_t value) {
    if (draw) {
        int next = 0;
        while (next < st.steps && (st.got >> next & 1)) next++;
        ImVec2 a(IN0(), y), b(IN1(), y + U(34));
        dl->AddRectFilled(a, b, FIELD);
        dl->AddRect(a, b, FIELD_EDGE, 0, 0, U(2));
        char t[96];
        float frac = 1;
        if (next < st.steps) {
            progress_text(t, sizeof t, st, value, st.threshold[next]);
            frac = st.threshold[next] > 0 ? (float)(value < 0 ? 0 : value) / (float)st.threshold[next] : 0;
        } else {
            snprintf(t, sizeof t, "%s", menu_text(UI_ACH_COMPLETE));
        }
        if (frac > 0) amber(dl, ImVec2(a.x + U(4), a.y + U(4)), ImVec2(a.x + U(4) + (b.x - a.x - U(8)) * fminf(1, frac), b.y - U(4)));
        text(dl, face(true), U(22), (a.x + b.x) / 2, (a.y + b.y) / 2, WHITE, t, 1);
    }
    return y + U(34);
}

// The highest step reached, for the line under a name.
int top_step(unsigned got, int n) {
    int k = -1;
    for (int i = 0; i < n; i++)
        if (got >> i & 1) k = i;
    return k;
}

// The icon, the name, and under the name a line (the step reached, or the count) with a diamond of tier when tier >= 0.
float head_with_icon(ImDrawList *dl, bool draw, const MenuTarget *t, float y, const char *icon, const char *name,
                     const char *line, ImU32 line_col, int tier) {
    float isz = U(120), tx = IN0();
    const Tex *it = icon ? icon_tex(t, icon) : nullptr;
    if (it) {
        if (draw) image(dl, *it, ImVec2(IN0() - U(8), y), ImVec2(IN0() - U(8) + isz, y + isz));
        tx = IN0() + isz + U(18);
    }
    if (draw) {
        ImFont *fb = face(true), *fr = face(false);
        text(dl, fb, fit(fb, U(40), name, IN1() - tx), tx, y + isz / 2 - U(22), WHITE, name);
        float lx = tx + (tier >= 0 ? U(34) : 0);
        if (tier >= 0) diamond(dl, roundf(tx + U(11)), roundf(y + isz / 2 + U(26)), U(11), tier);
        text(dl, fr, fit(fr, U(26), line, IN1() - lx), lx, y + isz / 2 + U(26), line_col, line);
    }
    return y + isz;
}

// The line under a stat's name: the highest step reached, or that none is yet.
void step_line(char *out, size_t n, int step) {
    if (step >= 0) snprintf(out, n, menu_text(UI_ACH_STEP_GOT), menu_text(TIER_NAME[step]));
    else snprintf(out, n, "%s", menu_text(UI_ACH_NONE_YET));
}

// ---- the two lists
struct Hall { int64_t thr[ACH_STEPS]; unsigned got; int64_t at[ACH_STEPS]; int n, have; };

Hall hall_now(void) {
    Hall h = {};
    h.n = ach_hall_steps(h.thr, &h.got, h.at);
    AchFoe f;
    for (int i = 0; i < h.n; i++)
        if (ach_foe(i, &f) && f.got_at) h.have++;
    return h;
}

AchStat hall_as_stat(const Hall &h) {   // the hall's steps in a stat's clothes, for the table and the gauge
    AchStat s = {};
    s.unit = ACH_UNIT_COUNT, s.steps = h.n ? ACH_STEPS : 0, s.got = h.got, s.value = h.have;
    for (int k = 0; k < ACH_STEPS; k++) s.threshold[k] = h.thr[k], s.got_at[k] = h.at[k];
    return s;
}

float caption_medals(ImDrawList *dl, bool draw, const MenuTarget *t, float y0, int sel) {
    float y = y0 + U(PAD);
    if (sel == 0) {   // the summary: the count under the name, what the page is under it
        int got = 0, total = 0;
        ach_totals(&got, &total);
        char a[32], b[32], line[96];
        num(a, sizeof a, got), num(b, sizeof b, total), snprintf(line, sizeof line, menu_text(UI_ACH_OF), a, b);
        y = head_with_icon(dl, draw, t, y, ach_icon(ACH_ICON_SUMMARY), menu_text(UI_ACH_GOT), line, SALMON, -1) + U(26);
        y = paragraph(dl, draw, y, menu_text(UI_ACH_SUM_DESC), U(28), TEXT);
        return y + U(PAD - 8);
    }
    AchStat st;
    if (!ach_stat(sel - 1, &st)) return y + U(PAD);
    char line[96];
    int top = top_step(st.got, st.steps);
    step_line(line, sizeof line, top);
    y = head_with_icon(dl, draw, t, y, st.icon, menu_text((UiTextId)st.name), line, top >= 0 ? GOLDTXT : DIM, top) + U(26);
    y = paragraph(dl, draw, y, menu_text((UiTextId)st.desc), U(28), TEXT);
    y += U(20);
    rule(dl, draw, y);
    y += U(26);
    y = steps_table(dl, draw, y, st, st.value) + U(18);
    y = gauge(dl, draw, y, st, st.value);
    return y + U(PAD);
}

float caption_foes(ImDrawList *dl, bool draw, const MenuTarget *t, float y0, int sel) {
    float y = y0 + U(PAD);
    if (sel == 0) {
        Hall h = hall_now();
        AchStat st = hall_as_stat(h);
        char line[96];
        int top = top_step(h.got, st.steps);
        step_line(line, sizeof line, top);
        y = head_with_icon(dl, draw, t, y, ach_icon(ACH_ICON_HALL), menu_text(UI_ACH_HALL), line, top >= 0 ? GOLDTXT : DIM, top) +
            U(26);
        y = paragraph(dl, draw, y, menu_text(UI_ACH_HALL_DESC), U(28), TEXT);
        y += U(20);
        rule(dl, draw, y);
        y += U(26);
        y = steps_table(dl, draw, y, st, h.have) + U(18);
        y = gauge(dl, draw, y, st, h.have);
        return y + U(PAD);
    }
    AchFoe f;
    if (!ach_foe(sel - 1, &f)) return y + U(PAD);
    ImFont *fb = face(true), *fr = face(false);
    if (!f.got_at) {
        if (draw) text(dl, fb, U(44), IN0(), y + U(24), SOFT, "???");
        y += U(48 + 22);
        y = paragraph(dl, draw, y, menu_text(UI_ACH_UNKNOWN_FOE), U(28), SOFT);
        return y + U(PAD - 6);
    }
    char beaten[64], n[32];
    num(n, sizeof n, f.count < 0 ? 0 : f.count);
    snprintf(beaten, sizeof beaten, menu_text(UI_ACH_BEATEN), n);
    if (draw) {
        float bw = tw(fr, U(25), beaten) + U(36);
        text(dl, fb, fit(fb, U(40), f.name, IN1() - IN0() - bw - U(16)), IN0(), y + U(24), WHITE, f.name);
        diamond(dl, IN1() - U(12), roundf(y + U(24)), U(12), 2);
        text(dl, fr, U(25), IN1() - U(36), y + U(24), GOLDTXT, beaten, 2);
    }
    y += U(48 + 18);
    if (draw && f.got_at) {
        char d[48], when[96];
        date_text(d, sizeof d, f.got_at), snprintf(when, sizeof when, menu_text(UI_ACH_WHEN), d);
        text(dl, fr, U(24), IN0(), y + U(12), DIM, when);
    }
    y += U(24 + 18);
    rule(dl, draw, y);
    y += U(26);
    if (f.caption[0]) y = paragraph(dl, draw, y, f.caption, U(27), TEXT, U(38));
    return y + U(PAD - 6);
}

int list_count(int list) { return 1 + (list == 0 ? ach_stat_count() : ach_foe_count()); }

void list_row(int list, int i, Row &r, char *val, size_t vn, char *name, size_t nn) {
    r = Row();
    if (list == 0 && i == 0) {
        int got = 0, total = 0;
        ach_totals(&got, &total);
        char a[32], b[32];
        num(a, sizeof a, got), num(b, sizeof b, total), snprintf(val, vn, menu_text(UI_ACH_OF), a, b);
        r.name = menu_text(UI_ACH_GOT), r.icon = ach_icon(ACH_ICON_SUMMARY), r.value = val, r.big = true, r.frac = -1;
        return;
    }
    if (list == 1 && i == 0) {
        Hall h = hall_now();
        char a[32], b[32];
        num(a, sizeof a, h.have), num(b, sizeof b, h.n), snprintf(val, vn, menu_text(UI_ACH_OF), a, b);
        r.name = menu_text(UI_ACH_HALL), r.icon = ach_icon(ACH_ICON_HALL), r.value = val, r.big = true, r.frac = -1;
        r.tiers = h.got, r.tiers_n = h.n ? ACH_STEPS : 0;
        return;
    }
    if (list == 0) {
        AchStat st;
        if (!ach_stat(i - 1, &st)) return;
        r.name = menu_text((UiTextId)st.name), r.icon = st.icon, r.tiers = st.got, r.tiers_n = st.steps;
        int next = 0;
        while (next < st.steps && (st.got >> next & 1)) next++;
        if (next >= st.steps) {
            r.complete = true, snprintf(val, vn, "%s", menu_text(UI_ACH_COMPLETE));
        } else {
            progress_text(val, vn, st, st.value, st.threshold[next]);
            r.frac = st.threshold[next] > 0 ? (float)(st.value < 0 ? 0 : st.value) / (float)st.threshold[next] : 0;
        }
        r.locked = !st.got && st.value <= 0;
        r.value = val;
        return;
    }
    AchFoe f;
    if (!ach_foe(i - 1, &f)) return;
    if (!f.got_at) {
        r.name = "???", r.value = "\xe2\x80\x94", r.hidden = true, r.frac = -1;   // an em dash
        return;
    }
    snprintf(name, nn, "%s", f.name);
    char n[32];
    num(n, sizeof n, f.count < 0 ? 0 : f.count);
    snprintf(val, vn, "\xc3\x97 %s", n);   // "× n"
    r.name = name, r.value = val, r.mark = true, r.frac = -1;
}

// The guide at the bottom right: "Section" with the lists' two keys, "Menu" with the way back (2026-12-01: it said
// "Back" while B / Esc closed the whole menu, and nothing showed the way to the menu's other tabs; oké). Each label, then
// its buttons' light discs (a pill for a key's longer name). What the pointer is on: 0 nothing, -1 / 1 the lists' keys,
// 2 the way back (a click there does what the button does).
int guide(ImDrawList *dl, const AchHints &h) {
    ImFont *f = face(false), *fk = face(true);
    float size = U(28), ksize = U(20), r = U(17), gap = U(12), kgap = U(6), sep = U(44);
    float kl = fmaxf(2 * r, tw(fk, ksize, h.l) + U(16)), kr = fmaxf(2 * r, tw(fk, ksize, h.r) + U(16));
    float kb = fmaxf(2 * r, tw(fk, ksize, h.back) + U(16));
    float lw0 = tw(f, size, h.lists), lw1 = tw(f, size, h.menu);
    float w0 = lw0 + gap + kl + kgap + kr, w1 = lw1 + gap + kb;
    float total = w0 + sep + w1, pad = U(34);
    float x1 = W, x0 = W - total - pad - U(40), y0 = H - U(88);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1 + U(30), y0 + U(72)), IM_COL32(10, 8, 5, 160), U(20));
    float cy = H - U(52), x = W - U(40) - total;
    ImVec2 m = ImGui::GetIO().MousePos;
    auto disc = [&](float bx, float kw, const char *key) {
        dl->AddRectFilled(ImVec2(bx, cy - r), ImVec2(bx + kw, cy + r), IM_COL32(240, 236, 226, 255), r);
        text(dl, fk, ksize, bx + kw / 2, cy, IM_COL32(24, 18, 10, 255), key, 1, false);
        return m.x >= bx - U(3) && m.x < bx + kw + U(3) && m.y >= y0;
    };
    int hit = 0;
    text(dl, f, size, x, cy, WHITE, h.lists);
    float bx = x + lw0 + gap;
    if (disc(bx, kl, h.l)) hit = -1;
    if (disc(bx + kl + kgap, kr, h.r)) hit = 1;
    x += w0 + sep;
    text(dl, f, size, x, cy, WHITE, h.menu);
    if (disc(x + lw1 + gap, kb, h.back) || (m.x >= x - U(12) && m.x < x + lw1 + gap && m.y >= y0)) hit = 2;
    return hit;
}
}   // namespace

int ach_page_frame(const MenuTarget *t, float scale, const AchHints &hints) {
    S = scale, W = (float)t->width, H = (float)t->height, X0 = floorf((W - 1920 * S) / 2);
    textures(t, false);
    ImGuiIO &io = ImGui::GetIO();
    // input: L / R the lists and, past them, the menu's tabs before and after; up and down the rows; B / Esc back to the
    // menu's tab the screen was opened from. The pointer picks the row under it, the wheel scrolls, a click on L or R or
    // a list's name switches.
    int ask = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ? ACH_BACK
                                                                                                                  : ACH_STAY;
    int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false)   ? 1
             : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1
                                                                                                         : 0;
    if (g_cap_click) step = g_cap_click, g_cap_click = 0;
    if (step < 0 && g_list == 0) ask = ACH_PREV_TAB;
    else if (step > 0 && g_list == 1) ask = ACH_NEXT_TAB;
    else if (step) g_list = step > 0;
    int n = list_count(g_list), &sel = g_sel[g_list];
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, true) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, true) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown, true))
        sel++;
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, true) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, true) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp, true))
        sel--;
    if (ImGui::IsKeyPressed(ImGuiKey_PageDown, true)) sel += 6;
    if (ImGui::IsKeyPressed(ImGuiKey_PageUp, true)) sel -= 6;
    if (ImGui::IsKeyPressed(ImGuiKey_Home, false)) sel = 0;
    if (ImGui::IsKeyPressed(ImGuiKey_End, false)) sel = n - 1;
    sel = sel < 0 ? 0 : sel >= n ? n - 1 : sel;

    ImDrawList *dl = ImGui::GetForegroundDrawList();
    // behind: the game dimmed as the pause menu dims it
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(6, 4, 2, 214));
    // the wood panel, the scroll bar left of it
    image(dl, g_art[ART_PANEL], P(70, 146), P(1120, 1080 + 40));
    const float LX = 126, LW = 956, LABEL = 600, TOP = 196, BIG = 104, STEP = 86, RH = 72;
    // the summary row stays; the others scroll under it
    char val[96], name[96];
    Row r;
    list_row(g_list, 0, r, val, sizeof val, name, sizeof name);
    ImVec2 lp = P(LX, TOP);
    row(dl, t, lp.x, lp.y, U(LW), U(LABEL), U(BIG), r, sel == 0);
    if (io.MousePos.x >= lp.x && io.MousePos.x < lp.x + U(LW) && io.MousePos.y >= lp.y && io.MousePos.y < lp.y + U(BIG) &&
        (io.MouseDelta.x || io.MouseDelta.y))
        sel = 0;
    separator(dl, X0 + U(LX + LW / 2), U(TOP + BIG + 38), U(LW - 60));
    g_list_y0 = U(TOP + BIG + 76), g_list_y1 = H - U(24);
    int fits = (int)((g_list_y1 - g_list_y0 + U(STEP - RH)) / U(STEP));
    if (fits < 1) fits = 1;
    float &scroll = g_scroll[g_list];
    if (io.MouseWheel != 0 && io.MousePos.x < X0 + U(1120)) scroll -= io.MouseWheel * 2;
    if (sel > 0) {   // the selection in view
        if (sel - 1 < scroll) scroll = (float)(sel - 1);
        if (sel - 1 > scroll + fits - 1) scroll = (float)(sel - fits);
    }
    float most = (float)(n - 1 - fits) > 0 ? (float)(n - 1 - fits) : 0;
    scroll = scroll < 0 ? 0 : scroll > most ? most : roundf(scroll);
    dl->PushClipRect(ImVec2(0, g_list_y0 - U(14)), ImVec2(W, g_list_y1), true);
    for (int i = 1 + (int)scroll; i < n && i <= (int)scroll + fits; i++) {
        float y = g_list_y0 + U(STEP) * (float)(i - 1 - (int)scroll);
        list_row(g_list, i, r, val, sizeof val, name, sizeof name);
        row(dl, t, lp.x, y, U(LW), U(LABEL), U(RH), r, sel == i);
        if (io.MousePos.x >= lp.x && io.MousePos.x < lp.x + U(LW) && io.MousePos.y >= y && io.MousePos.y < y + U(RH) &&
            (io.MouseDelta.x || io.MouseDelta.y))
            sel = i;
    }
    dl->PopClipRect();
    if (n - 1 > fits) {   // the scroll bar: a dark track, an amber thumb, pointed ends
        float ty0 = U(390), ty1 = U(710), x = X0 + U(50);
        dl->AddRectFilled(ImVec2(x - U(8), ty0), ImVec2(x + U(8), ty1), IM_COL32(30, 26, 20, 255));
        dl->AddTriangleFilled(ImVec2(x - U(8), ty0), ImVec2(x + U(8), ty0), ImVec2(x, ty0 - U(10)), IM_COL32(30, 26, 20, 255));
        dl->AddTriangleFilled(ImVec2(x - U(8), ty1), ImVec2(x + U(8), ty1), ImVec2(x, ty1 + U(10)), IM_COL32(30, 26, 20, 255));
        float span = ty1 - ty0, len = fmaxf(U(40), span * fits / (float)(n - 1)), pos = most > 0 ? scroll / most : 0;
        dl->AddRectFilled(ImVec2(x - U(6), ty0 + U(2) + (span - len - U(4)) * pos), ImVec2(x + U(6), ty0 + U(2) + (span - len - U(4)) * pos + len),
                          IM_COL32(178, 112, 44, 255), U(6));
    }
    // the caption box of the selected row
    float y1 = g_list == 0 ? caption_medals(dl, false, t, U(TOP), sel) : caption_foes(dl, false, t, U(TOP), sel);
    if (g_art[ART_CAPTION].set) {
        float m = U(58);   // the texture's soft shadow margin round its visible box
        nine(dl, g_art[ART_CAPTION], ImVec2(X0 + U(BOX_X0) - m, U(TOP) - m), ImVec2(X0 + U(BOX_X1) + m, y1 + m), 72, U(72));
    } else {
        dl->AddRectFilled(ImVec2(X0 + U(BOX_X0), U(TOP)), ImVec2(X0 + U(BOX_X1), y1), IM_COL32(45, 31, 21, 245));
    }
    if (g_list == 0) caption_medals(dl, true, t, U(TOP), sel);
    else caption_foes(dl, true, t, U(TOP), sel);
    const char *credit = menu_text(g_list == 0 ? UI_ACH_CREDIT : UI_ACH_FOES_CREDIT);
    text(dl, face(false), fit(face(false), U(20), credit, IN1() - IN0() + U(PAD)), IN0(), y1 + U(40), DIM, credit);
    header(dl, hints, true);
    if (int g = guide(dl, hints); g && io.MouseClicked[0]) {
        if (g == 2) ask = ACH_BACK;
        else g_cap_click = g;   // the next frame steps as L or R does
    }
    return ask;
}

// ---- the toast
namespace {
AchEvent g_ev;
bool g_toast_on;
double g_toast_t;   // seconds since it appeared
const float T_IN = 0.3f, T_HOLD = 4.2f, T_OUT = 0.5f;
const float PLATE_VIS[4] = {44, 39, 768, 169};   // the visible plate inside the banner's masks (813 x 208)

void banner(ImDrawList *dl, const MenuTarget *t, float top, float a, const char *kind, const char *title, const char *sub,
            const char *icon, int tier) {
    ImFont *f1 = face(false), *f2 = face(true), *f3 = face(false);
    const float side = U(34), gap = U(24), ph = U(150), dia = U(28);
    const Tex *it = icon ? icon_tex(t, icon) : nullptr;
    float isz = it ? ph - U(34) : 0;
    float s1 = U(24), s2 = U(36), s3 = U(24);
    float wt = fmaxf(kind[0] ? dia + tw(f1, s1, kind) : 0, fmaxf(tw(f2, s2, title), sub[0] ? tw(f3, s3, sub) : 0));
    float pw = fminf(U(900), fmaxf(U(560), (it ? isz + gap : 0) + wt + 2 * side));
    float room = pw - 2 * side - (it ? isz + gap : 0);
    if (wt > room) {   // too long even for the widest plate: smaller
        s1 = fit(f1, s1, kind, room - dia), s2 = fit(f2, s2, title, room), s3 = fit(f3, s3, sub, room);
        wt = room;
    }
    float x0 = floorf((W - pw) / 2), y0 = top;
    // the masks laid out so that their visible plate is [x0, x0 + pw) x [y0, y0 + ph)
    float sx = pw / (PLATE_VIS[2] - PLATE_VIS[0]), sy = ph / (PLATE_VIS[3] - PLATE_VIS[1]);
    ImVec2 ma(x0 - PLATE_VIS[0] * sx, y0 - PLATE_VIS[1] * sy), mb(ma.x + 813 * sx, ma.y + 208 * sy);
    image(dl, g_art[ART_BANNER_SHADOW], ImVec2(ma.x, ma.y + U(6)), ImVec2(mb.x, mb.y + U(6)), IM_COL32(0, 0, 0, (int)(230 * a)));
    image(dl, g_art[ART_BANNER], ma, mb, IM_COL32(26, 19, 11, (int)(237 * a)));
    image(dl, g_art[ART_BANNER_DECO], ma, mb, IM_COL32(191, 147, 43, (int)(77 * a)));
    if (!g_art[ART_BANNER].set) dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + ph), IM_COL32(26, 19, 11, (int)(237 * a)));
    float cx = x0 + pw / 2, cy = y0 + ph / 2, group = (it ? isz + gap : 0) + wt, gx = cx - group / 2;
    float h1 = kind[0] ? U(24) : 0, h2 = U(36), h3 = sub[0] ? U(24) : 0, g = U(10);
    float block = h1 + (h1 ? g : 0) + h2 + (h3 ? g : 0) + h3, ytop = cy - block / 2;
    float y1m = ytop + h1 / 2, y2m = ytop + h1 + (h1 ? g : 0) + h2 / 2, y3m = y2m + h2 / 2 + g + h3 / 2;
    if (it) {
        float iy = cy - isz / 2;
        if (tier >= 0) soft_glow(dl, ImVec2(gx + isz / 2, cy), isz * 0.3f, isz / 2 + U(14), alpha(TIER_COL[tier], 0.3f * a));
        image(dl, *it, ImVec2(gx, iy), ImVec2(gx + isz, iy + isz), IM_COL32(255, 255, 255, (int)(255 * a)));
        float tx = gx + isz + gap;
        if (kind[0]) {
            diamond(dl, roundf(tx + U(9)), roundf(y1m), U(9), tier, tier >= 0);
            text(dl, f1, s1, tx + dia, y1m, alpha(GOLDTXT, a), kind);
        }
        text(dl, f2, s2, tx, y2m, alpha(WHITE, a), title);
        if (sub[0]) text(dl, f3, s3, tx, y3m, alpha(SOFT, a), sub);
    } else {   // no icon: the lines centred
        if (kind[0]) {
            float kw = dia + tw(f1, s1, kind);
            diamond(dl, roundf(cx - kw / 2 + U(9)), roundf(y1m), U(9), tier, tier >= 0);
            text(dl, f1, s1, cx - kw / 2 + dia, y1m, alpha(GOLDTXT, a), kind);
        }
        text(dl, f2, s2, cx, y2m, alpha(WHITE, a), title, 1);
        if (sub[0]) text(dl, f3, s3, cx, y3m, alpha(SOFT, a), sub, 1);
    }
}
}   // namespace

bool ach_toast_waiting(void) { return g_toast_on || ach_event_count() > 0; }

bool ach_toast_frame(const MenuTarget *t, float scale, bool menu_open) {
    S = scale, W = (float)t->width, H = (float)t->height, X0 = floorf((W - 1920 * S) / 2);
    if (!cfg_bool("REKARINA_ACHIEVEMENT_TOASTS")) {   // off: the unlocks are dropped from the queue, unseen
        AchEvent e;
        while (ach_event_pop(&e)) {}
        g_toast_on = false;
        return false;
    }
    ImGuiIO &io = ImGui::GetIO();
    if (!g_toast_on) {
        if (menu_open || !ach_event_pop(&g_ev)) return false;
        g_toast_on = true, g_toast_t = 0;
        ach_sound(&g_ev);
    } else {
        g_toast_t += io.DeltaTime;
    }
    if (g_toast_t > T_IN + T_HOLD + T_OUT) {
        g_toast_on = false;
        return false;
    }
    textures(t, true);
    if (menu_open) return false;   // it goes on under the menu; the next one waits for the menu to close
    float k = (float)g_toast_t, a = k < T_IN ? k / T_IN : k > T_IN + T_HOLD ? 1 - (k - T_IN - T_HOLD) / T_OUT : 1;
    a = a * a * (3 - 2 * a);   // smoothstep
    float top = U(50) - U(20) * (1 - a);
    char kind[128] = "", title[160] = "", sub[160] = "";
    const char *icon = nullptr;
    int tier = -1;
    if (g_ev.kind == ACH_EVENT_STEP) {
        AchStat st;
        if (ach_stat(g_ev.index, &st)) {
            tier = g_ev.step;
            snprintf(kind, sizeof kind, "%s \xc2\xb7 %s", menu_text(UI_ACH_TOAST), menu_text(TIER_NAME[tier]));
            snprintf(title, sizeof title, "%s", menu_text((UiTextId)st.name));
            if (g_ev.step == st.steps - 1) snprintf(sub, sizeof sub, "%s", menu_text(UI_ACH_ALL_STEPS));
            else {
                char v[64];
                value_text(v, sizeof v, st, st.threshold[g_ev.step], true);
                snprintf(sub, sizeof sub, menu_text(UI_ACH_REACHED), v);
            }
            icon = st.icon;
        }
    } else if (g_ev.kind == ACH_EVENT_FOE) {
        AchFoe f;
        Hall h = hall_now();
        char a1[32], b1[32], of[64];
        num(a1, sizeof a1, h.have), num(b1, sizeof b1, h.n), snprintf(of, sizeof of, menu_text(UI_ACH_OF), a1, b1);
        snprintf(kind, sizeof kind, "%s \xc2\xb7 %s", menu_text(UI_ACH_FOES), of);
        if (ach_foe(g_ev.index, &f)) snprintf(title, sizeof title, "%s", f.name);
        snprintf(sub, sizeof sub, "%s", menu_text(UI_ACH_FOE_FIRST));
        tier = 2;
    } else if (g_ev.kind == ACH_EVENT_HALL) {
        Hall h = hall_now();
        tier = g_ev.step;
        snprintf(kind, sizeof kind, "%s \xc2\xb7 %s", menu_text(UI_ACH_TOAST), menu_text(TIER_NAME[tier]));
        snprintf(title, sizeof title, "%s", menu_text(UI_ACH_HALL));
        if (g_ev.step == ACH_STEPS - 1) snprintf(sub, sizeof sub, "%s", menu_text(UI_ACH_ALL_STEPS));
        else {
            char v[32];
            num(v, sizeof v, h.thr[g_ev.step]);
            snprintf(sub, sizeof sub, menu_text(UI_ACH_REACHED), v);
        }
        icon = ach_icon(ACH_ICON_HALL);
    } else {   // ACH_EVENT_LOADED: what a loaded save brought, one notice
        snprintf(title, sizeof title, "%s", menu_text(UI_ACH_TAB));
        snprintf(sub, sizeof sub, menu_text(UI_ACH_LOADED), (int)g_ev.value);
        icon = ach_icon(ACH_ICON_SUMMARY);
    }
    if (!title[0]) return false;
    banner(ImGui::GetForegroundDrawList(), t, top, a, kind, title, sub, icon, tier);
    return true;
}

#else   // TotK: no achievements
int ach_page_frame(const MenuTarget *, float, const AchHints &) { return ACH_BACK; }
bool ach_toast_frame(const MenuTarget *, float, bool) { return false; }
bool ach_toast_waiting(void) { return false; }
void ach_page_fonts(ImFontAtlas *, float, const char *) {}
bool ach_page_fonts_stale(void) { return false; }
const char *ach_page_foe_words(void) { return nullptr; }
void ach_page_vk_release(void) {}
#endif
