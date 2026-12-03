// The rules of hw_policy.h, each with the site that explains it. A rule changed here changes what that kind of PC gets;
// tests/hw_policy_check.c pins every field on the made-up PCs it knows, so such a change shows there first.
#include "hw_policy.h"

#include <stdio.h>
#include <string.h>

HwPolicy hw_pol;

static int has(const char *s, const char *sub) { return s && strstr(s, sub) != NULL; }

// Navi 21, 22 and 23 (RX 6600 to 6950 XT, their mobile and Pro forms): every PCI device id the PCI ID database names a
// card for on those chips. Navi 24 (RX 6400 / 6500 XT, 4 GB cards) and the RDNA 2 integrated GPUs are not in it: no
// report of theirs.
static int navi21_23(uint32_t device) {
    static const uint16_t ids[] = {0x73a1, 0x73a2, 0x73a3, 0x73a5, 0x73ab, 0x73ae, 0x73af, 0x73bf,   // Navi 21
                                   0x73df,                                                           // Navi 22
                                   0x73e0, 0x73e1, 0x73e3, 0x73ef, 0x73ff};                          // Navi 23
    for (size_t i = 0; i < sizeof ids / sizeof *ids; i++)
        if (device == ids[i]) return 1;
    return 0;
}

// RDNA 4 (RX 9060 to 9070 XT, Radeon AI PRO R9700): RADV names those chips by their GFX level ("AMD Radeon RX 9070 XT
// (RADV GFX1201)") where older ones keep a code name (NAVI33, PHOENIX, VANGOGH); the Navi 48 and 44 ids as well, for a
// Mesa that names them otherwise.
static int rdna4(const HwFacts *f) {
    return has(f->name, "(RADV GFX12") || f->device == 0x7550 || f->device == 0x7551 || f->device == 0x7590;
}

