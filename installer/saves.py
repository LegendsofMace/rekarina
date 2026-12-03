"""Bringing a save into the game folder: from an emulator, from another port of the game, from a folder or a .zip.

The game keeps one save per local account, as a console does (runtime/fs_host.c):

    <game folder>/profile/account.uid          16 bytes, the local account
    <game folder>/profile/save/<uid>/          the committed save: account.sav, option.sav, slot_00 .. slot_05 with
                                               caption.sav and progress.sav each
    <game folder>/profile/save-tx/             the running game's working copy and commits not swapped in yet
    <game folder>/profile/save-backup/         the game's own last saves (rekarina.ini save_backups, 3 by default)
    <game folder>/profile/playthrough.json     the name of the playthrough those three are
    <game folder>/profile/playthroughs/<id>/   another playthrough: save/, save-tx/, save-backup/, playthrough.json

An emulator and the other ports keep the same files under a folder of their own, so an import is a copy: the save the
game folder holds now (save/<uid> and save-tx, which may hold a newer commit) moves to
profile/save-before-import/<time>/, the source's files become save/<uid>, and the source is left as it was. restore()
puts a moved save back the same way.

    candidates()                 -> [Save] found in the places emulators and the other ports use, newest first
    find_root(path)              -> the save folder at or below a folder the player chose, or None
    describe(path, source)       -> Save
    current(dest)                -> Save of the game folder, or None
    import_save(dest, path)      -> the folder the replaced save went to (None: there was none)
    import_zip(dest, zip_path)   -> the same, for an archive of a save folder
    backups(dest)                -> [Path] of the saves imports replaced, newest first
    restore(dest, backup)        the save an import replaced comes back; the imported one takes its place in the backups

Playthroughs: the save the game folder plays is one of several. The one in save/<uid> (with its save-tx and the game's
own backups of it, save-backup) is the active playthrough, named in profile/playthrough.json; every other one is a
folder of profile/playthroughs/ holding the same three and its playthrough.json (section "playthroughs").

    playthroughs(dest)                       -> [Playthrough], the active one first, then the last played first
    new_playthrough(dest, name)              the active one is stored, an empty save takes its place
    switch_playthrough(dest, id)             a stored one becomes the active one, the active one is stored
    rename_playthrough(dest, id, name)       -> its id (a stored one's folder follows the name where it can)
    delete_playthrough(dest, id)             -> the folder under profile/playthroughs-deleted it moved to
    game_backups(dest)                       -> [Save] of the game's backups of the active playthrough, newest first
    backup_count(dest)                       -> how many of them the game keeps (rekarina.ini save_backups)
    restore_game_backup(dest, path)          one of them comes back as import_save brings a save in
    recover(dest)                            finishes or undoes a switch a launcher left halfway

A place is only a place to look: whatever is found there must be this game's save by its files (is_save) before it is
offered. Nothing here needs the game's files or a window; installer/saves_test.py runs it on made-up folders.
"""
import json
import os
import re
import shutil
import tempfile
import time
import zipfile
from dataclasses import dataclass
from pathlib import Path

TITLE = '0400486024DEC000'   # the game's title id: the save folder's name in the emulators that name it by title
PROFILE, SAVE, TX, UID = 'profile', 'save', 'save-tx', 'account.uid'
BEFORE = 'save-before-import'
GAME_BACKUP = 'save-backup'                  # runtime/fs_host.c rotate_backup
GAME_BACKUPS_DEFAULT, GAME_BACKUPS_MAX = 3, 50   # rekarina.ini save_backups (runtime/cfg.c metas[])
META = 'playthrough.json'                    # a playthrough's name: {"name": ..., "created": <unix time>}
PLAYS, DELETED = 'playthroughs', 'playthroughs-deleted'
JOURNAL = 'playthrough-switch.json'          # a switch in progress (section "playthroughs")
NAME_MAX = 60
SLOT = re.compile(r'^slot_\d\d$')
FILES = ('progress.sav', 'caption.sav')
MAX_BYTES = 64 << 20          # a save is a few hundred kilobytes; anything far beyond that is something else
MAX_FILES = 400
WALK_DIRS = 4000              # folders one place may cost to look through

# where a save came from, as catalog ids: ui.saves_from_<id>
PORT, EMULATOR, FOLDER, ARCHIVE, OWN = 'port', 'emulator', 'folder', 'zip', 'own'

