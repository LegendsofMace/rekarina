"""The NUP reader with a fallback for a file that cannot be mapped: its bytes read by range.

tools/vendor/nup's NupReader maps the whole .nup into memory (mmap) and reads every part of it as a slice of the
mapping. Wine refuses such a mapping of a large file on some Linux filesystems (a player's ext4 folder under Proton:
"[WinError 8] Not enough memory" for a .nup of several GiB), so the setup could not read the dump at all. NupFile
is the vendor's reader (which stays byte-identical to upstream) whose mapping, when the system refuses it, is an
object that reads the asked range from the file instead: the reader slices it as it slices the mapping, and every
check (the superblock, the TOC's SHA-256, the bounds) runs as before.

    from nup_ranges import NupFile
    with NupFile(path) as reader: ...

REKARINA_NUP_NO_MMAP=1 (a test switch) takes the range reader at once, as if the mapping had been refused.
Standard library and the vendor package only.
"""
import mmap
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / 'vendor' / 'nup'))
import nup.read as nup_read  # noqa: E402


class FileRanges:
    """Bytes of an open file by range, as the reader slices its mapping: f[a:b] reads b - a bytes from a (fewer at the
    end of the file), f[i] one byte, len(f) the file's size."""

    def __init__(self, path):
        self.fh = open(path, 'rb')
        self.size = os.fstat(self.fh.fileno()).st_size

    def __len__(self):
        return self.size

    def __getitem__(self, key):
        if isinstance(key, slice):
            start, stop, step = key.indices(self.size)
            if step != 1:
                raise ValueError('FileRanges: a slice with a step')
            if stop <= start:
                return b''
            self.fh.seek(start)
            return self.fh.read(stop - start)
        if key < 0:
            key += self.size
        if not 0 <= key < self.size:
            raise IndexError('FileRanges: index out of range')
        self.fh.seek(key)
        return self.fh.read(1)[0]

    def close(self):
        self.fh.close()


class _MapOrRanges:
    """Stands in for the mmap module inside nup.read while a NupFile is opened: mmap.mmap(...) gives the file's ranges.
    mmap stays a class, as the reader's close() asks isinstance(mapping, mmap.mmap)."""
    ACCESS_READ = mmap.ACCESS_READ

    def __init__(self, ranges):
        class Map:
            def __new__(cls, fileno, length, access=None):
                return ranges
        self.mmap = Map


def _no_mmap_forced():
    return os.environ.get('REKARINA_NUP_NO_MMAP', '') not in ('', '0')


class NupFile(nup_read.NupReader):
    """The vendor's NupReader; when the mapping is refused (OSError), or with REKARINA_NUP_NO_MMAP=1, it reads by range.
    by_ranges: 1 when it does."""

    def __init__(self, path):
        self.by_ranges = 0
        self._ranges = None
        if not _no_mmap_forced():
            try:
                super().__init__(path)
                return
            except OSError as e:   # the mapping refused (Wine: WinError 8); a missing or unreadable file fails below too
                if not os.path.isfile(path):
                    raise
                print(f'nup_ranges: {path}: the file cannot be mapped ({e}); reading it by range', file=sys.stderr)
        self._ranges = FileRanges(path)
        self.by_ranges = 1
        real = nup_read.mmap
        nup_read.mmap = _MapOrRanges(self._ranges)   # one opening at a time: the setup's tools are single-threaded here
        try:
            super().__init__(path)
        except BaseException:
            if self._ranges:   # (the reader's own clean-up may have closed them through close())
                self._ranges.close()
                self._ranges = None
            raise
        finally:
            nup_read.mmap = real

    def close(self):
        super().close()   # (the vendor closes a real mapping only; its own file handle in any case)
        if self._ranges:
            self._ranges.close()
            self._ranges = None
