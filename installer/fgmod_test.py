"""Tests of installer/fgmod.py on a stand-in package (the real one is a 21 MB download): install, status, a foreign
version.dll, a damaged file, and removal that leaves the player's own files.

    python -m unittest installer.fgmod_test
"""
import hashlib
import shutil
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

from . import fgmod, net


class FgModTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.dest = self.tmp / 'game'
        self.dest.mkdir()
        contents = {'version.dll': b'proxy', 'dlssg_sm86.ini': b'[General]\nEnabled=1\n',
                    'dlssg_sm86/kernels/fg_kernels.dll': b'kernels' * 100, 'NOTICES.txt': b'notices'}
        self.parts = tuple(fgmod.Part(p if p != 'NOTICES.txt' else 'dlssg_sm86/NOTICES.txt', len(b),
                                      hashlib.sha256(b).hexdigest()) for p, b in contents.items())
        self.zip = self.tmp / 'pkg.zip'
        with zipfile.ZipFile(self.zip, 'w') as z:
            for p, b in contents.items():
                z.writestr(p, b)
        data = self.zip.read_bytes()
        self.patches = [mock.patch.object(fgmod, 'PARTS', self.parts),
                        mock.patch.object(fgmod, 'MEMBER', {'dlssg_sm86/NOTICES.txt': 'NOTICES.txt'}),
                        mock.patch.object(fgmod, 'ARCHIVE_SIZE', len(data)),
                        mock.patch.object(fgmod, 'ARCHIVE_SHA256', hashlib.sha256(data).hexdigest()),
                        mock.patch.object(fgmod, 'URL', 'https://example.invalid/pkg.zip'),
                        mock.patch.object(net, 'fetch_file', self.fetch)]
        for p in self.patches:
            p.start()

    def tearDown(self):
        for p in self.patches:
            p.stop()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def fetch(self, url, path, size=None, sha256=None, **_kw):
        b = self.zip.read_bytes()
        if size is not None and len(b) != size or sha256 and hashlib.sha256(b).hexdigest() != sha256:
            raise net.DownloadError('size or digest')
        Path(path).write_bytes(b)
        return hashlib.sha256(b).hexdigest()

    def test_install_status_remove(self):
        self.assertEqual(fgmod.status(self.dest), 'none')
        written = fgmod.install(self.dest, self.tmp / 'temp')
        self.assertEqual(sorted(written), sorted(p.path for p in self.parts))
        self.assertEqual(fgmod.status(self.dest), 'installed')
        (self.dest / 'dlssg_sm86' / 'player.log').write_text('the mod wrote this')
        gone = fgmod.remove(self.dest)
        self.assertEqual(sorted(gone), sorted(p.path for p in self.parts))
        self.assertFalse((self.dest / 'version.dll').exists())
        self.assertTrue((self.dest / 'dlssg_sm86' / 'player.log').is_file())   # not the mod's: stays with its folder
        self.assertFalse((self.dest / 'dlssg_sm86' / 'kernels').exists())      # emptied: gone
        self.assertEqual(fgmod.status(self.dest), 'none')

    def test_foreign_proxy_is_never_overwritten(self):
        (self.dest / 'version.dll').write_bytes(b'another mod')
        self.assertEqual(fgmod.status(self.dest), 'foreign')
        with self.assertRaises(fgmod.ModError) as e:
            fgmod.install(self.dest, self.tmp / 'temp')
        self.assertEqual(e.exception.id, 'foreign')
        self.assertEqual((self.dest / 'version.dll').read_bytes(), b'another mod')

    def test_a_changed_part_is_reported_and_kept_on_remove(self):
        fgmod.install(self.dest, self.tmp / 'temp')
        (self.dest / 'dlssg_sm86.ini').write_text('[General]\nEnabled=0\n')   # the player's own edit
        self.assertEqual(fgmod.status(self.dest, deep=True), 'changed')
        fgmod.remove(self.dest)
        self.assertTrue((self.dest / 'dlssg_sm86.ini').is_file())

    def test_a_damaged_package_stops_before_anything_counts_as_installed(self):
        bad = self.parts[:2] + (fgmod.Part(self.parts[2].path, self.parts[2].size, '0' * 64),) + self.parts[3:]
        with mock.patch.object(fgmod, 'PARTS', bad):
            with self.assertRaises(fgmod.ModError) as e:
                fgmod.install(self.dest, self.tmp / 'temp')
        self.assertEqual(e.exception.id, 'bad')
        self.assertFalse((self.dest / fgmod.RECORD).exists())
        self.assertFalse((self.dest / 'version.dll').exists())   # nothing written before the bad part was found

    def test_offered_only_on_rtx_20_and_30_under_windows(self):
        from .components import Gpu
        self.assertTrue(fgmod.offered(Gpu('NVIDIA GeForce RTX 3080', 'nvidia', 10 << 30), windows=True))
        self.assertTrue(fgmod.offered(Gpu('NVIDIA GeForce RTX 2070', 'nvidia', 8 << 30), windows=True))
        self.assertFalse(fgmod.offered(Gpu('NVIDIA GeForce RTX 4070', 'nvidia', 12 << 30), windows=True))
        self.assertFalse(fgmod.offered(Gpu('NVIDIA GeForce RTX 3080', 'nvidia', 10 << 30), windows=False))
        self.assertFalse(fgmod.offered(Gpu('AMD Radeon RX 6800', 'amd', 16 << 30), windows=True))
        self.assertFalse(fgmod.offered(None, windows=True))


if __name__ == '__main__':
    unittest.main()
