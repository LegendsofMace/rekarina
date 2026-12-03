// The defaults runtime/hw_policy.c gives made-up PCs, each field that a rule decides pinned on each PC. A rule changed
// there changes a line here on purpose, or this check fails. No game files, no GPU, no Vulkan headers:
//   clang -O1 -Iruntime tests/hw_policy_check.c runtime/hw_policy.c -o build/hw_policy_check && build/hw_policy_check
#include <stdio.h>
#include <string.h>

#include "hw_policy.h"

static int fails;
#define CHECK(pc, field, want)                                                                                          \
    do {                                                                                                                \
        if ((unsigned)p.field != (unsigned)(want)) {                                                                   \
            fails++;                                                                                                    \
            printf("FAIL %s: %s = %u, want %u\n", pc, #field, (unsigned)p.field, (unsigned)(want));                     \
        }                                                                                                               \
    } while (0)

#define API(maj, min, pat) (((unsigned)(maj) << 22) | ((unsigned)(min) << 12) | (unsigned)(pat))

static HwPolicy run(const char *pc, HwFacts f) {
    HwPolicy p;
    hw_policy_decide(&f, &p);
    char line[1024];
    hw_policy_line(&p, line, sizeof line);
    printf("%s: %s\n", pc, line);
    return p;
}

int main(void) {
    {   // NVIDIA's Windows driver on an RTX 50 card (the development PC)
        const char *pc = "RTX 5070";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x10de, .device = 0x2f04, .api_version = API(1, 4, 312),
                                       .driver_id = HW_DRV_NVIDIA_PROPRIETARY, .name = "NVIDIA GeForce RTX 5070",
                                       .driver_info = "591.44", .subtexel_bits = 8});
        CHECK(pc, nvidia, 1); CHECK(pc, rtx, 1); CHECK(pc, rtx_fg, 1); CHECK(pc, gpl, 1); CHECK(pc, coop_khr_allowed, 1);
        CHECK(pc, fsr4_exts, 0); CHECK(pc, feedback_layout, 0); CHECK(pc, nonuniform, 0); CHECK(pc, mesh_whole, 0);
        CHECK(pc, gather_bias, 0); CHECK(pc, async_compute, 1); CHECK(pc, dyn_vertex, 1); CHECK(pc, dyn_a2c, 1);
        CHECK(pc, mesh_noopt, 0); CHECK(pc, mesh_gpl, 1); CHECK(pc, cache_fresh, 1); CHECK(pc, warm_no_app_cache, 1);
        CHECK(pc, cache_reset_mb, 0); CHECK(pc, pred_wait, 0); CHECK(pc, foliage_shadow_off, 1); CHECK(pc, shadow_noclamp, 0);
        CHECK(pc, mesh_task_cond, 1); CHECK(pc, color_tail_refused, 0); CHECK(pc, mirror_sparse, 1); CHECK(pc, import_grace_s, 0);
        CHECK(pc, mesh_task_emu, 0);
    }
    {   // RTX 30: DLSS, and DLSS frame generation offered (from the RTX 20 series on since 2.0.0-rc.25; Streamline decides)
        const char *pc = "RTX 3060";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x10de, .device = 0x2504, .api_version = API(1, 4, 312),
                                       .driver_id = HW_DRV_NVIDIA_PROPRIETARY, .name = "NVIDIA GeForce RTX 3060",
                                       .driver_info = "591.44", .subtexel_bits = 8});
        CHECK(pc, rtx, 1); CHECK(pc, rtx_fg, 1); CHECK(pc, async_compute, 1);
    }
    {   // a GTX card: NVIDIA's rules, no DLSS
        const char *pc = "GTX 1660";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x10de, .device = 0x2184, .api_version = API(1, 3, 280),
                                       .driver_id = HW_DRV_NVIDIA_PROPRIETARY, .name = "NVIDIA GeForce GTX 1660",
                                       .driver_info = "581.80", .subtexel_bits = 8});
        CHECK(pc, rtx, 0); CHECK(pc, rtx_fg, 0); CHECK(pc, foliage_shadow_off, 1); CHECK(pc, pred_wait, 0);
    }
    {   // AMD's Windows driver for RDNA 1 and 2 (its own shader compiler): RX 5000 / 6000 and RDNA 2 integrated GPUs
        const char *pc = "RX 6600";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x1002, .device = 0x73ff, .api_version = API(1, 4, 315),
                                       .driver_id = HW_DRV_AMD_PROPRIETARY, .name = "AMD Radeon RX 6600",
                                       .driver_info = "26.10.1 (AMD proprietary shader compiler)", .subtexel_bits = 8});
        CHECK(pc, amd, 1); CHECK(pc, amd_prop, 1); CHECK(pc, amd_sc, 1); CHECK(pc, amd_llpc, 0); CHECK(pc, mesa, 0);
        CHECK(pc, gpl, 0); CHECK(pc, coop_khr_allowed, 0); CHECK(pc, fsr4_exts, 1); CHECK(pc, feedback_layout, 1);
        CHECK(pc, nonuniform, 0); CHECK(pc, mesh_whole, 1); CHECK(pc, gather_bias, 8); CHECK(pc, async_compute, 0);
        CHECK(pc, dyn_vertex, 1); CHECK(pc, dyn_a2c, 0); CHECK(pc, mesh_noopt, 0); CHECK(pc, mesh_gpl, 1);
        CHECK(pc, cache_fresh, 0); CHECK(pc, warm_no_app_cache, 0); CHECK(pc, cache_reset_mb, 768); CHECK(pc, pred_wait, 0);
        CHECK(pc, foliage_shadow_off, 0); CHECK(pc, shadow_noclamp, 0); CHECK(pc, mesh_task_cond, 0);
        CHECK(pc, color_tail_refused, 1); CHECK(pc, mirror_sparse, 0); CHECK(pc, import_grace_s, 30); CHECK(pc, mesh_task_emu, 1);
    }
    {   // Navi 21 on the RDNA 1/2 branch: the task draws go through the mesh emulation
        const char *pc = "RX 6800";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x1002, .device = 0x73bf, .api_version = API(1, 4, 315),
                                       .driver_id = HW_DRV_AMD_PROPRIETARY, .name = "AMD Radeon RX 6800",
                                       .driver_info = "26.11.2 (AMD proprietary shader compiler)", .subtexel_bits = 8});
        CHECK(pc, amd_sc, 1); CHECK(pc, mesh_task_emu, 1); CHECK(pc, mesh_task_cond, 0);
    }
    {   // an integrated RDNA 2 (Rembrandt) on the same branch: its native task path ran without a loss here
        const char *pc = "Radeon 680M";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x1002, .device = 0x1681, .api_version = API(1, 4, 315),
                                       .driver_id = HW_DRV_AMD_PROPRIETARY, .name = "AMD Radeon(TM) Graphics",
                                       .driver_info = "26.11.2 (AMD proprietary shader compiler)", .subtexel_bits = 8});
        CHECK(pc, amd_sc, 1); CHECK(pc, mesh_task_emu, 0);
    }
    {   // AMD's Windows driver for RDNA 3 and 4 (LLPC)
        const char *pc = "RX 9070 XT";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x1002, .device = 0x7550, .api_version = API(1, 4, 315),
                                       .driver_id = HW_DRV_AMD_PROPRIETARY, .name = "AMD Radeon RX 9070 XT",
                                       .driver_info = "26.10.1 (LLPC)", .subtexel_bits = 8});
        CHECK(pc, amd_sc, 0); CHECK(pc, amd_llpc, 1); CHECK(pc, gpl, 1); CHECK(pc, coop_khr_allowed, 1); CHECK(pc, dyn_a2c, 1);
        CHECK(pc, mesh_noopt, 1); CHECK(pc, shadow_noclamp, 1); CHECK(pc, mesh_task_cond, 0); CHECK(pc, color_tail_refused, 1);
        CHECK(pc, import_grace_s, 30); CHECK(pc, cache_reset_mb, 768); CHECK(pc, mesh_gpl, 1); CHECK(pc, mesh_task_emu, 0);
    }
    {   // the Steam Deck under Proton: RADV
        const char *pc = "Steam Deck (RADV)";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x1002, .device = 0x163f, .api_version = API(1, 4, 318),
                                       .driver_id = HW_DRV_MESA_RADV, .name = "AMD Custom GPU 0405 (RADV VANGOGH)",
                                       .driver_info = "Mesa 25.1.0", .subtexel_bits = 8});
        CHECK(pc, amd, 1); CHECK(pc, amd_prop, 0); CHECK(pc, amd_sc, 0); CHECK(pc, mesa, 1); CHECK(pc, gpl, 1);
        CHECK(pc, mesh_gpl, 0); CHECK(pc, mesh_noopt, 0); CHECK(pc, shadow_noclamp, 0); CHECK(pc, mesh_task_cond, 1);
        CHECK(pc, color_tail_refused, 0); CHECK(pc, import_grace_s, 0); CHECK(pc, mirror_sparse, 0); CHECK(pc, fsr4_exts, 1);
        CHECK(pc, feedback_layout, 1); CHECK(pc, mesh_whole, 1); CHECK(pc, pred_wait, 0); CHECK(pc, cache_reset_mb, 768);
        CHECK(pc, mesh_task_emu, 1);   // RADV below RDNA 4 (the handheld profile emulates all)
    }
    {   // Navi 21 under RADV: its native mesh path hung at the foliage's indirect mesh draws too (2.0.2, an RX 6800)
        const char *pc = "RX 6800 (RADV)";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x1002, .device = 0x73bf, .api_version = API(1, 4, 363),
                                       .driver_id = HW_DRV_MESA_RADV, .name = "AMD Radeon RX 6800 (RADV NAVI21)",
                                       .driver_info = "Mesa 26.3.1", .subtexel_bits = 8});
        CHECK(pc, amd_prop, 0); CHECK(pc, mesa, 1); CHECK(pc, mesh_task_emu, 1); CHECK(pc, mesh_task_cond, 1);
    }
    {   // RDNA 3 under RADV: the light tile pass's mesh draw hung a Steam Machine and a Phoenix APU (2026-12-02)
        const char *pc = "Steam Machine (RADV)";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x1002, .device = 0x7481, .api_version = API(1, 4, 350),
                                       .driver_id = HW_DRV_MESA_RADV, .name = "AMD Steam Machine (RADV NAVI33)",
                                       .driver_info = "Mesa 26.2.0-devel", .subtexel_bits = 8});
        CHECK(pc, mesa, 1); CHECK(pc, mesh_task_emu, 1); CHECK(pc, mesh_task_cond, 1);
    }
    {   // a Phoenix APU under RADV (Radeon 780M, ROG Ally): the same rule
        const char *pc = "780M (RADV)";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x1002, .device = 0x15bf, .api_version = API(1, 4, 318),
                                       .driver_id = HW_DRV_MESA_RADV, .name = "AMD Radeon 780M Graphics (RADV PHOENIX)",
                                       .driver_info = "Mesa 25.2.4", .subtexel_bits = 8});
        CHECK(pc, mesh_task_emu, 1);
    }
    {   // RDNA 4 under RADV: the native mesh path, no loss there in two players' reports
        const char *pc = "RX 9070 XT (RADV)";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x1002, .device = 0x7550, .api_version = API(1, 4, 363),
                                       .driver_id = HW_DRV_MESA_RADV, .name = "AMD Radeon RX 9070 XT (RADV GFX1201)",
                                       .driver_info = "Mesa 26.3.1-arch3.5", .subtexel_bits = 8});
        CHECK(pc, mesa, 1); CHECK(pc, mesh_task_emu, 0); CHECK(pc, fsr4_exts, 1);
    }
    {   // Intel's Windows driver on Arc
        const char *pc = "Arc B570";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x8086, .device = 0xe20c, .api_version = API(1, 4, 323),
                                       .driver_id = HW_DRV_INTEL_PROPRIETARY_WINDOWS, .name = "Intel(R) Arc(TM) B570 Graphics",
                                       .driver_info = "101.8136", .subtexel_bits = 8});
        CHECK(pc, intel, 1); CHECK(pc, intel_win, 1); CHECK(pc, intel_legacy, 0); CHECK(pc, nonuniform, 1);
        CHECK(pc, dyn_vertex, 1); CHECK(pc, import_grace_s, 30); CHECK(pc, mesh_gpl, 0); CHECK(pc, async_compute, 0);
        CHECK(pc, mesh_whole, 1); CHECK(pc, gather_bias, 8); CHECK(pc, cache_reset_mb, 0); CHECK(pc, mesh_task_emu, 1);
    }
    {   // Intel's older integrated GPUs: Vulkan 1.3.215 and older, which draw nothing with dynamic vertex input
        const char *pc = "UHD 630";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x8086, .device = 0x3e92, .api_version = API(1, 3, 215),
                                       .driver_id = HW_DRV_INTEL_PROPRIETARY_WINDOWS, .name = "Intel(R) UHD Graphics 630",
                                       .driver_info = "101.2130", .subtexel_bits = 8});
        CHECK(pc, intel_legacy, 1); CHECK(pc, dyn_vertex, 0); CHECK(pc, intel_win, 1);
    }
    {   // NVIDIA's own driver on Linux: NVIDIA's rules
        const char *pc = "RTX 4070 (Linux)";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x10de, .device = 0x2786, .api_version = API(1, 4, 312),
                                       .driver_id = HW_DRV_NVIDIA_PROPRIETARY, .name = "NVIDIA GeForce RTX 4070",
                                       .driver_info = "580.95.05", .subtexel_bits = 8});
        CHECK(pc, mesa, 0); CHECK(pc, mirror_sparse, 1); CHECK(pc, rtx_fg, 1); CHECK(pc, async_compute, 1);
    }
    {   // NVK, Mesa's driver for NVIDIA cards: NVIDIA's rules except the sparse mirrors
        const char *pc = "NVK";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x10de, .device = 0x2786, .api_version = API(1, 4, 318),
                                       .driver_id = HW_DRV_MESA_NVK, .name = "NVIDIA GeForce RTX 4070 (NVK AD104)",
                                       .driver_info = "Mesa 25.1.0", .subtexel_bits = 8});
        CHECK(pc, nvidia, 1); CHECK(pc, mesa, 1); CHECK(pc, mirror_sparse, 0); CHECK(pc, pred_wait, 0);
    }
    {   // llvmpipe (software): no vendor rule
        const char *pc = "llvmpipe";
        HwPolicy p = run(pc, (HwFacts){.vendor = 0x10005, .device = 0, .api_version = API(1, 4, 318),
                                       .driver_id = HW_DRV_MESA_LLVMPIPE, .name = "llvmpipe (LLVM 20.1.0, 256 bits)",
                                       .driver_info = "Mesa 25.1.0", .subtexel_bits = 8});
        CHECK(pc, nvidia, 0); CHECK(pc, amd, 0); CHECK(pc, intel, 0); CHECK(pc, mesa, 0); CHECK(pc, nonuniform, 1);
        CHECK(pc, gpl, 1); CHECK(pc, import_grace_s, 0); CHECK(pc, mesh_gpl, 0);
    }
    printf(fails ? "hw_policy_check: %d FAILED\n" : "hw_policy_check: all pinned fields as expected\n", fails);
    return fails != 0;
}