# Emulators by their data folder's name: the yuzu family keeps saves by title id, Ryujinx and its forks by a number.
EMULATORS = ('Ryujinx', 'Ryubing', 'yuzu', 'suyu', 'eden', 'citron', 'sudachi', 'torzu')
# Other ports of the game: (name, the builder's or launcher's settings folder under the local app data, its default
# install folder under the home folder). Their save is <install>/user/save/<account>/, the same files as ours.
PORTS = (('Hookshot', 'HookshotBuilder', Path('Games') / 'Hookshot'),
         ('Longshot', 'LongshotLauncher', Path('Games') / 'Longshot'))


class SaveError(Exception):
    """An import that cannot be done; code is a catalog id (saves.<code>), detail goes into its text."""

    def __init__(self, code, **detail):
        super().__init__(code)
        self.code, self.detail = code, detail


@dataclass
class Save:
    path: Path
    source: str = FOLDER       # PORT, EMULATOR, FOLDER, ARCHIVE or OWN
    name: str = ''             # the emulator's or port's name, '' for a folder
    slots: int = 0             # save slots with a progress file
    files: int = 0
    size: int = 0              # bytes
    modified: float = 0.0      # the newest file's time


# ---- what a save is ---------------------------------------------------------------------------------------------------

def slot_dirs(path):
    try:
        return sorted(p for p in Path(path).iterdir() if p.is_dir() and SLOT.match(p.name) and (p / FILES[0]).is_file())
    except OSError:
        return []


def is_save(path):
    """A folder that holds this game's save: at least one slot_NN with its progress file."""
    return bool(slot_dirs(path))


def _tree(path):
    """(files, bytes, newest time) of a folder; links are not followed."""
    files = size = 0
    newest = 0.0
    for root, dirs, names in os.walk(path):
        dirs[:] = [d for d in dirs if not os.path.islink(os.path.join(root, d))]
        for n in names:
            p = os.path.join(root, n)
            if os.path.islink(p):
                continue
            try:
                st = os.stat(p)
            except OSError:
                continue
            files, size, newest = files + 1, size + st.st_size, max(newest, st.st_mtime)
    return files, size, newest


def describe(path, source=FOLDER, name=''):
    path = Path(path)
    files, size, newest = _tree(path)
    return Save(path, source, name, len(slot_dirs(path)), files, size, newest)


def find_root(path, depth=5):
    """The save folder at `path` or the nearest one below it (a chosen emulator folder, an unpacked export)."""
    path = Path(path)
    level, seen = [path], 0
    for _ in range(depth + 1):
        below = []
        for p in level:
            if is_save(p):
                return p
            try:
                kids = sorted(k for k in p.iterdir() if k.is_dir() and not k.is_symlink())
            except OSError:
                continue
            seen += len(kids)
            if seen > WALK_DIRS:
                return None
            below += kids
        level = below
    return None


# ---- the places to look -----------------------------------------------------------------------------------------------

def _roots(env, home):
    """(name, data folder) of every emulator data folder that exists."""
    out = []
    bases = []
    for key in ('APPDATA', 'LOCALAPPDATA'):
        if env.get(key):
            bases.append(Path(env[key]))
    config = Path(env.get('XDG_CONFIG_HOME') or home / '.config')
    data = Path(env.get('XDG_DATA_HOME') or home / '.local' / 'share')
    bases += [config, data]
    try:
        for app in sorted((home / '.var' / 'app').iterdir()):   # Flatpak: every app has its own config and data
            bases += [app / 'config', app / 'data']
    except OSError:
        pass
    for base in bases:
        for name in EMULATORS:
            for folder in {name, name.lower()}:
                p = base / folder
                if p.is_dir():
                    out.append((name, p))
    return out


def _emulator_saves(name, root):
    found = []
    try:   # Ryujinx: bis/user/save/<number>/0 (and /1, the copy being written)
        for d in sorted((root / 'bis' / 'user' / 'save').iterdir()):
            found += [d / '0']
    except OSError:
        pass
    try:   # the yuzu family: nand/user/save/0000000000000000/<account>/<title id>
        for account in sorted((root / 'nand' / 'user' / 'save' / '0000000000000000').iterdir()):
            found += [account / TITLE, account / TITLE.lower()]
    except OSError:
        pass
    return [(name, p) for p in found if is_save(p)]