void hw_policy_decide(const HwFacts *f, HwPolicy *p) {
    memset(p, 0, sizeof *p);
    // who
    p->nvidia = f->vendor == 0x10de;
    p->amd = f->vendor == 0x1002;
    p->intel = f->vendor == 0x8086;
    p->amd_prop = f->driver_id == HW_DRV_AMD_PROPRIETARY;
    // AMD split RDNA 1 and 2 off into a driver branch of its own; its driverInfo reads "26.10.1 (AMD proprietary shader
    // compiler)" where the RDNA 3 and 4 driver names LLPC (vk_caps.c vk_caps_driver)
    p->amd_sc = p->amd_prop && has(f->driver_info, "shader compiler");
    p->amd_llpc = p->amd_prop && !p->amd_sc;
    p->mesa = f->driver_id == HW_DRV_MESA_RADV || f->driver_id == HW_DRV_INTEL_OPEN_SOURCE_MESA || f->driver_id == HW_DRV_MESA_NVK;
    p->intel_win = p->intel && !p->mesa;
    p->intel_legacy = p->intel && f->api_version <= ((1u << 22) | (3u << 12) | 215u);   // VK_MAKE_API_VERSION(0, 1, 3, 215)
    p->rtx = p->nvidia && has(f->name, "RTX");
    // The menu offers DLSS Frame Generation on every RTX card from the RTX 20 series on (Turing: GeForce RTX 20 and TITAN
    // RTX; Ampere: GeForce RTX 30, RTX A2000 to A6000). NVIDIA's runtime refuses those two by itself; it runs there when
    // the player's setup lets it (the mod dlssg_for_sm86 on Windows, which the launcher installs on request,
    // installer/fgmod.py; dlssg-open under Proton), and Streamline's own answer at the start decides (vk_dlssg.c
    // vk_dlssg_offered): without it the row says the card does not run it. A player's report, 2026-11-28.
    p->rtx_fg = p->nvidia && !has(f->name, "Quadro") &&
                (has(f->name, "RTX 20") || has(f->name, "TITAN RTX") || has(f->name, "RTX 30") || has(f->name, "RTX A") ||
                 has(f->name, "RTX 40") || has(f->name, "RTX 50") || has(f->name, "Ada") || has(f->name, "RTX PRO"));

    // device creation
    p->gpl = !p->amd_sc;                       // vk_caps.c vk_caps_gpl: RDNA 1/2 crashed linking stage libraries in play
    p->coop_khr_allowed = !p->amd_sc;          // vk_device.c: that branch crashed building the movie network with them
    p->fsr4_exts = p->amd;                     // vk_device.c: FSR 4's float8 and matrix extensions, AMD only
    p->feedback_layout = p->amd;               // vk_device.c: the read without the layout showed dark blocks on AMD
    p->nonuniform = !p->nvidia && !p->amd;     // vk_device.c: NonUniform where neither driver is known to need none
    p->mesh_whole = !p->nvidia;                // vk_device.c: AMD's RDNA 1/2 driver loses split index stores
    p->gather_bias = p->nvidia ? 0 : (uint8_t)f->subtexel_bits;   // vk_caps.c vk_caps_init: NVIDIA rounds as Maxwell
    p->async_compute = p->nvidia;              // vk_sync.c: shared resources without ownership transfers, NVIDIA only

    // pipelines
    p->dyn_vertex = !p->intel_legacy;          // vk_pipeline.c: Intel's older integrated GPUs draw nothing with it
    p->dyn_a2c = !p->amd_sc;                   // vk_pipeline.c: RDNA 2 and older apply alpha to coverage while it is off
    p->mesh_noopt = p->amd_llpc;               // vk_pipeline.c mesh_noopt: device losses at a task shader's first draw
    p->mesh_gpl = p->nvidia || p->amd_prop;    // vk_pipeline.c: the drivers mesh pipeline libraries were proven on
    p->cache_fresh = p->nvidia;                // vk_pipeline.c: only NVIDIA's own disk cache holds what was skipped
    p->warm_no_app_cache = p->nvidia;          // vk_pipeline.c: the entry step's variants in the driver's cache only
    p->cache_reset_mb = p->amd ? 768 : 0;      // vk_pipeline.c: AMD's driver stops at about 850 MiB of cache file

    // draws, memory, textures
    p->pred_wait = 0;                          // vk_exec_xfer.c pred_flush: an unavailable query counts as visible, on
                                               // every driver (the wait could hang the GPU without end on AMD too)
    p->foliage_shadow_off = p->nvidia;         // vk_exec_draw.c foliage_shadow_default: no frame time bought there
    p->shadow_noclamp = p->amd_llpc;           // vk_exec_draw.c shadow_clamp_mode: the device clamp warps cascades
    p->mesh_task_cond = !p->amd_prop;          // vk_exec_draw.c mesh_task_cond: lost devices under a condition
    // vk_exec_draw.c mesh_emu_tasks: the native mesh path of Navi 21 to 23 hangs at the foliage's indirect mesh draws,
    // on AMD's Windows driver (2026-11-26) and on RADV as well: an RX 6800 under Mesa 26.3.1 lost the device twice in
    // 2.0.2 at the same draw marks (program 4047, ms 26b35affbec03a57 finished, the next mesh draw not; 2026-11-29).
    // Intel's Windows driver drew the grass, leaves and rocks of the mesh draws in one flat colour (an Arc B570,
    // driver 101.9175, from rc.1 to 2.0.3); through the compute emulation they had their textures again (the same
    // player's run with REKARINA_MESH_EMULATE=1, 2026-11-29).
    // RADV below RDNA 4 as a whole: the RDNA 3 chips hung the same way, at a plain mesh draw of the light tile pass
    // (ms 9a3732bd78b6f9c4, fs b0f07a8664212c17, the draw marks of both losses): a Steam Machine (RADV NAVI33, Mesa
    // 26.2, 2.0.6, the machine rebooted; a player's report, 2026-12-02) and a Phoenix APU (RADV PHOENIX, Mesa 25.2.4,
    // rc.25). Another port of the same game (Longshot, gpu/vk/device_policy.h) draws every mesh draw on RADV through
    // compute: RADV's native task and mesh path deadlocked its graphics and compute rings on Navi 2x and the RDNA 3
    // APUs, with no Mesa version known to end it. The reports of two RX 9070 XTs under RADV (RDNA 4, 2.0.4 to 2.0.8)
    // hold no loss at a mesh draw, so RDNA 4 keeps the native path. REKARINA_MESH_EMULATE=0 gives it back to the others.
    p->mesh_task_emu = (p->amd_prop && navi21_23(f->device)) || (f->driver_id == HW_DRV_MESA_RADV && !rdna4(f)) ||
                       p->intel_win;
    p->color_tail_refused = p->amd_prop;       // vk_texture.c color_tail_refused: its 64 KiB alignment
    p->mirror_sparse = p->nvidia && !p->mesa;  // vk_memory.c: sparse buffers measured on NVIDIA's driver only
    p->import_grace_s = p->amd_prop || p->intel_win ? 30 : 0;   // vk_memory.c: imports slow on those Windows drivers
}

size_t hw_policy_line(const HwPolicy *p, char *out, size_t n) {
    return (size_t)snprintf(out, n,
        "nvidia=%u amd=%u intel=%u amd_prop=%u amd_sc=%u amd_llpc=%u mesa=%u intel_win=%u intel_legacy=%u rtx=%u rtx_fg=%u "
        "gpl=%u coop_khr_allowed=%u fsr4_exts=%u feedback_layout=%u nonuniform=%u mesh_whole=%u gather_bias=%u "
        "async_compute=%u dyn_vertex=%u dyn_a2c=%u mesh_noopt=%u mesh_gpl=%u cache_fresh=%u warm_no_app_cache=%u "
        "cache_reset_mb=%u pred_wait=%u foliage_shadow_off=%u shadow_noclamp=%u mesh_task_cond=%u mesh_task_emu=%u color_tail_refused=%u "
        "mirror_sparse=%u import_grace_s=%u",
        p->nvidia, p->amd, p->intel, p->amd_prop, p->amd_sc, p->amd_llpc, p->mesa, p->intel_win, p->intel_legacy, p->rtx,
        p->rtx_fg, p->gpl, p->coop_khr_allowed, p->fsr4_exts, p->feedback_layout, p->nonuniform, p->mesh_whole,
        p->gather_bias, p->async_compute, p->dyn_vertex, p->dyn_a2c, p->mesh_noopt, p->mesh_gpl, p->cache_fresh,
        p->warm_no_app_cache, p->cache_reset_mb, p->pred_wait, p->foliage_shadow_off, p->shadow_noclamp,
        p->mesh_task_cond, p->mesh_task_emu, p->color_tail_refused, p->mirror_sparse, p->import_grace_s);
}
