"""Build libamd_fidelityfx_vk.so, AMD FSR 3.1 frame generation for Linux, from the FidelityFX SDK 1.1.4 sources.

AMD ships its FidelityFX API library (amd_fidelityfx_vk.dll and, since FSR SDK 2, the loader with its frame generation
library) for Windows only, so the Linux game had no AMD frame generation. This builds the same API for Linux: the five
ffx-api entry points (ffxCreateContext, ffxDestroyContext, ffxConfigure, ffxQuery, ffxDispatch) and nothing else
exported, with FSR 3.1 frame generation (frame interpolation and optical flow), the Vulkan frame interpolation swapchain
and the FSR 3.1 upscaler, over AMD's Vulkan backend. runtime/vk_ffx.cpp vk_ffx_fg_load opens it from beside the game
for frame generation; the Linux FSR 4 upscaler (fsr4up-vk) stays the upscaling library.

    python3 tools/build_ffx_linux.py --toolchain <the Linux release's llvm/ folder> --include <its runtime/deps/include>
                                     [--cache <folder>] [--out <file>] [-j <jobs>]
    python3 tools/build_ffx_linux.py --check <libamd_fidelityfx_vk.so>

Runs on Linux (the Linux release is made in WSL). The SDK is AMD's v1.1.4 release zip (MIT, pinned by its SHA-256 in
SDK_SHA256, kept in --cache, default build/ffx-cache, and downloaded only when missing there). tools/ffx_linux/ holds
what makes it build on Linux:
- patches/: GCC and clang fixes to the sources, the context size and scratch alignment for 4-byte wchar_t, the descriptor
  pool and unified memory fixes, FSR 3.1.5's fixes, wave32 and 32-bit shaders only (ffx-api-linux.patch says why);
- win32/: the Win32 critical sections, events, threads and performance counter the frame interpolation swapchain
  calls, on POSIX threads and CLOCK_MONOTONIC, so AMD's swapchain source stays as it is;
- ffx_sc/: AMD's shader compiler (FidelityFX_SC) ported to Linux with its glslang path only, built here with the
  machine's own C++ compiler and run over the Vulkan shaders as AMD's CMake files do on Windows (glslangValidator
  from the machine, Ubuntu's glslang-tools);
- ffx_provider_linux.cpp (the provider registry without AMD's D3D12 driver lookup), ffx_linux_compat.h (the MSVC C
  library names the sources use, force-included), exports.map (the five entry points).
The shader compiler port, the compat header, the SDK patch and the shader permutation list below come from xplane-fsr3
(https://github.com/JonathanOrr/xplane-fsr3, MIT, Copyright (c) 2026 JonathanOrr); the frame generation part (the Win32
shim, the frame generation patch and registry) from loteran's Linux build of the SDK for another port.

The library is compiled by the release's clang++ (--toolchain: bin/clang++) against the whole Steam Runtime SDK sysroot
(--sysroot: make_release_linux.py's toolchain/release-work/sniper; the kit's own llvm/sysroot holds only the headers the
game's compile reads, without most of libstdc++'s) with the release's Vulkan headers (--include), libstdc++ and libgcc
linked in: it needs glibc 2.31 at most (the game's
own floor) and libvulkan.so.1. No path of this machine goes into it. --out defaults to build/oot/libamd_fidelityfx_vk.so,
where tools/make_rekarina_release.py takes it for the Linux setup's bin/; ffx-linux-licenses/ beside it holds AMD's
licence and xplane-fsr3's, which the release carries in its licenses/. --check reads an ELF file's dynamic symbols
(nothing is loaded): x86-64, the five entry points exported and nothing else, no glibc symbol newer than GLIBC_MAX.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HERE = ROOT / 'tools' / 'ffx_linux'
SDK_VERSION = '1.1.4'
SDK_URL = f'https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases/download/v{SDK_VERSION}/FidelityFX-SDK-v{SDK_VERSION}.zip'
SDK_SHA256 = '0216556bfb0e243cec30004a2a98d38f4e3f7406cb7938e3c1b85c758e95d952'
LIB = 'libamd_fidelityfx_vk.so'
EXPORTS = ['ffxConfigure', 'ffxCreateContext', 'ffxDestroyContext', 'ffxDispatch', 'ffxQuery']
GLIBC_MAX = (2, 31)   # the Steam Runtime sysroot's glibc, the game's own floor
PATCHES = ['fidelityfx-sdk-v1.1.4-linux.patch', 'fsr-3.1.5-backport.patch', 'ffx-api-linux.patch',
           'fidelityfx-sdk-v1.1.4-framegeneration-linux.patch']
# the zip's members the build reads (docs/license.md is AMD's MIT licence)
MEMBERS = ('docs/license.md', 'ffx-api/include/', 'ffx-api/src/', 'sdk/include/', 'sdk/src/',
           'sdk/tools/ffx_shader_compiler/libs/')
TEXT = ('.h', '.cpp', '.c', '.glsl', '.hpp', '.txt', '.hlsl', '.md')

# The Vulkan shader permutations, as the SDK's CMakeCompile*Shaders.txt files make them for its GLSL path: per pass four
# header sets (wave32, wave64, 16-bit, wave64 16-bit; the library takes the first only, ffx-api-linux.patch), base
# options, then the options whose every value gets a permutation. From xplane-fsr3's gen_shaders.sh.
SHADERS = {
    'fsr3upscaler': (['-DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0',
                      '-DFFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0',
                      '-DFFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1',
                      '-DFFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0',
                      '-DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2'],
                     ['-DFFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE={0,1}',
                      '-DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT={0,1}',
                      '-DFFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS={0,1}',
                      '-DFFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS={0,1}',
                      '-DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH={0,1}',
                      '-DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING={0,1}']),
    'frameinterpolation': (['-DFFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0',
                            '-DFFX_FRAMEINTERPOLATION_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0',
                            '-DFFX_FRAMEINTERPOLATION_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1',
                            '-DFFX_FRAMEINTERPOLATION_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0',
                            '-DFFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2'],
                           ['-DFFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS={0,1}',
                            '-DFFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS={0,1}',
                            '-DFFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH={0,1}']),
    'opticalflow': ([], ['-DFFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT={0,1}']),
}
VARIANTS = [('', 0), ('_wave64', 0), ('_16bit', 1), ('_wave64_16bit', 1)]

FFX_API_SOURCES = ['src/ffx_api.cpp', 'src/backends.cpp', 'src/validation.cpp', 'src/ffx_provider_fsr3upscale.cpp',
                   'src/ffx_provider_framegeneration.cpp', 'src/vk/ffx_provider_framegenerationswapchain_vk.cpp']
FISC = 'src/backends/vk/FrameInterpolationSwapchain'
SDK_SOURCES = ['src/components/fsr3upscaler/ffx_fsr3upscaler.cpp',
               'src/components/frameinterpolation/ffx_frameinterpolation.cpp',
               'src/components/opticalflow/ffx_opticalflow.cpp', 'src/backends/vk/ffx_vk.cpp',
               f'{FISC}/FrameInterpolationSwapchainVK.cpp', f'{FISC}/FrameInterpolationSwapchainVK_Helpers.cpp',
               f'{FISC}/FrameInterpolationSwapchainVK_UiComposition.cpp', f'{FISC}/FrameInterpolationSwapchainVK_DebugPacing.cpp',
               'src/backends/shared/ffx_shader_blobs.cpp',
               'src/backends/shared/blob_accessors/ffx_fsr3upscaler_shaderblobs.cpp',
               'src/backends/shared/blob_accessors/ffx_frameinterpolation_shaderblobs.cpp',
               'src/backends/shared/blob_accessors/ffx_opticalflow_shaderblobs.cpp',
               'src/shared/ffx_assert.cpp', 'src/shared/ffx_message.cpp', 'src/shared/ffx_breadcrumbs_list.cpp',
               'src/shared/ffx_object_management.cpp']
DEFINES = ['FFX_GCC', 'FFX_BACKEND_VK', 'FFX_FSR3UPSCALER', 'FFX_FI', 'FFX_OF', 'FFX_SDK_DEFAULT_CONTEXT_SIZE=(1024 * 256)',
           'FFXDLL_VERSION_MAJOR=1', 'FFXDLL_VERSION_MINOR=0', 'FFXDLL_VERSION_PATCH=1', 'FFXDLL_VERSION_API=VK',
           'CI_PIPELINE_ID=0']


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while block := f.read(1 << 20):
            h.update(block)
    return h.hexdigest()


def fetch_sdk(cache):
    cache.mkdir(parents=True, exist_ok=True)
    zp = cache / f'FidelityFX-SDK-v{SDK_VERSION}.zip'
    if zp.is_file() and sha256(zp) == SDK_SHA256:
        return zp
    part = zp.with_name(zp.name + '.part')
    print(f'build_ffx_linux: downloading {SDK_URL}', flush=True)
    with urllib.request.urlopen(SDK_URL, timeout=120) as r, open(part, 'wb') as f:
        shutil.copyfileobj(r, f, 1 << 20)
    got = sha256(part)
    if got != SDK_SHA256:
        part.unlink()
        sys.exit(f'build_ffx_linux: the SDK zip has SHA-256 {got}, not the pinned {SDK_SHA256}')
    os.replace(part, zp)
    return zp


def unpack(zp, sdk):
    with zipfile.ZipFile(zp) as z:
        for info in z.infolist():
            name = info.filename
            if info.is_dir() or not name.startswith(MEMBERS) or name.startswith('ffx-api/bin/'):
                continue
            target = sdk / name
            if '..' in Path(name).parts:
                sys.exit(f'build_ffx_linux: a member outside the folder: {name}')
            target.parent.mkdir(parents=True, exist_ok=True)
            data = z.read(info)
            if name.endswith(TEXT):
                data = data.replace(b'\r\n', b'\n')   # the zip's text files have CRLF ends; the patches are LF
            target.write_bytes(data)


def run(cmd, **kw):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, errors='replace', **kw)
    if r.returncode:
        sys.exit(f'build_ffx_linux: {Path(str(cmd[0])).name} failed ({r.returncode}):\n{(r.stderr or r.stdout)[-3000:]}')
    return r


def build_sc(sdk, work, cxx, cc, jobs):
    """FidelityFX_SC with the machine's compilers (it runs here only)."""
    libs = sdk / 'sdk' / 'tools' / 'ffx_shader_compiler' / 'libs'
    inc = ['-I', HERE / 'ffx_sc', '-I', libs / 'MD5', '-I', libs / 'SPIRV-Reflect', '-I', libs / 'tiny-process-library']
    srcs = [(cxx, HERE / 'ffx_sc' / n) for n in ('ffx_sc.cpp', 'glsl_compiler.cpp', 'utils.cpp')]
    srcs += [(cxx, libs / 'MD5' / 'md5.cpp'), (cc, libs / 'SPIRV-Reflect' / 'spirv_reflect.c'),
             (cxx, libs / 'tiny-process-library' / 'process.cpp'), (cxx, libs / 'tiny-process-library' / 'process_unix.cpp')]
    out = work / 'sc'
    out.mkdir(parents=True, exist_ok=True)

    def one(i, comp, src):
        o = out / f'{i:02d}_{src.stem}.o'
        std = ['-std=c++17'] if comp == cxx else ['-std=c11']
        run([comp, *std, '-O2', '-w', '-pthread', *inc, '-c', src, '-o', o])
        return o

    with concurrent.futures.ThreadPoolExecutor(jobs) as ex:
        objs = list(ex.map(lambda a: one(*a), [(i, c, s) for i, (c, s) in enumerate(srcs)]))
    exe = work / 'FidelityFX_SC'
    run([cxx, *objs, '-pthread', '-o', exe])
    return exe


