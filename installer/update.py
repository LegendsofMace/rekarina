"""The launcher's update: is there a newer Rekarina release, and getting it into this release folder.

    check()      asks for the newest release (the site's record, else GitHub) and compares it with this folder's VERSION
    download()   the release's setup archive, checked against the release's signed checksum list
    stage()      unpacks it beside the running files, ready for the swap
    restart()    starts Rekarina-Launcher.exe, which swaps the staged files in and starts the new window

Nothing of the player's goes to the network: the one request is a GET of the public release record, with the header
`User-Agent: Rekarina-Launcher/<version>` (net.py). The game dump is never downloaded or uploaded: an update brings
the tools, and the setup steps then rebuild the game from the dump the player already has.

The file the game reads
-----------------------
check() keeps its last answer in update.json in the user's application data (%APPDATA%\\Rekarina\\update.json; off
Windows $XDG_CONFIG_HOME/Rekarina/update.json), UTF-8, one JSON object. The game's runtime reads two keys of it to
show its "a newer version is out" notice, and these two keep their name, type and meaning in every later version:

    "latest"   string   the newest release's version without a leading "v" ("1.0.1"); "" when none is known
    "checked"  integer  when that was learned, seconds since 1970 (UTC)

The other keys are the launcher's own and may change: "format" (1), "current" (the version that asked), "available",
"notes" (the release text, shortened), "page" (the release's web page), "asset" ({"name", "url", "size", "digest"} of
the setup archive, or null), "sums_url" (the SHA256SUMS asset, or ""), "retry_after" (after a rate limit answer: no
request before this time). An answer of the site's feed is reused for ten minutes, one of GitHub for six hours; a check
that fails (offline, rate limit) leaves the file's "latest" as it was.

Where things are
----------------
The repository is REPO below; REKARINA_REPO ("owner/name") names another one (a fork, a test). REKARINA_UPDATE_API
replaces https://api.github.com (tests serve a release record from localhost).

FEED names the project's own site: the address of a small JSON file there, written by tools/make_rekarina_release.py
(--site-url) in the shape of GitHub's release record (tag_name, body, html_url, assets with name,
browser_download_url, size and digest), so one reader serves both. With a feed, check() asks the site first and
GitHub only when the site does not answer or answers nonsense; without one (FEED empty) GitHub is the only source.
REKARINA_UPDATE_FEED names another feed (a test, a mirror).
docs/distribution.md has the site's file layout.

The test channel
----------------
A player who turns test builds on (channel() 'test', set_channel; launcher.json "channel") is offered test builds
too: TEST_FEED lists them in the history's record shape, their files under TEST_DOWNLOADS/<version>/, signed as a
release is. A test build's version has a suffix ("2.0.0-rc.1") and version_key() orders it before the release it
leads to, so the release is offered to a player on its test builds. check() offers the newest of the newest release
and the newest test build; list_releases() lists both. On the stable channel the test list is never asked for, and a
test build on a list of releases (a GitHub pre-release) is left out.

Who vouches for a download
--------------------------
SIGNING_KEYS holds the project's Ed25519 public keys (hex). With one in it, an archive is installed only when the
release carries SHA256SUMS and SHA256SUMS.sig, the signature is one of these keys' over the bytes of SHA256SUMS
(ed25519.py), and the archive's SHA-256 is its line there: a site, a mirror or a release page that somebody else got
to write to cannot hand out another program. The key's private half signs with tools/release_sign.py and never
leaves the maintainer's machine. Without a key (the tuple empty) the archive is checked against the digest GitHub
lists for it or the unsigned SHA256SUMS, as before. An older signed release is never offered: check() only names a
release newer than this folder's VERSION, and stage() refuses an archive that holds another version than the one
asked for.

How the swap works
------------------
The window that downloads the update runs on the release folder's own Python, and Windows does not let a running
program's files be replaced. So nothing is replaced while it runs:

 1. stage() unpacks the archive into <release>/update-staging/new and, last of all, writes update-staging/ready.txt.
 2. restart() starts Rekarina-Launcher.exe and the window closes.
 3. The launcher exe (installer/launcher/rekarina.c, apply_update) sees ready.txt before it starts any Python: it
    moves each top-level entry of the release that the new one replaces into <release>/update-old-<n> and the staged
    entry into its place (renames on one disk: quick, and each either happens or does not). A running exe may be
    renamed, so the launcher moves itself too. When a move fails, because some program holds a file of the old
    release open, it moves everything back, says so, and starts the old version: the folder is never left half
    new. (Windows 11 also renames the folder of an exe that is merely running: a second Rekarina window then goes
    on from update-old-<n> until it is closed, and what it still holds is removed at a later start.)
 4. It starts the new Rekarina-Launcher.exe with --after-update. That window removes update-old-* (cleanup) and runs
    the setup steps on the remembered game folder: a step whose inputs did not change is skipped (oot.py's keys), so
    only what the release changed is rebuilt, and the shaders are prepared and warmed again when the translator or
    the runtime changed.

Only entries the archive brings are touched: temp/ (the generated code and the objects of the last build), the game
folder, its caches, rekarina.ini and the settings in the application data stay as they are.

A source checkout (no bundled Python beside VERSION, or a .git folder) is never updated this way: check() reports,
can_apply is False.

On Linux: the AppImage updates itself
-------------------------------------
On Linux the release is one file, the AppImage, and the launcher runs from its read-only mount: nothing beside the
running files can be swapped as above. The AppImage runtime names the file it was started from in APPIMAGE. An update,
or another version from the Versions page, is then that version's AppImage (Rekarina-<version>-x86_64.AppImage on the
download host, website/publish_linux.py), downloaded into .rekarina-update/ beside the file and checked against the
signed SHA256SUMS-linux exactly as the Windows archive is against SHA256SUMS (install_appimage). restart() renames it
over the file the player started (the running copy keeps its mount: the runtime holds the old file open), so the
player's path, menu entry and Steam shortcut stay right, and starts it with --after-update, which rebuilds the game
folder as step 4 above does. Versions before the first signed Linux build (LINUX_SIGNED) carry no signature and are
not installed this way: the Versions page links their AppImage instead.
"""
import binascii
import json
import os
import re
import shutil
import subprocess
import time
import urllib.error
import zipfile
from pathlib import Path

from . import ed25519, net

