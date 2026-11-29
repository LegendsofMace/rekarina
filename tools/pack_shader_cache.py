"""Fold what the game translated into <cache>/shader-cache.pack, and delete it where it was.

Each translated shader is four files of the cache (runtime/gfx_shader.c): its .spv, .res.json, .use and in/*.in. Since
2.0 the game appends them to one file, the store (shader-cache.added and its .idx, section "the store"), as Longshot and
ReLink keep theirs; versions before wrote them as loose files, about 250,000 after an install (slow to copy, back up,
scan and sync, and each one a slow file operation under Wine and Proton): <key>.spv, <key>.res.json, <name>.use and
in/<input id>.in, in the cache itself or (2.0 before the store, and a second copy of the game on a folder whose store
the first holds) in one folder per first byte of the name, <k>/ and in/<k>/. All of them are read.
rekarina.exe reads the pack first, then the store, then the loose files, and keeps adding new translations, so this
tool can run again at any time the game is closed: it merges the existing pack with the store and the loose files (a
loose file wins over a stored one, both over a packed one of the same name), writes the pack anew and deletes the
store and the loose files. The installer runs it after preparing the shaders.

Layout, little-endian (gfx_shader.c, section "cache pack"): b'TKSPACK2', u32 count, u32 0, then count entries of 48
bytes sorted by (kind, name): name (the 32 bytes the file name's 64 hex digits spell), u32 kind (low byte: 1 .spv,
2 .res.json, 3 .use, 4 in/*.in; bit 8: the data is one zstd frame of the file), u32 size as stored, u64 offset; then
the data. The translated shaders are 6 of the 7 GiB of an install's cache and compress to about a sixth, so the pack
is written, copied into the game folder and read at a start as about 1.2 GiB instead of 7. A pack of the layout
before (b'TKSPACK1': the same without the compression) is read and written anew in this one.

    python tools\\pack_shader_cache.py <install folder>\\shader-cache [--keep] [--merge-from <another pack>]

--merge-from first adds the entries of another pack made under the same translator that this cache lacks (a union):
a setup that prepares the shaders again keeps what the game folder's pack held.

--keep leaves the loose files in place. Close the game first: a running rekarina.exe has read the old pack's index.
"""
import argparse
import os
import re
import shutil
import struct
import sys
import threading
import time
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

try:
    import zstandard
except ImportError:   # the release's Python 3.14: its own compression.zstd behind the package's name (tools/py314)
    sys.path.insert(0, str(Path(__file__).resolve().parent / 'py314'))
    import zstandard

MAGIC, MAGIC_PLAIN = b'TKSPACK2', b'TKSPACK1'
PACK = 'shader-cache.pack'
KINDS = {'.spv': 1, '.res.json': 2, '.use': 3, '.in': 4}
NAME = re.compile(r'([0-9a-f]{64})(\.spv|\.res\.json|\.use|\.in)')
SHARD = re.compile(r'[0-9a-f]{2}')   # a folder of loose files: the first byte of their names
STORE, STORE_IDX = 'shader-cache.added', 'shader-cache.added.idx'   # the game's store (gfx_shader.c "the store")
STORE_MAGIC = 0x41534b54   # "TKSA", a record's head
USE_SIZE = 20     # gfx_shader.c use_store: magic, version, three masks
ZSTD = 0x100      # in an entry's kind: the data is a zstd frame
LEVEL = 3         # 400 MB/s a thread; level 19 gains a tenth for forty times the time
SMALL = 256       # a file under this many bytes is stored as it is
BATCH = 512       # files read and compressed at a time, on THREADS threads
THREADS = max(1, min(8, (os.cpu_count() or 2) - 1))
SAY_EVERY = 2.0   # seconds between the "N of M files" lines the setup's time left follows (installer/oot.py PACK_FILES)