def _port_saves(env, home):
    found = []
    local = Path(env['LOCALAPPDATA']) if env.get('LOCALAPPDATA') else None
    for name, settings, default in PORTS:
        installs = [home / default]
        if local:
            try:   # a settings file of theirs may name the folder the player built the port into
                for f in sorted((local / settings).glob('*.json')):
                    installs += _paths_in(json.loads(f.read_text(encoding='utf-8', errors='replace')))
            except (OSError, ValueError):
                pass
        for install in installs:
            try:
                for account in sorted((Path(install) / 'user' / 'save').iterdir()):
                    if is_save(account):
                        found.append((name, account))
            except OSError:
                pass
    return found


def _paths_in(value, depth=0):
    """Every string of a settings value that names an existing folder."""
    if isinstance(value, str):
        return [Path(value)] if 2 < len(value) < 600 and os.path.isabs(value) and os.path.isdir(value) else []
    if depth > 4:
        return []
    kids = value.values() if isinstance(value, dict) else value if isinstance(value, list) else ()
    return [p for k in kids for p in _paths_in(k, depth + 1)]


def candidates(env=None, home=None):
    """The saves found on this machine, newest first; one entry per folder."""
    env = os.environ if env is None else env
    home = Path(home) if home else Path.home()
    out, seen = [], set()
    pairs = [(PORT, n, p) for n, p in _port_saves(env, home)]
    for name, root in _roots(env, home):
        pairs += [(EMULATOR, n, p) for n, p in _emulator_saves(name, root)]
    for source, name, path in pairs:
        key = os.path.normcase(os.path.realpath(path))
        if key not in seen:
            seen.add(key)
            out.append(describe(path, source, name))
    return sorted(out, key=lambda s: -s.modified)


# ---- the game folder's own save -----------------------------------------------------------------------------------------

def profile_dir(dest):
    """The folder the game keeps its saves in, as runtime/main.c portable_path finds it: profile_dir (REKARINA_ or TOTK_
    in the environment, else rekarina.ini), a relative one under the game folder; without it <game folder>/profile.
    A player who moved the saves to a faster drive with that line saw the Saves page show the game folder's empty
    profile while the game played the moved save (2026-12-03)."""
    value = os.environ.get('REKARINA_PROFILE_DIR') or os.environ.get('TOTK_PROFILE_DIR') or \
        _ini_value(dest, 'PROFILE_DIR')
    value = (value or '').strip()
    if not value:
        return Path(dest) / PROFILE
    if value[:1] in ('\\', '/') or value[1:2] == ':':
        return Path(value)
    return Path(dest) / value


def account(dest, create=False):
    """The save folder's name: the local account's 16 bytes as the game prints them (high half first). None when the
    game folder has no account yet; with create a new one is made, as the game would at its first start."""
    f = profile_dir(dest) / UID
    try:
        raw = f.read_bytes()
    except OSError:
        raw = b''
    if len(raw) != 16 or not any(raw):
        if raw or not create:
            if raw:
                raise SaveError('bad_account', path=str(f))
            return None
        raw = os.urandom(16)
        while not any(raw):
            raw = os.urandom(16)
        f.parent.mkdir(parents=True, exist_ok=True)
        tmp = f.with_name(f.name + '.new')
        tmp.write_bytes(raw)
        os.replace(tmp, f)
    return raw[8:][::-1].hex() + raw[:8][::-1].hex()


def save_dir(dest, create=False):
    uid = account(dest, create)
    return profile_dir(dest) / SAVE / uid if uid else None


def current(dest):
    d = save_dir(dest)
    return describe(d, OWN) if d and is_save(d) else None


def backups(dest):
    try:
        found = [p for p in (profile_dir(dest) / BEFORE).iterdir() if p.is_dir()]
    except OSError:
        return []
    return sorted(found, key=lambda p: p.name, reverse=True)


# ---- import and restore -------------------------------------------------------------------------------------------------

def _check(source):
    source = Path(source)
    if not is_save(source):
        raise SaveError('not_a_save', path=str(source))
    files, size, _ = _tree(source)
    if size > MAX_BYTES or files > MAX_FILES:
        raise SaveError('too_large', path=str(source))
    return source


