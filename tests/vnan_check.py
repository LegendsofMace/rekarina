"""Build and run tests/vnan_check.c: runtime/simd_fp.h vnan against the lane-by-lane NaN rule.

Usage: vnan_check.py
"""
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests' / 'diff'))
from common import MSYS_BIN, compiler  # noqa: E402


def main():
    work = ROOT / 'build' / 'test' / 'vnan'
    work.mkdir(parents=True, exist_ok=True)
    exe = work / ('vnan_check.exe' if os.name == 'nt' else 'vnan_check')
    env = dict(os.environ)
    if os.name == 'nt' and MSYS_BIN.exists():
        env['PATH'] = str(MSYS_BIN) + os.pathsep + env.get('PATH', '')
    for opt in (['-O1'], ['-O2', '-march=x86-64-v3'], ['-O2', '-march=x86-64-v2']):
        subprocess.check_call([compiler(), *opt, '-fno-strict-aliasing', '-I', str(ROOT / 'runtime'),
                               str(ROOT / 'tests' / 'vnan_check.c'), '-o', str(exe)], env=env)
        print(' '.join(opt), end=': ', flush=True)
        if subprocess.run([str(exe)], env=env).returncode:
            return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
