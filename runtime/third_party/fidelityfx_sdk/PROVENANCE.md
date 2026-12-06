# AMD FidelityFX SDK (GPU sources of FSR 3.1's upscaler)

- Upstream: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, v1.1.4, commit `c6efa6bf7f2027b3ec94f28578bb5965eabb9e55`.
- License: MIT, `LICENSE.txt` beside this file. Keep it with any distribution.
- Unmodified: `include/FidelityFX/gpu/` (the core headers, `fsr1/`, `spd/`, `fsr3upscaler/`) and
  `shaders/fsr3upscaler/` (the passes, as GLSL). Nothing here is edited; a change belongs in the recipes.

`tools/build_shaders.py` compiles the passes from the recipes `runtime/shaders/fsr3_*.ffx` into
`runtime/fsr3_*_spv.h`, and `runtime/vk_fsr3own.c` runs them: AMD FSR 3.1 without AMD's runtime library,
which is Windows only, so it runs on Linux and the Deck as well.