def _stamp(root):
    name = time.strftime('%Y%m%d-%H%M%S')
    n, out = 1, root / name
    while out.exists():
        n, out = n + 1, root / f'{name}-{n}'
    return out


def _set_aside(dest):
    """Move the game folder's save (and what the running game left in save-tx) to a new backup folder; None when there
    is nothing to keep. A file the game or another program holds open stops it before anything has moved."""
    profile = profile_dir(dest)
    target = save_dir(dest, create=True)
    tx = profile / TX
    keep_save = target.is_dir() and any(target.iterdir())
    keep_tx = tx.is_dir() and any(tx.iterdir())
    if not keep_save and not keep_tx:
        return None
    backup = _stamp(profile / BEFORE)
    backup.mkdir(parents=True)
    moved = []
    try:
        for src, name in ((target, SAVE), (tx, TX)):
            if src.is_dir() and any(src.iterdir()):
                os.rename(src, backup / name)
                moved.append((src, backup / name))
    except OSError as e:
        for src, at in reversed(moved):
            os.rename(at, src)
        shutil.rmtree(backup, ignore_errors=True)
        raise SaveError('busy', detail=str(e)) from e
    return backup


def _put_back(dest, backup):
    """A backup's save and save-tx go back to their places (which must be free)."""
    profile = profile_dir(dest)
    target = save_dir(dest, create=True)
    for name, to in ((SAVE, target), (TX, profile / TX)):
        if (backup / name).is_dir():
            to.parent.mkdir(parents=True, exist_ok=True)
            if to.is_dir() and not any(to.iterdir()):
                to.rmdir()
            os.rename(backup / name, to)
    try:
        backup.rmdir()
        backup.parent.rmdir()
    except OSError:
        pass


def game_running(dest):
    """Whether the game of this folder runs now (Windows: its exe cannot be opened for writing then). A running game
    holds the save in memory and writes it over whatever an import puts there."""
    if os.name != 'nt':
        return False
    for name in ('Rekarina.exe', 'totk.exe'):
        exe = Path(dest) / name
        if exe.is_file():
            try:
                with open(exe, 'r+b'):
                    pass
            except PermissionError:
                return True
            except OSError:
                pass
    return False


def import_save(dest, source):
    """The save in folder `source` becomes the game folder's save. Returns the backup folder of the save it replaced,
    or None when the game folder had none. The source is not changed."""
    source = _check(source)
    if game_running(dest):
        raise SaveError('running')
    recover(dest)   # a switch of playthroughs a launcher left halfway ends first: it moves these same folders
    target = save_dir(dest, create=True)
    if os.path.normcase(os.path.realpath(source)) == os.path.normcase(os.path.realpath(target)):
        raise SaveError('same', path=str(source))
    target.parent.mkdir(parents=True, exist_ok=True)
    staging = target.with_name(target.name + '.importing')
    shutil.rmtree(staging, ignore_errors=True)
    try:
        shutil.copytree(source, staging, symlinks=False, ignore=_links)
    except (OSError, shutil.Error) as e:
        shutil.rmtree(staging, ignore_errors=True)
        raise SaveError('copy_failed', detail=str(e)) from e
    if not is_save(staging):
        shutil.rmtree(staging, ignore_errors=True)
        raise SaveError('copy_failed', detail=str(source))
    try:
        backup = _set_aside(dest)
    except SaveError:
        shutil.rmtree(staging, ignore_errors=True)
        raise
    try:
        if target.is_dir():
            target.rmdir()   # empty: _set_aside moved a save that held anything
        os.rename(staging, target)
    except OSError as e:
        if backup:
            _put_back(dest, backup)
        shutil.rmtree(staging, ignore_errors=True)
        raise SaveError('busy', detail=str(e)) from e
    return backup


def _links(folder, names):
    return [n for n in names if os.path.islink(os.path.join(folder, n))]