class Say:
    """The count of files done, every SAY_EVERY seconds: the files packed, then the loose ones removed (on a hard disk
    each is minutes for an install's 250,000)."""

    def __init__(self, total):
        self.total, self.at = total, time.monotonic()

    def __call__(self, done, last=False):
        if last or time.monotonic() - self.at >= SAY_EVERY:
            self.at = time.monotonic()
            print(f'pack_shader_cache: {done} of {self.total} files', flush=True)


def loose_folders(cache):
    """(folder, kinds it holds) of every place the game writes loose files: one folder per first byte of the name
    (<cache>/<2 hex digits>, in/<2 hex digits>; runtime/gfx_shader.c, section "loose files"), each set before the
    one folder of the versions before (<cache>, in/): a name loose in both is taken from its own folder, and a folder
    comes before the one that holds it."""
    out = []
    for top, kinds in ((cache, (1, 2, 3)), (cache / 'in', (4,))):
        if not top.is_dir():
            continue
        with os.scandir(top) as it:
            out += sorted((Path(e.path), kinds) for e in it if SHARD.fullmatch(e.name) and e.is_dir())
        out.append((top, kinds))
    return out


def loose_files(cache):
    """{(kind, name): [paths]} of the cache's loose files; *.in only under in/. A name can be loose in its folder and
    in the one folder of before: both are folded in as one entry and both are removed."""
    found = {}
    for folder, kinds in loose_folders(cache):
        with os.scandir(folder) as it:
            for e in it:
                m = NAME.fullmatch(e.name)
                if not m or not e.is_file():
                    continue
                kind = KINDS[m.group(2)]
                if kind in kinds:
                    found.setdefault((kind, bytes.fromhex(m.group(1))), []).append(Path(e.path))
    return found


class Store:
    """The game's store of what it translated since the pack (runtime/gfx_shader.c, section "the store"): records of
    a 48-byte head ("TKSA", the kind word as the pack's, the name, the stored size, the CRC-32 of the stored bytes) and
    the bytes, in shader-cache.added; an entry per record (name, kind word, size, offset of the head) after a 16-byte
    head in shader-cache.added.idx. entries: {(kind, name): (kind word, offset, size)}, a later record of a name
    replacing an earlier one; read() gives a record's stored bytes, None when cut short or damaged (a crash)."""

    def __init__(self, cache):
        self.entries, self.f, self.lock = {}, None, threading.Lock()
        self.paths = [cache / STORE, cache / STORE_IDX]
        try:
            ix = self.paths[1].read_bytes()
            self.f = open(self.paths[0], 'rb')
        except OSError:
            return
        if ix[:8] != b'TKSAIDX1':
            return
        size = os.fstat(self.f.fileno()).st_size
        for o in range(16, len(ix) - 47, 48):
            name, word, length, offset = struct.unpack_from('<32sIIQ', ix, o)
            kind = word & 0xff
            if 1 <= kind <= 4 and not word & ~(0xff | ZSTD) and offset + 48 + length <= size:
                self.entries[(kind, name)] = (word, offset, length)

    def read(self, key):
        word, offset, length = self.entries[key]
        with self.lock:
            self.f.seek(offset)
            rec = self.f.read(48 + length)
        if len(rec) != 48 + length:
            return None
        magic, hword, hname, hsize, check = struct.unpack_from('<II32sII', rec)
        body = rec[48:]
        if (magic, hword, hname, hsize) != (STORE_MAGIC, word, key[1], length) or zlib.crc32(body) != check:
            return None
        if key[0] == 3 and (word & ZSTD or length != USE_SIZE):
            return None
        return word, body

    def close(self):
        if self.f:
            self.f.close()
            self.f = None

    def remove(self):
        """Both files deleted (the index first): False when the game holds them (it is running)."""
        self.close()
        try:
            for path in reversed(self.paths):
                path.unlink(missing_ok=True)
            return True
        except OSError:
            return False


