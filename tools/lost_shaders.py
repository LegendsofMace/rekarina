"""lost_shaders.py <rekarina-lost-shaders.bin> <out_dir> [spirv-cross.exe]: the shaders of the draws a lost graphics
device stopped in (runtime/vk_exec_draw.c draw marks, written beside a player's log and carried by the problem report)
as one .spv file each, named by the id the log prints and the stage, and as GLSL when spirv-cross is given.

The file: "RKLS", version 1, the count; then per shader its 8-byte id, its stage (0 vertex or task, 1 geometry or mesh,
2 fragment), its word count and its SPIR-V words. Read only; nothing in it is run."""
import struct
import subprocess
import sys
from pathlib import Path

STAGES = {0: 'vs', 1: 'ms', 2: 'fs'}


def main():
    src, out = Path(sys.argv[1]), Path(sys.argv[2])
    cross = sys.argv[3] if len(sys.argv) > 3 else None
    data = src.read_bytes()
    magic, version, count = struct.unpack_from('<III', data, 0)
    if magic != 0x534c4b52 or version != 1:
        sys.exit(f'{src}: not a lost-shaders file (magic {magic:#x}, version {version})')
    out.mkdir(parents=True, exist_ok=True)
    at = 12
    for _ in range(count):
        sid, stage, words = struct.unpack_from('<QII', data, at)
        at += 16
        code = data[at:at + 4 * words]
        at += 4 * words
        name = out / f'{sid:016x}-{STAGES.get(stage, stage)}.spv'
        name.write_bytes(code)
        line = f'{name.name}: {words} words'
        if cross:
            glsl = name.with_suffix('.glsl')
            r = subprocess.run([cross, '--vulkan-semantics', str(name), '--output', str(glsl)], capture_output=True, text=True)
            line += f', GLSL {"written" if r.returncode == 0 else "failed: " + r.stderr.strip()[:200]}'
        print(line)


if __name__ == '__main__':
    main()