# Fork setting (LegendsofMace's fork): the launcher's updater asks only this fork's GitHub releases. The site feed, the
# test list and the site's download host are off (''), so nothing here asks rekarina.dev or upstream.
# To restore upstream's values:
#   REPO = 'hooxielooxie/Rekarina'
#   FEED = 'https://rekarina.dev/releases/latest.json'
#   HOME = 'https://rekarina.dev/'
#   DOWNLOADS = 'https://dl.rekarina.dev/releases'
#   TEST_FEED = 'https://rekarina.dev/releases/test.json'
#   TEST_DOWNLOADS = 'https://dl.rekarina.dev/test'
#   FORK_RELEASES = False
REPO = 'LegendsofMace/rekarina'
API = 'https://api.github.com'
FEED = ''   # the site's release record; '' leaves GitHub as the only source
HOME = 'https://github.com/LegendsofMace/rekarina/'
DOWNLOADS = ''   # the files of the site's history (docs/distribution.md); '' with no site feed
# The test channel (the Versions page's "Test builds" switch): the site's list of test builds and where their files are.
# A test build is signed like a release and never named by latest.json or releases.json, so a launcher on the stable
# channel, and every launcher made before the channel existed, never sees one.
TEST_FEED = ''   # fork setting: no test list (upstream: 'https://rekarina.dev/releases/test.json')
TEST_DOWNLOADS = ''   # fork setting: no test download host (upstream: 'https://dl.rekarina.dev/test')
# Fork setting: GitHub's /releases/latest leaves pre-releases out, and this fork publishes its test builds as GitHub
# pre-releases. True: the update check, when GitHub has no full release, and the Versions page list the fork's
# pre-releases too (never drafts). A pre-release without the project's signature is never installed: the window offers
# its release page instead (release_signed).
FORK_RELEASES = True
CHANNELS = ('stable', 'test')
# hex Ed25519 public keys of tools/release_sign.py keygen; () takes unsigned releases. The first signs the releases;
# the second is the spare whose private half is kept offline, for a release after the first is lost or leaked.
SIGNING_KEYS = ('3d2c5774c8f60fc0067af2a9f51480a7ca11f29f01c71bfdca15abbc5426a2e5',
                'e69d2622597a0ceb2cd48cf44b1db3f424518329f67e7a2bcdb7b4656858c646')
CACHE_SECONDS = 6 * 3600   # a GitHub answer: its hourly limit of requests is shared by the player's address
# An answer of the site's feed (its own server, no such limit): a test build published since shows at the next launcher
# start, not hours later (a tester was still offered the build before the newest one after starting the launcher again)
FEED_CACHE_SECONDS = 10 * 60
CHECK_TIMEOUT = 6
NOTES_CHARS = 4000
FORMAT = 1
STAGING, READY, NEW = 'update-staging', 'ready.txt', 'new'
LAUNCHER = 'Rekarina-Launcher.exe'
# what a staged release must hold to be swapped in: without these the launcher could not start again
REQUIRED = ('VERSION', LAUNCHER, 'python/pythonw.exe', 'python/python.exe', 'installer/gui_oot.py', 'installer/update.py')
# top-level names an archive never replaces: the player's build files and the update's own folders
PROTECTED = ('temp', STAGING)


class UpdateError(Exception):
    """A failure with a message id (installer/text/en.json, "update.*") and its parameters."""

    def __init__(self, id, **params):
        super().__init__(id)
        self.id, self.params = id, params


def repo():
    name = os.environ.get('REKARINA_REPO', '').strip()
    return name if re.fullmatch(r'[\w.-]+/[\w.-]+', name) else REPO


def api():
    return (os.environ.get('REKARINA_UPDATE_API', '').strip() or API).rstrip('/')


def feed():
    return os.environ.get('REKARINA_UPDATE_FEED', '').strip() or FEED


def test_feed():
    return os.environ.get('REKARINA_UPDATE_TEST_FEED', '').strip() or TEST_FEED


def test_downloads():
    return (os.environ.get('REKARINA_UPDATE_TEST_DOWNLOADS', '').strip() or TEST_DOWNLOADS).rstrip('/')


def channel(root=None):
    """'test' when the player turned test builds on (launcher.json "channel"; REKARINA_UPDATE_CHANNEL overrides it),
    else 'stable'. A launcher that is a test build itself (root's version, when given) follows the test channel while
    the player has not chosen: the first test build went out by its link, and a tester who never turned the switch on
    was offered no later one. launcher.json is the user's, shared by every game folder, so nothing is written here."""
    name = os.environ.get('REKARINA_UPDATE_CHANNEL', '').strip().lower()
    if name not in CHANNELS:
        name = launcher_state().get('channel')
    if name not in CHANNELS and root is not None and '-rc.' in net.local_version(root):   # (not a checkout's -dev)
        name = 'test'
    return name if name in CHANNELS else 'stable'


def set_channel(name):
    """Follow the 'stable' or 'test' channel from now on. The last update answer is dropped, so the next check asks
    the chosen channel at once. False when launcher.json could not be written."""
    if name not in CHANNELS:
        raise ValueError(f'no channel {name!r}')
    saved = set_launcher_state(channel=name)
    cache = load_cache()
    if cache:
        save_cache({**cache, 'checked': 0, 'retry_after': 0})
    return saved


def signing_keys():
    """The public keys as bytes; a text that is not 32 bytes of hex is a mistake in this file, not a missing key."""
    return [bytes.fromhex(k) for k in SIGNING_KEYS]


def state_dir():
    # (under RecompLauncher its data folder, RECOMPLAUNCHER_DATA: its games write nothing outside their folder)
    data = os.environ.get('RECOMPLAUNCHER_DATA') if under_recomplauncher() else None
    if data:
        return Path(data)
    base = os.environ.get('APPDATA') if os.name == 'nt' else os.environ.get('XDG_CONFIG_HOME')
    return Path(base or Path.home() / '.config') / 'Rekarina'


def state_path():
    return state_dir() / 'update.json'


def parse_version(text):
    """'v1.2.10' -> (1, 2, 10): the leading numbers of a version, whatever follows them ('1.0.0-rc1', '1.0.0+abc').
    () for a text without one."""
    m = re.match(r'\s*[vV]?(\d+(?:\.\d+)*)', text or '')
    return tuple(int(n) for n in m.group(1).split('.')) if m else ()