def read_pack(path):
    """({(kind, name): (offset, stored size, stored kind)}, the pack is of the layout before) of an existing pack;
    ({}, False) when there is none or it fails a check."""
    try:
        f = open(path, 'rb')
    except FileNotFoundError:
        return {}, False
    with f:
        size = os.fstat(f.fileno()).st_size
        head = f.read(16)
        if len(head) != 16 or head[:8] not in (MAGIC, MAGIC_PLAIN):
            print(f'{path}: not a cache pack, rebuilt from the loose files only', flush=True)
            return {}, False
        count = struct.unpack_from('<I', head, 8)[0]
        raw = f.read(48 * count)
        if len(raw) != 48 * count:
            print(f'{path}: truncated index, rebuilt from the loose files only', flush=True)
            return {}, False
        out = {}
        for i in range(count):
            name, kind, length, offset = struct.unpack_from('<32sIIQ', raw, 48 * i)
            if offset + length <= size and (head[:8] == MAGIC or kind < ZSTD):
                out[(kind & 0xff, name)] = (offset, length, kind)
        return out, head[:8] == MAGIC_PLAIN


def merge(pack_path, other_path):
    """The entries of the pack at other_path that the pack at pack_path lacks, added to it (both made under the same
    translator identity: their entries are named by what they hold). The stored bytes are copied as they are. Returns
    (entries after, entries added); (0, 0) when other_path holds no pack. A setup that prepares the shaders again from a
    fresh temp folder keeps what the game folder's pack held this way (installer/oot.py, tools/package_oot.py)."""
    other, _ = read_pack(other_path)
    if not other:
        return 0, 0
    mine, _ = read_pack(pack_path)
    extra = [k for k in other if k not in mine]
    if not extra:
        return len(mine), 0
    keys = sorted(set(mine) | set(other))
    tmp = Path(pack_path).with_name(PACK + '.merge.tmp')
    offset = 16 + 48 * len(keys)
    index = []
    with open(tmp, 'wb') as f, open(other_path, 'rb') as fo, (open(pack_path, 'rb') if mine else open(other_path, 'rb')) as fm:
        f.write(bytes(offset))
        for key in keys:
            src, (at, length, kind) = (fm, mine[key]) if key in mine else (fo, other[key])
            src.seek(at)
            data = src.read(length)
            if len(data) != length:
                continue
            f.write(data)
            index.append(struct.pack('<32sIIQ', key[1], kind, length, offset))
            offset += length
        f.seek(0)
        f.write(MAGIC + struct.pack('<II', len(index), 0) + b''.join(index))
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, pack_path)
    return len(index), len(extra)


def valid(kind, data):
    return len(data) == USE_SIZE if kind == 3 else len(data) > 0


def stored(kind, data):
    """(the kind word, the bytes) a file goes into the pack as: a zstd frame where that is smaller."""
    if kind != 3 and len(data) >= SMALL:
        z = zstandard.ZstdCompressor(level=LEVEL).compress(data)
        if len(z) < len(data) - len(data) // 16:
            return kind | ZSTD, z
    return kind, data


