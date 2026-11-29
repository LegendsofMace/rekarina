"""tools/pack_shader_cache.py on a fake shader cache: the pack layout gfx_shader.c reads (sorted index, bounds, data),
loose files folded in and deleted, a second run merging new loose files, a loose file winning over its packed copy,
malformed files skipped and --keep. No game files; stdlib only.

Run: python tests/pack_shader_cache_test.py
"""
import hashlib
import struct
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
import pack_shader_cache as psc  # noqa: E402

USE = struct.pack('<5I', 0x4d554b54, 1, 3, 0, 1)   # gfx_shader.c use_store


def name(seed):
    return hashlib.sha256(seed.encode()).hexdigest()


def read_pack(path):
    """{(kind, name hex): the file's bytes}, checking what gfx_shader.c pack_open checks; a compressed entry is
    given unpacked."""
    b = path.read_bytes()
    assert b[:8] == psc.MAGIC
    count = struct.unpack_from('<I', b, 8)[0]
    out, last = {}, None
    for i in range(count):
        nm, word, size, offset = struct.unpack_from('<32sIIQ', b, 16 + 48 * i)
        kind = word & 0xff
        assert word & ~(0xff | psc.ZSTD) == 0
        assert offset + size <= len(b) and offset >= 16 + 48 * count
        assert last is None or (last[0], last[1]) < (kind, nm), 'index not sorted by (kind, name)'
        last = (kind, nm)
        data = b[offset:offset + size]
        out[(kind, nm.hex())] = psc.zstandard.ZstdDecompressor().decompress(data) if word & psc.ZSTD else data
    return out


def stored_kind(path, kind, nm):
    """The kind word of one entry as the pack has it."""
    b = path.read_bytes()
    for i in range(struct.unpack_from('<I', b, 8)[0]):
        n, word, _size, _offset = struct.unpack_from('<32sIIQ', b, 16 + 48 * i)
        if n.hex() == nm and word & 0xff == kind:
            return word
    return None


class PackTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.cache = Path(self.tmp.name) / 'shader-cache'
        (self.cache / 'in').mkdir(parents=True)

    def tearDown(self):
        self.tmp.cleanup()

    def shader(self, seed, spv=b'\x03\x02\x23\x07spirv', res=b'{"x":1}'):
        k = name(seed)
        (self.cache / f'{k}.spv').write_bytes(spv + seed.encode())
        (self.cache / f'{k}.res.json').write_bytes(res)
        (self.cache / f'{name("use" + seed)}.use').write_bytes(USE)
        (self.cache / 'in').mkdir(exist_ok=True)   # in_store makes it again after a pack removed it
        (self.cache / 'in' / f'{name("in" + seed)}.in').write_bytes(b'TKSI' + seed.encode())
        return k

    def test_pack_holds_every_file_and_deletes_the_loose_ones(self):
        keys = [self.shader(str(i)) for i in range(50)]
        (self.cache / 'notes.txt').write_text('kept')
        (self.cache / f'{keys[0]}.code').write_bytes(b'kept too')
        n, new, skipped, _ = psc.pack(self.cache)
        self.assertEqual((n, new, skipped), (200, 200, 0))
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(got[(1, keys[3])], b'\x03\x02\x23\x07spirv3')
        self.assertEqual(got[(2, keys[3])], b'{"x":1}')
        self.assertEqual(got[(3, name('use3'))], USE)
        self.assertEqual(got[(4, name('in3'))], b'TKSI3')
        left = sorted(p.name for p in self.cache.iterdir())
        self.assertEqual(left, sorted([psc.PACK, 'notes.txt', f'{keys[0]}.code']))   # in/ removed when empty

    def sharded(self, seed):
        """A shader as the game writes it since 2.0: each loose file in the folder of its name's first byte."""
        k, u, i = name(seed), name('use' + seed), name('in' + seed)
        for folder, file, data in ((self.cache / k[:2], f'{k}.spv', b'\x03\x02\x23\x07spirv' + seed.encode()),
                                   (self.cache / k[:2], f'{k}.res.json', b'{"x":2}'),
                                   (self.cache / u[:2], f'{u}.use', USE),
                                   (self.cache / 'in' / i[:2], f'{i}.in', b'TKSI' + seed.encode())):
            folder.mkdir(parents=True, exist_ok=True)
            (folder / file).write_bytes(data)
        return k

    def test_the_folders_of_loose_files_and_the_one_folder_before_are_both_packed(self):
        """Loose files in the 256 folders (runtime/gfx_shader.c, section "loose files") and in the one folder of the
        versions before, a name in both: one entry each, every loose file removed, the emptied folders too; the
        launcher sees loose files in either place (installer/oot.py has_loose_shader_files)."""
        sys.path.insert(0, str(ROOT))
        from installer import oot
        self.assertFalse(oot.has_loose_shader_files(self.cache))
        new = [self.sharded(f's{i}') for i in range(40)]
        self.assertTrue(oot.has_loose_shader_files(self.cache))
        old = [self.shader(f'o{i}') for i in range(10)]
        twice = self.sharded('o3')   # also loose in the one folder: the folder's copy (newer) and the old one both go
        self.assertEqual(twice, old[3])
        n, removed, skipped, _ = psc.pack(self.cache)
        self.assertEqual((n, removed, skipped), (200, 204, 0))
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(got[(2, twice)], b'{"x":2}')   # its own folder's copy
        self.assertEqual(got[(1, new[5])], b'\x03\x02\x23\x07spirvs5')
        self.assertEqual(got[(2, new[5])], b'{"x":2}')
        self.assertEqual(got[(4, name('ins7'))], b'TKSIs7')
        self.assertEqual(got[(1, old[2])], b'\x03\x02\x23\x07spirvo2')
        self.assertEqual(sorted(p.name for p in self.cache.iterdir()), [psc.PACK])   # every folder emptied and removed
        self.assertFalse(oot.has_loose_shader_files(self.cache))
        self.sharded('later')   # a translation in play after the pack: found again
        self.assertTrue(oot.has_loose_shader_files(self.cache))

    def store(self, records, cut=0):
        """The game's store as runtime/gfx_shader.c store_put writes it: (kind, name hex, bytes, compress) records,
        each a 48-byte head and its stored bytes in shader-cache.added, an entry each in shader-cache.added.idx; cut:
        bytes chopped off the data's end (a run that ended inside a write)."""
        import zlib
        data, ix = bytearray(), bytearray(b'TKSAIDX1' + bytes(8))
        for kind, nm, raw, squeeze in records:
            word, body = kind, raw
            if squeeze:
                word, body = kind | psc.ZSTD, psc.zstandard.ZstdCompressor(level=3).compress(raw)
            nb = bytes.fromhex(nm)
            ix += struct.pack('<32sIIQ', nb, word, len(body), len(data))
            data += struct.pack('<II32sII', psc.STORE_MAGIC, word, nb, len(body), zlib.crc32(body)) + body
        (self.cache / psc.STORE).write_bytes(bytes(data[:len(data) - cut]))
        (self.cache / psc.STORE_IDX).write_bytes(bytes(ix))

    def test_the_games_store_is_folded_in_and_removed(self):
        """The store (runtime/gfx_shader.c, section "the store"): its records go into the pack (a compressed one as it
        is), a later record of a name wins, a damaged one and one a crash cut short are left out, a loose file wins over
        a stored one; the store's two files are deleted, and the launcher sees a store as something to fold in."""
        sys.path.insert(0, str(ROOT))
        from installer import oot
        old = self.shader('packed')
        psc.pack(self.cache)
        big = b'\x03\x02\x23\x07' + bytes(4000)
        bad, cut, loose = name('bad'), name('cut'), self.shader('loose')
        self.store([(1, name('s1'), big, True), (2, name('s1'), b'{"s":1}', False), (3, name('u1'), USE, False),
                    (4, name('i1'), b'TKSIstored', False), (2, name('s1'), b'{"s":2}', False),   # the later one wins
                    (2, old, b'{"newer":1}', False), (2, loose, b'{"stored":1}', False),
                    (1, bad, b'\x03\x02\x23\x07bad', False), (1, cut, big, False)], cut=10)
        raw = bytearray((self.cache / psc.STORE).read_bytes())
        raw[raw.index(b'\x03\x02\x23\x07bad') + 5] ^= 1   # the record of bad no longer matches its CRC
        (self.cache / psc.STORE).write_bytes(bytes(raw))
        n, new, skipped, _ = psc.pack(self.cache)
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(got[(1, name('s1'))], big)
        self.assertEqual(stored_kind(self.cache / psc.PACK, 1, name('s1')) & psc.ZSTD, psc.ZSTD)
        self.assertEqual(got[(2, name('s1'))], b'{"s":2}')
        self.assertEqual(got[(3, name('u1'))], USE)
        self.assertEqual(got[(4, name('i1'))], b'TKSIstored')
        self.assertEqual(got[(2, old)], b'{"newer":1}')    # the store over the pack
        self.assertEqual(got[(2, loose)], b'{"x":1}')      # a loose file over the store
        self.assertNotIn((1, bad), got)
        self.assertNotIn((1, cut), got)
        self.assertEqual(new, 4 + 5)                        # the loose shader's four files, five stored entries won
        self.assertFalse((self.cache / psc.STORE).exists() or (self.cache / psc.STORE_IDX).exists())
        self.assertFalse(oot.has_loose_shader_files(self.cache))
        self.store([(4, name('later'), b'TKSIlater', False)])   # a translation in play after the pack
        self.assertTrue(oot.has_loose_shader_files(self.cache))

    def test_it_counts_its_files_for_the_setups_time_left(self):
        """The "N of M files" lines (Say), which installer/oot.py pack_counter turns into the counter of the phase
        'pack': the files packed, then the loose ones removed, the last line at the total."""
        import contextlib
        import io
        sys.path.insert(0, str(ROOT))
        from installer import oot
        for i in range(300):
            self.shader(str(i))
        saved, psc.SAY_EVERY = psc.SAY_EVERY, 0.0   # a line for every batch
        out = io.StringIO()
        try:
            with contextlib.redirect_stdout(out):
                psc.pack(self.cache)
        finally:
            psc.SAY_EVERY = saved
        seen = []
        rep = type('Rep', (), {'progress': lambda self, *a: seen.append(a)})()
        parse = oot.pack_counter(rep, 'oot_prepare')
        for line in out.getvalue().splitlines():
            parse(line)
        self.assertEqual(seen[-1], ('oot_prepare', 'pack', 2400, 2400, 'files'))   # 1,200 packed and 1,200 removed
        counts = [s[2] for s in seen]
        self.assertEqual(counts, sorted(counts))
        self.assertGreater(len(counts), 3)

    def test_second_run_merges_new_loose_files_and_loose_wins(self):
        a = self.shader('a')
        psc.pack(self.cache)
        b = self.shader('b')
        (self.cache / f'{a}.res.json').write_bytes(b'{"newer":1}')
        n, new, _, _ = psc.pack(self.cache)
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(n, 8)
        self.assertEqual(new, 5)
        self.assertEqual(got[(2, a)], b'{"newer":1}')
        self.assertEqual(got[(1, b)], b'\x03\x02\x23\x07spirvb')

    def test_malformed_files_are_skipped_or_replaced_by_the_packed_copy(self):
        a = self.shader('a')
        psc.pack(self.cache)
        (self.cache / f'{name("usea")}.use').write_bytes(b'short')   # bad loose copy: the packed one stays
        (self.cache / f'{name("bad")}.use').write_bytes(b'short')    # bad and nowhere else: skipped
        (self.cache / f'{name("empty")}.spv').write_bytes(b'')
        n, _, skipped, _ = psc.pack(self.cache)
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(got[(3, name('usea'))], USE)
        self.assertNotIn((3, name('bad')), got)
        self.assertEqual((n, skipped), (4, 2))
        self.assertTrue((self.cache / f'{name("bad")}.use').exists())   # never deleted unless packed

    def test_keep_leaves_the_loose_files(self):
        k = self.shader('a')
        psc.pack(self.cache, keep=True)
        self.assertTrue((self.cache / f'{k}.spv').exists())
        self.assertEqual(len(read_pack(self.cache / psc.PACK)), 4)

    def test_a_broken_pack_is_rebuilt_from_the_loose_files(self):
        self.shader('a')
        (self.cache / psc.PACK).write_bytes(b'garbage')
        n, _, _, _ = psc.pack(self.cache)
        self.assertEqual(n, 4)

    def test_a_large_shader_is_stored_compressed_and_a_small_file_as_it_is(self):
        big = b'#' + bytes(range(64)) * 400          # 25 KiB that compress well
        k = self.shader('big', spv=big)
        _, _, _, size = psc.pack(self.cache)
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(got[(1, k)], big + b'big')
        self.assertEqual(stored_kind(self.cache / psc.PACK, 1, k), 1 | psc.ZSTD)
        self.assertEqual(stored_kind(self.cache / psc.PACK, 2, k), 2)        # 7 bytes: as it is
        self.assertEqual(stored_kind(self.cache / psc.PACK, 3, name('usebig')), 3)
        self.assertLess(size, len(big) // 4)

    def test_a_pack_of_the_layout_before_is_written_anew_compressed(self):
        big = b'#' + bytes(range(64)) * 400
        files = {(1, name('old')): big, (2, name('old')): b'{"x":1}', (3, name('useold')): USE}
        keys = sorted((kind, bytes.fromhex(nm)) for kind, nm in files)
        offset, index, data = 16 + 48 * len(keys), [], b''
        for kind, nm in keys:
            d = files[(kind, nm.hex())]
            index.append(struct.pack('<32sIIQ', nm, kind, len(d), offset + len(data)))
            data += d
        (self.cache / psc.PACK).write_bytes(psc.MAGIC_PLAIN + struct.pack('<II', len(keys), 0) + b''.join(index) + data)
        n, new, skipped, size = psc.pack(self.cache)                           # no loose file: converted all the same
        self.assertEqual((n, new, skipped), (3, 0, 0))
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(got[(1, name('old'))], big)
        self.assertEqual(got[(3, name('useold'))], USE)
        self.assertLess(size, len(big) // 4)
        self.assertEqual(psc.pack(self.cache)[:3], (3, 0, 0))                  # and left alone the next time

    def other_pack(self, *seeds):
        """A pack of those shaders made elsewhere (the game folder's), the cache left without a pack."""
        for s in seeds:
            self.shader(s, spv=b'#' + bytes(range(64)) * 400 if s == 'big' else b'\x03\x02\x23\x07spirv')
        psc.pack(self.cache)
        other = Path(self.tmp.name) / 'folder' / 'shader-cache' / psc.PACK
        other.parent.mkdir(parents=True, exist_ok=True)
        (self.cache / psc.PACK).replace(other)
        return other

    def test_merge_adds_what_only_the_other_pack_holds(self):
        """installer/oot.py seed_from_folder and tools/package_oot.py keep_pack_entries: the union of two packs made
        under one translator, this pack's entry winning, the other's bytes copied as they are stored."""
        other = self.other_pack('big', 'b')
        big = name('big')
        self.shader('b', res=b'{"mine":1}')
        c = self.shader('c')
        psc.pack(self.cache)
        total, added = psc.merge(self.cache / psc.PACK, other)
        self.assertEqual((total, added), (12, 4))                               # the big shader's four files
        got = read_pack(self.cache / psc.PACK)                                   # (checks the order and the bounds)
        self.assertEqual(got[(1, big)], b'#' + bytes(range(64)) * 400 + b'big')
        self.assertEqual(stored_kind(self.cache / psc.PACK, 1, big), 1 | psc.ZSTD)
        self.assertEqual(got[(2, name('b'))], b'{"mine":1}')
        self.assertEqual(got[(1, c)], b'\x03\x02\x23\x07spirvc')
        self.assertEqual(psc.merge(self.cache / psc.PACK, other), (12, 0))      # nothing new: not written again
        self.assertEqual(psc.merge(self.cache / psc.PACK, Path(self.tmp.name) / 'none'), (0, 0))
        self.assertEqual(len(read_pack(other)), 8)                               # the other pack is not touched
        self.assertFalse(any(p.name.endswith('.tmp') for p in self.cache.iterdir()))

    def test_merge_from_on_the_command_line(self):
        """--merge-from into a cache without a pack copies it, then the loose files are folded in."""
        import contextlib
        import io
        from unittest import mock
        other = self.other_pack('a')
        self.shader('b')
        with mock.patch.object(sys, 'argv', ['pack_shader_cache.py', str(self.cache), '--merge-from', str(other)]), \
                contextlib.redirect_stdout(io.StringIO()):
            psc.main()
        got = read_pack(self.cache / psc.PACK)
        self.assertEqual(len(got), 8)
        self.assertIn((1, name('a')), got)
        self.assertTrue(other.is_file())

    def test_the_package_keeps_the_folder_entries_under_the_same_translator(self):
        """tools/package_oot.py keep_pack_entries: the build's pack takes in what only the game folder's holds when both
        were made under this translator; under another one, or a folder without an identity, it does not."""
        import contextlib
        import io
        import package_oot
        other = self.other_pack('a', 'b')
        self.shader('b')
        psc.pack(self.cache)
        xid = Path(self.tmp.name) / 'rekarina_xlate.id'
        xid.write_bytes(b'identity-1')
        with contextlib.redirect_stdout(io.StringIO()):
            for folder_id in (b'identity-0', None):
                package_oot.keep_pack_entries(self.cache, other.parent, folder_id, xid)
                self.assertEqual(len(read_pack(self.cache / psc.PACK)), 4)
            package_oot.keep_pack_entries(self.cache, other.parent, b'identity-1', xid)
        self.assertEqual(len(read_pack(self.cache / psc.PACK)), 8)


if __name__ == '__main__':
    unittest.main()