def permutation_jobs(sdk, out, sc, glslang):
    gpu = sdk / 'sdk' / 'include' / 'FidelityFX' / 'gpu'
    api = ['-compiler=glslang', '-e', 'CS', '--target-env', 'vulkan1.2', '-S', 'comp', '-Os', '-DFFX_GLSL=1']
    if glslang:
        api.append(f'-glslangexe={glslang}')
    jobs = []
    for comp, (base, perm) in SHADERS.items():
        for shader in sorted((sdk / 'sdk' / 'src' / 'backends' / 'vk' / 'shaders' / comp).glob('*.glsl')):
            for suffix, half in VARIANTS:
                jobs.append([sc, '-reflection', '-deps=gcc', '-DFFX_GPU=1', *base, *api, *perm,
                             f'-name={shader.stem}{suffix}', f'-DFFX_HALF={half}', f'-I{gpu}', f'-I{gpu / comp}',
                             f'-output={out}', shader])
    return jobs


def compile_lib(sdk, work, shaders, clangxx, sysroot, include, out, jobs):
    s, a = sdk / 'sdk', sdk / 'ffx-api'
    case = work / 'case'   # ffx-api includes <FidelityFx/host/...>: the folder is FidelityFX
    case.mkdir(exist_ok=True)
    if not (case / 'FidelityFx').exists():
        (case / 'FidelityFx').symlink_to(s / 'include' / 'FidelityFX', target_is_directory=True)
    incs = [HERE / 'win32', case, a / 'include', a / 'src', s / 'include', s / 'include' / 'FidelityFX' / 'host',
            s / 'src' / 'shared', s / 'src' / 'backends' / 'shared', s / 'src' / 'components', shaders,
            s / 'include' / 'FidelityFX' / 'gpu', s / 'include' / 'FidelityFX' / 'gpu' / 'fsr3upscaler',
            s / 'include' / 'FidelityFX' / 'gpu' / 'frameinterpolation', s / 'include' / 'FidelityFX' / 'gpu' / 'opticalflow',
            s / FISC, include]
    target = ['--target=x86_64-linux-gnu', f'--sysroot={sysroot}']
    flags = [*target, '-std=c++17', '-O2', '-fPIC', '-w', '-fvisibility=hidden', '-fvisibility-inlines-hidden',
             '-include', HERE / 'ffx_linux_compat.h', f'-ffile-prefix-map={work}=ffx', f'-ffile-prefix-map={ROOT}=rekarina',
             *[f'-D{d}' for d in DEFINES], *[x for i in incs for x in ('-I', i)]]
    srcs = [a / n for n in FFX_API_SOURCES] + [HERE / 'ffx_provider_linux.cpp'] + [s / n for n in SDK_SOURCES]
    objdir = work / 'obj'
    objdir.mkdir(exist_ok=True)

    def one(i, src):
        o = objdir / f'{i:02d}_{src.stem}.o'
        run([clangxx, *flags, '-c', src, '-o', o])
        return o

    with concurrent.futures.ThreadPoolExecutor(jobs) as ex:
        objs = list(ex.map(lambda a_: one(*a_), list(enumerate(srcs))))
    run([clangxx, *target, '-shared', '-fuse-ld=lld', '-s', '-Wl,--no-undefined', '-Wl,--exclude-libs,ALL',
         '-static-libstdc++', '-static-libgcc', '-Wl,--build-id=none', f'-Wl,--version-script={HERE / "exports.map"}',
         *objs, '-lvulkan', '-lpthread', '-ldl', '-lm', '-o', out])