def pack(cache, keep=False):
    cache = Path(cache)
    out = cache / PACK
    packed, plain = read_pack(out)
    loose = loose_files(cache)
    store = Store(cache)
    if not loose and not store.entries and not plain:
        store.close()
        # Nothing to fold in: every file of the cache is already in the pack, so writing it again copies the same
        # bytes over the same entries (and leaves a file system the old pack's blocks to release as well). The
        # installer runs this after every prepare. A pack of the layout before is written anew once, compressed.
        return len(packed), 0, 0, out.stat().st_size if out.is_file() else 0
    keys = sorted(set(packed) | set(loose) | set(store.entries))
    say = Say(len(keys) + (0 if keep else sum(len(v) for v in loose.values())))
    tmp = out.with_name(PACK + '.tmp')
    index, written, skipped, offset, from_store = [], [], 0, 16 + 48 * len(keys), 0
    old = open(out, 'rb') if packed else None

    def one(key):
        """(kind word, bytes, the loose files it came from or None) of a key, None when nothing valid holds it. The
        packed copy is read by the writing thread (one handle): this gives its place instead of its bytes."""
        for path in loose.get(key, ()):   # a valid loose file, else the stored copy, else the packed one, else nothing
            try:
                data = path.read_bytes()
            except OSError:
                continue
            if valid(key[0], data):
                return stored(key[0], data) + (loose[key],)
        if key in store.entries:
            got = store.read(key)   # (as the store has it: compressed where the game compressed it)
            if got is not None:
                return got + ('store',)
        return packed.get(key)

    try:
        with open(tmp, 'wb') as f, ThreadPoolExecutor(THREADS) as pool:
            f.write(bytes(offset))   # header and index, written once the offsets are known
            for at in range(0, len(keys), BATCH):
                batch = keys[at:at + BATCH]
                got = list(pool.map(one, batch))
                again = []   # packed copies of the layout before: read here, compressed on the pool
                for i, g in enumerate(got):
                    if g is not None and len(g) == 3 and isinstance(g[0], int) and not isinstance(g[1], (bytes, bytearray)):
                        old.seek(g[0])
                        data = old.read(g[1])
                        if g[2] & ZSTD:
                            got[i] = (g[2], data, None)
                        else:
                            again.append((i, batch[i][0], data))
                for (i, kind, data), s in zip(again, pool.map(lambda a: stored(a[1], a[2]) if valid(a[1], a[2]) else None, again)):
                    got[i] = s + (None,) if s else None
                for key, g in zip(batch, got):
                    if g is None:
                        skipped += 1
                        continue
                    kind, data, source = g
                    if source == 'store':
                        from_store += 1
                    elif source is not None:
                        written += source
                    f.write(data)
                    index.append(struct.pack('<32sIIQ', key[1], kind, len(data), offset))
                    offset += len(data)
                say(at + len(batch))
            f.seek(0)
            f.write(MAGIC + struct.pack('<II', len(index), 0) + b''.join(index))
            f.flush()
            os.fsync(f.fileno())
    finally:
        if old:
            old.close()
        store.close()
    os.replace(tmp, out)
    if not keep:
        for n, p in enumerate(written, 1):
            p.unlink(missing_ok=True)
            say(len(keys) + n)
        say(say.total, last=True)
        if store.entries and not store.remove():
            print(f'pack_shader_cache: {cache / STORE} is in use (is the game running?): left as it is, its files are '
                  'in the pack too', flush=True)
        try:
            (cache / 'work').rmdir()   # the game's folder for the translator's files while it is asked: only when empty
        except OSError:
            pass
        for folder, _ in loose_folders(cache):   # in/'s folders before in/ itself; the cache stays
            if folder != cache:
                try:
                    folder.rmdir()   # only when empty
                except OSError:
                    pass
    return len(index), len(written) + from_store, skipped, offset


def main():
    ap = argparse.ArgumentParser(description='Fold a shader cache into shader-cache.pack.')
    ap.add_argument('cache', type=Path, help='the shader-cache folder next to rekarina.exe')
    ap.add_argument('--keep', action='store_true', help='keep the loose files')
    ap.add_argument('--merge-from', type=Path, metavar='PACK',
                    help='first add the entries of that pack (made under the same translator) the cache lacks')
    a = ap.parse_args()
    if not a.cache.is_dir():
        sys.exit(f'{a.cache} is not a folder')
    if a.merge_from and a.merge_from.is_file() and a.merge_from.resolve() != (a.cache / PACK).resolve():
        if (a.cache / PACK).is_file():
            total, added = merge(a.cache / PACK, a.merge_from)
            print(f'{a.cache / PACK}: {added} entries of {a.merge_from} added ({total} in all)', flush=True)
        else:
            shutil.copy2(a.merge_from, a.cache / PACK)
            print(f'{a.cache / PACK}: copied from {a.merge_from}', flush=True)
    n, new, skipped, size = pack(a.cache, a.keep)
    print(f'{a.cache / PACK}: {n} files, {size / 2**20:.0f} MiB ({new} loose or stored files folded in'
          f'{", " + str(skipped) + " unreadable or empty skipped" if skipped else ""})', flush=True)


if __name__ == '__main__':
    main()