def version_key(text):
    """The order of releases: the numbers (1.0 is 1.0.0), then a test build before the release it leads to
    ('2.0.0-rc.1' < '2.0.0-rc.2' < '2.0.0'; any '-' suffix is a test build, its last number counts), build metadata
    after '+' ignored. () for a text without a version. Two versions are one release when their keys are equal."""
    m = re.match(r'\s*[vV]?(\d+(?:\.\d+)*)(-[0-9A-Za-z.-]*)?', text or '')
    if not m:
        return ()
    numbers = tuple(int(n) for n in m.group(1).split('.'))
    numbers = numbers + (0,) * (4 - len(numbers)) if len(numbers) < 4 else numbers
    if not m.group(2):
        return numbers + (1, 0)
    last = re.findall(r'\d+', m.group(2))
    return numbers + (0, int(last[-1]) if last else 0)


def is_test_version(text):
    """True for a test build's version ('2.0.0-rc.1'): a release has numbers only."""
    key = version_key(text)
    return bool(key) and key[-2] == 0


# Suffixes that lead to a numbered release: the bare release is newer. Other suffixes (fork builds such as
# -foundation-N) keep their own order by version_key and are not superseded by that bare release.
_PRERELEASE_SUFFIX = re.compile(r'^-(?:rc|alpha|beta|dev)(?:[.-]|$)', re.I)


def _version_suffix(text):
    m = re.match(r'\s*[vV]?\d+(?:\.\d+)*(-[0-9A-Za-z.-]*)?', text or '')
    return (m.group(1) or '') if m else ''


def newer(candidate, current):
    """True when version text candidate is a later release than current (1.0 equals 1.0.0; a test build comes before
    its release; no version is never newer). A bare same-number release is not newer than a fork build suffix
    (-foundation-N and the like); -rc/-alpha/-beta/-dev still lose to their release."""
    a, b = version_key(candidate), version_key(current)
    if not a or a <= b:
        return False
    # Same leading numbers: bare 2.0.10 must not beat 2.0.10-foundation-2 (fork setting), while bare 2.0.0 still
    # beats 2.0.0-rc.3.
    cand_suf, cur_suf = _version_suffix(candidate), _version_suffix(current)
    if (not cand_suf and cur_suf and parse_version(candidate) == parse_version(current)
            and not _PRERELEASE_SUFFIX.match(cur_suf)):
        return False
    return True


def under_recomplauncher():
    """RecompLauncher installed this folder (it sets RECOMPLAUNCHER=1 for every program it starts): it delivers the
    updates, so nothing here asks for one or installs one (its docs/DEVELOPERS.md: never update yourself under it)."""
    return os.environ.get('RECOMPLAUNCHER') == '1'


def can_apply(root=None):
    """True in a release folder: its own Python and launcher beside VERSION, and no checkout around it. On Linux: run
    from an AppImage whose folder can be written (appimage()). Never under RecompLauncher."""
    if under_recomplauncher():
        return False
    if appimage():
        return True
    root = Path(root or net.ROOT)
    return (os.name == 'nt' and (root / 'VERSION').is_file() and (root / 'python' / 'pythonw.exe').is_file()
            and (root / LAUNCHER).is_file() and not (root / '.git').exists() and not (root.parent / '.git').exists())


def load_cache():
    try:
        data = json.loads(state_path().read_text(encoding='utf-8'))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def save_cache(data):
    """Replace update.json in one step, so the game never reads half a file. A profile that cannot be written only
    costs the reuse of the answer."""
    path = state_path()
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_name(path.name + '.tmp')
        with open(tmp, 'w', encoding='utf-8', newline='\n') as f:
            json.dump(data, f, indent=1, ensure_ascii=False)
            f.write('\n')
        os.replace(tmp, path)
    except OSError:
        pass


