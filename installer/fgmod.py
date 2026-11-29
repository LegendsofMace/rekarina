"""The RTX 30 frame generation mod: a third-party add-on the player may install from the launcher, never part of a
Rekarina release.

NVIDIA's DLSS Frame Generation runtime refuses RTX 30 and RTX 20 cards by itself. A community mod, dlssg_for_sm86
(MIT for its own code; NVIDIA's runtime unmodified, and kernel images derived from NVIDIA's, binary only: its
THIRD_PARTY_NOTICES.txt), makes it run there: a proxy version.dll beside the game tells NVIDIA's libraries the card is
a newer one and gives the runtime kernels built for the older card. The game needs nothing else: it offers DLSS
Frame Generation from the RTX 30 series on and asks Streamline at the start (runtime/hw_policy.c rtx_fg,
runtime/vk_dlssg.c vk_dlssg_offered).

Rekarina does not carry the mod. On the player's explicit choice (the launcher's home screen, with a note that it is a
third-party mod) install() downloads the package from its own repository at the pinned version, checks the archive's
size and SHA-256 and every file's SHA-256, and puts the files beside the game, recording them in RECORD; remove()
deletes exactly those files again (a file the player changed or put there stays). A version.dll that is not the
mod's is never overwritten: the install stops and says so.

    python -m installer.fgmod --dest DIR (--install | --remove | --status)
"""
import argparse
import hashlib
import json
import os
import shutil
import sys
import zipfile
from dataclasses import dataclass
from pathlib import Path

from . import net

TITLE = 'dlssg_for_sm86 MFG (RTX 20/30 frame generation mod)'
VERSION = '1.2-mfg'
# The package: the release "DLSSG MFG 1.2" (sm86-7) of dlssg_for_sm86-MFG-version by Pipo, unchanged (its proxy, which
# carries NVIDIA's runtime and the kernels in itself, and its INI), with its licence and notices, in a repository of
# its own, apart from Rekarina's. Not dlssg_for_sm86 0.4.2 itself: that one is for D3D12 games only ("Windows x64 /
# D3D12" in its README), and the game draws through Vulkan; testers ran the MFG version's frame generation in rc.24
# (huchi001, NDimez, 2026-11-28).
URL = 'https://github.com/hooxielooxie/dlssg-sm86-pack/releases/download/v1.2-mfg/dlssg-sm86-pack-1.2-mfg.zip'
ARCHIVE_SIZE = 4443721
ARCHIVE_SHA256 = '14821c95cac294d33aabd0765d26330ff9277cb2ae38f78685eca0cc0a46225a'
RECORD = 'dlssg_sm86/.rekarina-installed.json'


@dataclass(frozen=True)
class Part:
    path: str      # under the game folder, the same inside the archive
    size: int
    sha256: str


PARTS = (
    Part('version.dll', 12196352, '346c513e460b0f2b3f9c9b300f3e56aff4bfffcb7dbd47f7053ca72ed0952cef'),
    Part('dlssg_sm86.ini', 4267, 'd0f335a65a1eee792756dd482c9e8c078ff0ef17f1659ac90b13be0c0e79daec'),
    Part('dlssg_sm86/LICENSE-MFG.txt', 1061, 'e3b3f3be6d9e6e316a08b4f327bbc435fe55337b7eff83a38443675dda2ed0f2'),
    Part('dlssg_sm86/NOTICE.txt', 1013, '422af52a578d85e227be687bd1b5d4adf8c71813dbcb7203e8afad7136065c5d'),
    Part('dlssg_sm86/THIRD_PARTY_NOTICES-sdli1995.txt', 10517, '6729e527a07ae224904e824bfdcdda52b6e1e80a0c5d23246d69b3804f241184'),
)
# where each part lies inside the archive, when not at its own path (the notices lie at the archive's root; beside the
# game they go into a folder of their own)
MEMBER = {'dlssg_sm86/LICENSE-MFG.txt': 'LICENSE-MFG.txt', 'dlssg_sm86/NOTICE.txt': 'NOTICE.txt',
          'dlssg_sm86/THIRD_PARTY_NOTICES-sdli1995.txt': 'THIRD_PARTY_NOTICES-sdli1995.txt'}


class ModError(Exception):
    """id: a catalog id (fgmod.<id>); params: its values."""

    def __init__(self, id, **params):
        super().__init__(id)
        self.id, self.params = id, params


def _sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while block := f.read(1 << 20):
            h.update(block)
    return h.hexdigest()


def offered(gpu, windows=None):
    """The launcher offers the mod for an RTX 30 or RTX 20 card on Windows: newer cards run NVIDIA's frame generation
    themselves, and the mod's proxy is a Windows library."""
    win = sys.platform == 'win32' if windows is None else windows
    return bool(win and gpu and gpu.rtx in (20, 30))


