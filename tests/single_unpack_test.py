"""The one-file Rekarina.exe (installer/launcher/rekarina_single.c) unpacks its zip by itself, and where that fails with
Windows' tar.exe: a stub compiled here, a zip of test files behind it (deflated at several levels, stored, empty, a
Cyrillic name, a path longer than 260 characters), run with --unpack-only --home <scratch> (no window, nothing outside
the scratch folder).

    python tests/single_unpack_test.py

Under RecompLauncher (RECOMPLAUNCHER=1, RECOMPLAUNCHER_DATA): its setup step (-c <code> {install} <options>) unpacks
into {data}\\setup\\<version> and runs that folder's python with the same arguments, the folder in place of {install},
its output and exit code passed on; Play without the step offers {data}\\game and asks nothing. An echo program
compiled here stands in for python.exe and Rekarina-Launcher.exe.

Needs a clang for Windows: REKARINA_CLANG, the setup folder's own llvm\\bin\\clang.exe, or one on PATH; skipped
without one.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VERSION = '9.9.9-test'
SYSTEM32 = Path(os.environ.get('SystemRoot', r'C:\Windows')) / 'System32'
# python.exe's and Rekarina-Launcher.exe's stand-in: its arguments one a line (UTF-8) to ECHO_OUT or its output, and
# exit code 3 with a reason on its error output when one of them is --fail. A windows program, so no console comes up.
ECHO = r'''
#include <windows.h>
#include <shellapi.h>
#include <wchar.h>
int WINAPI wWinMain(HINSTANCE a, HINSTANCE b, wchar_t *c, int d) {
    int argc = 0, failed = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc), path[1024];
    HANDLE out = GetEnvironmentVariableW(L"ECHO_OUT", path, 1024)
        ? CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL) : GetStdHandle(STD_OUTPUT_HANDLE);
    static char u[32768];
    for (int i = 0; i < argc; i++) {
        int n = WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, u, sizeof u - 1, NULL, NULL);
        u[n - 1] = '\n';
        DWORD put;
        WriteFile(out, u, (DWORD)n, &put, NULL);
        if (!wcscmp(argv[i], L"--fail")) failed = 1;
    }
    CloseHandle(out);
    if (failed) {
        DWORD put;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), "the reason\n", 11, &put, NULL);
        return 3;
    }
    return 0;
}
'''


def find_clang():
    for c in (os.environ.get('REKARINA_CLANG'), ROOT / 'llvm' / 'bin' / 'clang.exe', shutil.which('clang')):
        if c and Path(c).is_file():
            return str(c)
    return None


def long_name(p):
    """A path Python can open past 260 characters."""
    return '\\\\?\\' + str(Path(p).resolve())


@unittest.skipUnless(sys.platform == 'win32', 'the one-file program is for Windows')
class SingleUnpackTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        clang = find_clang()
        if not clang:
            raise unittest.SkipTest('no clang (REKARINA_CLANG)')
        cls.tmp = Path(tempfile.mkdtemp(prefix='rk-single-'))
        stub = cls.tmp / 'stub.exe'
        subprocess.run([clang, '-O2', '-mwindows', '-municode', str(ROOT / 'installer' / 'launcher' / 'rekarina_single.c'),
                        '-lole32', '-luuid', '-lshell32', '-o', str(stub)], check=True)
        cls.program = stub.read_bytes()
        text = b''.join(p.read_bytes() for p in sorted((ROOT / 'installer').glob('*.py')))
        cls.files = {
            'Rekarina-Launcher.exe': b'MZ' + os.urandom(3000),
            'installer/all.py': text,                                   # text: dynamic codes, long matches
            'bin/stub.exe': cls.program,                                # a program's bytes
            'data/random.bin': os.urandom(300_000),                     # what deflate stores as it is
            'data/zeros.bin': bytes(5_000_000),                         # one byte copied over itself
            'data/small.txt': b'hi',                                    # the fixed codes
            'data/empty.txt': b'',
            'data/stored.bin': os.urandom(1000) + text[:20000],
            'Папка/файл.txt': 'не только ASCII'.encode('utf-8'),        # a name Windows' tar.exe refuses
            'deep/' + '/'.join(['d' * 50] * 5) + '/long.txt': b'a path longer than 260 characters\n' * 10,
        }
        cls.exe, cls.infos = cls.make('Rekarina.exe', cls.files)
        cls.ascii_files = {k: v for k, v in cls.files.items() if k.isascii()}
        cls.ascii_exe, _ = cls.make('Rekarina-ascii.exe', cls.ascii_files)
        (cls.tmp / 'echo.c').write_text(ECHO)
        subprocess.run([clang, '-O2', '-mwindows', '-municode', str(cls.tmp / 'echo.c'), '-lshell32', '-o',
                        str(cls.tmp / 'echo.exe')], check=True)
        echo = (cls.tmp / 'echo.exe').read_bytes()
        cls.rl_exe, _ = cls.make('Rekarina-rl.exe', {'Rekarina-Launcher.exe': echo, 'python/python.exe': echo,
                                                     'installer/oot.py': b'# stand-in\n', 'VERSION': VERSION.encode() + b'\n'})
        cls.n = 0

    @classmethod
    def make(cls, name, files):
        payload = cls.tmp / (name + '.zip')
        with zipfile.ZipFile(payload, 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as z:
            for i, (member, data) in enumerate(files.items()):
                if member == 'data/stored.bin':
                    z.writestr(member, data, compress_type=zipfile.ZIP_STORED)
                else:
                    z.writestr(member, data, compresslevel=(1, 6, 9)[i % 3])
            infos = {i.filename: i for i in z.infolist()}
        zip_bytes = payload.read_bytes()
        exe = cls.tmp / name
        exe.write_bytes(cls.program + zip_bytes + b'RKSFX001' + len(cls.program).to_bytes(8, 'little') +
                        len(zip_bytes).to_bytes(8, 'little') + VERSION.encode().ljust(32, b'\0'))
        return exe, infos

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def run_exe(self, exe=None, tar=None, builtin=True):
        type(self).n += 1
        home = self.tmp / f'home{self.n}'
        env = dict(os.environ)
        env.pop('REKARINA_UNPACK_TAR', None)
        env.pop('REKARINA_UNPACK_BUILTIN', None)
        if tar is not None:
            env['REKARINA_UNPACK_TAR'] = str(tar)
        if not builtin:
            env['REKARINA_UNPACK_BUILTIN'] = 'off'
        t0 = time.monotonic()
        p = subprocess.run([str(exe or self.exe), '--unpack-only', '--home', str(home)], env=env, timeout=300)
        folder = home / 'setup' / VERSION
        log = (folder / 'unpack.log').read_text(encoding='utf-8') if (folder / 'unpack.log').is_file() else ''
        print(f'\n  ({time.monotonic() - t0:.1f} s) ' + log.strip().replace('\n', '\n  '))
        mark = folder / 'unpacked.txt'
        return p.returncode, folder, log, mark.read_text(encoding='utf-8').strip() if mark.is_file() else None

    def check_files(self, folder, files):
        for name, data in files.items():
            path = long_name(folder / name.replace('/', '\\'))
            with open(path, 'rb') as f:
                self.assertEqual(f.read(), data, name)
            y, mo, d, h, mi, s = self.infos[name].date_time    # the zip's time, local
            self.assertLess(abs(os.stat(path).st_mtime - time.mktime((y, mo, d, h, mi, s, 0, 0, -1))), 3, name)

    def test_builtin_first(self):
        code, folder, log, mark = self.run_exe()
        self.assertEqual(code, 0, log)
        self.check_files(folder, self.files)
        self.assertEqual(mark, 'the built-in unpacker')
        self.assertIn(f'the built-in unpacker: {len(self.files)} files', log)
        self.assertNotIn('tar.exe', log)

    def test_tar_takes_over(self):
        if not (SYSTEM32 / 'tar.exe').is_file():
            self.skipTest('no tar.exe in this Windows')
        code, folder, log, mark = self.run_exe(self.ascii_exe, builtin=False)
        self.assertEqual(code, 0, log)
        self.check_files(folder, self.ascii_files)
        self.assertIn('tar.exe: done', log)
        self.assertEqual(mark, 'tar.exe (the built-in unpacker: not tried (REKARINA_UNPACK_BUILTIN=off))')

    def test_both_fail(self):
        code, folder, log, mark = self.run_exe(tar=self.tmp / 'missing' / 'tar.exe', builtin=False)
        self.assertEqual(code, 1)
        self.assertIsNone(mark)
        self.assertIn('the built-in unpacker failed: not tried', log)
        self.assertIn('missing\\tar.exe is not there', log)
        code, folder, log, mark = self.run_exe(tar=SYSTEM32 / 'where.exe', builtin=False)   # exits 2 on tar's options
        self.assertEqual(code, 1)
        self.assertIn('where.exe ended with code 2', log)

    def damaged(self, name):
        """A copy of the program with one byte of name's packed data changed."""
        info = self.infos[name]
        data = bytearray(self.exe.read_bytes())
        local = len(self.program) + info.header_offset
        at = local + 30 + int.from_bytes(data[local + 26:local + 28], 'little') + int.from_bytes(data[local + 28:local + 30], 'little')
        data[at + info.compress_size // 2] ^= 0x5A
        exe = self.tmp / f'damaged{self.n}.exe'
        exe.write_bytes(bytes(data))
        return exe

    def test_damaged_stored(self):
        code, folder, log, mark = self.run_exe(self.damaged('data/stored.bin'), tar='off')
        self.assertEqual(code, 1)
        self.assertIn('data\\stored.bin: its CRC-32 differs', log)
        self.assertIsNone(mark)

    def rl_env(self, base):
        """RecompLauncher's environment, with a local application data folder of the test's own."""
        env = dict(os.environ, RECOMPLAUNCHER='1', RECOMPLAUNCHER_DATA=str(base / 'recompdata'),
                   LOCALAPPDATA=str(base / 'local'))
        for name in ('REKARINA_UNPACK_TAR', 'REKARINA_UNPACK_BUILTIN', 'ECHO_OUT'):
            env.pop(name, None)
        (base / 'local').mkdir(parents=True, exist_ok=True)
        return env

    def test_recomplauncher_setup_step(self):
        type(self).n += 1
        base = self.tmp / f'rl{self.n}'
        data = base / 'recompdata'
        folder = data / 'setup'                  # one folder for every release, so a build meets the same paths
        (folder / 'sub').mkdir(parents=True)     # an older release's files there
        (folder / 'unpacked.txt').write_text('the built-in unpacker\n')
        (folder / 'VERSION').write_text('1.0.0\n')
        (folder / 'sub' / 'file.bin').write_bytes(b'x' * 1000)
        (folder / 'gone.txt').write_text('a file the new release does not have\n')
        (folder / 'temp').mkdir()
        (folder / 'temp' / 'work.bin').write_bytes(b'a build\'s working file')
        code = "import runpy, sys; print(\"a quote\"); sys.path.insert(0, sys.argv.pop(1))"
        rest = ['--game=D:\\a b\\x "q".nup', '--dest', str(data) + '/game', 'tail\\', 'Ünïcode ✓', '', '--vendor-library',
                'none']
        p = subprocess.run([str(self.rl_exe), '-c', code, str(base) + '\\', *rest], env=self.rl_env(base),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300)
        lines = p.stdout.decode('utf-8').split('\n')
        self.assertEqual(p.returncode, 0, lines)
        self.assertEqual(lines[0], "progress 0 Unpacking Rekarina's files")
        self.assertEqual(Path(lines[1]).resolve(), (folder / 'python' / 'python.exe').resolve())
        self.assertEqual(lines[2:-1], ['-c', code, str(folder), *rest])   # the folder in place of {install}
        self.assertEqual(lines[-1], '')
        self.assertEqual((folder / 'VERSION').read_text(), VERSION + '\n')
        self.assertTrue((folder / 'unpacked.txt').is_file())
        self.assertFalse((folder / 'sub').exists() or (folder / 'gone.txt').exists(), 'the older release\'s files stay')
        self.assertEqual((folder / 'temp' / 'work.bin').read_bytes(), b'a build\'s working file')
        self.assertEqual(list((base / 'local').iterdir()), [], 'nothing written outside RecompLauncher\'s folder')
        log = (folder / 'unpack.log').read_text(encoding='utf-8')
        self.assertIn("another version's files in the folder", log)
        self.assertIn("RecompLauncher's setup step ended with code 0", log)

        # the same release again: nothing unpacked; a step that fails passes on its exit code and its last words
        (folder / 'mine.txt').write_text('stays\n')
        p = subprocess.run([str(self.rl_exe), '-c', code, str(base), '--fail'], env=self.rl_env(base),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300)
        out = p.stdout.decode('utf-8')
        self.assertEqual(p.returncode, 3, out)
        self.assertTrue(out.rstrip().endswith('the reason'), out)
        self.assertTrue((folder / 'mine.txt').is_file())

        # Play without the step: no question, and the launcher is offered {data}\game
        env = self.rl_env(base)
        env['ECHO_OUT'] = str(base / 'launcher-args.txt')
        p = subprocess.run([str(self.rl_exe)], env=env, timeout=300)
        self.assertEqual(p.returncode, 0)
        deadline = time.monotonic() + 30
        got = []
        while time.monotonic() < deadline:
            path = base / 'launcher-args.txt'
            got = path.read_text(encoding='utf-8').split('\n') if path.is_file() else []
            if '--dest' in got:
                break
            time.sleep(0.2)
        self.assertEqual(got[1:3], ['--dest', str(data / 'game')], got)
        self.assertEqual(list((base / 'local').iterdir()), [])

    def test_damaged_deflated(self):
        """Windows' tar.exe, where there is one, does not take a damaged zip either."""
        code, folder, log, mark = self.run_exe(self.damaged('installer/all.py'))
        self.assertEqual(code, 1)
        self.assertRegex(log, r'installer\\all\.py: (its packed data is damaged|its CRC-32 differs)')
        self.assertIsNone(mark)


if __name__ == '__main__':
    unittest.main()