def import_zip(dest, archive):
    """An archive of a save folder (a save manager's export, a backup the player zipped)."""
    archive = Path(archive)
    with tempfile.TemporaryDirectory(prefix='rekarina-save-') as tmp:
        try:
            with zipfile.ZipFile(archive) as z:
                infos = z.infolist()
                if len(infos) > MAX_FILES * 4 or sum(i.file_size for i in infos) > MAX_BYTES:
                    raise SaveError('too_large', path=str(archive))
                base = os.path.realpath(tmp)
                for i in infos:
                    to = os.path.realpath(os.path.join(tmp, i.filename))
                    if os.path.commonpath([base, to]) != base:
                        raise SaveError('bad_archive', path=str(archive))
                z.extractall(tmp)
        except (zipfile.BadZipFile, OSError, ValueError) as e:
            raise SaveError('bad_archive', path=str(archive)) from e
        root = find_root(tmp)
        if not root:
            raise SaveError('not_a_save', path=str(archive))
        return import_save(dest, root)


def restore(dest, backup):
    """The save in a backup folder comes back; the save it replaces goes into the backups in its turn."""
    backup = Path(backup)
    if not (backup / SAVE).is_dir() and not (backup / TX).is_dir():
        raise SaveError('no_backup', path=str(backup))
    if game_running(dest):
        raise SaveError('running')
    recover(dest)
    holding = backup.with_name(backup.name + '.restoring')
    os.rename(backup, holding)   # out of the way of the new backup's name
    try:
        _set_aside(dest)
    except SaveError:
        os.rename(holding, backup)
        raise
    _put_back(dest, holding)
    try:
        holding.rmdir()
    except OSError:
        pass


# ---- playthroughs -------------------------------------------------------------------------------------------------------
# A playthrough is four things, as paths under the profile folder: its committed save, the game's journal of it
# (save-tx), the game's backups of it (save-backup) and its name (playthrough.json). The active one's are the places
# the game reads: save/<uid>, save-tx, save-backup, playthrough.json; a stored one's are save, save-tx, save-backup and
# playthrough.json in its folder under playthroughs/. A switch is renames on one disk: nothing is copied, so a full disk
# cannot stop it halfway. Before the first rename a journal (profile/playthrough-switch.json) lists every move and
# counts the ones done; it is rewritten after each (a temporary file flushed to the disk, then os.replace). recover()
# carries a journal it finds on from that count: a move whose source is gone is one a crash cut off before the count
# was written. A move that fails while the launcher runs (a file open in another program) takes the done ones back,
# last first, and the switch is refused as an import is. Whatever a move finds already at its target (the game started
# from its own exe while a switch waited, and saved) goes to save-before-import first, where Restore previous finds
# it; an empty folder there (the game makes its folders at start) is just removed.

@dataclass
class Playthrough:
    id: str                    # '' for the active one, else its folder's name under profile/playthroughs
    path: Path                 # the folder its save is in: save/<uid>, or playthroughs/<id>/save
    name: str = ''             # '' only for an active one from before playthroughs, never named
    active: bool = False
    slots: int = 0             # in its newest save
    played: float = 0.0        # the newest file of its save and journal: when the game last saved it
    created: float = 0.0
    backups: int = 0           # the game's backups of it


_UNSAFE = re.compile(r'[<>:"/\\|?*\x00-\x1f]')   # what Windows refuses in a file name
_RESERVED = {'CON', 'PRN', 'AUX', 'NUL'} | {f'{d}{n}' for d in ('COM', 'LPT') for n in range(1, 10)}


def _parts(dest, pid, create=False):
    """The four paths of a playthrough, relative to the profile folder in the form the journal keeps; the active one's
    save is None while the game folder has no account (create makes one, as the game would at its first start)."""
    if pid:
        base = f'{PLAYS}/{pid}'
        return f'{base}/{SAVE}', f'{base}/{TX}', f'{base}/{GAME_BACKUP}', f'{base}/{META}'
    uid = account(dest, create)
    return (f'{SAVE}/{uid}' if uid else None), TX, GAME_BACKUP, META


def _read_json(path):
    try:
        value = json.loads(Path(path).read_text(encoding='utf-8'))
    except (OSError, ValueError):
        return None
    return value if isinstance(value, dict) else None