def available():
    """The package's address is pinned: until then the launcher shows no button."""
    return bool(URL)


def status(dest, deep=False):
    """'installed' (every part there at its size; deep: and its SHA-256), 'changed' (the record is there but a part is
    gone or differs), 'foreign' (a version.dll that is not the mod's), or 'none'. The home screen asks without deep:
    its refresh would hash 40 MB each time."""
    dest = Path(dest)
    if (dest / RECORD).is_file():
        ok = all((dest / p.path).is_file() and (dest / p.path).stat().st_size == p.size and
                 (not deep or _sha256(dest / p.path) == p.sha256) for p in PARTS)
        return 'installed' if ok else 'changed'
    proxy = dest / 'version.dll'
    if proxy.is_file() and _sha256(proxy) != PARTS[0].sha256:
        return 'foreign'
    return 'none'


def install(dest, temp, url=None, progress=None, cancel=None, log=None):
    """Download the package and put its files beside the game. progress(done, total) in bytes; cancel() stops it;
    log(text). Raises ModError (fgmod.foreign: another version.dll is there; fgmod.download: the archive could not be
    had; fgmod.bad: a file of it is not the pinned one; fgmod.write: the folder refused a file)."""
    dest, temp = Path(dest), Path(temp)
    log = log or (lambda text: None)
    url = url or URL
    if not url:
        raise ModError('download', detail='no address')
    if status(dest) == 'foreign':
        raise ModError('foreign', path=str(dest / 'version.dll'))
    temp.mkdir(parents=True, exist_ok=True)
    archive = temp / 'fgmod.zip'
    log(f'fgmod: {TITLE} {VERSION} from {url}')
    try:
        net.fetch_file(url, archive, ARCHIVE_SIZE, ARCHIVE_SHA256, progress=progress, cancel=cancel, log=log)
    except net.DownloadError as e:
        raise ModError('download', detail=str(e)) from None
    written = []
    try:
        with zipfile.ZipFile(archive) as z:   # every part checked before any is written: a bad one leaves nothing
            parts = []
            for p in PARTS:
                data = z.read(MEMBER.get(p.path, p.path))
                if len(data) != p.size or hashlib.sha256(data).hexdigest() != p.sha256:
                    raise ModError('bad', name=p.path)
                parts.append((p, data))
            for p, data in parts:
                target = dest / p.path
                target.parent.mkdir(parents=True, exist_ok=True)
                tmp = target.with_name(target.name + '.part')
                tmp.write_bytes(data)
                os.replace(tmp, target)
                written.append(p.path)
        (dest / RECORD).write_text(json.dumps({'version': VERSION, 'files': written}, indent=1), encoding='utf-8')
    except (OSError, zipfile.BadZipFile, KeyError) as e:
        raise ModError('write', detail=str(e)) from None
    finally:
        archive.unlink(missing_ok=True)
    log(f'fgmod: installed {len(written)} files')
    return written


def remove(dest, log=None):
    """Delete the mod's files (each only when it is still the mod's) and its folders when they are empty. Returns the
    paths deleted."""
    dest = Path(dest)
    log = log or (lambda text: None)
    gone = []
    for p in PARTS:
        f = dest / p.path
        try:
            if f.is_file() and _sha256(f) == p.sha256:
                f.unlink()
                gone.append(p.path)
        except OSError as e:
            log(f'fgmod: {p.path} stays: {e}')
    (dest / RECORD).unlink(missing_ok=True)
    for d in sorted({str(Path(p.path).parent) for p in PARTS if '/' in p.path}, key=len, reverse=True):
        for sub in (Path(d), *Path(d).parents):
            if str(sub) in ('.', ''):
                continue
            try:
                (dest / sub).rmdir()   # only an empty one
            except OSError:
                pass
    log(f'fgmod: removed {len(gone)} files')
    return gone


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--dest', type=Path, required=True)
    ap.add_argument('--url', help='the package (for tests: a local file:// address)')
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument('--install', action='store_true')
    g.add_argument('--remove', action='store_true')
    g.add_argument('--status', action='store_true')
    a = ap.parse_args(argv)
    if a.install:
        temp = a.dest / '.fgmod-temp'
        try:
            print(install(a.dest, temp, a.url, log=print))
        except ModError as e:
            print('failed:', e.id, e.params)
            return 1
        finally:
            shutil.rmtree(temp, ignore_errors=True)
    elif a.remove:
        print(remove(a.dest, log=print))
    print(status(a.dest))
    return 0


if __name__ == '__main__':
    sys.exit(main())