# --check: the ELF file's dynamic symbols, read from its section headers (no tool, nothing loaded)
def elf_dynamic(path):
    d = Path(path).read_bytes()
    if d[:4] != b'\x7fELF' or d[4] != 2 or d[5] != 1:
        return None, 'not a 64-bit little-endian ELF file'
    if struct.unpack_from('<H', d, 18)[0] != 62:
        return None, 'not x86-64'
    shoff, = struct.unpack_from('<Q', d, 40)
    shentsize, shnum = struct.unpack_from('<HH', d, 58)
    secs = [struct.unpack_from('<IIQQQQIIQQ', d, shoff + i * shentsize) for i in range(shnum)]
    dynsym = next((s for s in secs if s[1] == 11), None)   # SHT_DYNSYM
    if not dynsym:
        return None, 'no dynamic symbols'
    strtab = secs[dynsym[6]]
    versym = next((s for s in secs if s[1] == 0x6fffffff), None)   # SHT_GNU_versym
    verneed = next((s for s in secs if s[1] == 0x6ffffffe), None)  # SHT_GNU_verneed
    def cstr(off):
        o = strtab[4] + off
        return d[o:d.index(b'\0', o)].decode('ascii', 'replace')
    need = {}   # version index -> name (GLIBC_2.x)
    if verneed:
        vstr = secs[verneed[6]]
        o = verneed[4]
        for _ in range(verneed[8] or 64):
            vn_version, vn_cnt, vn_file, vn_aux, vn_next = struct.unpack_from('<HHIII', d, o)
            a = o + vn_aux
            for _ in range(vn_cnt):
                vna_hash, vna_flags, vna_other, vna_name, vna_next = struct.unpack_from('<IHHII', d, a)
                so = vstr[4] + vna_name
                need[vna_other] = d[so:d.index(b'\0', so)].decode('ascii', 'replace')
                if not vna_next:
                    break
                a += vna_next
            if not vn_next:
                break
            o += vn_next
    defined, versions = [], set()
    n = dynsym[5] // 24
    for i in range(1, n):
        name, info, other, shndx, value, size = struct.unpack_from('<IBBHQQ', d, dynsym[4] + i * 24)
        if versym:
            v, = struct.unpack_from('<H', d, versym[4] + i * 2)
            if (v & 0x7fff) in need:
                versions.add(need[v & 0x7fff])
        if shndx and (info >> 4) in (1, 2):   # defined, GLOBAL or WEAK
            defined.append(cstr(name))
    return {'defined': sorted(defined), 'versions': sorted(versions)}, None