def _write_json(path, value):
    """All of it or none: a temporary file, flushed to the disk, renamed over the old one."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + '.new')
    with open(tmp, 'w', encoding='utf-8', newline='\n') as f:
        json.dump(value, f, ensure_ascii=False, indent=1)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def _has(path):
    """A file, or a folder with anything in it."""
    path = Path(path)
    try:
        return path.is_file() or (path.is_dir() and any(path.iterdir()))
    except OSError:
        return False


def _newest_commit(tx):
    """The finished commit the game has not swapped in yet (save-tx/ready-<n>, the highest n), or None."""
    best, at = -1, None
    try:
        for p in Path(tx).iterdir():
            m = re.fullmatch(r'ready-(\d+)', p.name)
            if m and p.is_dir() and int(m.group(1)) > best:
                best, at = int(m.group(1)), p
    except OSError:
        pass
    return at


def _game_backup_dirs(folder):
    """The game's backup folders, newest first: rotate_backup names them by the UTC time, digits first."""
    try:
        return sorted((p for p in Path(folder).iterdir() if p.is_dir() and p.name[:1].isdigit()),
                      key=lambda p: p.name, reverse=True)
    except OSError:
        return []


def _play(profile, pid, parts, active):
    save, tx, backup, meta = (profile / p if p else None for p in parts)
    m = _read_json(meta) or {}
    newest = _newest_commit(tx) or save
    name = m.get('name') if isinstance(m.get('name'), str) else ''
    created = m.get('created') if isinstance(m.get('created'), (int, float)) else 0
    played = max(_tree(save)[2] if save else 0.0, _tree(tx)[2])
    return Playthrough(pid, save or profile / SAVE, name[:NAME_MAX], active, len(slot_dirs(newest)) if newest else 0,
                       played, float(created), len(_game_backup_dirs(backup)))


def playthroughs(dest):
    """The active playthrough first, then the stored ones, the last played first. A stored folder with none of the
    four parts (left empty by hand) is not one."""
    profile = profile_dir(dest)
    stored = []
    try:
        folders = sorted(p for p in (profile / PLAYS).iterdir() if p.is_dir() and _safe_id(p.name))
    except OSError:
        folders = []
    for folder in folders:
        parts = _parts(dest, folder.name)
        if any(_has(profile / p) for p in parts):
            stored.append(_play(profile, folder.name, parts, False))
    stored.sort(key=lambda t: (-t.played, -t.created, t.name.casefold()))
    return [_play(profile, '', _parts(dest, ''), True)] + stored


def clean_name(name):
    """A name as it is kept: printable characters, single spaces, 1 to NAME_MAX of them."""
    name = ' '.join(''.join(c if c.isprintable() else ' ' for c in str(name)).split())
    if not name or len(name) > NAME_MAX:
        raise SaveError('bad_name', max=NAME_MAX)
    return name


def _check_unique(plays, name, unnamed=''):
    """No two playthroughs share a name (in any case); unnamed: what the page calls an active one without a name."""
    for t in plays:
        if (t.name or unnamed).casefold() == name.casefold():
            raise SaveError('name_taken', name=name)


def _safe_id(pid):
    return (isinstance(pid, str) and bool(pid) and not pid.startswith('.') and pid == pid.strip()
            and not _UNSAFE.search(pid))


def _folder_base(name):
    base = _UNSAFE.sub('_', name)[:40].strip(' .') or 'playthrough'
    return '_' + base if base.split('.')[0].upper() in _RESERVED else base


def _folder_for(root, name):
    """A new folder name under root for a playthrough called name: the name without what Windows refuses in a file
    name, at most 40 characters, a number added when it is taken. The name itself is kept in playthrough.json."""
    base = _folder_base(name)
    out, n = base, 1
    while os.path.lexists(root / out):
        n += 1
        out = f'{base} ({n})'
    return out


def _begin(dest):
    if game_running(dest):
        raise SaveError('playing')
    recover(dest)


def _store_active(dest, active, unnamed):
    """The journal's moves that store the active playthrough in a new folder; none when it holds nothing at all."""
    profile = profile_dir(dest)
    here = _parts(dest, '', create=True)
    if not any(_has(profile / p) for p in here):
        return {'moves': [], 'out': '', 'out_name': ''}
    name = active.name or unnamed.strip() or 'playthrough'
    folder = _folder_for(profile / PLAYS, name)
    return {'moves': [[a, b] for a, b in zip(here, _parts(dest, folder))], 'out': f'{PLAYS}/{folder}',
            'out_name': '' if active.name else name}