def trim_notes(body):
    text = (body or '').replace('\r\n', '\n').replace('\r', '\n').strip()
    if len(text) > NOTES_CHARS:
        cut = text.rfind('\n', 0, NOTES_CHARS)
        text = text[:cut if cut > NOTES_CHARS // 2 else NOTES_CHARS].rstrip() + '\n...'
    return text


def asset_name(version):
    return f'Rekarina-Setup-{version}-windows.zip'


def read_release(record):
    """The cache fields of a GitHub release record; ValueError when it is not one."""
    if not isinstance(record, dict) or not isinstance(record.get('tag_name'), str):
        raise ValueError('no tag_name')
    version = record['tag_name'].strip().lstrip('vV')
    if not parse_version(version):
        raise ValueError(f'tag {record["tag_name"]!r} is not a version')
    asset, sums, sig = None, '', ''
    for a in record.get('assets') or []:
        if not isinstance(a, dict):
            continue
        if a.get('name') == asset_name(version) and a.get('browser_download_url'):
            asset = {'name': a['name'], 'url': a['browser_download_url'], 'size': int(a.get('size') or 0),
                     'digest': a.get('digest') or ''}
        elif a.get('name') == 'SHA256SUMS' and a.get('browser_download_url'):
            sums = a['browser_download_url']
        elif a.get('name') == 'SHA256SUMS.sig' and a.get('browser_download_url'):
            sig = a['browser_download_url']
    return {'latest': version, 'notes': trim_notes(record.get('body')), 'page': record.get('html_url') or '',
            'asset': asset, 'sums_url': sums, 'sig_url': sig}


def ask_release():
    """The newest release's cache fields: from the site's feed when there is one and it answers with a release
    record, else from GitHub. The errors of the GitHub request are the caller's to sort."""
    url = feed()
    if url:
        try:
            with net.open_url(url, CHECK_TIMEOUT, {'Accept': 'application/json'}) as r:
                return {**read_release(json.loads(r.read(4 << 20).decode('utf-8'))), 'source': 'feed'}
        except net.NET_ERRORS as e:
            if isinstance(e, urllib.error.HTTPError):
                e.close()
        except (ValueError, TypeError, UnicodeDecodeError):
            pass
    try:
        with net.open_url(f'{api()}/repos/{repo()}/releases/latest', CHECK_TIMEOUT,
                          {'Accept': 'application/vnd.github+json', 'X-GitHub-Api-Version': '2022-11-28'}) as r:
            return {**read_release(json.loads(r.read(4 << 20).decode('utf-8'))), 'source': 'github'}
    except urllib.error.HTTPError as e:
        # Fork setting: GitHub answers 404 to /releases/latest while the repository has only pre-releases. The newest
        # pre-release of the list is then the newest release (never a draft).
        if not (FORK_RELEASES and e.code == 404):
            raise
        e.close()
    return {**github_newest_prerelease(), 'source': 'github'}


def github_newest_prerelease():
    """read_release()'s fields of the newest pre-release GitHub lists for the repository (drafts left out). The
    errors of the request are the caller's to sort; ValueError when the list holds none."""
    with net.open_url(f'{api()}/repos/{repo()}/releases?per_page=50', CHECK_TIMEOUT,
                      {'Accept': 'application/vnd.github+json', 'X-GitHub-Api-Version': '2022-11-28'}) as r:
        records = json.loads(r.read(8 << 20).decode('utf-8'))
    best = None
    for record in records if isinstance(records, list) else []:
        if not isinstance(record, dict) or record.get('draft'):
            continue
        try:
            fields = read_release(record)
        except (ValueError, TypeError):
            continue
        if best is None or version_key(fields['latest']) > version_key(best['latest']):
            best = fields
    if best is None:
        raise ValueError('no release in the list')
    return best


def release_signed(info):
    """False when SIGNING_KEYS is set and the release lists no SHA256SUMS or no SHA256SUMS.sig: download() would refuse
    it (expected_sha256, update.bad_signature), so the window offers its release page instead of an install."""
    return not signing_keys() or bool(info.get('sums_url') and info.get('sig_url'))


def result(cache, current, status, reason='', root=None):
    latest = cache.get('latest') or ''
    available = newer(latest, current)   # also from an older answer when this check failed: the release is still out
    files = {'asset': cache.get('asset'), 'sums_url': cache.get('sums_url') or '', 'sig_url': cache.get('sig_url') or ''}
    if appimage():   # the version's AppImage, not the Windows archive the record names
        files = linux_files(latest)
    return {'status': 'available' if available else status, 'available': available, 'current': current,
            'version': latest, 'notes': cache.get('notes') or '', 'page': cache.get('page') or '',
            **files, 'checked': cache.get('checked') or 0,
            'can_apply': can_apply(root) and release_signed(files), 'reason': reason}


def check(root=None, force=False, now=None):
    """Is a newer release out? Never raises and never waits longer than CHECK_TIMEOUT per source (the site's feed
    when there is one, then GitHub).

    Returns {'status': 'available' | 'current' | 'kept' | 'unknown', 'available', 'current', 'version' (the newest known, ''
    when none), 'notes', 'page', 'asset', 'sums_url', 'sig_url', 'checked', 'can_apply', 'reason'}. 'unknown' (offline, rate
    limit, no release published yet, an answer that makes no sense) carries its reason for the log, not for the
    player: the window shows nothing alarming. A failed check still says 'available' when an earlier answer named a
    newer release. force skips the reuse of an earlier answer and a rate limit's waiting time. 'kept': the folder runs the
    earlier version the player keeps (kept_version): nothing is asked and no update is offered; force lets it go."""
    current = net.local_version(root)
    if under_recomplauncher():   # nothing asked, nothing cached for the game's notice
        return result({}, current, 'unknown', 'recomplauncher', root=root)
    now = int(time.time() if now is None else now)
    cache = load_cache()
    chan = channel(root)
    kept = kept_version()   # an earlier version the player installed from the Versions page and keeps
    if kept and (force or version_key(kept) != version_key(current)):
        set_kept_version('')   # Check for updates lets it go; another version than the kept one runs here now
    elif kept:
        if newer(cache.get('latest') or '', current):   # the game's notice reads update.json: no newer one is named
            cache = {**cache, 'latest': current, 'available': False}
            save_cache(cache)
        return {**result(cache, current, 'kept', root=root), 'kept': kept}
    if not force:
        reuse = FEED_CACHE_SECONDS if cache.get('source') in ('feed', 'test') else CACHE_SECONDS
        if (cache.get('current') == current and cache.get('latest') and (cache.get('channel') or 'stable') == chan
                and 0 <= now - int(cache.get('checked') or 0) < reuse):
            return result(cache, current, 'current', root=root)
        if now < int(cache.get('retry_after') or 0):
            return result(cache, current, 'unknown', 'rate_limit', root=root)
    try:
        fields = ask_release()
    except urllib.error.HTTPError as e:
        e.close()
        if e.code in (403, 429):   # the hourly limit of requests without an account, shared by the player's address
            reset = e.headers.get('X-RateLimit-Reset', '') if e.headers else ''
            wait_until = int(reset) if reset.isdigit() else now + 3600
            save_cache({**cache, 'format': FORMAT, 'latest': cache.get('latest') or '', 'checked': int(cache.get('checked') or 0),
                        'retry_after': min(wait_until, now + 3600)})
            return result(cache, current, 'unknown', 'rate_limit', root=root)
        return result(cache, current, 'unknown', 'no_release' if e.code == 404 else f'http_{e.code}', root=root)
    except net.NET_ERRORS:
        return result(cache, current, 'unknown', 'offline', root=root)
    except (ValueError, TypeError, UnicodeDecodeError):
        return result(cache, current, 'unknown', 'bad_reply', root=root)
    if chan == 'test':
        # the newest test build, when it is later than the newest release; the test list failing leaves the release
        try:
            tests = ask_test_releases()
        except (*net.NET_ERRORS, ValueError, TypeError, UnicodeDecodeError):
            tests = []
        if tests and newer(tests[0]['latest'], fields['latest']):
            fields = {k: tests[0][k] for k in ('latest', 'notes', 'page', 'asset', 'sums_url', 'sig_url')}
            fields['source'] = 'test'
    cache = {'format': FORMAT, **fields, 'checked': now, 'current': current, 'channel': chan,
             'available': newer(fields['latest'], current)}
    save_cache(cache)
    return result(cache, current, 'current', root=root)


# ---- download -----------------------------------------------------------------------------------------------------

def small_file(url):
    """A release's checksum list or its signature: at most 1 MiB. UpdateError when it does not arrive."""
    try:
        with net.open_url(url, 30) as r:
            return r.read(1 << 20)
    except net.NET_ERRORS as e:
        if isinstance(e, urllib.error.HTTPError):
            e.close()
        raise UpdateError('update.download_failed', reason=str(e) or type(e).__name__) from None


def signed_by_us(sums, signature_text):
    """True when the text of SHA256SUMS.sig (128 hex digits) is the signature of one of SIGNING_KEYS over sums."""
    try:
        signature = binascii.unhexlify(signature_text.strip())
    except (binascii.Error, ValueError):
        return False
    return any(ed25519.verify(key, sums, signature) for key in signing_keys())


def expected_sha256(info):
    """The SHA-256 the archive must have. With SIGNING_KEYS: its line in the release's SHA256SUMS, after that file's
    signature was checked (the module text, "Who vouches for a download"); UpdateError update.bad_signature when
    the release has no signature or another one. Without keys: the digest GitHub lists for the asset, else its line
    in SHA256SUMS; UpdateError when the release offers neither: an archive nobody vouches for is not installed."""
    asset = info.get('asset') or {}
    signed = bool(signing_keys())
    digest = (asset.get('digest') or '').strip().lower()
    if not signed and digest.startswith('sha256:') and re.fullmatch(r'[0-9a-f]{64}', digest[7:]):
        return digest[7:]
    if signed and not (info.get('sums_url') and info.get('sig_url')):
        raise UpdateError('update.bad_signature', name=asset.get('name') or '')
    if info.get('sums_url'):
        sums = small_file(info['sums_url'])
        if signed and not signed_by_us(sums, small_file(info['sig_url']).decode('ascii', 'replace')):
            raise UpdateError('update.bad_signature', name=asset.get('name') or '')
        text = sums.decode('utf-8', 'replace')
        for line in text.splitlines():
            m = re.fullmatch(r'\s*([0-9a-fA-F]{64})\s+\*?(.+?)\s*', line)
            if m and m.group(2) == asset.get('name'):
                return m.group(1).lower()
    raise UpdateError('update.unverified', name=asset.get('name') or '')


def download(info, folder, progress=None, cancel=None, sleep=None):
    """The setup archive of check()'s answer into folder: four tries with a growing pause, then the size and the
    SHA-256 must be the release's. Returns its path. UpdateError; net.Cancelled when cancel() said so."""
    asset = info.get('asset')
    if not asset or not asset.get('url'):
        raise UpdateError('update.no_asset', version=info.get('version') or '', name=asset_name(info.get('version') or ''))
    sha256 = expected_sha256(info)
    target = Path(folder) / asset['name']
    try:
        net.fetch_file(asset['url'], target, asset.get('size') or None, sha256, progress, cancel, tries=4, sleep=sleep)
    except net.DownloadError as e:
        raise UpdateError('update.download_failed', reason=str(e)) from None
    except OSError as e:
        raise UpdateError('update.write_failed', path=str(folder), reason=str(e)) from None
    return target


# ---- stage --------------------------------------------------------------------------------------------------------

def safe_parts(name):
    """The path parts of a zip member, or None for one that would leave the folder it is unpacked into."""
    parts = [p for p in name.replace('\\', '/').split('/') if p not in ('', '.')]
    if not parts or name.startswith(('/', '\\')) or any(p == '..' or ':' in p for p in parts):
        return None
    return parts


def stage(archive, root, version, progress=None, cancel=None):
    """Unpack the release archive into <root>/update-staging/new and mark it ready for the launcher exe's swap (the
    module text, step 1). The archive's one top folder (the release's name) is dropped. Checked before the mark is
    written: the archive holds the version it is named for and everything a launcher needs to start. Returns the
    staging folder. UpdateError."""
    root, archive = Path(root), Path(archive)
    staging = root / STAGING
    new = staging / NEW
    try:
        (staging / READY).unlink(missing_ok=True)   # first: a half-unpacked folder must never look ready
        shutil.rmtree(new, ignore_errors=True)
        if new.exists():
            raise UpdateError('update.write_failed', path=str(new), reason='the old staging folder could not be removed')
        with zipfile.ZipFile(archive) as z:
            members = [(m, safe_parts(m.filename)) for m in z.infolist() if not m.is_dir()]
            if any(parts is None for _, parts in members):
                raise UpdateError('update.bad_archive', reason='a member path leaves the folder')
            tops = {parts[0] for _, parts in members}
            strip = 1 if len(tops) == 1 and all(len(parts) > 1 for _, parts in members) else 0
            total = sum(m.file_size for m, _ in members)
            free = shutil.disk_usage(root).free
            if free < total + (64 << 20):
                raise UpdateError('update.no_space', path=str(root), need=round((total + (64 << 20)) / 1e9, 1),
                                  free=round(free / 1e9, 1))
            done = 0
            for m, parts in members:
                if cancel and cancel():
                    raise net.Cancelled
                rel = parts[strip:]
                if not rel or rel[0].lower() in PROTECTED or rel[0].lower().startswith('update-old'):
                    continue
                target = new.joinpath(*rel)
                target.parent.mkdir(parents=True, exist_ok=True)
                with z.open(m) as src, open(target, 'wb') as out:
                    shutil.copyfileobj(src, out, 1 << 20)
                try:   # the archive's file times, as an unpacker would set them
                    stamp = time.mktime(m.date_time + (0, 0, -1))
                    os.utime(target, (stamp, stamp))
                except (OverflowError, ValueError, OSError):
                    pass
                done += m.file_size
                if progress:
                    progress(done, total)
        lacking = [r for r in REQUIRED if not (new / r).is_file()]
        if lacking:
            raise UpdateError('update.bad_archive', reason='it lacks ' + ', '.join(lacking))
        staged = (new / 'VERSION').read_text(encoding='utf-8').strip()
        if version_key(staged) != version_key(version):
            raise UpdateError('update.bad_archive', reason=f'it holds version {staged}, not {version}')
        with open(staging / READY, 'w', encoding='utf-8', newline='\n') as f:
            f.write(staged + '\n')
    except zipfile.BadZipFile as e:
        raise UpdateError('update.bad_archive', reason=str(e)) from None
    except OSError as e:
        raise UpdateError('update.write_failed', path=str(staging), reason=str(e)) from None
    return new


def staged_version(root=None):
    """The version waiting in update-staging for the launcher exe's swap (on Linux: the AppImage waiting beside the
    running one for restart()), or ''."""
    if appimage():
        return appimage_staged()[0]
    root = Path(root or net.ROOT)
    try:
        return (root / STAGING / READY).read_text(encoding='utf-8').strip() if (root / STAGING / NEW).is_dir() else ''
    except OSError:
        return ''


def install(info, root=None, report=None, cancel=None):
    """download() and stage() for the window: report(step, state, done, total) with the steps of STEPS. Returns the
    staging folder. UpdateError when the folder is not a release (a checkout only reports); net.Cancelled."""
    root = Path(root or net.ROOT)
    report = report or (lambda *a: None)
    if appimage():
        return install_appimage(info, report, cancel)
    if not can_apply(root):
        raise UpdateError('update.dev_only')
    folder = root / STAGING / 'download'
    try:
        shutil.rmtree(folder, ignore_errors=True)
        folder.mkdir(parents=True, exist_ok=True)
    except OSError as e:
        raise UpdateError('update.write_failed', path=str(folder), reason=str(e)) from None
    report('update_download', 'started', None, None)
    archive = download(info, folder, lambda done, total: report('update_download', 'progress', done, total), cancel)
    report('update_download', 'done', None, None)
    report('update_unpack', 'started', None, None)
    try:
        new = stage(archive, root, info['version'], lambda done, total: report('update_unpack', 'progress', done, total), cancel)
    finally:
        shutil.rmtree(folder, ignore_errors=True)
    report('update_unpack', 'done', None, None)
    return new


STEPS = ('update_download', 'update_unpack', 'update_restart')


# ---- an earlier version --------------------------------------------------------------------------------------------
# The launcher's Versions page (gui_oot.py) lists every release and installs the one the player picks, an earlier one
# included, the way an update is installed: install() with that release's info, so the archive is downloaded and checked
# against the signed checksum list exactly as an update's, and stage() takes only an archive of the version asked for.
# The list is the site's history, releases.json beside its latest.json (website/publish_release.py keeps it: every
# published version with its date, notes and files), else GitHub's list of releases. An earlier version stays: the
# launcher keeps it (launcher.json "kept_version") and check() offers no update while the folder runs that version,
# until Check for updates (check(force=True)) lets it go. A version older than the one that brings this flag offers
# updates again by itself: it does not know the flag.

def releases_url():
    """The site's list of releases: REKARINA_UPDATE_RELEASES, else releases.json beside the feed; '' without a feed."""
    url = os.environ.get('REKARINA_UPDATE_RELEASES', '').strip()
    if url:
        return url
    url = feed()
    return url.rsplit('/', 1)[0] + '/releases.json' if '/' in url else ''


def downloads():
    """Where the site's history says the files are: <downloads>/<version>/<name> (docs/distribution.md)."""
    return (os.environ.get('REKARINA_UPDATE_DOWNLOADS', '').strip() or DOWNLOADS).rstrip('/')


def release_entry(record, files_at=None):
    """read_release()'s fields of one record plus 'date' (YYYY-MM-DD, '' unknown) and 'xlate_id' (the translator's
    identity; '' unknown). A record is GitHub's shape (tag_name, assets, published_at) or the site history's
    (website/publish_release.py: version, date, notes, files of name, size and sha256, each at <downloads>/<version>/,
    or at <files_at>/<version>/ for the test list; SHA256SUMS.sig beside them, unlisted). ValueError when it is
    neither."""
    if isinstance(record, dict) and 'tag_name' not in record and isinstance(record.get('version'), str):
        version = record['version'].strip().lstrip('vV')
        if not parse_version(version) or not isinstance(record.get('files'), list):
            raise ValueError('not a release of the history')
        base = f'{files_at or downloads()}/{version}'
        assets = [{'name': f['name'], 'browser_download_url': f'{base}/{f["name"]}', 'size': int(f.get('size') or 0),
                   'digest': 'sha256:' + f['sha256'] if f.get('sha256') else ''}
                  for f in record['files'] if isinstance(f, dict) and isinstance(f.get('name'), str)]
        if any(a['name'] == 'SHA256SUMS' for a in assets):
            assets.append({'name': 'SHA256SUMS.sig', 'browser_download_url': f'{base}/SHA256SUMS.sig'})
        record = {'tag_name': 'v' + version, 'body': record.get('notes') or '', 'assets': assets,
                  'html_url': f'{HOME}releases/', 'published_at': record.get('date') or '',
                  'xlate_id': record.get('xlate_id') or ''}
    fields = read_release(record)
    date = record.get('published_at') or record.get('created_at') or ''
    return {**fields, 'date': date[:10] if isinstance(date, str) else '',
            'xlate_id': record.get('xlate_id') if isinstance(record.get('xlate_id'), str) else ''}


def history_entries(data, files_at=None):
    """[release_entry] of a list of releases ({"releases": [...]} or a bare list), the newest first. ValueError when
    it holds none."""
    records = data.get('releases') if isinstance(data, dict) else data
    if not isinstance(records, list):
        raise ValueError('no list of releases')
    out = []
    for r in records:
        try:
            e = release_entry(r, files_at)
        except (ValueError, TypeError):
            continue   # a draft or a record of another shape: left out, the rest stay
        if files_at is None and is_test_version(e['latest']) and not FORK_RELEASES:
            continue   # a test build on a list of releases: only the test channel lists those (fork setting: listed)
        if files_at is None and isinstance(r, dict) and r.get('prerelease') and not FORK_RELEASES:
            continue   # a GitHub pre-release: only the test channel lists those (fork setting: FORK_RELEASES lists them)
        out.append(e)
    if not out:
        raise ValueError('no release in the list')
    return sorted(out, key=lambda e: version_key(e['latest']), reverse=True)


def ask_test_releases():
    """[release_entry] of every test build on the site's test list, the newest first ([] when the list is empty or
    missing). Network errors and a list that makes no sense are the caller's to sort."""
    if not test_feed():   # fork setting: no test list, nothing to ask
        return []
    try:
        with net.open_url(test_feed(), CHECK_TIMEOUT, {'Accept': 'application/json'}) as r:
            data = json.loads(r.read(8 << 20).decode('utf-8'))
    except urllib.error.HTTPError as e:
        e.close()
        if e.code == 404:
            return []   # no test build was ever published
        raise
    try:
        return [{**e, 'test': True} for e in history_entries(data, test_downloads())]
    except ValueError:
        if isinstance(data, dict) and data.get('releases') == []:
            return []   # every test build was pulled
        raise


def ask_releases():
    """[release_entry] of every release, the newest first, and the source ('feed' or 'github'). The errors of the
    GitHub request are the caller's to sort."""
    def entries(data):
        return history_entries(data)

    url = releases_url()
    if url:
        try:
            with net.open_url(url, CHECK_TIMEOUT, {'Accept': 'application/json'}) as r:
                return entries(json.loads(r.read(8 << 20).decode('utf-8'))), 'feed'
        except net.NET_ERRORS as e:
            if isinstance(e, urllib.error.HTTPError):
                e.close()
        except (ValueError, TypeError, UnicodeDecodeError):
            pass
    with net.open_url(f'{api()}/repos/{repo()}/releases?per_page=50', CHECK_TIMEOUT,
                      {'Accept': 'application/vnd.github+json', 'X-GitHub-Api-Version': '2022-11-28'}) as r:
        return entries(json.loads(r.read(8 << 20).decode('utf-8'))), 'github'


def xlate_id(root=None):
    """The translator identity of this release folder (bin/rekarina_xlate.id, an older folder's totk_xlate.id); ''."""
    root = Path(root or net.ROOT)
    for name in ('rekarina_xlate.id', 'totk_xlate.id'):
        try:
            return (root / 'bin' / name).read_text(encoding='utf-8').strip()
        except OSError:
            continue
    return ''


def linux_appimage_url(version, test):
    """The Linux AppImage of a version on the download host (website/publish_linux.py), '' before Linux builds existed:
    test builds since 2.0.0-rc.9, releases since 2.0.0."""
    first = '2.0.0-rc.9' if test else '2.0.0'
    host = test_downloads() if test else downloads()
    if not version or not host or version_key(version) < version_key(first):   # fork setting: no download host, no link
        return ''
    return f'{host}/{version}/{appimage_name(version)}'


# ---- Linux: the AppImage updates itself (the module text, "On Linux") ------------------------------------------------

APPIMAGE_STAGE = '.rekarina-update'                      # beside the AppImage: the download and its ready mark
LINUX_SIGNED = {'test': '2.0.5-rc.4', 'stable': '2.0.5'}   # the first versions whose SHA256SUMS-linux is signed


def appimage_name(version):
    return f'Rekarina-{version}-x86_64.AppImage'


def appimage():
    """The AppImage this launcher was started from (APPIMAGE, set by the AppImage runtime), when it is a file whose
    folder can be written; None otherwise (Windows, a source checkout, an AppImage on a read-only disk)."""
    name = os.environ.get('APPIMAGE', '').strip()
    if not name:
        return None
    path = Path(name)
    try:
        return path if path.is_file() and os.access(path.parent, os.W_OK | os.X_OK) else None
    except OSError:
        return None


def linux_files(version, test=None):
    """The download fields (asset, sums_url, sig_url) of a version's AppImage; asset None for a version before the first
    signed Linux build of its channel, or before Linux builds existed."""
    test = is_test_version(version) if test is None else bool(test)
    url = linux_appimage_url(version, test)
    if not url or version_key(version) < version_key(LINUX_SIGNED['test' if test else 'stable']):
        return {'asset': None, 'sums_url': '', 'sig_url': ''}
    base = url.rsplit('/', 1)[0]
    return {'asset': {'name': appimage_name(version), 'url': url, 'size': 0, 'digest': ''},
            'sums_url': base + '/SHA256SUMS-linux', 'sig_url': base + '/SHA256SUMS-linux.sig'}


def appimage_staged():
    """(version, path) of the AppImage waiting beside the running one, or ('', None)."""
    image = appimage()
    if not image:
        return '', None
    try:
        lines = (image.parent / APPIMAGE_STAGE / READY).read_text(encoding='utf-8').split('\n')
    except OSError:
        return '', None
    if len(lines) < 2 or not lines[0].strip() or not lines[1].strip() or '/' in lines[1] or lines[1].strip() in ('.', '..'):
        return '', None
    path = image.parent / APPIMAGE_STAGE / lines[1].strip()
    return (lines[0].strip(), path) if path.is_file() else ('', None)


def install_appimage(info, report=None, cancel=None):
    """download() of a version's AppImage beside the running one, checked as an update's archive is (signed
    SHA256SUMS-linux), made executable and marked ready for restart(). Returns its path. UpdateError; net.Cancelled."""
    report = report or (lambda *a: None)
    image = appimage()
    if not image:
        raise UpdateError('update.dev_only')
    version = info.get('version') or ''
    if not (info.get('asset') or {}).get('url'):
        raise UpdateError('update.no_asset', version=version, name=appimage_name(version))
    folder = image.parent / APPIMAGE_STAGE
    try:
        (folder / READY).unlink(missing_ok=True)   # first: a half-downloaded file must never look ready
        folder.mkdir(exist_ok=True)
        for old in folder.glob('*.AppImage'):
            old.unlink()
    except OSError as e:
        raise UpdateError('update.write_failed', path=str(folder), reason=str(e)) from None
    report('update_download', 'started', None, None)
    got = download(info, folder, lambda done, total: report('update_download', 'progress', done, total), cancel)
    report('update_download', 'done', None, None)
    report('update_unpack', 'started', None, None)
    try:
        with open(got, 'rb') as f:
            head = f.read(16)
        if head[:4] != b'\x7fELF' or head[8:11] != b'AI\x02':   # an ELF that carries the type-2 AppImage mark
            raise UpdateError('update.bad_archive', reason='it is not an AppImage')
        os.chmod(got, 0o755)
        with open(folder / READY, 'w', encoding='utf-8', newline='\n') as f:
            f.write(f'{version}\n{got.name}\n')
    except OSError as e:
        raise UpdateError('update.write_failed', path=str(folder), reason=str(e)) from None
    report('update_unpack', 'done', None, None)
    return got


def restart_appimage(image, arguments=()):
    """Rename the AppImage waiting beside the running one over it, then start the file the player started, with
    --after-update when a version was swapped in. False when it did not start."""
    _, new = appimage_staged()
    args = list(arguments)
    if new:
        try:
            os.replace(new, image)   # one rename on one disk: the old file stays open in the running mount
            (image.parent / APPIMAGE_STAGE / READY).unlink(missing_ok=True)
            if '--after-update' not in args:
                args.append('--after-update')
        except OSError:
            return False
    # the runtime of the new file sets these for its own mount; the old mount's paths must not reach it
    env = {k: v for k, v in os.environ.items() if k not in ('APPIMAGE', 'APPDIR', 'ARGV0', 'OWD', 'TCL_LIBRARY', 'TK_LIBRARY')}
    try:
        subprocess.Popen([str(image), *args], cwd=str(image.parent), close_fds=True, start_new_session=True, env=env)
        return True
    except OSError:
        return False


def list_releases(root=None):
    """Every release for the Versions page: {'status': 'listed' | 'unknown', 'reason', 'current', 'kept', 'releases':
    [{'version', 'date', 'notes', 'page', 'asset', 'sums_url', 'sig_url', 'installed', 'newest', 'shaders' ('same': the same
    translator as this folder's, 'other': another one, the shaders are prepared again; '': not known), 'can_apply',
    'test' (a test build)}], 'channel' ('stable' | 'test'), 'test_reason' (why the test builds are missing)}. On the
    test channel the test builds are listed with the releases. Never raises, never waits longer than CHECK_TIMEOUT per
    source."""
    current = net.local_version(root)
    out = {'status': 'unknown', 'reason': '', 'current': current, 'kept': kept_version() == current, 'releases': []}
    try:
        entries, _ = ask_releases()
    except urllib.error.HTTPError as e:
        e.close()
        out['reason'] = 'rate_limit' if e.code in (403, 429) else 'no_release' if e.code == 404 else f'http_{e.code}'
        return out
    except net.NET_ERRORS:
        out['reason'] = 'offline'
        return out
    except (ValueError, TypeError, UnicodeDecodeError):
        out['reason'] = 'bad_reply'
        return out
    out['channel'] = channel(root)
    if out['channel'] == 'test':
        # the test builds join the list in their place (a test build before the release it leads to); when their list
        # cannot be read the releases are still shown, and test_reason says why the test builds are not
        try:
            tests = ask_test_releases()
        except urllib.error.HTTPError as e:
            e.close()
            tests, out['test_reason'] = [], f'http_{e.code}'
        except net.NET_ERRORS:
            tests, out['test_reason'] = [], 'offline'
        except (ValueError, TypeError, UnicodeDecodeError):
            tests, out['test_reason'] = [], 'bad_reply'
        known = {version_key(e['latest']) for e in entries}
        entries = sorted(entries + [t for t in tests if version_key(t['latest']) not in known],
                         key=lambda e: version_key(e['latest']), reverse=True)
    mine, apply, linux = xlate_id(root), can_apply(root), os.name != 'nt' or appimage() is not None
    for i, e in enumerate(entries):
        installed = version_key(e['latest']) == version_key(current)
        shaders = '' if not (mine and e['xlate_id']) else 'same' if e['xlate_id'] == mine else 'other'
        files = {'asset': e['asset'], 'sums_url': e['sums_url'], 'sig_url': e['sig_url']}
        if linux:   # the entries' translator ids are the Windows build's; a version comes as its AppImage
            shaders, files = 'linux', linux_files(e['latest'], e.get('test'))
        out['releases'].append({'version': e['latest'], 'date': e['date'], 'notes': e['notes'], 'page': e['page'],
                                **files, 'installed': installed, 'newest': i == 0, 'shaders': shaders,
                                'can_apply': apply and (linux or release_signed(files)),
                                'test': bool(e.get('test')), 'linux_url': linux_appimage_url(e['latest'], e.get('test'))})
    out['status'] = 'listed'
    return out


def launcher_state_path():
    """launcher.json in the user's application data: the launcher window's remembered state (gui_oot.py)."""
    return state_dir() / 'launcher.json'


def launcher_state():
    """launcher.json as a dict ({} when it is missing or unreadable)."""
    try:
        data = json.loads(launcher_state_path().read_text(encoding='utf-8'))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def set_launcher_state(**values):
    """Write these keys of launcher.json (a value of '' or None removes its key); the other keys stay. False when the
    file could not be written."""
    path = launcher_state_path()
    data = launcher_state()
    for key, value in values.items():
        if value in ('', None):
            data.pop(key, None)
        else:
            data[key] = value
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_name(path.name + '.tmp')
        with open(tmp, 'w', encoding='utf-8', newline='\n') as f:
            json.dump(data, f, indent=1)
        os.replace(tmp, path)
        return True
    except OSError:
        return False


def kept_version():
    """The earlier version the player chose to keep ('' none): check() offers no update while the folder runs it."""
    value = launcher_state().get('kept_version')
    return value if isinstance(value, str) else ''


def set_kept_version(version):
    """Keep version (the one being installed from the Versions page), or '' to let it go. The other keys of
    launcher.json stay. False when the file could not be written."""
    return set_launcher_state(kept_version=version or '')


def install_version(entry, root=None, report=None, cancel=None):
    """install() of a release the Versions page lists (an earlier one or the newest): the same download, signature
    check and staging as an update. An earlier version is kept (set_kept_version) once it is staged; the newest lets
    the kept one go."""
    info = {'version': entry['version'], 'asset': entry['asset'], 'sums_url': entry['sums_url'],
            'sig_url': entry['sig_url']}
    new = install(info, root, report, cancel)
    newest = entry.get('newest', False)
    set_kept_version('' if newest else entry['version'])
    return new


def restart(root=None, arguments=()):
    """Start the launcher exe, which swaps a staged update in before it opens the window. The caller closes its own
    window right after: the swap waits a few seconds for this Python to end. False when the exe did not start. On Linux
    the AppImage swaps itself (restart_appimage)."""
    image = appimage()
    if image:
        return restart_appimage(image, arguments)
    exe = Path(root or net.ROOT) / LAUNCHER
    try:
        subprocess.Popen([str(exe), *arguments], cwd=str(exe.parent), close_fds=True,
                         creationflags=subprocess.DETACHED_PROCESS if os.name == 'nt' else 0)
        return True
    except OSError:
        return False


def cleanup(root=None):
    """Remove what a finished swap left: the old release's files in update-old-* and an empty staging folder. Files
    still in use (the launcher exe that did the swap, for a moment) stay for the next start."""
    image = appimage()
    if image:   # what an AppImage update left beside the file: a download that was never swapped in
        if not appimage_staged()[0]:
            shutil.rmtree(image.parent / APPIMAGE_STAGE, ignore_errors=True)
        return
    root = Path(root or net.ROOT)
    for old in root.glob('update-old*'):
        shutil.rmtree(old, ignore_errors=True)
    if not staged_version(root):
        shutil.rmtree(root / STAGING, ignore_errors=True)