def problems(path):
    info, err = elf_dynamic(path)
    if err:
        return [err]
    bad = []
    if info['defined'] != EXPORTS:
        bad.append(f'exports {", ".join(info["defined"]) or "nothing"}, not exactly {", ".join(EXPORTS)}')
    for v in info['versions']:
        if v.startswith('GLIBC_') and v[6:].replace('.', '').isdigit():
            if tuple(int(x) for x in v[6:].split('.')) > GLIBC_MAX:
                bad.append(f'needs {v}, newer than glibc {".".join(map(str, GLIBC_MAX))}')
        elif v.startswith(('GLIBCXX_', 'CXXABI_', 'GCC_')):
            bad.append(f'needs {v}: libstdc++ or libgcc not linked in')
    return bad


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--toolchain', type=Path, help="the Linux release's llvm/ folder (bin/clang++)")
    ap.add_argument('--sysroot', type=Path, help="the whole Steam Runtime SDK sysroot (make_release_linux.py's "
                    "toolchain/release-work/sniper; default: the toolchain's sysroot/, which lacks most C++ headers)")
    ap.add_argument('--include', type=Path, help="the Linux release's runtime/deps/include (the Vulkan headers)")
    ap.add_argument('--cache', type=Path, default=ROOT / 'build' / 'ffx-cache')
    ap.add_argument('--out', type=Path, default=ROOT / 'build' / 'oot' / LIB)
    ap.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4)
    ap.add_argument('--glslang', help='glslangValidator to use (default: the one on PATH)')
    ap.add_argument('--check', type=Path, help='only check a built library')
    ap.add_argument('--keep', type=Path, help='work in this folder and keep it (default: a temporary one, removed)')
    a = ap.parse_args()
    if a.check:
        bad = problems(a.check)
        print('\n'.join(bad) if bad else f'{a.check}: ok')
        return 1 if bad else 0
    if not sys.platform.startswith('linux'):
        sys.exit('build_ffx_linux: runs on Linux (the Linux release is made in WSL)')
    if not a.toolchain or not a.include:
        sys.exit('build_ffx_linux: --toolchain and --include name the Linux release kit')
    clangxx, sysroot = a.toolchain / 'bin' / 'clang++', a.sysroot or a.toolchain / 'sysroot'
    for need in (clangxx, sysroot, a.include / 'vulkan' / 'vulkan.h', sysroot / 'usr' / 'include' / 'c++'):
        if not need.exists():
            sys.exit(f'build_ffx_linux: missing: {need}')
    cxx, cc = shutil.which('c++') or shutil.which('g++'), shutil.which('cc') or shutil.which('gcc')
    glslang = a.glslang or shutil.which('glslangValidator')
    for name, tool in (('a C++ compiler (c++)', cxx), ('a C compiler (cc)', cc), ('glslangValidator', glslang),
                       ('patch', shutil.which('patch'))):
        if not tool:
            sys.exit(f'build_ffx_linux: {name} is missing on this machine (Ubuntu: g++ glslang-tools patch)')
    zp = fetch_sdk(a.cache)
    work = a.keep.resolve() if a.keep else Path(tempfile.mkdtemp(prefix='ffx-linux-'))
    try:
        if a.keep and work.exists():
            shutil.rmtree(work)
        sdk = work / 'sdk'
        sdk.mkdir(parents=True)
        unpack(zp, sdk)
        for p in PATCHES:
            with open(HERE / 'patches' / p, 'rb') as f:
                r = subprocess.run(['patch', '-s', '-p1', '-d', str(sdk)], stdin=f, capture_output=True, text=True)
            if r.returncode:
                sys.exit(f'build_ffx_linux: {p} does not apply:\n{r.stdout[-2000:]}{r.stderr[-1000:]}')
        print('build_ffx_linux: the SDK is unpacked and patched; the shader compiler next', flush=True)
        sc = build_sc(sdk, work, cxx, cc, a.jobs)
        shaders = work / 'shaders'
        shaders.mkdir()
        jobs = permutation_jobs(sdk, shaders, sc, glslang)
        print(f'build_ffx_linux: {len(jobs)} shader permutation sets', flush=True)
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            list(ex.map(run, jobs))
        print(f'build_ffx_linux: {len(list(shaders.glob("*.h")))} shader headers; the library next', flush=True)
        a.out.parent.mkdir(parents=True, exist_ok=True)
        part = a.out.with_name(a.out.name + '.part')
        compile_lib(sdk, work, shaders, clangxx, sysroot, a.include, part, a.jobs)
        bad = problems(part)
        if bad:
            sys.exit('build_ffx_linux: the library is not usable: ' + '; '.join(bad))
        os.replace(part, a.out)
        lic = a.out.parent / 'ffx-linux-licenses'
        lic.mkdir(exist_ok=True)
        shutil.copy2(sdk / 'docs' / 'license.md', lic / 'FidelityFX-SDK-LICENSE.txt')
        shutil.copy2(HERE / 'LICENSE.xplane-fsr3', lic / 'xplane-fsr3-LICENSE.txt')
        record = {'library': LIB, 'sha256': sha256(a.out), 'size': a.out.stat().st_size,
                  'sdk': {'version': SDK_VERSION, 'url': SDK_URL, 'sha256': SDK_SHA256},
                  'glslang': run([glslang, '--version']).stdout.splitlines()[0].strip()}
        a.out.with_suffix('.json').write_text(json.dumps(record, indent=2) + '\n', encoding='utf-8')
        print(f'build_ffx_linux: {a.out} ({record["size"]} bytes, SHA-256 {record["sha256"][:16]}): FSR 3.1 frame '
              f'generation and upscaling, FidelityFX SDK {SDK_VERSION}')
    finally:
        if not a.keep:
            shutil.rmtree(work, ignore_errors=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