def _aside(profile, path):
    """Something found where a move puts a playthrough's part: kept in save-before-import (a save as its save/, so
    that Restore previous can bring it back)."""
    keep = _stamp(profile / BEFORE)
    keep.mkdir(parents=True)
    os.rename(path, keep / (SAVE if path.parent.name == SAVE else path.name))


def _move(profile, src, dst):
    """One move of a switch; nothing to do when src is not there (moved already, or the playthrough has no such
    part)."""
    src, dst = profile / src, profile / dst
    if not os.path.lexists(src):
        return
    if os.path.lexists(dst):
        if dst.is_dir() and not dst.is_symlink() and not any(dst.iterdir()):
            dst.rmdir()
        else:
            _aside(profile, dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    os.rename(src, dst)


def _step(profile, j):
    """The journal's next move, or while undoing the last done one taken back; False when none is left."""
    moves, done = j['moves'], j['done']
    if j.get('undo'):
        if not done:
            return False
        _move(profile, moves[done - 1][1], moves[done - 1][0])
        j['done'] = done - 1
    else:
        if done == len(moves):
            return False
        _move(profile, *moves[done])
        j['done'] = done + 1
    _write_json(profile / JOURNAL, j)
    return True


def _finish(profile, j):
    """After the last move: the names, the emptied folder; then the journal goes. Each step can run again."""
    if j.get('undo'):
        if j.get('out'):
            _rmdir(profile / j['out'])
    else:
        out = profile / j['out'] if j.get('out') else None
        if out and out.is_dir() and j.get('out_name') and not (out / META).exists():
            _write_json(out / META, {'name': j['out_name'], 'created': _tree(out)[2] or time.time()})
        if j.get('op') == 'new' and not (profile / META).exists():
            _write_json(profile / META, {'name': j['name'], 'created': j.get('created') or time.time()})
        if j.get('in'):
            _rmdir(profile / j['in'])
    (profile / JOURNAL).unlink()


def _rmdir(path):
    try:
        path.rmdir()
    except OSError:
        pass


def _valid(j):
    def rel(p):
        return isinstance(p, str) and bool(p) and not os.path.isabs(p) and ':' not in p and '..' not in p.split('/')
    return (isinstance(j, dict) and isinstance(j.get('moves'), list) and isinstance(j.get('done'), int)
            and all(isinstance(m, list) and len(m) == 2 and rel(m[0]) and rel(m[1]) for m in j['moves'])
            and 0 <= j['done'] <= len(j['moves'])
            and all(rel(j[k]) for k in ('out', 'in') if j.get(k)))


def _switch(dest, j):
    """Run a new journal: every move, or on a failure none."""
    profile = profile_dir(dest)
    try:
        _write_json(profile / JOURNAL, j)
        while _step(profile, j):
            pass
    except OSError as e:
        j['undo'] = True
        try:
            _write_json(profile / JOURNAL, j)
            while _step(profile, j):
                pass
            _finish(profile, j)
        except OSError:
            pass   # the journal stays, and recover() takes the undoing on from where it stopped
        raise SaveError('busy', detail=str(e)) from e
    try:
        _finish(profile, j)
    except OSError as e:
        raise SaveError('busy', detail=str(e)) from e


def recover(dest):
    """A switch the journal says is not finished is carried on to its end, or back to its start if it was being taken
    back. 'finished', 'undone', or None: nothing to do, or the game runs (it holds the save; the next call does it).
    A journal that cannot be read is put aside (.bad) and nothing moves."""
    profile = profile_dir(dest)
    path = profile / JOURNAL
    if not path.exists() or game_running(dest):
        return None
    j = _read_json(path)
    try:
        if not _valid(j):
            os.replace(path, path.with_name(path.name + '.bad'))
            return None
        while _step(profile, j):
            pass
        _finish(profile, j)
    except OSError as e:
        raise SaveError('busy', detail=str(e)) from e
    return 'undone' if j.get('undo') else 'finished'


def new_playthrough(dest, name, unnamed=''):
    """The active playthrough is stored and an empty save takes its place: the game starts at its title screen, as on a
    fresh install. unnamed: the name the active one gets if it never had one (what the page calls it). Returns the
    stored one's id, or None when the active one held nothing to keep."""
    _begin(dest)
    name = clean_name(name)
    plays = playthroughs(dest)
    _check_unique(plays, name, unnamed)
    j = {'op': 'new', 'name': name, 'created': time.time(), 'done': 0, **_store_active(dest, plays[0], unnamed)}
    _switch(dest, j)
    return j['out'].rpartition('/')[2] or None


def switch_playthrough(dest, pid, unnamed=''):
    """Stored playthrough pid becomes the active one; the active one is stored (unnamed: as new_playthrough)."""
    _begin(dest)
    plays = playthroughs(dest)
    if not _safe_id(pid) or not any(t.id == pid for t in plays):
        raise SaveError('no_playthrough', name=str(pid))
    j = {'op': 'switch', 'in': f'{PLAYS}/{pid}', 'done': 0, **_store_active(dest, plays[0], unnamed)}
    j['moves'] += [[a, b] for a, b in zip(_parts(dest, pid), _parts(dest, '', create=True))]
    _switch(dest, j)


def rename_playthrough(dest, pid, name, unnamed=''):
    """A new name; a stored one's folder follows it where it can (a folder open in Explorer keeps its old name, which
    changes nothing). Returns the playthrough's id after it."""
    _begin(dest)
    name = clean_name(name)
    plays = playthroughs(dest)
    this = next((t for t in plays if t.id == pid), None)
    if this is None:
        raise SaveError('no_playthrough', name=str(pid))
    _check_unique([t for t in plays if t is not this], name, unnamed)
    profile = profile_dir(dest)
    try:
        _write_json(profile / _parts(dest, pid)[3], {'name': name, 'created': this.created or time.time()})
    except OSError as e:
        raise SaveError('busy', detail=str(e)) from e
    if not pid or _folder_base(name).casefold() == pid.casefold():
        return pid
    folder = _folder_for(profile / PLAYS, name)
    try:
        os.rename(profile / PLAYS / pid, profile / PLAYS / folder)
    except OSError:
        return pid
    return folder


def delete_playthrough(dest, pid):
    """A stored playthrough moves whole to profile/playthroughs-deleted/<id>: nothing is deleted for good, the player
    empties that folder when they want the space back. The active one is not deleted: switch to another first."""
    _begin(dest)
    if not pid:
        raise SaveError('delete_active')
    profile = profile_dir(dest)
    src = profile / PLAYS / pid
    if not _safe_id(pid) or not src.is_dir():
        raise SaveError('no_playthrough', name=str(pid))
    out, n = profile / DELETED / pid, 1
    while os.path.lexists(out):
        n += 1
        out = profile / DELETED / f'{pid} ({n})'
    try:
        out.parent.mkdir(parents=True, exist_ok=True)
        os.rename(src, out)
    except OSError as e:
        raise SaveError('busy', detail=str(e)) from e
    return out


def game_backups(dest):
    """The game's own backups of the active playthrough's save (runtime/fs_host.c rotate_backup), newest first."""
    return [describe(p, OWN) for p in _game_backup_dirs(profile_dir(dest) / GAME_BACKUP) if is_save(p)]


def _ini_value(dest, name):
    """A key of the game folder's rekarina.ini read as runtime/cfg.c reads it: the last line wins, a REKARINA_ or TOTK_
    prefix and quotes are allowed; '' when it is not there or the file cannot be read."""
    value = ''
    try:
        lines = (Path(dest) / 'rekarina.ini').read_text(encoding='utf-8-sig', errors='replace').splitlines()
    except OSError:
        lines = []
    for line in lines:
        key, eq, rest = line.strip().partition('=')
        key = key.strip().upper()
        for prefix in ('REKARINA_', 'TOTK_'):
            key = key[len(prefix):] if key.startswith(prefix) else key
        if eq and key == name:
            value = rest.strip().strip('"').strip()
    return value


def backup_count(dest):
    """How many backups the game keeps: save_backups in the game folder's rekarina.ini (_ini_value; an empty or
    unreadable value is the default), held to the range fs_host.c save_backups holds it to."""
    value = _ini_value(dest, 'SAVE_BACKUPS')
    try:
        n = int(value)
    except ValueError:
        return GAME_BACKUPS_DEFAULT
    return max(1, min(GAME_BACKUPS_MAX, n))


def restore_game_backup(dest, path):
    """One of the game's backups becomes the save the game plays. It is copied as import_save copies, so the backup
    stays where it is; the save it replaces goes to save-before-import, where Restore previous finds it."""
    return import_save(dest, path)
