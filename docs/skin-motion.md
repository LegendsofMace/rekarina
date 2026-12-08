# Skinned motion vectors (`skin_motion`, test build)

With DLSS on, OoT's skinned and animated models (the hero's clothes, the large fish boss) had no motion vectors of
their own: stock Rekarina only runs its per-object motion pass for TotK's camera block, so in OoT DLSS saw the camera's
motion alone and smeared their surface textures. This branch ports ShortFuse's skinned motion vectors (NX2navi
`2bfab9bb`, MIT) as Arnaud Couturier integrated them into his Rekarina fork (`269486e`, `c3e6f9c`, GPL-3.0). It stays on
this fork; see THIRD_PARTY_NOTICES.md.

**On by default.** `skin_motion = 0` under `[display]` in `rekarina.ini`, or the environment variable
`REKARINA_SKIN_MOTION=0` (which overrides the ini), turns it off and gives exactly the build before this work: same
picture, same shader translations, same shader cache keys.

## What the setting turns on

| Piece | Where | Off |
| --- | --- | --- |
| Tracked model hooks (`set tracked_models REKARINA_SKIN_MOTION 0`), page slots 0xb50/0xb60/0xb70 | `recomp/patches-oot-v111.txt`, `runtime/tracked_model_cpu_impl.h` | the game runs its original `bl` instructions |
| `OP_MODEL_SCOPE` records around a model's CallCommands | `runtime/nvn_api_cmd.c`, `runtime/vk_exec.c` | never recorded |
| Matrix palette reflection of vertex shaders | `runtime/gfx_shader.c reflect_palette` | not run |
| `"mvprev_ampere": true` in translator jobs, `TKMV\1` key tag | `runtime/gfx_shader.c`, `tools/xlate/Program.cs`, patch 0049 | not sent / not added |
| Skinned motion list and its replay | `runtime/vk_skin_motion.inc`, `runtime/vk_exec_draw.c`, `runtime/vk_dlaa.c mv_pass` | `mvobj_draw` takes the stock path; `mv_pass` skips it |

`motion_guard_degrees = 35|45|60` (default 60): a part that turns more than that in one frame is drawn with the
depth-checked shader (`shaders/model_motion.frag`).

## Building

- The translator changed (patch 0049 and Program.cs), so rebuild it: `python tools/build_xlate.py`. That needs the
  **.NET 10 SDK** (and MSVC for the NativeAOT build; without it a JIT build is made). `PATCH_COUNT` is 48.
- The translator identity stays the same (SAME_AS in `tools/build_xlate.py`, Windows and Linux hashes), so existing
  shader caches stay valid. The `TKMV\1` cache tag applies only with `skin_motion = 1`: those vertex-shader variants are
  translated once more and cached under new keys.
- `recomp/patches-oot-v111.txt` gained a patch set, so the game C is regenerated (the normal build does this). The build
  checks the three original instruction words against the game; a mismatch stops it.
- `runtime/model_motion_spv.h` is generated from `runtime/shaders/model_motion.frag` (source sha256 in its header).

## In-game test plan

Use DLSS (Quality or Balanced), frame generation off first, then on. `skin_motion` is on by default; no line is needed.

1. **Hero's tunic, Hyrule Field:** run in circles and straight lines in daylight, camera behind and to the side. Compare
   the tunic's texture and the shield with `skin_motion = 0` and `1`, and against Arnaud's v1.2.27. With it on the
   fabric should hold its pattern instead of smearing.
2. **Large fish boss:** the same comparison while it swims and turns (fast turns exercise the depth guard).
3. **Pause menu / item preview:** open the Equipment tab with it on; nothing new should appear (the pass only runs for
   the scene camera).
4. **Cutscenes, doors, warps:** no flashes or trails at cuts.

### Log lines to check (rekarina log)

- `motion policy: rotation guard threshold 60 degrees per rendered frame` — the setting is read.
- `patches: ... tracked_models on ...` — the hooks are on (off when the setting is 0).
- `model motion: skinned draws seen N, drawn with their own motion M (checked against last frame's depth G), left to
  the camera: ...` every 120 frames. M should be a large share of N while characters move. Large counts under
  `position reads other blocks` mean the new translator is not in use; `shader or pipeline not ready` should fall to
  near 0 after the first minute.
- `vk_exec: per-object motion recorded a frame: ...` with non-zero draws.
- No `rt_fatal`, especially none naming `MODEL_SCOPE` or `invalid model ownership range`.

## Identical-output check with the setting off

1. Build this branch and the base branch (ffb36db) with the same settings and `skin_motion = 0` under `[display]`
   (this branch is on by default, so the line is needed; the base branch has no such setting).
2. The translator `.id` files must be the same (`translator identity 2d67c14c...` on Linux, `b9d1309...` on Windows,
   printed "kept by SAME_AS").
3. Start from the same save with the same shader cache: the log must show no shader translated anew that the base build
   had cached, `patches: ... tracked_models off`, and no `model motion:` lines.
4. Compare screenshots at the same spot (paused, DLSS on): they should match. A test capture
   (`REKARINA_DUMP` if available) can be diffed byte for byte.
