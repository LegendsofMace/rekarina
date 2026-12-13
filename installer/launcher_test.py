"""Checks of the launcher's own parts: update.py, components.py, eta.py, net.py and what oot.py builds on them.

    python -m unittest installer.launcher_test        (from the folder that holds installer/)

No game, no graphics driver, no internet: a release record, a setup archive and component files are served from
127.0.0.1 by a server of this file, and the application data folder (update.json, timings.json) is a temp folder.
"""
import dataclasses
import hashlib
import http.server
import io
import json
import os
import shutil
import ssl
import struct
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
import zipfile
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from . import components, ed25519, eta, net, oot, update

GIB = 1 << 30


class Server:
    """A local HTTP server: routes[path] is (status, headers, body) or a function(handler) returning one. With
    ranges=True a Range header is honoured (206), as GitHub's release storage does."""

    def __init__(self, ranges=False):
        self.routes, self.hits, self.agents = {}, [], []
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                outer.hits.append(self.path)
                outer.agents.append(self.headers.get('User-Agent'))
                route = outer.routes.get(self.path)
                if route is None:
                    self.send_error(404)
                    return
                status, headers, body = route(self) if callable(route) else route
                span = self.headers.get('Range')
                if ranges and status == 200 and span and span.startswith('bytes='):
                    first, _, last = span[6:].partition('-')
                    first, last = int(first), min(int(last), len(body) - 1) if last else len(body) - 1   # "N-": to the end
                    headers = {**headers, 'Content-Range': f'bytes {first}-{last}/{len(body)}'}
                    status, body = 206, body[first:last + 1]
                self.send_response(status)
                for k, v in headers.items():
                    self.send_header(k, v)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                pass

        self.httpd = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.url = f'http://127.0.0.1:{self.httpd.server_address[1]}'
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


def release_zip(version, top='Rekarina-Setup', extra=None):
    """A stand-in for a release archive: the files update.REQUIRED names and a few more."""
    files = {'VERSION': version + '\n', 'Rekarina-Launcher.exe': 'new launcher', 'LICENSE': 'MIT',
             'python/pythonw.exe': 'new pythonw', 'python/python.exe': 'new python', 'installer/gui_oot.py': '# new',
             'installer/update.py': '# new', 'tools/package_oot.py': '# new', 'temp/should-not-land.txt': 'x'}
    files.update(extra or {})
    data = io.BytesIO()
    with zipfile.ZipFile(data, 'w', zipfile.ZIP_DEFLATED) as z:
        for name, text in files.items():
            z.writestr(f'{top}/{name}' if top else name, text)
    return data.getvalue()


def release_record(version, archive, digest=True, sums=False, base='', sig=False):
    name = update.asset_name(version)
    assets = [{'name': name, 'size': len(archive), 'browser_download_url': f'{base}/download/{name}',
               'digest': 'sha256:' + hashlib.sha256(archive).hexdigest() if digest else None}]
    if sums:
        assets.append({'name': 'SHA256SUMS', 'size': 1, 'browser_download_url': f'{base}/download/SHA256SUMS'})
    if sig:
        assets.append({'name': 'SHA256SUMS.sig', 'size': 1, 'browser_download_url': f'{base}/download/SHA256SUMS.sig'})
    return {'tag_name': 'v' + version, 'html_url': f'https://github.com/{update.REPO}/releases/tag/v{version}',
            'body': 'Notes\r\n- one\r\n- two\r\n', 'assets': assets}


class Sandbox(unittest.TestCase):
    """A temp folder as the application data folder and a local server as GitHub."""

    ranges = False

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.server = Server(self.ranges)
        self.saved = {k: os.environ.get(k) for k in ('APPDATA', 'XDG_CONFIG_HOME', 'REKARINA_UPDATE_API', 'REKARINA_REPO',
                                                     'REKARINA_UPDATE_FEED', 'NO_PROXY', 'REKARINA_UPDATE_CHANNEL',
                                                     'REKARINA_UPDATE_TEST_FEED', 'REKARINA_UPDATE_TEST_DOWNLOADS')}
        self.keys, self.feed, self.test_feed = update.SIGNING_KEYS, update.FEED, update.TEST_FEED
        update.FEED = ''                        # no test asks the real site: a feed is named per test
        update.TEST_FEED = self.server.url + '/releases/test.json'   # nor its test list: 404 here unless a test serves one
        update.SIGNING_KEYS = ()                # and none needs the project's private key: SignedTest sets its own
        os.environ.update(APPDATA=str(self.dir / 'appdata'), XDG_CONFIG_HOME=str(self.dir / 'appdata'),
                          REKARINA_UPDATE_API=self.server.url, NO_PROXY='127.0.0.1,localhost')
        for k in ('REKARINA_REPO', 'REKARINA_UPDATE_FEED', 'REKARINA_UPDATE_CHANNEL', 'REKARINA_UPDATE_TEST_FEED',
                  'REKARINA_UPDATE_TEST_DOWNLOADS'):
            os.environ.pop(k, None)
        self.latest = f'/repos/{update.REPO}/releases/latest'

    def tearDown(self):
        update.SIGNING_KEYS, update.FEED, update.TEST_FEED = self.keys, self.feed, self.test_feed
        self.server.close()
        for k, v in self.saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        self.tmp.cleanup()

    def root(self, version='1.0.0', release=True):
        """A folder that looks like an unpacked release (or, without the Python, like a checkout)."""
        root = self.dir / 'release'
        (root / 'installer').mkdir(parents=True, exist_ok=True)
        (root / 'VERSION').write_bytes(version.encode() + b'\n')
        if release:
            (root / 'python').mkdir(exist_ok=True)
            for name in ('python/pythonw.exe', 'python/python.exe', 'Rekarina-Launcher.exe'):
                (root / name).write_bytes(b'old')
        return root

    def serve_release(self, version, archive=None, **kw):
        archive = archive if archive is not None else release_zip(version)
        record = release_record(version, archive, base=self.server.url, **kw)
        self.server.routes[self.latest] = (200, {'Content-Type': 'application/json'}, json.dumps(record).encode())
        self.server.routes[f'/download/{update.asset_name(version)}'] = (200, {}, archive)
        return archive


class VersionTest(unittest.TestCase):
    def test_parse(self):
        self.assertEqual(update.parse_version('v1.2.10'), (1, 2, 10))
        self.assertEqual(update.parse_version('1.0.0-rc1'), (1, 0, 0))
        self.assertEqual(update.parse_version('1.0.0+abc123'), (1, 0, 0))
        self.assertEqual(update.parse_version('nightly'), ())

    def test_newer(self):
        self.assertTrue(update.newer('1.0.1', '1.0.0'))
        self.assertTrue(update.newer('v1.10.0', '1.9.9'))      # numbers, not text: 10 is after 9
        self.assertTrue(update.newer('2', '1.9'))
        self.assertFalse(update.newer('1.0', '1.0.0'))         # the same release
        self.assertFalse(update.newer('1.0.0', '1.0.1'))
        self.assertFalse(update.newer('', '1.0.0'))
        self.assertFalse(update.newer('garbage', '0.1'))
        self.assertTrue(update.newer('1.0.0', '0.3.10-dev'))

    def test_test_builds(self):
        """A test build comes before the release it leads to and after the releases before it."""
        self.assertTrue(update.newer('2.0.0', '2.0.0-rc.3'))     # the release is news to a player on its test build
        self.assertFalse(update.newer('2.0.0-rc.3', '2.0.0'))
        self.assertTrue(update.newer('2.0.0-rc.2', '2.0.0-rc.1'))
        self.assertTrue(update.newer('2.0.0-rc.10', '2.0.0-rc.9'))   # numbers, not text
        self.assertTrue(update.newer('2.0.0-rc.1', '1.2.10'))
        self.assertFalse(update.newer('1.2.10', '2.0.0-rc.1'))
        self.assertFalse(update.newer('2.0.0+abc', '2.0.0'))      # build metadata is not a new release
        self.assertNotEqual(update.version_key('2.0.0-rc.1'), update.version_key('2.0.0'))
        self.assertEqual(update.version_key('v2.0'), update.version_key('2.0.0'))
        self.assertTrue(update.is_test_version('2.0.0-rc.1'))
        self.assertFalse(update.is_test_version('2.0.0'))
        self.assertFalse(update.is_test_version('nightly'))

    def test_fork_build_suffixes(self):
        """A fork build with a non-prerelease suffix is not older than the bare same-number release."""
        self.assertTrue(update.newer('2.0.10-foundation-2', '2.0.10-foundation-1'))
        self.assertTrue(update.newer('2.0.10-foundation-2', '2.0.10-hdr-dlss-hud-test.1'))
        self.assertFalse(update.newer('2.0.10', '2.0.10-foundation-2'))
        self.assertFalse(update.newer('2.0.10', '2.0.10-foundation-1'))
        self.assertTrue(update.newer('2.0.11', '2.0.10-foundation-2'))
        self.assertTrue(update.newer('2.0.11-rc.1', '2.0.10-foundation-2'))
        self.assertTrue(update.newer('2.0.0', '2.0.0-rc.3'))  # prerelease suffixes still lose to the release


class CheckTest(Sandbox):
    def test_available_then_cached(self):
        root = self.root('1.0.0')
        self.serve_release('1.0.1')
        info = update.check(root, now=1000)
        self.assertEqual((info['status'], info['available'], info['version'], info['current']), ('available', True, '1.0.1', '1.0.0'))
        self.assertEqual(info['notes'], 'Notes\n- one\n- two')
        self.assertEqual(info['can_apply'], os.name == 'nt')                      # a release folder, not this checkout
        self.assertEqual(info['asset']['name'], 'Rekarina-Setup-1.0.1-windows.zip')
        self.assertEqual(self.server.agents[-1], net.user_agent())               # the one thing a request says
        self.assertRegex(net.user_agent(), r'^Rekarina-Launcher/[0-9A-Za-z.+_-]+$')
        # the file the game reads
        stored = json.loads(update.state_path().read_text(encoding='utf-8'))
        self.assertEqual((stored['latest'], stored['checked']), ('1.0.1', 1000))
        self.assertNotIn(b'\r', update.state_path().read_bytes())
        # within six hours the answer is reused, after them asked again; force asks at once
        self.assertEqual(update.check(root, now=1000 + 6 * 3600 - 1)['version'], '1.0.1')
        self.assertEqual(len(self.server.hits), 1)
        update.check(root, now=1000 + 6 * 3600 + 1)
        self.assertEqual(len(self.server.hits), 2)
        update.check(root, force=True, now=1000 + 6 * 3600 + 2)
        self.assertEqual(len(self.server.hits), 3)

    def test_current(self):
        root = self.root('1.0.1')
        self.serve_release('1.0.1')
        info = update.check(root, now=5)
        self.assertEqual((info['status'], info['available']), ('current', False))

    def test_other_version_asks_again(self):
        self.serve_release('1.0.1')
        update.check(self.root('1.0.0'), now=10)
        info = update.check(self.root('1.0.1'), now=20)   # the launcher was updated: the old answer is not its own
        self.assertEqual((info['status'], len(self.server.hits)), ('current', 2))

    def test_quiet_failures(self):
        root = self.root('1.0.0')
        self.assertEqual(update.check(root, now=1)['reason'], 'no_release')          # 404: nothing published yet
        self.server.routes[self.latest] = (200, {}, b'<html>not json')
        self.assertEqual(update.check(root, now=2)['reason'], 'bad_reply')
        self.server.routes[self.latest] = (200, {}, json.dumps({'tag_name': 'nightly'}).encode())
        self.assertEqual(update.check(root, now=3)['reason'], 'bad_reply')
        self.server.routes[self.latest] = (500, {}, b'')
        self.assertEqual(update.check(root, now=4)['status'], 'unknown')
        os.environ['REKARINA_UPDATE_API'] = 'http://127.0.0.1:9'                     # nothing listens: offline
        info = update.check(root, now=5)
        self.assertEqual((info['status'], info['reason'], info['available']), ('unknown', 'offline', False))

    def test_rate_limit_waits(self):
        root = self.root('1.0.0')
        self.server.routes[self.latest] = (403, {'X-RateLimit-Reset': '2000'}, b'{}')
        self.assertEqual(update.check(root, now=1000)['reason'], 'rate_limit')
        self.assertEqual(update.check(root, now=1500)['reason'], 'rate_limit')
        self.assertEqual(len(self.server.hits), 1)             # the second check did not ask
        self.serve_release('1.0.1')
        self.assertEqual(update.check(root, now=2001)['version'], '1.0.1')

    def test_failure_keeps_known_release(self):
        root = self.root('1.0.0')
        self.serve_release('1.0.1')
        update.check(root, now=10)
        self.server.routes[self.latest] = (500, {}, b'')
        info = update.check(root, force=True, now=20)
        self.assertEqual((info['status'], info['version']), ('available', '1.0.1'))   # the release is still out
        self.assertEqual(json.loads(update.state_path().read_text(encoding='utf-8'))['latest'], '1.0.1')

    def test_repo_override(self):
        os.environ['REKARINA_REPO'] = 'someone/fork'
        self.assertEqual(update.repo(), 'someone/fork')
        os.environ['REKARINA_REPO'] = 'not a repo; rm -rf'
        self.assertEqual(update.repo(), update.REPO)

    def test_checkout_only_reports(self):
        root = self.root('1.0.0', release=False)
        self.serve_release('1.0.1')
        info = update.check(root, now=1)
        self.assertEqual((info['available'], info['can_apply']), (True, False))
        with self.assertRaises(update.UpdateError) as e:
            update.install(info, root)
        self.assertEqual(e.exception.id, 'update.dev_only')
        release = self.root('1.0.0')
        (release / '.git').mkdir()
        self.assertFalse(update.can_apply(release))             # a checkout that also has a bundled Python


class ForkSettingTest(Sandbox):
    """The fork setting: only this fork's GitHub releases, pre-releases included, and no install of an unsigned one."""

    def test_constants(self):
        self.assertEqual(update.REPO, 'LegendsofMace/rekarina')
        # (Sandbox's setUp swaps FEED, TEST_FEED and SIGNING_KEYS for its local server: check the saved originals)
        self.assertEqual((self.feed, self.test_feed, update.DOWNLOADS, update.TEST_DOWNLOADS), ('', '', '', ''))
        self.assertTrue(update.FORK_RELEASES)
        self.assertEqual(len(self.keys), 2)                   # upstream's keys: nothing unsigned is installed
        self.assertEqual(update.releases_url(), '')

    def only_pre_releases(self, sums=False, sig=False):
        archive = release_zip('2.0.10-foundation-1')
        record = release_record('2.0.10-foundation-1', archive, base=self.server.url, sums=sums, sig=sig)
        record['prerelease'] = True
        self.server.routes[self.latest] = (404, {}, b'{"message": "Not Found"}')
        self.server.routes[f'/repos/{update.REPO}/releases?per_page=50'] = (200, {}, json.dumps([record]).encode())

    def test_check_falls_back_to_the_newest_pre_release(self):
        self.only_pre_releases()
        info = update.check(self.root('2.0.9'), force=True, now=1)
        self.assertEqual(info['status'], 'available')
        self.assertEqual(info['version'], '2.0.10-foundation-1')
        self.assertEqual(info['page'], f'https://github.com/{update.REPO}/releases/tag/v2.0.10-foundation-1')
        self.assertFalse(info['can_apply'])                   # unsigned: the window offers the release page only

    def test_no_fallback_when_the_fork_setting_is_off(self):
        self.only_pre_releases()
        fork = update.FORK_RELEASES
        update.FORK_RELEASES = False
        try:
            self.assertEqual(update.check(self.root('2.0.10'), force=True, now=1)['reason'], 'no_release')
        finally:
            update.FORK_RELEASES = fork

    def as_release_folder(self):
        # on Windows can_apply() is true in a release folder; on Linux it is false unless an AppImage: say true here
        saved = (update.can_apply, update.SIGNING_KEYS)
        update.can_apply = lambda root=None: True
        update.SIGNING_KEYS = self.keys                       # the project's keys (Sandbox's setUp empties them)
        return saved

    def restore(self, saved):
        update.can_apply, update.SIGNING_KEYS = saved

    def test_signed_release_can_be_applied(self):
        saved = self.as_release_folder()
        try:
            self.serve_release('1.0.1', sums=True, sig=True)
            info = update.check(self.root('1.0.0'), force=True, now=1)
            self.assertTrue(info['can_apply'])
        finally:
            self.restore(saved)

    def test_unsigned_release_is_not_applied(self):
        saved = self.as_release_folder()
        try:
            for sums, sig in ((False, False), (True, False), (False, True)):   # no signature, or no checksum list
                self.serve_release('1.0.1', sums=sums, sig=sig)
                info = update.check(self.root('1.0.0'), force=True, now=1)
                self.assertTrue(info['available'])
                self.assertFalse(info['can_apply'], (sums, sig))
        finally:
            self.restore(saved)

    def test_versions_page_offers_no_install_of_an_unsigned_release(self):
        saved = self.as_release_folder()
        try:
            records = [release_record('1.0.2', release_zip('1.0.2'), base=self.server.url),
                       release_record('1.0.1', release_zip('1.0.1'), base=self.server.url, sums=True, sig=True)]
            self.server.routes[f'/repos/{update.REPO}/releases?per_page=50'] = (200, {}, json.dumps(records).encode())
            listed = {r['version']: r['can_apply'] for r in update.list_releases(self.root('1.0.0'))['releases']}
            linux = os.name != 'nt' or update.appimage() is not None   # (list_releases leaves Linux AppImages to their own rules)
            self.assertEqual(listed, {'1.0.2': linux, '1.0.1': True})   # unsigned 1.0.2: False on Windows
        finally:
            self.restore(saved)


class DownloadTest(Sandbox):
    def info(self, version='1.0.1', **kw):
        archive = self.serve_release(version, **kw)
        return update.check(self.root('1.0.0'), force=True, now=1), archive

    def test_digest(self):
        info, archive = self.info()
        seen = []
        path = update.download(info, self.dir / 'dl', progress=lambda done, total: seen.append((done, total)))
        self.assertEqual(path.read_bytes(), archive)
        self.assertEqual(seen[-1], (len(archive), len(archive)))
        self.assertFalse(list((self.dir / 'dl').glob('*.part')))

    def test_wrong_digest_fails_after_four_tries(self):
        info, archive = self.info()
        name = f'/download/{update.asset_name("1.0.1")}'
        self.server.routes[name] = (200, {}, archive[:-1] + b'X')      # same size, other bytes
        waits = []
        with self.assertRaises(update.UpdateError) as e:
            update.download(info, self.dir / 'dl', sleep=waits.append)
        self.assertEqual(e.exception.id, 'update.download_failed')
        self.assertEqual(self.server.hits.count(name), 4)
        self.assertEqual(waits, [1, 2, 4])
        self.assertFalse(list((self.dir / 'dl').glob('*')))            # nothing under the archive's name, no .part

    def test_retry_then_success(self):
        info, archive = self.info()
        name = f'/download/{update.asset_name("1.0.1")}'
        calls = []

        def flaky(handler):
            calls.append(1)
            return (503, {}, b'') if len(calls) < 3 else (200, {}, archive)
        self.server.routes[name] = flaky
        path = update.download(info, self.dir / 'dl', sleep=lambda s: None)
        self.assertEqual((path.read_bytes(), len(calls)), (archive, 3))

    def test_server_without_ranges_starts_again(self):
        """A file cut short and a server that answers the resume with the whole file: the file starts again, whole."""
        data = bytes(range(256)) * 4000
        asks = []

        def cut_once(handler):
            asks.append(handler.headers.get('Range'))
            return (200, {}, data[:300_000]) if len(asks) == 1 else (200, {}, data)
        self.server.routes['/lib.dll'] = cut_once
        got = net.fetch_file(self.server.url + '/lib.dll', self.dir / 'lib.dll', len(data),
                             hashlib.sha256(data).hexdigest(), sleep=lambda s: None)
        self.assertEqual(((self.dir / 'lib.dll').read_bytes(), got), (data, hashlib.sha256(data).hexdigest()))
        self.assertEqual(asks, [None, 'bytes=300000-'])
        self.assertFalse(list(self.dir.glob('*.part')))

    def test_sha256sums(self):
        info, archive = self.info(digest=False, sums=True)
        good = f'{hashlib.sha256(b"other").hexdigest()}  other.zip\n{hashlib.sha256(archive).hexdigest()} *{info["asset"]["name"]}\n'
        self.server.routes['/download/SHA256SUMS'] = (200, {}, good.encode())
        self.assertEqual(update.download(info, self.dir / 'dl').read_bytes(), archive)
        self.server.routes['/download/SHA256SUMS'] = (200, {}, f'{"0" * 64}  {info["asset"]["name"]}\n'.encode())
        with self.assertRaises(update.UpdateError):
            update.download(info, self.dir / 'dl2', sleep=lambda s: None)

    def test_unverified_is_refused(self):
        info, _ = self.info(digest=False)
        with self.assertRaises(update.UpdateError) as e:
            update.download(info, self.dir / 'dl')
        self.assertEqual(e.exception.id, 'update.unverified')

    def test_cancel(self):
        info, _ = self.info()
        with self.assertRaises(net.Cancelled):
            update.download(info, self.dir / 'dl', cancel=lambda: True)
        self.assertFalse(list((self.dir / 'dl').glob('*')))


class ResumeTest(Sandbox):
    """A download cut short goes on from the bytes that arrived (net.fetch_file with a server that honours Range, as
    GitHub's raw files and R2 do): a player's line cut every optional library short at the same few megabytes."""
    ranges = True

    def test_cut_short_resumes(self):
        data = bytes(range(256)) * 4000
        asks = []

        def cut_twice(handler):
            asks.append(handler.headers.get('Range'))
            if len(asks) == 1:
                return 200, {}, data[:300_000]          # the server ends the file early
            if len(asks) == 2:
                return 200, {}, data                    # a range: sent from 300,000 ...
            return 200, {}, data
        self.server.routes['/lib.dll'] = cut_twice
        seen = []
        got = net.fetch_file(self.server.url + '/lib.dll', self.dir / 'lib.dll', len(data),
                             hashlib.sha256(data).hexdigest(), progress=lambda d, t: seen.append((d, t)),
                             sleep=lambda s: None)
        self.assertEqual((self.dir / 'lib.dll').read_bytes(), data)
        self.assertEqual(got, hashlib.sha256(data).hexdigest())
        self.assertEqual(asks, [None, 'bytes=300000-'])          # the second try asked only for the rest
        self.assertEqual(seen[-1], (len(data), len(data)))
        self.assertFalse(list(self.dir.glob('*.part')))

    def test_wrong_bytes_after_a_resume_start_over(self):
        data = bytes(range(256)) * 4000
        bad = data[:300_000] + b'X' * (len(data) - 300_000)
        asks = []

        def route(handler):
            asks.append(handler.headers.get('Range'))
            if len(asks) == 1:
                return 200, {}, data[:300_000]
            return 200, {}, (bad if len(asks) == 2 else data)   # the resumed rest is wrong once: the next try is whole
        self.server.routes['/lib.dll'] = route
        net.fetch_file(self.server.url + '/lib.dll', self.dir / 'lib.dll', len(data), hashlib.sha256(data).hexdigest(),
                       sleep=lambda s: None)
        self.assertEqual((self.dir / 'lib.dll').read_bytes(), data)
        self.assertEqual(asks, [None, 'bytes=300000-', None])

    def test_stale_part_is_not_taken(self):
        data = b'right bytes' * 1000
        (self.dir / 'lib.dll.part').write_bytes(b'wrong' * 100)   # left by an earlier run: never checked
        self.server.routes['/lib.dll'] = (200, {}, data)
        asks = []
        self.server.routes['/lib.dll'] = lambda h: (asks.append(h.headers.get('Range')), (200, {}, data))[1]
        net.fetch_file(self.server.url + '/lib.dll', self.dir / 'lib.dll', len(data), hashlib.sha256(data).hexdigest())
        self.assertEqual(((self.dir / 'lib.dll').read_bytes(), asks), (data, [None]))


def answer(body, asked=None):
    """A stand-in for net.windows_open that answers body (and notes each address in asked)."""
    return lambda url, timeout, headers=None: (asked.append(url) if asked is not None else None) or io.BytesIO(body)


CERT_REFUSED = ssl.SSLCertVerificationError(1, '[SSL: CERTIFICATE_VERIFY_FAILED] certificate verify failed: unable to '
                                               'get local issuer certificate (_ssl.c:1032)')
CERT_REFUSED.verify_message = 'unable to get local issuer certificate'


class CertFallbackTest(unittest.TestCase):
    """net.fetch_bytes: when Python's certificate check fails (an HTTPS-scanning antivirus or proxy, a chain without
    its intermediate), the file comes through Windows' own TLS; a cut connection is tried again and then through Windows;
    an answer that will not change (404) stays a failure."""

    def test_a_failed_certificate_check_goes_through_windows(self):
        saved = urllib.request.urlopen
        said, asked = [], []

        def refuse(*a, **k):
            raise urllib.error.URLError(CERT_REFUSED)

        urllib.request.urlopen = refuse
        try:
            data, how = net.fetch_bytes('https://example.org/x.json', 5, said.append,
                                        windows=answer(b'{"ok": 1}', asked))
            self.assertEqual((data, how, asked), (b'{"ok": 1}', 'windows', ['https://example.org/x.json']))
            self.assertIn("certificate check failed", said[0])

            tried = []

            def cut(*a, **k):   # the far side cut the connection (WinError 10054): tried again, then through Windows
                tried.append(1)
                raise urllib.error.URLError(ConnectionResetError(10054, 'reset'))

            def no_windows(url, timeout, headers=None):
                raise OSError('Windows could not fetch it either')

            urllib.request.urlopen = cut
            saved_pause, net.pause = net.pause, lambda s: None
            try:
                del asked[:]
                data, how = net.fetch_bytes('https://example.org/x.json', 5, said.append,
                                            windows=answer(b'{"ok": 2}', asked))
                self.assertEqual((data, how, len(tried), len(asked)), (b'{"ok": 2}', 'windows', 3, 1))
                with self.assertRaises(urllib.error.URLError):   # both ways failed: Python's error
                    net.fetch_bytes('https://example.org/x.json', 5, said.append, windows=no_windows)

                def missing(*a, **k):   # an answer that will not change: no second try, no second way
                    tried.append(1)
                    raise urllib.error.HTTPError('https://example.org/x.json', 404, 'Not Found', {}, None)

                urllib.request.urlopen = missing
                del tried[:], asked[:]
                with self.assertRaises(urllib.error.HTTPError):
                    net.fetch_bytes('https://example.org/x.json', 5, said.append, windows=answer(b'', asked))
                self.assertEqual((len(tried), asked), (1, []))
            finally:
                net.pause = saved_pause
        finally:
            urllib.request.urlopen = saved

    @unittest.skipUnless(os.name == 'nt', "Windows' own TLS")
    def test_a_broken_certificate_store_still_gets_the_index(self):
        # Python with no root certificate at all against the real package index: its check fails, PowerShell's
        # HttpWebRequest (SChannel, the Windows store: net.windows_open) brings the file
        empty = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)   # verifies, trusts nothing
        said = []
        try:
            data, how = net.fetch_bytes(oot.ZBIC_INDEX, 20, said.append, context=empty)
        except OSError as e:
            if not isinstance(e, net.CertificateFailed):   # Python never reached the server's certificate
                self.skipTest(f'no network: {e}')
            raise
        self.assertEqual(how, 'windows')
        self.assertIn('urls', json.loads(data))
        self.assertTrue(said)


class CertEveryDownloadTest(Sandbox):
    """Every download takes the second way on the same rule as fetch_bytes (net.open_url): a player's launcher stopped
    on Python's certificate check at every optional library and at every Retry, because fetch_file and RemoteZip
    never went through Windows. Python's way is refused here with the error that player had; Windows' way is a
    stand-in that asks the local server with the same headers, so ranges and resumes go through it as they would."""
    ranges = True

    def setUp(self):
        super().setUp()
        self.windows_asked, self.said, self.real = [], [], urllib.request.urlopen

        def windows(url, timeout, headers=None):
            self.windows_asked.append((url, (headers or {}).get('Range')))
            return self.real(urllib.request.Request(url, headers=headers or {}), timeout=timeout)

        def refuse(*a, **k):
            raise urllib.error.URLError(CERT_REFUSED)

        for patch in (mock.patch.object(urllib.request, 'urlopen', refuse), mock.patch.object(net, 'windows_open', windows),
                      mock.patch.object(net, 'pause', lambda s: None)):
            patch.start()
            self.addCleanup(patch.stop)

    def zip_with(self, members):
        data = io.BytesIO()
        with zipfile.ZipFile(data, 'w', zipfile.ZIP_DEFLATED) as z:
            for name, body in members.items():
                z.writestr(name, body)
        return data.getvalue()

    def test_fetch_file_goes_through_windows(self):
        data = bytes(range(256)) * 4000
        self.server.routes['/lib.dll'] = (200, {}, data)
        url = self.server.url + '/lib.dll'
        got = net.fetch_file(url, self.dir / 'lib.dll', len(data), hashlib.sha256(data).hexdigest(), log=self.said.append)
        self.assertEqual(((self.dir / 'lib.dll').read_bytes(), got), (data, hashlib.sha256(data).hexdigest()))
        self.assertEqual(self.windows_asked, [(url, None)])
        self.assertIn("certificate check failed", self.said[0])
        self.assertTrue(all(agent == net.user_agent() for agent in self.server.agents))   # the same header that way

    def test_remote_zip_ranges_go_through_windows(self):
        archive = self.zip_with({'readme.txt': 'x' * 5000, 'bin/x64/sl.one.dll': b'one' * 3000})
        self.server.routes['/sdk.zip'] = (200, {}, archive)
        remote = net.RemoteZip(self.server.url + '/sdk.zip', len(archive), log=self.said.append)
        self.assertEqual(remote.read('bin/x64/sl.one.dll'), b'one' * 3000)
        self.assertEqual(len(self.windows_asked), 2)                                  # the directory, the member
        self.assertTrue(all(span and span.startswith('bytes=') for _, span in self.windows_asked))
        self.assertEqual(len(self.said), 2)

    def test_fetch_bytes_goes_through_the_same_windows_way(self):
        self.server.routes['/x.json'] = (200, {}, b'{"ok": 3}')
        data, how = net.fetch_bytes(self.server.url + '/x.json', 5, self.said.append)
        self.assertEqual((data, how, len(self.windows_asked)), (b'{"ok": 3}', 'windows', 1))

    def test_a_cut_download_resumes_through_windows(self):
        data = bytes(range(256)) * 4000
        asks = []

        def cut_once(handler):
            asks.append(handler.headers.get('Range'))
            return 200, {}, (data[:300_000] if len(asks) == 1 else data)   # the server ends the file early once
        self.server.routes['/lib.dll'] = cut_once
        url = self.server.url + '/lib.dll'
        seen = []
        net.fetch_file(url, self.dir / 'lib.dll', len(data), hashlib.sha256(data).hexdigest(),
                       progress=lambda d, t: seen.append((d, t)), sleep=lambda s: None)
        self.assertEqual((self.dir / 'lib.dll').read_bytes(), data)
        self.assertEqual(asks, [None, 'bytes=300000-'])                          # the second try asked only for the rest
        self.assertEqual(self.windows_asked, [(url, None), (url, 'bytes=300000-')])
        self.assertEqual(seen[-1], (len(data), len(data)))

    def test_other_errors_do_not_go_through_windows(self):
        data = b'library' * 1000
        self.server.routes['/lib.dll'] = (200, {}, data)
        self.server.routes['/sdk.zip'] = (200, {}, self.zip_with({'a.dll': b'a'}))
        for error in (ConnectionResetError(10054, 'reset'), TimeoutError('timed out'), ssl.SSLError(1, 'WRONG_VERSION_NUMBER')):
            def fail(*a, **k):
                raise urllib.error.URLError(error)
            with mock.patch.object(urllib.request, 'urlopen', fail):
                with self.assertRaises(net.DownloadError) as e:
                    net.fetch_file(self.server.url + '/lib.dll', self.dir / 'lib.dll', len(data), tries=2, sleep=lambda s: None)
                self.assertFalse(net.untrusted(e.exception))
                with self.assertRaises(net.DownloadError) as e:
                    net.RemoteZip(self.server.url + '/sdk.zip', 100, tries=2, sleep=lambda s: None).directory()
                self.assertFalse(net.untrusted(e.exception))
        self.assertEqual(self.windows_asked, [])

        def missing(*a, **k):   # an answer that will not change: no second try and no second way
            raise urllib.error.HTTPError(self.server.url + '/lib.dll', 404, 'Not Found', {}, None)
        with mock.patch.object(urllib.request, 'urlopen', missing):
            with self.assertRaises(net.DownloadError):
                net.fetch_file(self.server.url + '/lib.dll', self.dir / 'lib.dll', len(data), sleep=lambda s: None)
        self.assertEqual(self.windows_asked, [])

    def test_both_ways_failing_says_it_was_the_certificate(self):
        def no_trust(url, timeout, headers=None):
            self.windows_asked.append((url, (headers or {}).get('Range')))
            raise OSError('The underlying connection was closed: Could not establish trust relationship for the '
                          'SSL/TLS secure channel.')

        with mock.patch.object(net, 'windows_open', no_trust):
            with self.assertRaises(net.DownloadError) as e:
                net.fetch_file(self.server.url + '/lib.dll', self.dir / 'lib.dll', 10, tries=2, sleep=lambda s: None)
            self.assertTrue(net.untrusted(e.exception))
            self.assertIn('certificate check failed', str(e.exception))
            self.assertIn('unable to get local issuer certificate', str(e.exception))
            self.assertIn('Could not establish trust relationship', str(e.exception))
            with self.assertRaises(net.DownloadError) as e:
                net.RemoteZip(self.server.url + '/sdk.zip', 100, tries=2, sleep=lambda s: None).directory()
            self.assertTrue(net.untrusted(e.exception))
            del self.windows_asked[:]
            with self.assertRaises(net.CertificateFailed):
                net.fetch_bytes(self.server.url + '/x.json', 5)
            self.assertEqual(len(self.windows_asked), 1)                         # no third way, no retries of a refusal

            files, _ = ComponentsInstallTest.table(self)
            result = components.install(self.dir / 'game', None, self.dir / 't', files=files)
        self.assertEqual((sorted(result['failed']), result['untrusted']), (['fsr.dll', 'sl.one.dll', 'sl.two.dll'],) * 2)
        id, params = oot.components_failure(result['failed'], result['untrusted'])
        self.assertEqual((id, params['files']), ('oot.components_certificate', 'fsr.dll, sl.one.dll, sl.two.dll'))
        from .guilogic import Catalog
        for lang in ('en', 'ru'):
            text = Catalog(lang)(id, **params)
            self.assertNotIn('{', text)
            self.assertIn('Could not establish trust relationship', text)
        self.assertIn('certificate', Catalog('en')(id, **params))

    def test_a_failure_of_another_kind_keeps_its_own_text(self):
        files = (components.File('lib.dll', 'fsr', 'fsr', self.server.url + '/lib.dll', 10, '0' * 64),)   # a 404
        with mock.patch.object(urllib.request, 'urlopen', self.real):
            result = components.install(self.dir / 'game', None, self.dir / 't', files=files)
        self.assertEqual((list(result['failed']), result['untrusted'], self.windows_asked), (['lib.dll'], [], []))
        self.assertEqual(oot.components_failure(result['failed'], result['untrusted'])[0], 'oot.components_failed')

    def test_windows_response_reports_a_body_cut_short(self):
        def response(body, length, code=0):
            process = SimpleNamespace(stdout=io.BufferedReader(io.BytesIO(body)), wait=lambda timeout=None: code,
                                      poll=lambda: code, kill=lambda: None)
            return net.WindowsResponse(process, 'https://example.org/f', 200, 'OK', {'Content-Length': str(length)})
        self.assertEqual(response(b'x' * 10, 10).read(), b'x' * 10)
        r = response(b'x' * 10, 20)                                               # .NET ends a cut body quietly
        self.assertEqual(r.read(8), b'x' * 8)
        self.assertEqual(r.read(8), b'xx')
        with self.assertRaises(ConnectionError):
            r.read(8)
        with self.assertRaises(ConnectionError):
            response(b'x' * 10, 10, code=2).read()                                # PowerShell's copy failed


class Ed25519Test(unittest.TestCase):
    # RFC 8032, section 7.1: private seed, public key, message, signature
    VECTORS = (
        ('9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60',
         'd75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a', '',
         'e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b'),
        ('4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb',
         '3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c', '72',
         '92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00'),
        ('c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7',
         'fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025', 'af82',
         '6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a'),
    )

    def test_rfc_vectors(self):
        for seed, public, message, signature in self.VECTORS:
            seed, public, message, signature = (bytes.fromhex(x) for x in (seed, public, message, signature))
            self.assertEqual(ed25519.public_key(seed), public)
            self.assertEqual(ed25519.sign(seed, message), signature)
            self.assertTrue(ed25519.verify(public, message, signature))

    def test_refusals(self):
        seed, public, message, signature = (bytes.fromhex(x) for x in self.VECTORS[1])
        self.assertFalse(ed25519.verify(public, message + b'x', signature))                       # another message
        self.assertFalse(ed25519.verify(public, message, signature[:5] + b'\0' + signature[6:]))  # a changed signature
        self.assertFalse(ed25519.verify(bytes.fromhex(self.VECTORS[0][1]), message, signature))   # another key
        self.assertFalse(ed25519.verify(public, message, signature[:63]))                         # a short one
        high = signature[:32] + (int.from_bytes(signature[32:], 'little') + ed25519.ORDER).to_bytes(32, 'little')
        self.assertFalse(ed25519.verify(public, message, high))                                   # s not below the order
        self.assertFalse(ed25519.verify(b'\xff' * 32, message, signature))                        # no point of the curve


class FeedTest(Sandbox):
    """The project's own site as the first source (update.FEED / REKARINA_UPDATE_FEED), GitHub behind it."""

    def serve_feed(self, version, archive=None):
        archive = archive if archive is not None else release_zip(version)
        record = release_record(version, archive, base=self.server.url)
        self.server.routes['/releases/latest.json'] = (200, {'Content-Type': 'application/json'}, json.dumps(record).encode())
        self.server.routes[f'/download/{update.asset_name(version)}'] = (200, {}, archive)
        os.environ['REKARINA_UPDATE_FEED'] = self.server.url + '/releases/latest.json'
        return archive

    def test_feed_first(self):
        root = self.root('1.0.0')
        self.serve_release('1.0.1')             # what GitHub has
        archive = self.serve_feed('1.0.2')      # what the site has
        info = update.check(root, now=10)
        self.assertEqual((info['version'], info['available']), ('1.0.2', True))
        self.assertEqual(self.server.hits, ['/releases/latest.json'])            # GitHub was not asked
        self.assertEqual(update.download(info, self.dir / 'dl').read_bytes(), archive)

    def test_feed_answer_reused_ten_minutes(self):
        # a build published since the last answer shows at the next start, not six hours later
        root = self.root('1.0.0')
        self.serve_feed('1.0.1')
        self.assertEqual(update.check(root, now=1000)['version'], '1.0.1')
        self.serve_feed('1.0.2')
        self.assertEqual(update.check(root, now=1000 + 10 * 60 - 1)['version'], '1.0.1')   # reused
        self.assertEqual(update.check(root, now=1000 + 10 * 60 + 1)['version'], '1.0.2')   # asked again
        self.assertEqual(self.server.hits, ['/releases/latest.json'] * 2)

    def test_falls_back_to_github(self):
        root = self.root('1.0.0')
        self.serve_release('1.0.1')
        os.environ['REKARINA_UPDATE_FEED'] = self.server.url + '/releases/latest.json'   # 404: the site has no record
        self.assertEqual(update.check(root, now=10)['version'], '1.0.1')
        self.server.routes['/releases/latest.json'] = (200, {}, b'<html>a parked domain')
        self.assertEqual(update.check(root, force=True, now=20)['version'], '1.0.1')
        os.environ['REKARINA_UPDATE_FEED'] = 'http://127.0.0.1:9/latest.json'            # the site is down
        self.assertEqual(update.check(root, force=True, now=30)['version'], '1.0.1')

    def test_no_source_answers(self):
        os.environ['REKARINA_UPDATE_FEED'] = self.server.url + '/releases/latest.json'
        info = update.check(self.root('1.0.0'), now=10)
        self.assertEqual((info['status'], info['reason']), ('unknown', 'no_release'))


class SignedTest(Sandbox):
    """With a key in update.SIGNING_KEYS only a release whose SHA256SUMS that key signed is downloaded."""
    SEED = bytes(range(32))

    def setUp(self):
        super().setUp()
        update.SIGNING_KEYS = (ed25519.public_key(self.SEED).hex(),)

    def release(self, sums=None, signature=None, seed=None, **kw):
        archive = self.serve_release('1.0.1', sums=True, sig=True, **kw)
        text = (f'{hashlib.sha256(archive).hexdigest()}  {update.asset_name("1.0.1")}\n'.encode() if sums is None else sums)
        self.server.routes['/download/SHA256SUMS'] = (200, {}, text)
        if signature is None:
            signature = ed25519.sign(seed or self.SEED, text).hex().encode() + b'\n'
        self.server.routes['/download/SHA256SUMS.sig'] = (200, {}, signature)
        return update.check(self.root('1.0.0'), force=True, now=1), archive

    def refused(self, info, id='update.bad_signature'):
        with self.assertRaises(update.UpdateError) as e:
            update.download(info, self.dir / 'dl', sleep=lambda s: None)
        self.assertEqual(e.exception.id, id)
        self.assertNotIn(f'/download/{update.asset_name("1.0.1")}', self.server.hits)   # the archive was not even asked for

    def test_signed_release(self):
        info, archive = self.release()
        self.assertEqual(update.download(info, self.dir / 'dl').read_bytes(), archive)

    def test_second_key(self):
        update.SIGNING_KEYS = (ed25519.public_key(b'k' * 32).hex(), ed25519.public_key(self.SEED).hex())
        info, archive = self.release()
        self.assertEqual(update.download(info, self.dir / 'dl').read_bytes(), archive)

    def test_other_key(self):
        self.refused(self.release(seed=b'x' * 32)[0])

    def test_sums_changed_after_signing(self):
        good = f'{"1" * 64}  {update.asset_name("1.0.1")}\n'.encode()
        signature = ed25519.sign(self.SEED, good).hex().encode()
        self.refused(self.release(sums=good.replace(b'1', b'2', 1), signature=signature)[0])

    def test_garbage_signature(self):
        self.refused(self.release(signature=b'not hex')[0])
        self.refused(self.release(signature=b'')[0])

    def test_unsigned_release(self):
        archive = self.serve_release('1.0.1', sums=True)    # a digest and SHA256SUMS, no signature
        self.server.routes['/download/SHA256SUMS'] = (
            200, {}, f'{hashlib.sha256(archive).hexdigest()}  {update.asset_name("1.0.1")}\n'.encode())
        self.refused(update.check(self.root('1.0.0'), force=True, now=1))

    def test_archive_not_in_signed_sums(self):
        info, _ = self.release(sums=f'{"1" * 64}  other.zip\n'.encode())
        self.refused(info, 'update.unverified')

    def test_other_archive_than_signed(self):
        info, archive = self.release()
        name = f'/download/{update.asset_name("1.0.1")}'
        self.server.routes[name] = (200, {}, archive[:-1] + b'X')
        with self.assertRaises(update.UpdateError) as e:
            update.download(info, self.dir / 'dl', sleep=lambda s: None)
        self.assertEqual(e.exception.id, 'update.download_failed')
        self.assertFalse(list((self.dir / 'dl').glob('*')))


class StageTest(Sandbox):
    def stage(self, archive, version='1.0.1'):
        root = self.root('1.0.0')
        (root / 'temp' / 'oot-12345678').mkdir(parents=True, exist_ok=True)
        (root / 'temp' / 'oot-12345678' / 'keep.txt').write_bytes(b'generated code')
        path = self.dir / 'a.zip'
        path.write_bytes(archive)
        return root, path, version

    def test_stage(self):
        root, path, version = self.stage(release_zip('1.0.1'))
        new = update.stage(path, root, version)
        self.assertEqual(new, root / 'update-staging' / 'new')
        self.assertEqual((new / 'VERSION').read_text().strip(), '1.0.1')            # the top folder is dropped
        self.assertEqual((new / 'python' / 'pythonw.exe').read_bytes(), b'new pythonw')
        self.assertFalse((new / 'temp').exists())                                  # the player's build files are not an update's
        self.assertEqual(update.staged_version(root), '1.0.1')
        self.assertEqual((root / 'VERSION').read_text().strip(), '1.0.0')           # nothing of the running release moved
        self.assertEqual((root / 'temp' / 'oot-12345678' / 'keep.txt').read_bytes(), b'generated code')
        update.cleanup(root)
        self.assertTrue((root / 'update-staging' / 'new').is_dir())                # a ready update survives a cleanup

    def test_flat_archive(self):
        root, path, version = self.stage(release_zip('1.0.1', top=''))
        self.assertEqual((update.stage(path, root, version) / 'VERSION').read_text().strip(), '1.0.1')

    def test_refused(self):
        data = io.BytesIO()
        with zipfile.ZipFile(data, 'w') as z:   # an archive without the Python that would start the window
            z.writestr('Rekarina-Setup/VERSION', '1.0.1')
            z.writestr('Rekarina-Setup/installer/gui_oot.py', '')
        for archive, why in ((release_zip('1.0.2'), 'version'), (b'not a zip', 'zip'),
                             (release_zip('1.0.1', extra={'../outside.txt': 'x'}), 'leaves'), (data.getvalue(), 'lacks')):
            root, path, version = self.stage(archive)
            with self.assertRaises(update.UpdateError, msg=why) as e:
                update.stage(path, root, version)
            self.assertEqual(e.exception.id, 'update.bad_archive', why)
            self.assertEqual(update.staged_version(root), '', why)                 # never marked ready
            self.assertFalse((self.dir / 'outside.txt').exists())

    @unittest.skipUnless(os.name == 'nt', 'the launcher updates itself on Windows only')
    def test_install(self):
        root = self.root('1.0.0')
        archive = self.serve_release('1.0.1')
        info = update.check(root, now=1)
        steps = []
        new = update.install(info, root, lambda step, state, done, total: steps.append((step, state)))
        self.assertEqual((new / 'Rekarina-Launcher.exe').read_bytes(), b'new launcher')
        self.assertEqual([s for s in steps if s[1] != 'progress'],
                         [('update_download', 'started'), ('update_download', 'done'), ('update_unpack', 'started'),
                          ('update_unpack', 'done')])
        self.assertFalse((root / 'update-staging' / 'download').exists())           # the archive is gone once unpacked
        self.assertEqual(update.staged_version(root), '1.0.1')
        self.assertGreater(len(archive), 0)


class SiteSandbox(Sandbox):
    """The Versions page's list and install (update.list_releases, install_version), from a local copy of the site:
    releases.json in the shape website/publish_release.py writes, the files under <downloads>/<version>/, each
    release's SHA256SUMS signed with SignedTest's key."""
    SEED = SignedTest.SEED

    def setUp(self):
        super().setUp()
        update.SIGNING_KEYS = (ed25519.public_key(self.SEED).hex(),)
        self.saved.update({k: os.environ.get(k) for k in ('REKARINA_UPDATE_RELEASES', 'REKARINA_UPDATE_DOWNLOADS')})
        os.environ.pop('REKARINA_UPDATE_RELEASES', None)
        os.environ['REKARINA_UPDATE_FEED'] = self.server.url + '/releases/latest.json'
        os.environ['REKARINA_UPDATE_DOWNLOADS'] = self.server.url + '/dl'
        self.archives = {}

    def site(self, versions=('1.0.0', '1.0.1', '1.0.2'), xlate=None, seed=None):
        """The site's history of versions (the oldest first, as publish_release.py appends) and latest.json naming
        the last; xlate maps a version to the translator identity its record carries."""
        history = []
        for v in versions:
            archive = self.archives.setdefault(v, release_zip(v, extra={'bin/rekarina_xlate.id': f'id-{v}\n'}))
            name = update.asset_name(v)
            sums = f'{hashlib.sha256(archive).hexdigest()}  {name}\n'.encode()
            for path, body in ((name, archive), ('SHA256SUMS', sums),
                               ('SHA256SUMS.sig', ed25519.sign(seed or self.SEED, sums).hex().encode() + b'\n')):
                self.server.routes[f'/dl/{v}/{path}'] = (200, {}, body)
            entry = {'version': v, 'date': f'2026-11-{10 + len(history):02d}', 'notes': f'Rekarina {v}\n- a change',
                     'files': [{'name': 'Rekarina.exe', 'size': 1, 'sha256': '0' * 64},
                               {'name': name, 'size': len(archive), 'sha256': hashlib.sha256(archive).hexdigest()},
                               {'name': 'SHA256SUMS', 'size': len(sums), 'sha256': hashlib.sha256(sums).hexdigest()}]}
            if xlate and v in xlate:
                entry['xlate_id'] = xlate[v]
            history.append(entry)
        self.server.routes['/releases/releases.json'] = (200, {'Content-Type': 'application/json'},
                                                         json.dumps({'releases': history}).encode())
        newest = versions[-1]
        latest = release_record(newest, self.archives[newest], digest=False, sums=True, sig=True, base=self.server.url + '/dl/' + newest)
        for a in latest['assets']:   # the feed names the same files as the history: <downloads>/<version>/<name>
            a['browser_download_url'] = a['browser_download_url'].replace('/download/', '/')
        self.server.routes['/releases/latest.json'] = (200, {'Content-Type': 'application/json'}, json.dumps(latest).encode())

    def swap(self, root):
        """What the launcher exe does with a staged release at its next start, as far as these checks need: the staged
        VERSION and translator identity become the folder's."""
        new = root / update.STAGING / update.NEW
        (root / 'bin').mkdir(exist_ok=True)
        (root / 'VERSION').write_bytes((new / 'VERSION').read_bytes())
        (root / 'bin' / 'rekarina_xlate.id').write_bytes((new / 'bin' / 'rekarina_xlate.id').read_bytes())
        shutil.rmtree(root / update.STAGING)

    def pick(self, listed, version):
        return next(r for r in listed['releases'] if r['version'] == version)


class VersionsTest(SiteSandbox):
    def test_list_from_the_site(self):
        self.site(xlate={'1.0.0': 'id-1.0.0', '1.0.2': 'id-1.0.2'})
        root = self.root('1.0.2')
        (root / 'bin').mkdir()
        (root / 'bin' / 'rekarina_xlate.id').write_bytes(b'id-1.0.2\n')
        listed = update.list_releases(root)
        self.assertEqual(listed['status'], 'listed')
        self.assertEqual([r['version'] for r in listed['releases']], ['1.0.2', '1.0.1', '1.0.0'])   # the newest first
        self.assertEqual([(r['installed'], r['newest']) for r in listed['releases']], [(True, True), (False, False), (False, False)])
        self.assertEqual([r['shaders'] for r in listed['releases']], ['same', '', 'other'])          # 1.0.1 carries no identity
        old = self.pick(listed, '1.0.1')
        self.assertEqual((old['date'], old['notes']), ('2026-11-11', 'Rekarina 1.0.1\n- a change'))
        self.assertEqual(old['asset']['url'], f'{self.server.url}/dl/1.0.1/{update.asset_name("1.0.1")}')
        self.assertEqual((old['sums_url'], old['sig_url']),
                         (f'{self.server.url}/dl/1.0.1/SHA256SUMS', f'{self.server.url}/dl/1.0.1/SHA256SUMS.sig'))
        self.assertEqual(self.server.hits, ['/releases/releases.json'])            # GitHub was not asked

    def test_falls_back_to_github(self):
        root = self.root('1.0.1')
        records = [release_record(v, release_zip(v), base=self.server.url) for v in ('1.0.1', '1.0.2', '1.0.0')]
        records[0]['published_at'] = '2026-11-12T10:00:00Z'
        self.server.routes[f'/repos/{update.REPO}/releases?per_page=50'] = (200, {}, json.dumps(records).encode())
        listed = update.list_releases(root)                                          # the site has no releases.json
        self.assertEqual([r['version'] for r in listed['releases']], ['1.0.2', '1.0.1', '1.0.0'])
        self.assertEqual(self.pick(listed, '1.0.1')['date'], '2026-11-12')
        self.server.routes['/releases/releases.json'] = (200, {}, b'<html>a parked domain')
        self.assertEqual(len(update.list_releases(root)['releases']), 3)
        os.environ['REKARINA_UPDATE_FEED'] = 'http://127.0.0.1:9/latest.json'      # the site is down
        os.environ['REKARINA_UPDATE_API'] = 'http://127.0.0.1:9'                   # and GitHub too
        self.assertEqual(update.list_releases(root)['status'], 'unknown')

    @unittest.skipUnless(os.name == 'nt', 'the launcher updates itself on Windows only')
    def test_earlier_and_back(self):
        """1.0.2 runs; the player installs 1.0.1 from the page, keeps it, then goes back to the newest."""
        self.site()
        root = self.root('1.0.2')
        (root / 'bin').mkdir()
        (root / 'bin' / 'rekarina_xlate.id').write_bytes(b'id-1.0.2\n')
        settings = update.launcher_state_path()
        settings.parent.mkdir(parents=True, exist_ok=True)
        settings.write_text(json.dumps({'game': 'D:/game', 'dest': 'D:/Rekarina'}), encoding='utf-8')   # the window's own keys
        self.assertEqual(update.check(root, now=1)['status'], 'current')            # update.json names 1.0.2

        steps = []
        new = update.install_version(self.pick(update.list_releases(root), '1.0.1'), root,
                                     lambda step, state, done, total: steps.append((step, state)))
        self.assertEqual((new / 'VERSION').read_text().strip(), '1.0.1')
        self.assertEqual(update.staged_version(root), '1.0.1')
        self.assertIn(f'/dl/1.0.1/SHA256SUMS.sig', self.server.hits)                # checked as an update is
        self.assertEqual(update.kept_version(), '1.0.1')
        self.assertEqual(json.loads(settings.read_text(encoding='utf-8')),
                         {'game': 'D:/game', 'dest': 'D:/Rekarina', 'kept_version': '1.0.1'})
        self.assertEqual([s for s in steps if s[1] != 'progress'][-1], ('update_unpack', 'done'))

        self.swap(root)
        self.server.hits.clear()
        info = update.check(root, force=False, now=2)
        self.assertEqual((info['status'], info['available'], info['kept']), ('kept', False, '1.0.1'))
        self.assertEqual(self.server.hits, [])                                       # nothing is asked while it is kept
        self.assertEqual(json.loads(update.state_path().read_text(encoding='utf-8'))['latest'], '1.0.1')   # the game's notice stays quiet
        self.assertEqual(update.check(root, now=10 ** 6)['status'], 'kept')         # also once the six hours are over
        listed = update.list_releases(root)
        self.assertTrue(listed['kept'])
        self.assertEqual(self.pick(listed, '1.0.1')['installed'], True)
        self.assertEqual(self.pick(listed, '1.0.2')['shaders'], '')                # the history carries no identity here

        new = update.install_version(self.pick(listed, '1.0.2'), root)               # back to the newest from the page
        self.assertEqual((new / 'VERSION').read_text().strip(), '1.0.2')
        self.assertEqual(update.kept_version(), '')
        self.assertEqual(json.loads(settings.read_text(encoding='utf-8')), {'game': 'D:/game', 'dest': 'D:/Rekarina'})
        self.swap(root)
        self.assertEqual((root / 'VERSION').read_text().strip(), '1.0.2')
        self.assertEqual(update.check(root, force=True, now=3)['status'], 'current')

    @unittest.skipUnless(os.name == 'nt', 'the launcher updates itself on Windows only')
    def test_check_lets_a_kept_version_go(self):
        self.site()
        root = self.root('1.0.1')
        update.set_kept_version('1.0.1')
        self.assertEqual(update.check(root, now=1)['status'], 'kept')
        info = update.check(root, force=True, now=2)                                 # Check for updates
        self.assertEqual((info['status'], info['version'], info['available']), ('available', '1.0.2', True))
        self.assertEqual(update.kept_version(), '')
        self.assertEqual(update.check(root, now=3)['status'], 'available')
        update.set_kept_version('1.0.0')                                             # another version runs than the kept one
        self.assertEqual(update.check(root, now=4)['status'], 'available')
        self.assertEqual(update.kept_version(), '')

    @unittest.skipUnless(os.name == 'nt', 'the launcher updates itself on Windows only')
    def test_earlier_needs_our_signature(self):
        self.site(seed=b'x' * 32)                                                    # signed by a key the launcher does not hold
        root = self.root('1.0.2')
        with self.assertRaises(update.UpdateError) as e:
            update.install_version(self.pick(update.list_releases(root), '1.0.1'), root)
        self.assertEqual(e.exception.id, 'update.bad_signature')
        self.assertNotIn(f'/dl/1.0.1/{update.asset_name("1.0.1")}', self.server.hits)
        self.assertEqual((update.staged_version(root), update.kept_version()), ('', ''))

    @unittest.skipUnless(os.name == 'nt', 'the launcher updates itself on Windows only')
    def test_listed_archive_of_another_version(self):
        self.site()
        self.server.routes['/dl/1.0.1/' + update.asset_name('1.0.1')] = (200, {}, self.archives['1.0.0'])
        sums = f'{hashlib.sha256(self.archives["1.0.0"]).hexdigest()}  {update.asset_name("1.0.1")}\n'.encode()
        self.server.routes['/dl/1.0.1/SHA256SUMS'] = (200, {}, sums)                 # signed, but the archive holds 1.0.0
        self.server.routes['/dl/1.0.1/SHA256SUMS.sig'] = (200, {}, ed25519.sign(self.SEED, sums).hex().encode())
        root = self.root('1.0.2')
        entry = self.pick(update.list_releases(root), '1.0.1')
        entry['asset']['size'] = len(self.archives['1.0.0'])
        with self.assertRaises(update.UpdateError) as e:
            update.install_version(entry, root)
        self.assertEqual(e.exception.id, 'update.bad_archive')
        self.assertEqual((update.staged_version(root), update.kept_version()), ('', ''))


class ChannelTest(SiteSandbox):
    """The test channel (update.channel, set_channel): test.json in the shape publish_release.py --channel test writes,
    the files under <test downloads>/<version>/, signed like a release."""

    def setUp(self):
        super().setUp()
        os.environ['REKARINA_UPDATE_TEST_DOWNLOADS'] = self.server.url + '/test'

    def serve_tests(self, versions=('2.0.0-rc.1', '2.0.0-rc.2')):
        records = []
        for v in versions:
            archive = self.archives.setdefault(v, release_zip(v, extra={'bin/rekarina_xlate.id': f'id-{v}\n'}))
            name = update.asset_name(v)
            sums = f'{hashlib.sha256(archive).hexdigest()}  {name}\n'.encode()
            for path, body in ((name, archive), ('SHA256SUMS', sums),
                               ('SHA256SUMS.sig', ed25519.sign(self.SEED, sums).hex().encode() + b'\n')):
                self.server.routes[f'/test/{v}/{path}'] = (200, {}, body)
            records.insert(0, {'version': v, 'date': '2026-11-24', 'notes': f'Test build {v}',
                               'files': [{'name': name, 'size': len(archive), 'sha256': hashlib.sha256(archive).hexdigest()},
                                         {'name': 'SHA256SUMS', 'size': len(sums), 'sha256': hashlib.sha256(sums).hexdigest()}]})
        self.server.routes['/releases/test.json'] = (200, {'Content-Type': 'application/json'},
                                                     json.dumps({'releases': records}).encode())

    def test_stable_never_sees_test_builds(self):
        self.site()
        self.serve_tests()
        root = self.root('1.0.2')
        self.assertEqual(update.channel(), 'stable')
        self.assertEqual(update.check(root, now=1)['status'], 'current')
        listed = update.list_releases(root)
        self.assertEqual([r['version'] for r in listed['releases']], ['1.0.2', '1.0.1', '1.0.0'])
        self.assertNotIn('/releases/test.json', self.server.hits)                  # not even asked

    def test_a_test_build_follows_the_test_channel_until_turned_off(self):
        """A launcher that is a test build itself (installed by the first one's link, the switch never touched) is
        offered the next test build; once the player turns test builds off it follows the releases."""
        self.site()
        self.serve_tests()
        root = self.root('2.0.0-rc.1')
        self.assertEqual(update.channel(), 'stable')                                # no folder named: the player's choice
        self.assertEqual(update.channel(root), 'test')
        info = update.check(root, now=1)
        self.assertEqual((info['status'], info['version']), ('available', '2.0.0-rc.2'))
        self.assertTrue(update.set_channel('stable'))                               # the Versions page's switch, off
        self.assertEqual(update.channel(root), 'stable')
        self.assertEqual(update.check(root, now=2)['status'], 'current')            # no release above rc.1 yet

    def test_test_channel_offers_the_newest_test_build(self):
        self.site()
        self.serve_tests()
        root = self.root('1.0.2')
        self.assertEqual(update.check(root, now=1)['status'], 'current')           # the stable answer is cached
        self.assertTrue(update.set_channel('test'))
        self.assertEqual(update.channel(), 'test')
        info = update.check(root, now=2)                                             # asked again at once, not in six hours
        self.assertEqual((info['status'], info['version']), ('available', '2.0.0-rc.2'))
        self.assertEqual(info['asset']['url'], f'{self.server.url}/test/2.0.0-rc.2/{update.asset_name("2.0.0-rc.2")}')
        self.assertEqual(info['sig_url'], f'{self.server.url}/test/2.0.0-rc.2/SHA256SUMS.sig')
        self.assertEqual(json.loads(update.state_path().read_text(encoding='utf-8'))['latest'], '2.0.0-rc.2')   # the game's notice
        listed = update.list_releases(root)
        self.assertEqual(listed['channel'], 'test')
        self.assertEqual([(r['version'], r['test'], r['newest']) for r in listed['releases']],
                         [('2.0.0-rc.2', True, True), ('2.0.0-rc.1', True, False), ('1.0.2', False, False),
                          ('1.0.1', False, False), ('1.0.0', False, False)])
        self.assertTrue(update.set_channel('stable'))                                # off again: only releases
        self.assertEqual(update.check(root, now=3)['status'], 'current')
        self.assertEqual(len(update.list_releases(root)['releases']), 3)
        with self.assertRaises(ValueError):
            update.set_channel('nightly')

    def test_release_after_its_test_builds(self):
        self.site(versions=('1.0.2', '2.0.0'))
        self.serve_tests()
        update.set_channel('test')
        info = update.check(self.root('2.0.0-rc.2'), now=1)                          # a tester gets the release
        self.assertEqual((info['status'], info['version']), ('available', '2.0.0'))
        listed = update.list_releases(self.root('2.0.0-rc.2'))
        self.assertEqual([r['version'] for r in listed['releases']], ['2.0.0', '2.0.0-rc.2', '2.0.0-rc.1', '1.0.2'])
        self.assertEqual([r['installed'] for r in listed['releases']], [False, True, False, False])

    def test_test_list_missing_empty_or_broken(self):
        self.site()
        update.set_channel('test')
        root = self.root('1.0.2')
        self.assertEqual(update.check(root, now=1)['status'], 'current')           # 404: no test build ever published
        self.server.routes['/releases/test.json'] = (200, {}, b'{"releases": []}')  # every one pulled
        self.assertEqual(update.check(root, force=True, now=2)['status'], 'current')
        self.assertEqual(len(update.list_releases(root)['releases']), 3)
        self.server.routes['/releases/test.json'] = (200, {}, b'<html>')
        listed = update.list_releases(root)                                          # the releases still show
        self.assertEqual((len(listed['releases']), listed['test_reason']), (3, 'bad_reply'))
        self.assertEqual(update.check(root, force=True, now=3)['status'], 'current')

    def test_github_pre_release_is_not_a_release(self):
        records = [release_record(v, release_zip(v), base=self.server.url) for v in ('1.0.1', '2.0.0-rc.1')]
        records[1]['prerelease'] = True
        self.server.routes[f'/repos/{update.REPO}/releases?per_page=50'] = (200, {}, json.dumps(records).encode())
        os.environ['REKARINA_UPDATE_FEED'] = 'http://127.0.0.1:9/latest.json'
        fork = update.FORK_RELEASES
        update.FORK_RELEASES = False            # upstream's rule
        try:
            self.assertEqual([r['version'] for r in update.list_releases(self.root('1.0.1'))['releases']], ['1.0.1'])
        finally:
            update.FORK_RELEASES = fork

    def test_fork_lists_github_pre_releases(self):
        records = [release_record(v, release_zip(v), base=self.server.url) for v in ('1.0.1', '2.0.0-rc.1')]
        records[1]['prerelease'] = True
        self.server.routes[f'/repos/{update.REPO}/releases?per_page=50'] = (200, {}, json.dumps(records).encode())
        os.environ['REKARINA_UPDATE_FEED'] = 'http://127.0.0.1:9/latest.json'
        fork = update.FORK_RELEASES
        update.FORK_RELEASES = True             # the fork setting
        try:
            self.assertEqual([r['version'] for r in update.list_releases(self.root('1.0.1'))['releases']],
                             ['2.0.0-rc.1', '1.0.1'])
        finally:
            update.FORK_RELEASES = fork

    @unittest.skipUnless(os.name == 'nt', 'the launcher updates itself on Windows only')
    def test_install_a_test_build(self):
        self.site()
        self.serve_tests()
        update.set_channel('test')
        root = self.root('1.0.2')
        new = update.install_version(self.pick(update.list_releases(root), '2.0.0-rc.2'), root)
        self.assertEqual((new / 'VERSION').read_text().strip(), '2.0.0-rc.2')
        self.assertIn('/test/2.0.0-rc.2/SHA256SUMS.sig', self.server.hits)          # checked as a release is
        self.assertEqual(update.kept_version(), '')                                  # the newest on the channel: not kept


class GpuTest(unittest.TestCase):
    def test_rtx_generation(self):
        for name, gen in (('NVIDIA GeForce RTX 5070', 50), ('NVIDIA GeForce RTX 4070 SUPER', 40),
                          ('NVIDIA GeForce RTX 3080 Ti', 30), ('NVIDIA GeForce RTX 2060', 20),
                          ('NVIDIA GeForce RTX 3050 Ti Laptop GPU', 30), ('NVIDIA GeForce GTX 1660 Ti', None),
                          ('NVIDIA GeForce GTX 1080', None), ('NVIDIA Quadro RTX 4000', 20), ('NVIDIA TITAN RTX', 20),
                          ('NVIDIA RTX A4000', 30), ('NVIDIA RTX 4000 Ada Generation', 40),
                          ('NVIDIA RTX 2000 Ada Generation Laptop GPU', 40), ('NVIDIA RTX PRO 6000 Blackwell', 50),
                          ('NVIDIA GeForce RTX(TM) 4060', 40)):
            self.assertEqual(components.rtx_generation(name), gen, name)

    def test_vendor_and_integrated(self):
        self.assertEqual(components.vendor_of('Whatever', r'PCI\VEN_10DE&DEV_2F04'), 'nvidia')
        self.assertEqual(components.vendor_of('AMD Radeon RX 7800 XT'), 'amd')
        self.assertEqual(components.vendor_of('Intel(R) Arc(TM) A770 Graphics'), 'intel')
        self.assertEqual(components.vendor_of('Microsoft Basic Display Adapter'), 'other')
        self.assertTrue(components.is_integrated('AMD Radeon(TM) Graphics', 'amd'))
        self.assertTrue(components.is_integrated('AMD Radeon(TM) 780M', 'amd'))
        self.assertFalse(components.is_integrated('AMD Radeon RX 7800 XT', 'amd'))
        self.assertTrue(components.is_integrated('Intel(R) UHD Graphics 770', 'intel'))
        self.assertTrue(components.is_integrated('Intel(R) Arc(TM) Graphics', 'intel'))
        self.assertFalse(components.is_integrated('Intel(R) Arc(TM) B580 Graphics', 'intel'))

    def test_combine_and_pick(self):
        cim = components.parse_cim(json.dumps([
            {'Name': 'AMD Radeon(TM) Graphics', 'PNPDeviceID': r'PCI\VEN_1002&DEV_164E', 'AdapterRAM': 2147483648},
            {'Name': 'NVIDIA GeForce RTX 5070', 'PNPDeviceID': r'PCI\VEN_10DE&DEV_2F04', 'AdapterRAM': 4293918720}]))
        registry = [('NVIDIA GeForce RTX 5070', r'pci\ven_10de&dev_2f04', 12 * GIB),
                    ('NVIDIA GeForce GTX 970', r'pci\ven_10de&dev_13c2', 4 * GIB)]   # a card that was taken out
        gpus = components.combine(cim, registry, {})
        self.assertEqual([g.name for g in gpus], ['AMD Radeon(TM) Graphics', 'NVIDIA GeForce RTX 5070'])
        best = components.pick(gpus)
        self.assertEqual((best.name, best.vram, best.vram_gb, best.rtx), ('NVIDIA GeForce RTX 5070', 12 * GIB, 12, 50))
        # WMI's 32-bit memory value alone says nothing for a card of 4 GiB or more; nvidia-smi does
        gpus = components.combine(cim, [], components.parse_nvidia_smi('NVIDIA GeForce RTX 5070, 12227\n'))
        self.assertEqual(components.pick(gpus).vram, 12227 << 20)
        self.assertEqual(components.combine(cim, [], {})[1].vram, 0)
        # one object, not a list, for a machine with one adapter; no WMI at all: the registry's rows
        one = components.parse_cim(json.dumps({'Name': 'Intel(R) UHD Graphics 770', 'PNPDeviceID': r'PCI\VEN_8086', 'AdapterRAM': 1 << 30}))
        self.assertEqual(components.pick(components.combine(one, [], {})).vendor, 'intel')
        self.assertEqual(components.pick(components.combine([], registry, {})).name, 'NVIDIA GeForce RTX 5070')
        self.assertIsNone(components.pick([]))
        self.assertEqual(components.parse_cim('garbage'), [])

    def gpu(self, name, gb):
        vendor = components.vendor_of(name)
        return components.Gpu(name, vendor, int(gb * GIB), components.is_integrated(name, vendor))

    def test_groups(self):
        self.assertEqual(components.groups_for(self.gpu('NVIDIA GeForce RTX 5070', 12)), ['fsr', 'dlss', 'dlssg'])
        self.assertEqual(components.groups_for(self.gpu('NVIDIA GeForce RTX 3060', 12)), ['fsr', 'dlss', 'dlssg'])
        self.assertEqual(components.groups_for(self.gpu('NVIDIA GeForce RTX 2080', 8)), ['fsr', 'dlss', 'dlssg'])
        self.assertEqual(components.groups_for(self.gpu('NVIDIA GeForce GTX 1660', 6)), ['fsr'])
        self.assertEqual(components.groups_for(self.gpu('AMD Radeon RX 7800 XT', 16)), ['fsr'])
        self.assertEqual(components.groups_for(None), ['fsr'])
        # Linux: NVIDIA's DLSS library for Linux on an RTX card, nothing else (the other files are Windows libraries)
        self.assertEqual(components.groups_for(self.gpu('NVIDIA GeForce RTX 4060 Laptop GPU', 8), windows=False),
                         ['dlss', 'dlssg'])   # frame generation through NGX from the RTX 40 series on
        self.assertEqual(components.groups_for(self.gpu('NVIDIA GeForce RTX 3060', 12), windows=False), ['dlss'])
        self.assertEqual(components.groups_for(self.gpu('NVIDIA GeForce GTX 1660', 6), windows=False), [])
        self.assertEqual(components.groups_for(self.gpu('AMD Radeon RX 7800 XT', 16), windows=False), [])
        self.assertEqual(components.groups_for(None, windows=False), [])
        self.assertEqual([f.name for f in components.LINUX_FILES],
                         ['libnvidia-ngx-dlss.so.310.9.16', 'libnvidia-ngx-dlssg.so.310.9.16'])
        self.assertEqual([f.name for f in components.wanted(self.gpu('AMD Radeon RX 6600', 8))],
                         ['amd_fidelityfx_loader_vk.dll', 'amd_fidelityfx_upscaler_vk.dll',
                          'amd_fidelityfx_framegeneration_vk.dll'])
        self.assertEqual(len(components.wanted(self.gpu('NVIDIA GeForce RTX 4090', 24))), len(components.FILES))

    def test_linux_sysfs_adapters(self):
        """Linux: the kernel's display devices name the card, so a handheld gets the handheld preset (an Ally X on
        Bazzite had no card and the desktop preset, 2026-11-28)."""
        import shutil
        import tempfile

        def sysfs(cards, product='', kfd=None):
            root = Path(tempfile.mkdtemp())
            self.addCleanup(shutil.rmtree, root, True)
            for n, (ven, dev, vram) in enumerate(cards):
                d = root / 'class' / 'drm' / f'card{n}' / 'device'
                d.mkdir(parents=True)
                (d / 'vendor').write_text(f'0x{ven}\n'), (d / 'device').write_text(f'0x{dev}\n')
                if vram is not None:
                    (d / 'mem_info_vram_total').write_text(f'{vram}\n')
                (root / 'class' / 'drm' / f'card{n}-DP-1').mkdir()   # a connector: no device
            if product:
                (root / 'class' / 'dmi' / 'id').mkdir(parents=True)
                (root / 'class' / 'dmi' / 'id' / 'product_name').write_text(product + '\n')
            for k, (cores, simds) in enumerate(kfd or ()):
                n = root / 'class' / 'kfd' / 'kfd' / 'topology' / 'nodes' / str(k)
                n.mkdir(parents=True)
                (n / 'properties').write_text(f'cpu_cores_count {cores}\nsimd_count {simds}\n')
            return root

        def adapters(root):
            return components.sysfs_adapters(root, name_of=lambda slot: '')

        # ROG Ally X: one AMD device, the APU's compute node has cores and SIMDs; by the firmware's name too
        ally = adapters(sysfs([('1002', '15bf', 10686 << 20)], kfd=[(16, 24)]))
        self.assertEqual([(g.vendor, g.vram_gb, g.integrated) for g in ally], [('amd', 10, True)])
        self.assertTrue(adapters(sysfs([('1002', '15bf', 512 << 20)], product='RC72LA'))[0].integrated)
        self.assertEqual(components.preset(components.pick(ally))['id'], 'handheld')
        # Steam Deck: Jupiter, its 1 GiB carve-out: the handheld preset with quarter textures
        deck = components.pick(adapters(sysfs([('1002', '163f', 1 << 30)], product='Jupiter')))
        self.assertEqual((deck.integrated, components.preset(deck)['id'], components.preset(deck)['tex']),
                         (True, 'handheld', 'quarter'))
        # a desktop's Radeon card (no APU node, a CPU node without SIMDs): discrete
        rx = adapters(sysfs([('1002', '744c', 24 << 30)], kfd=[(16, 0), (0, 96)]))
        self.assertEqual([(g.vendor, g.vram_gb, g.integrated) for g in rx], [('amd', 24, False)])
        # an APU and a Radeon card: the card is picked
        both = adapters(sysfs([('1002', '15bf', 512 << 20), ('1002', '7480', 8 << 30)], kfd=[(16, 12), (0, 32)]))
        self.assertEqual(components.pick(both).vram_gb, 8)
        # Intel: a processor's graphics unless the name says Arc; nothing at all when sysfs is empty
        self.assertTrue(adapters(sysfs([('8086', 'a7a0', None)]))[0].integrated)
        self.assertEqual(adapters(sysfs([])), [])

    def test_presets(self):
        def p(name, gb, have=components.GROUPS):
            r = components.preset(self.gpu(name, gb) if name else None, have)
            return r['id'], r['tex'], r['settings']

        # every card starts in base mode; an RTX card's menu row would switch on DLSS (taa = dlss)
        self.assertEqual(p('NVIDIA GeForce RTX 5070', 11.94), ('rtx_base', 'auto', {
            'dlaa': '0', 'taa': 'dlss', 'framegen': 'off', 'tex_quality': 'auto'}))
        self.assertEqual(p('NVIDIA GeForce RTX 4090', 24)[0], 'rtx_base')
        self.assertEqual(p('NVIDIA GeForce RTX 4060', 8)[0], 'rtx_base')
        self.assertEqual(p('NVIDIA GeForce RTX 3080', 10)[0], 'rtx_base')
        self.assertEqual(p('NVIDIA GeForce RTX 2060', 6)[:2], ('rtx_base', 'half'))
        self.assertEqual(p('NVIDIA GeForce RTX 3050 Laptop GPU', 4), ('rtx_base', 'quarter', {
            'dlaa': '1', 'taa': 'fsr1', 'framegen': 'off', 'dlss': 'quality', 'tex_quality': 'quarter'}))
        self.assertEqual(p('AMD Radeon RX 7800 XT', 16), ('base', 'auto', {
            'dlaa': '0', 'taa': 'fsr3', 'framegen': 'off', 'tex_quality': 'auto'}))
        self.assertEqual(p('Intel(R) Arc(TM) A770 Graphics', 16)[0], 'base')
        self.assertEqual(p('NVIDIA GeForce GTX 1660 Ti', 6)[:2], ('base', 'half'))
        self.assertEqual(p('AMD Radeon RX 570', 4), ('base', 'quarter', {
            'dlaa': '1', 'taa': 'fsr1', 'framegen': 'off', 'dlss': 'quality', 'tex_quality': 'quarter'}))
        self.assertEqual(p('AMD Radeon RX 6600', 7.98)[1], 'auto')                  # an "8 GB" card
        # a processor's own graphics: the scene at half of the game's picture, scaled by FSR 1
        self.assertEqual(p('AMD Radeon(TM) Graphics', 4), ('handheld', 'quarter', {
            'dlaa': '1', 'taa': 'fsr1', 'dlss': 'performance', 'framegen': 'off', 'tex_quality': 'quarter'}))
        self.assertEqual(p('AMD Custom GPU 0405', 1)[0], 'handheld')                # Steam Deck
        self.assertEqual(p('AMD Radeon 780M Graphics', 6)[:2], ('handheld', 'half'))
        self.assertEqual(p('Intel(R) Arc(TM) Graphics', 8)[0], 'handheld')
        self.assertEqual(p(None, 0), ('base', 'auto', {'dlaa': '0', 'taa': 'fsr3', 'framegen': 'off', 'tex_quality': 'auto'}))
        self.assertEqual(p('NVIDIA GeForce RTX 5070', 0)[0], 'rtx_base')            # memory unknown
        # a preset never switches on a library that is not in the folder
        self.assertEqual(p('NVIDIA GeForce RTX 5070', 12, {'fsr', 'dlss'})[0], 'rtx_base')
        self.assertEqual(p('NVIDIA GeForce RTX 5070', 12, {'fsr'})[0], 'base')
        self.assertEqual(p('NVIDIA GeForce RTX 5070', 12, set())[0], 'base')

    def test_preset_keys_are_runtime_keys(self):
        """Every key and value a preset writes is one runtime/cfg.c's table lists (skipped without the sources)."""
        cfg = net.ROOT / 'runtime' / 'cfg.c'
        if not cfg.is_file():
            self.skipTest('no runtime/cfg.c')
        import re
        text = cfg.read_text(encoding='utf-8', errors='replace')
        table = dict(re.findall(r'\{"([A-Z0-9_]+)",\s*"[^"]*",\s*"([^"]*)"', text))
        for name, gb in (('NVIDIA GeForce RTX 5070', 12), ('NVIDIA GeForce RTX 3050', 4), ('AMD Radeon RX 570', 4), ('', 0)):
            for key, value in components.preset(self.gpu(name, gb) if name else None)['settings'].items():
                self.assertIn(key.upper(), table, key)
                self.assertIn(value, table[key.upper()].split('|'), f'{key} = {value}')

    def test_pins(self):
        names = [f.name for f in components.FILES]
        self.assertEqual(len(names), len(set(names)))
        for f in components.WIN_FILES + components.LINUX_FILES:
            self.assertRegex(f.sha256, r'^[0-9a-f]{64}$')
            self.assertIn(f.source, components.SOURCES)
            self.assertRegex(f.url, r'^https://(raw\.githubusercontent\.com|github\.com)/(NVIDIA|NVIDIA-RTX|GPUOpen-LibrariesAndSDKs)/')
        self.assertNotEqual(components.pins_digest(), components.pins_digest(components.FILES[:-1]))


class ComponentsInstallTest(Sandbox):
    ranges = True

    def table(self):
        """Stand-ins for the pinned files: one served as it is, two inside an archive."""
        raw, a, b = b'fsr library' * 1000, b'streamline one' * 500, b'streamline two' * 700
        data = io.BytesIO()
        with zipfile.ZipFile(data, 'w', zipfile.ZIP_DEFLATED) as z:
            z.writestr('readme.txt', 'x' * 5000)
            z.writestr('bin/x64/sl.one.dll', a)
            z.writestr('bin/x64/sl.two.dll', b)
        archive = data.getvalue()
        self.server.routes['/raw/fsr.dll'] = (200, {}, raw)
        self.server.routes['/sdk.zip'] = (200, {}, archive)
        sha = lambda d: hashlib.sha256(d).hexdigest()   # noqa: E731
        member = lambda name, d: components.File(name, 'fsr', 'streamline', self.server.url + '/sdk.zip', len(d), sha(d),  # noqa: E731
                                                 f'bin/x64/{name}', len(archive), sha(archive))
        return (components.File('fsr.dll', 'fsr', 'fsr', self.server.url + '/raw/fsr.dll', len(raw), sha(raw)),
                member('sl.one.dll', a), member('sl.two.dll', b)), (raw, a, b)

    def test_install_with_ranges(self):
        files, (raw, a, b) = self.table()
        dest, seen, lines = self.dir / 'game', [], []
        result = components.install(dest, None, self.dir / 't', progress=lambda g, d, t: seen.append((d, t)),
                                    log=lines.append, files=files)
        self.assertEqual((result['installed'], result['failed']), (['fsr.dll', 'sl.one.dll', 'sl.two.dll'], {}))
        self.assertEqual(((dest / 'fsr.dll').read_bytes(), (dest / 'sl.one.dll').read_bytes(), (dest / 'sl.two.dll').read_bytes()),
                         (raw, a, b))
        self.assertEqual(seen[-1], (len(raw) + len(a) + len(b),) * 2)
        self.assertTrue(any('MIT License' in line for line in lines))              # the log names each license
        self.assertTrue(all(agent == net.user_agent() for agent in self.server.agents))
        self.assertFalse(list(dest.glob('*.part')))
        # a second run downloads nothing; a file the player replaced is kept
        hits = len(self.server.hits)
        (dest / 'sl.one.dll').write_bytes(b'the player put a newer one here')
        again = components.install(dest, None, self.dir / 't', files=files)
        self.assertEqual((again['installed'], again['present'], again['kept']), ([], ['fsr.dll', 'sl.two.dll'], ['sl.one.dll']))
        self.assertEqual(len(self.server.hits), hits)
        self.assertEqual(components.missing(dest, None, files), [])

    def test_an_earlier_pin_is_replaced(self):
        files, (raw, _a, _b) = self.table()
        dest = self.dir / 'game'
        dest.mkdir()
        old = b'the copy an earlier release pinned'
        (dest / 'fsr.dll').write_bytes(old)
        f = files[0]
        keep = components.install(dest, None, self.dir / 't', files=(f,))
        self.assertEqual((keep['installed'], keep['kept']), ([], ['fsr.dll']))   # not known as ours: the player's
        ours = dataclasses.replace(f, ours=(hashlib.sha256(old).hexdigest(),))
        result = components.install(dest, None, self.dir / 't', files=(ours,))
        self.assertEqual((result['installed'], result['kept'], result['failed']), (['fsr.dll'], [], {}))
        self.assertEqual((dest / 'fsr.dll').read_bytes(), raw)
        self.assertEqual(components.install(dest, None, self.dir / 't', files=(ours,))['present'], ['fsr.dll'])

    def test_wrong_file_is_not_installed(self):
        files, _ = self.table()
        self.server.routes['/raw/fsr.dll'] = (200, {}, b'another build' * 846 + b'x' * 2)   # the pinned size, other bytes
        self.assertEqual(len(b'another build' * 846 + b'x' * 2), files[0].size)
        net.pause = lambda s: None
        try:
            result = components.install(self.dir / 'game', None, self.dir / 't', files=files[:1])
        finally:
            net.pause = time.sleep
        self.assertEqual(result['installed'], [])
        self.assertIn('SHA-256', result['failed']['fsr.dll'])
        self.assertFalse((self.dir / 'game' / 'fsr.dll').exists())

    def test_offline_is_a_result_not_an_error(self):
        files, _ = self.table()
        self.server.close()
        self.server = Server()
        dead = tuple(components.File(f.name, f.group, f.source, f.url.replace(f.url.split('/')[2], '127.0.0.1:9'), f.size,
                                     f.sha256, f.member, f.archive_size, f.archive_sha256) for f in files)
        net.pause = lambda s: None
        try:
            result = components.install(self.dir / 'game', None, self.dir / 't', files=dead)
        finally:
            net.pause = time.sleep
        self.assertEqual(sorted(result['failed']), ['fsr.dll', 'sl.one.dll', 'sl.two.dll'])
        self.assertEqual(components.missing(self.dir / 'game', None, dead), ['fsr.dll', 'sl.one.dll', 'sl.two.dll'])
        self.assertEqual(components.usable(self.dir / 'game', dead), set())


class ComponentsNoRangeTest(Sandbox):
    """A server that answers a range request with the whole file: the archive is downloaded once instead."""

    def test_fallback_to_whole_archive(self):
        helper = ComponentsInstallTest.table
        files, (raw, a, b) = helper(self)
        dest = self.dir / 'game'
        result = components.install(dest, None, self.dir / 't', files=files)
        self.assertEqual((sorted(result['installed']), result['failed']), (['fsr.dll', 'sl.one.dll', 'sl.two.dll'], {}))
        self.assertEqual(((dest / 'sl.one.dll').read_bytes(), (dest / 'sl.two.dll').read_bytes()), (a, b))
        self.assertFalse(list((self.dir / 't').glob('*.zip')))                     # the archive does not stay


class RemoteZipTest(Sandbox):
    ranges = True

    def test_members(self):
        data = io.BytesIO()
        with zipfile.ZipFile(data, 'w') as z:
            z.writestr('stored.bin', b'abc' * 100, zipfile.ZIP_STORED)
            z.writestr('dir/packed.bin', b'xyz' * 10000, zipfile.ZIP_DEFLATED)
        archive = data.getvalue()
        self.server.routes['/a.zip'] = (200, {}, archive)
        remote = net.RemoteZip(self.server.url + '/a.zip', len(archive))
        self.assertEqual(remote.read('dir/packed.bin'), b'xyz' * 10000)
        self.assertEqual(remote.read('stored.bin'), b'abc' * 100)
        self.assertEqual(len(self.server.hits), 3)             # the directory once, then one request per member
        with self.assertRaises(net.DownloadError):
            remote.read('absent.bin')
        self.assertEqual(struct.unpack('<I', archive[:4])[0], 0x04034b50)


class EtaTest(Sandbox):
    def test_defaults_scale_with_cores(self):
        self.assertEqual(eta.estimate('oot_compile', 'first', 16, {}), (720.0, 'default'))
        self.assertEqual(eta.estimate('oot_compile', 'first', 8, {}), (1440.0, 'default'))    # half the cores, twice the time
        self.assertEqual(eta.estimate('oot_compile', 'first', 32, {}), (360.0, 'default'))
        self.assertEqual(eta.estimate('oot_compile', 'first', 2, {})[0], 720.0 * 4)           # the factor stops at 4
        self.assertEqual(eta.estimate('oot_compile', 'first', 128, {})[0], 360.0)             # and at a half
        self.assertEqual(eta.estimate('oot_prepare', 'first', 8, {})[0], 840.0)
        self.assertEqual(eta.estimate('oot_prepare', 'rerun', 16, {})[0], 60.0)
        self.assertEqual(eta.estimate('oot_prepare', 'translate', 16, {})[0], float(eta.ALL_SHADERS))
        self.assertEqual(eta.estimate('oot_prepare', 'translate', 8, {})[0], 2.0 * eta.ALL_SHADERS)
        self.assertEqual(eta.estimate('oot_extract', 'first', 4, {})[0], 20.0)                # not a processor's step
        self.assertEqual(eta.estimate('oot_components', 'first', 4, {})[0], 60.0)
        self.assertEqual(eta.estimate('something_new', 'first', 16, {}), (30.0, 'default'))

    def test_measured_overrides(self):
        timings = {'oot_compile': {'first': 501.5}}
        self.assertEqual(eta.estimate('oot_compile', 'first', 4, timings), (501.5, 'measured'))   # this machine's, unscaled
        self.assertEqual(eta.estimate('oot_compile', 'rerun', 16, timings), (240.0, 'default'))   # the other case is not known
        event = eta.estimates({'oot_compile': 'first', 'oot_check': 'rerun'}, 16, timings)
        self.assertEqual(event['steps']['oot_compile'], {'case': 'first', 'seconds': 501.5, 'source': 'measured'})
        self.assertEqual(event['steps']['oot_check'], {'case': 'rerun', 'seconds': 10.0, 'source': 'default'})

    def test_record_and_load(self):
        self.assertEqual(eta.load_timings(), {})
        eta.record('oot_compile', 'first', 702.44)
        eta.record('oot_compile', 'rerun', 163)
        eta.record('oot_prepare', 'first', 1500.0)
        eta.record('oot_prepare', 'first', 0)            # a step that reports no time is not kept
        eta.record('oot_prepare', 'other', 5)
        eta.record('oot_prepare', 'all', 2116.3)         # every variant: every setup run's case since 2026-11-19
        eta.record('oot_prepare', 'translate', 900.0)    # every variant translated: the case since 1.2.8
        self.assertEqual(eta.load_timings(), {'oot_compile': {'first': 702.4, 'rerun': 163.0},
                                              'oot_prepare': {'first': 1500.0, 'all': 2116.3, 'translate': 900.0}})
        self.assertEqual(eta.timings_path().parent, update.state_path().parent)   # beside update.json
        self.assertNotIn(b'\r', eta.timings_path().read_bytes())
        self.assertEqual(eta.estimates({'oot_prepare': 'first'}, 8)['steps']['oot_prepare']['source'], 'measured')
        eta.timings_path().write_bytes(b'{broken')
        self.assertEqual(eta.load_timings(), {})
        # a file of format 1 (to 1.2.7): its shader and package times held the driver's build, which the setup no longer
        # does (an hour and more on some PCs); the other steps' times stand
        eta.timings_path().write_text(json.dumps({'format': 1, 'steps': {
            'oot_compile': {'first': 700.0}, 'oot_prepare': {'all': 7200.0}, 'oot_package': {'rerun': 4000.0}}}))
        self.assertEqual(eta.load_timings(), {'oot_compile': {'first': 700.0}})
        eta.record('oot_package', 'rerun', 12.0)
        self.assertEqual(json.loads(eta.timings_path().read_text())['format'], 2)
        self.assertEqual(eta.load_timings(), {'oot_compile': {'first': 700.0}, 'oot_package': {'rerun': 12.0}})

    def run_to_compile(self, estimate=720.0):
        t = eta.Tracker(clock=lambda: 0.0)
        steps = ['oot_check', 'oot_extract', 'oot_compile', 'oot_prepare', 'oot_package']
        t.feed({'type': 'start', 'steps': steps}, now=0)
        t.feed({'type': 'eta', 'cores': 16, 'steps': {'oot_check': {'seconds': 10}, 'oot_extract': {'seconds': 20},
                                                      'oot_compile': {'seconds': estimate}, 'oot_prepare': {'seconds': 1800},
                                                      'oot_package': {'seconds': 360}}}, now=0)
        t.feed({'type': 'plan', 'run': steps[:3] + steps[4:], 'skip': {'oot_prepare': 'current'}}, now=0)
        t.feed({'type': 'step', 'step': 'oot_check', 'state': 'started'}, now=0)
        t.feed({'type': 'step', 'step': 'oot_check', 'state': 'done', 'seconds': 9.0}, now=9)
        t.feed({'type': 'step', 'step': 'oot_extract', 'state': 'started'}, now=9)
        t.feed({'type': 'step', 'step': 'oot_extract', 'state': 'done', 'seconds': 21.0}, now=30)
        t.feed({'type': 'step', 'step': 'oot_compile', 'state': 'started'}, now=30)
        return t

    def test_view(self):
        t = self.run_to_compile()
        v = t.view(now=30)
        rows = {r['id']: r for r in v['steps']}
        self.assertEqual([r['state'] for r in v['steps']], ['done', 'done', 'running', 'skipped', 'pending'])
        self.assertEqual((rows['oot_check']['seconds_taken'], rows['oot_extract']['seconds_taken']), (9.0, 21.0))
        self.assertEqual((rows['oot_compile']['remaining'], rows['oot_compile']['fraction'], rows['oot_compile']['counter']),
                         (720.0, None, None))
        self.assertEqual(rows['oot_package']['remaining'], 360.0)
        self.assertIsNone(rows['oot_prepare']['remaining'])                        # a skipped step costs nothing
        self.assertEqual((v['elapsed'], v['remaining'], v['index'], v['count'], v['running']), (30, 1080.0, 3, 5, 'oot_compile'))

    def test_clock_counts_down_then_grows_past_the_estimate(self):
        t = self.run_to_compile()
        t.view(now=30)
        self.assertAlmostEqual(t.view(now=130)['steps'][2]['remaining'], 620.0)
        self.assertAlmostEqual(t.view(now=30 + 576)['steps'][2]['remaining'], 144.0)   # at 80 % the clock's two rules meet
        late = t.view(now=30 + 3000)['steps'][2]['remaining']                      # far over the estimate, still running
        self.assertAlmostEqual(late, eta.OVERRUN * 3000)                           # a share of the time taken, not 0
        later = t.view(now=30 + 3600)['steps'][2]['remaining']
        self.assertAlmostEqual(later, eta.OVERRUN * 3600)                          # and it grows with it

    def test_progress_refines(self):
        t = self.run_to_compile(estimate=720.0)
        t.view(now=30)
        self.assertAlmostEqual(t.view(now=329.9)['steps'][2]['remaining'], 420.1)   # the window asks ten times a second
        # 300 s in, 412 of 681 objects: the counter says about 222 s for the rest, the estimate said 420
        t.feed({'type': 'progress', 'step': 'oot_compile', 'phase': 'compile', 'done': 412, 'total': 681, 'unit': 'objects'}, now=330)
        row = t.view(now=330)['steps'][2]
        self.assertAlmostEqual(row['fraction'], 0.95 * 412 / 681, places=6)
        self.assertEqual(row['counter'], (412, 681, 'objects'))
        target = 300 * (1 - row['fraction']) / row['fraction']
        self.assertAlmostEqual(target, 222.0, delta=1.0)
        # ... but the shown figure does not jump there from 420: it moves at a bounded speed and arrives
        self.assertGreater(row['remaining'], 400)
        shown, now = row['remaining'], 330
        while now < 330 + 120:
            now += 0.5
            new = t.view(now=now)['steps'][2]['remaining']
            self.assertLessEqual(shown - new, 0.5 * max(4.0, 0.02 * shown) + 1e-6)   # at most 4 s (or 2 %) per second down
            self.assertLessEqual(new - shown, 0.5 * max(2.0, 0.01 * shown) + 1e-6)
            shown = new
        self.assertLess(abs(shown - (now - 30) * (1 - row['fraction']) / row['fraction']), 5)

    def test_early_counter_is_mixed_with_the_estimate(self):
        t = self.run_to_compile(estimate=720.0)
        # 10 s in, 2 of 681: by the counter alone the rest would take 56 minutes
        t.feed({'type': 'progress', 'step': 'oot_compile', 'phase': 'compile', 'done': 2, 'total': 681, 'unit': 'objects'}, now=40)
        row = t.view(now=40)['steps'][2]
        alone = 10 * (1 - row['fraction']) / row['fraction']
        self.assertGreater(alone, 3000)
        self.assertLess(row['remaining'], 760)                                     # close to the estimate's 718
        self.assertGreater(row['remaining'], 700)

    def test_slow_step_raises_slowly(self):
        t = self.run_to_compile(estimate=100.0)
        t.view(now=30)
        self.assertAlmostEqual(t.view(now=229.9)['steps'][2]['remaining'], eta.OVERRUN * 199.9)   # over its estimate
        t.feed({'type': 'progress', 'step': 'oot_compile', 'phase': 'compile', 'done': 100, 'total': 400, 'unit': 'objects'}, now=230)
        first = t.view(now=230)['steps'][2]['remaining']                           # the counter says 640 s; shown: 50 s
        self.assertLess(first, 60)
        second = t.view(now=231)['steps'][2]['remaining']
        self.assertLessEqual(second - first, 2.0 + 1e-6)                           # up by at most 2 s per second
        self.assertGreater(second, first)

    def test_a_long_step_past_its_estimate_never_stands_still(self):
        """A shader step estimated as a rerun (a minute) that translates every variant for 40 minutes, with the phases
        and counters the real step reports (installer/oot.py Prepare.run): 5 minutes of seed without a counter, the
        translation's counter every 5 seconds, and 20 minutes of packing without a counter. The shown time follows the
        counter while it runs and is never the same figure for ten minutes (it stood at "2 min" for an hour)."""
        t = eta.Tracker(clock=lambda: 0.0)
        t.feed({'type': 'start', 'steps': ['oot_prepare', 'oot_package']}, now=0)
        t.feed({'type': 'eta', 'cores': 16, 'steps': {'oot_prepare': {'seconds': 60}, 'oot_package': {'seconds': 90}}}, now=0)
        t.feed({'type': 'step', 'step': 'oot_prepare', 'state': 'started'}, now=0)
        events = [(0, 'seed', None, None), (300, 'translate', None, None)]
        events += [(s, 'translate', round(72621 * (s - 300) / 2400), 72621) for s in range(305, 2700, 5)]
        events += [(2700, 'pack', None, None)]
        shown, at, k = [], 0.0, 0
        while at < 3900:
            while k < len(events) and events[k][0] <= at:
                _, phase, done, total = events[k]
                t.feed({'type': 'progress', 'step': 'oot_prepare', 'phase': phase, 'done': done, 'total': total}, now=at)
                k += 1
            row = t.view(now=at)['steps'][0]
            shown.append((at, row['remaining']))
            at += 0.5
        # in the translation, once its pace is known and the figure has come down to it: the counter's own time left
        # (and the pack's share of the estimate, 3 s), give or take 5 %
        for s in range(900, 2700, 60):
            left = shown[2 * s][1]
            truth = 2700 - s
            self.assertLess(abs(left - truth), 0.05 * truth + 10, s)
        minutes = [(s, round(left / 60)) for s, left in shown]
        for i, (start, m) in enumerate(minutes):
            if start + 600 <= 3900:
                window = {mm for s, mm in minutes[i:i + 1200]}
                self.assertGreater(len(window), 1, f'"{m} min" from {start} s on for ten minutes')
        self.assertGreater(shown[-1][1], shown[2 * 2800][1])   # the long pack: the figure grows with it

    def test_a_steady_translation_shows_its_own_time_left(self):
        """A player's setup (12 threads, a slow disk): the translation ran at a steady 8.9 shaders a second, 40,029 of
        72,621 at 1:32 into the run, about 61 minutes left, and 1.2.7 showed 3.7 hours, rising. The step's estimate of
        the default (2800 s) is far off; the counter's pace decides."""
        t = eta.Tracker(clock=lambda: 0.0)
        t.feed({'type': 'start', 'steps': ['oot_prepare', 'oot_package']}, now=0)
        t.feed({'type': 'eta', 'cores': 12, 'steps': {'oot_prepare': {'seconds': 2800}, 'oot_package': {'seconds': 90}}}, now=0)
        t.feed({'type': 'step', 'step': 'oot_prepare', 'state': 'started'}, now=0)
        t.feed({'type': 'progress', 'step': 'oot_prepare', 'phase': 'translate', 'done': 0, 'total': 72621}, now=60)
        at, left = 60.0, None
        while at < 60 + 4500:
            at += 5
            t.feed({'type': 'progress', 'step': 'oot_prepare', 'phase': 'translate', 'done': round(8.9 * (at - 60)),
                    'total': 72621}, now=at)
            row = t.view(now=at)['steps'][0]
            left = row['remaining']
        done = round(8.9 * 4500)
        truth = (72621 - done) / 8.9 + 0.05 * 2800        # the counter's rest, then the pack's share
        self.assertLess(abs(left - truth), 0.03 * truth)
        self.assertLess(left, 70 * 60)

    def test_rate(self):
        r = eta.Rate()
        self.assertIsNone(r.rate(0))
        r.feed(0, 0)
        r.feed(10, 100)
        self.assertIsNone(r.rate(10))                     # not over RATE_SPAN yet
        self.assertIsNone(r.overall(10))
        for s in range(20, 400, 10):
            r.feed(s, 10 * s)
        self.assertAlmostEqual(r.rate(390), 10.0)
        self.assertAlmostEqual(r.overall(390), 10.0)
        span = r.samples[-1][0] - r.samples[0][0]       # the last half of the time counted (at least RATE_WINDOW)
        self.assertLessEqual(span, eta.RATE_HALF * 390 + 10)
        self.assertGreaterEqual(span, eta.RATE_HALF * 390 - 10)
        t0, d0 = r.samples[0]
        self.assertAlmostEqual(r.rate(390 + 120), (3900 - d0) / (510 - t0))   # stopped: the pace falls
        self.assertAlmostEqual(r.overall(390 + 120), 3900 / 510)
        r.feed(400, 5)                                    # counted again from the start: a new history
        self.assertIsNone(r.rate(400))
        self.assertIsNone(r.overall(400))

    def translation(self, pace, seconds, estimate=3600.0, source='default', step_at=60.0):
        """A shader step's translation at pace(t) shaders a second (t: seconds since it began), its counter every 5 s
        as the setup reports it: [(seconds into the translation, shown time left, its true time left)]."""
        t = eta.Tracker(clock=lambda: 0.0)
        t.feed({'type': 'start', 'steps': ['oot_prepare', 'oot_package']}, now=0)
        t.feed({'type': 'eta', 'cores': 4, 'steps': {'oot_prepare': {'seconds': estimate, 'source': source},
                                                     'oot_package': {'seconds': 90}}}, now=0)
        t.feed({'type': 'step', 'step': 'oot_prepare', 'state': 'started'}, now=0)
        t.feed({'type': 'progress', 'step': 'oot_prepare', 'phase': 'translate', 'done': 0, 'total': 72621}, now=step_at)
        done, counts = 0.0, [(0.0, 0.0)]
        for s in range(1, int(seconds) + 1):
            done = min(72621.0, done + pace(s))
            counts.append((float(s), done))
        end = next((s for s, d in counts if d >= 72621), None)
        out, shown = [], None
        for s, d in counts:
            if s % 5 == 0 and s:
                t.feed({'type': 'progress', 'step': 'oot_prepare', 'phase': 'translate', 'done': int(d), 'total': 72621},
                       now=step_at + s)
            shown = t.view(now=step_at + s)['steps'][0]['remaining']
            if end is not None and s % 5 == 0:
                out.append((s, shown, end - s + 0.05 * estimate))
        return out, shown

    def test_a_slow_stretch_moves_the_figure_little(self):
        """A player's translation: 48,301 of 72,621 after 100 minutes at about 8 shaders a second (about 50 minutes
        left), then a few minutes far slower. 1.2.8 showed "about 5.9 h"; the figure now stays near the pace of the
        whole phase, and never above RATE_CAP times what that pace gives."""
        slow = (6000, 6300)
        pace = lambda s: 1.0 if slow[0] <= s < slow[1] else 8.05   # noqa: E731
        out, shown = self.translation(pace, 6300)
        overall_left = (72621 - (8.05 * 6000 + 300)) / ((8.05 * 6000 + 300) / 6300)
        self.assertLess(shown, eta.RATE_CAP * overall_left + 0.05 * 3600)
        self.assertLess(shown, 75 * 60)                   # 1.2.8: about 5.9 hours
        self.assertGreater(shown, 45 * 60)

    def test_a_fast_start_is_forgotten(self):
        """A player's translation (4 threads): its first 15,000 shaders at 60 a second (pairs the cache held), the rest
        at 33. The figure finds the steady pace by the time the fast start is a small part of the window, and then
        tracks the truth; it does not keep climbing towards the end ("it was fine, then it stopped at 1 min and kept
        increasing")."""
        pace = lambda s: 60.0 if s < 250 else 33.0   # noqa: E731
        out, _ = self.translation(pace, 2100)
        for s, shown, truth in out:
            if 900 <= s <= 1900:
                self.assertLess(abs(shown - truth), 0.1 * truth + 30, s)
        late = [shown for s, shown, _ in out if s >= 900]
        self.assertTrue(all(b <= a + 1e-6 for a, b in zip(late, late[1:])), 'the time left rose while the pace held')

    def test_this_pcs_own_time_mixes_in_early_when_it_agrees(self):
        steady = lambda s: 20.0   # noqa: E731   # the whole translation in 3,631 s
        # this PC's own time for the step says 5,000 s: early in the translation the figure leans towards it ...
        hist = self.translation(steady, 400, estimate=5000.0, source='measured')[1]
        plain = self.translation(steady, 400, estimate=5000.0, source='default')[1]
        self.assertGreater(hist, plain + 60)
        # ... and not once most of the counter is behind it
        hist_late = self.translation(steady, 2600, estimate=5000.0, source='measured')[1]
        plain_late = self.translation(steady, 2600, estimate=5000.0, source='default')[1]
        self.assertAlmostEqual(hist_late, plain_late, delta=1.0)
        # a time ten times the pace's is no guide: left out
        far = self.translation(steady, 400, estimate=50000.0, source='measured')[1]
        plain_far = self.translation(steady, 400, estimate=50000.0, source='default')[1]
        self.assertAlmostEqual(far, plain_far, delta=1.0)

    def test_the_pack_counts_its_files(self):
        """The pack after the translation, 40 minutes on a hard disk: with its counter (tools/pack_shader_cache.py) the
        figure follows the files instead of growing with the clock."""
        t = eta.Tracker(clock=lambda: 0.0)
        t.feed({'type': 'start', 'steps': ['oot_prepare', 'oot_package']}, now=0)
        t.feed({'type': 'eta', 'cores': 4, 'steps': {'oot_prepare': {'seconds': 3600}, 'oot_package': {'seconds': 90}}}, now=0)
        t.feed({'type': 'step', 'step': 'oot_prepare', 'state': 'started'}, now=0)
        t.feed({'type': 'progress', 'step': 'oot_prepare', 'phase': 'pack', 'done': None, 'total': None}, now=0)
        total, left = 500000, None
        for s in range(2, 2401, 2):
            t.feed({'type': 'progress', 'step': 'oot_prepare', 'phase': 'pack', 'done': round(total * s / 2400),
                    'total': total, 'unit': 'files'}, now=s)
            left = t.view(now=s)['steps'][0]['remaining']
            if s == 1200:
                self.assertLess(abs(left - 1200), 120)
        self.assertLess(left, 30)

    def test_phases(self):
        f = eta.step_fraction
        self.assertIsNone(f('oot_compile', 'compile', None, None, ['compile']))    # no counter yet, nothing behind it
        self.assertAlmostEqual(f('oot_compile', 'link', None, None, ['compile', 'link']), 0.95)
        self.assertIsNone(f('oot_prepare', 'libraries', 500, 1000, []))            # the driver's phase left the setup
        self.assertAlmostEqual(f('oot_prepare', 'pack', None, None, []), 0.95)     # the pack after the translation
        self.assertAlmostEqual(f('oot_prepare', 'translate', 50, 100, []), 0.05 + 0.45)
        self.assertAlmostEqual(f('oot_components', 'dlssg', 60, 100, []), 0.05 + 0.95 * 0.6)   # one counter over the groups
        self.assertAlmostEqual(f('oot_package', 'copy', None, None, []), 0.2)
        self.assertAlmostEqual(f('background', 'textures', 10, 20, []), 0.85 + 0.075)
        self.assertAlmostEqual(f('some_step', 'x', 1, 4, []), 0.25)                 # no table: the counter is the step
        self.assertIsNone(f('some_step', 'x', None, None, []))
        self.assertIsNone(f('oot_compile', 'unknown phase', 1, 2, []))
        self.assertEqual(f('oot_compile', 'compile', 900, 681, []), 0.95)           # a counter that overshoots

    def test_done_and_end(self):
        t = self.run_to_compile()
        t.feed({'type': 'step', 'step': 'oot_compile', 'state': 'done', 'seconds': 640.0}, now=670)
        t.feed({'type': 'step', 'step': 'oot_prepare', 'state': 'skipped', 'reason': 'current'}, now=670)
        t.feed({'type': 'step', 'step': 'oot_package', 'state': 'started'}, now=670)
        t.feed({'type': 'step', 'step': 'oot_package', 'state': 'done'}, now=1000)   # no seconds: by the clock
        t.feed({'type': 'end', 'result': 'ok'}, now=1000)
        v = t.view(now=5000)
        self.assertEqual((v['elapsed'], v['remaining'], v['running']), (1000, 0.0, None))
        self.assertEqual([r['seconds_taken'] for r in v['steps']], [9.0, 21.0, 640.0, None, 330])

    def test_words(self):
        words = {'eta.about_min': 'about {n} min', 'eta.about_under': 'under a minute', 'eta.about_hours': 'about {n} h',
                 'eta.left_min': 'about {n} minutes left', 'eta.left_one': 'about a minute left',
                 'eta.left_under': 'less than a minute left', 'eta.left_hours': 'about {n} hours left',
                 'eta.counter': '{done} of {total}', 'eta.counter_mb': '{done} of {total} MB',
                 'eta.step_of': 'Step {index} of {count}', 'eta.elapsed': '{time} elapsed'}
        cat = lambda id, **p: words[id].format(**p)   # noqa: E731
        self.assertEqual((eta.clock_text(21), eta.clock_text(432), eta.clock_text(3723), eta.clock_text(0)),
                         ('0:21', '7:12', '1:02:03', '0:00'))
        row = {'state': 'done', 'seconds_taken': 21.2, 'remaining': None, 'counter': None}
        self.assertEqual(eta.step_text(cat, row), '0:21')
        row = {'state': 'running', 'seconds_taken': 300, 'remaining': 290, 'counter': (412, 681, 'objects')}
        self.assertEqual(eta.step_text(cat, row), '412 of 681 · about 5 min')
        row = {'state': 'running', 'seconds_taken': 30, 'remaining': 20, 'counter': (31_000_000, 79_000_000, 'bytes')}
        self.assertEqual(eta.step_text(cat, row), '31 of 79 MB · under a minute')
        self.assertEqual(eta.step_text(cat, {'state': 'pending', 'remaining': 60, 'counter': None}), 'about 1 min')
        self.assertEqual(eta.step_text(cat, {'state': 'skipped', 'remaining': None, 'counter': None}), '')
        view = {'index': 4, 'count': 7, 'running': 'oot_compile', 'remaining': 37 * 60, 'elapsed': 432}
        self.assertEqual(eta.total_text(cat, view), 'Step 4 of 7 · about 37 minutes left · 7:12 elapsed')
        self.assertEqual(eta.total_text(cat, {**view, 'remaining': 70}), 'Step 4 of 7 · about a minute left · 7:12 elapsed')
        self.assertEqual(eta.total_text(cat, {**view, 'remaining': 7200}), 'Step 4 of 7 · about 2.0 hours left · 7:12 elapsed')
        self.assertEqual(eta.total_text(cat, {**view, 'running': None, 'remaining': 0}), '7:12 elapsed')

    def test_catalogs_have_the_words(self):
        from .guilogic import Catalog
        for lang in ('en', 'ru'):
            cat = Catalog(lang)
            for step in oot.all_steps():
                self.assertTrue(cat.has('step.' + step.id), step.id)
            for id in ('eta.about_min', 'eta.left_min', 'eta.left_one', 'eta.counter', 'eta.step_of', 'eta.elapsed',
                       'ui.oot_update_available', 'ui.oot_hw_line', 'ui.oot_components_missing', 'update.unverified',
                       'oot.components_failed', 'preset.rtx_base', 'preset.rtx_framegen', 'preset.rtx_dlss', 'preset.base', 'comp.dlssg'):
                self.assertIn(id, cat.texts, f'{lang}: {id}')
            for group in components.GROUPS:
                self.assertIn(f'phase.oot_components.{group}', cat.texts)
            for name in ('ui.oot_home_next', 'ui.oot_home_prev'):
                self.assertNotIn(name, cat.texts)

    def test_every_language_has_the_launcher_words(self):
        """The window never falls back to English in the middle of a screen: each of the fourteen catalogs has every
        id the English one has for the launcher, with the same parameters."""
        import re
        from .guilogic import UI_LANGUAGES, load_texts
        english = load_texts('en')
        ids = [i for i in english if i.startswith(('ui.oot_', 'eta.', 'step.oot_', 'step.update_', 'phase.oot_',
                                                    'phase.update_', 'preset.', 'comp.', 'update.', 'oot.',
                                                    'ui.saves_', 'saves.'))]
        self.assertIn('ui.oot_fact_gpu', ids)
        self.assertIn('ui.saves_play_switch', ids)
        for lang in UI_LANGUAGES:
            texts = load_texts(lang)
            for i in ids:
                self.assertIn(i, texts, f'{lang}: {i}')
                self.assertEqual(set(re.findall(r'\{(\w+)\}', texts[i])), set(re.findall(r'\{(\w+)\}', english[i])),
                                 f'{lang}: {i}')


class WindowPartsTest(unittest.TestCase):
    """The parts of the window (gui_oot.py) that need no window."""

    def setUp(self):
        try:
            from . import gui_oot
        except ImportError as e:   # a Python without Tk
            self.skipTest(str(e))
        self.gui = gui_oot

    def test_notes_text(self):
        notes = self.gui.notes_text('## Rekarina 1.0.1\r\n\r\n\r\n- **Shorter** loading\n* the `ripple` patch\n'
                                    '+ see [the page](https://example.org/x)\n\n\nPlain __words__ stay. 2 * 3 - 1\n')
        self.assertEqual(notes, 'Rekarina 1.0.1\n\n• Shorter loading\n• the ripple patch\n• see the page\n\n'
                                'Plain words stay. 2 * 3 - 1')
        self.assertEqual(self.gui.notes_text(''), '')
        self.assertEqual(self.gui.notes_text('\n\n  \n'), '')

    def test_step_share(self):
        share = self.gui.step_share
        self.assertEqual(share(None), 0.0)
        self.assertEqual(share({'fraction': 0.4, 'seconds_taken': 900, 'seconds_estimated': 10}), 0.4)   # the counter decides
        self.assertEqual(share({'fraction': 1.7}), 1.0)
        self.assertEqual(share({'fraction': None, 'seconds_taken': 30, 'seconds_estimated': 120}), 0.25)   # by the clock
        self.assertEqual(share({'fraction': None, 'seconds_taken': 500, 'seconds_estimated': 120}), 0.95)  # never full
        self.assertEqual(share({'fraction': None, 'seconds_taken': 5, 'seconds_estimated': 0}), 0.0)

    def test_colours_are_the_menus(self):
        """The window's colours are the in-game menu's (skipped without the runtime's sources)."""
        import re
        sources = [net.ROOT / 'runtime' / 'ui' / name for name in ('menu.cpp', 'option_rows.cpp')]
        if not all(p.is_file() for p in sources):
            self.skipTest('no runtime/ui sources')
        text = '\n'.join(p.read_text(encoding='utf-8', errors='replace') for p in sources)
        menu = {name: '#%02x%02x%02x' % tuple(int(v) for v in rgb.split(',')[:3])
                for name, rgb in re.findall(r'\b(k[A-Z]\w+) = IM_COL32\(([\d, ]+)\)', text)}
        g = self.gui
        if menu.get('kMenuCream') != g.CREAM:   # the launcher took the 2.0 look first; the menu follows in its own change
            self.skipTest('the in-game menu still has the look before 2.0')
        for ours, theirs in ((g.CREAM, 'kMenuCream'), (g.SOFT, 'kMenuDim'), (g.INSET, 'kMenuInset'), (g.ROW_EDGE, 'kMenuEdge'),
                             (g.NOTE, 'kMenuNote'), (g.ROW, 'kRow'), (g.ROW_HOT, 'kRowHot'), (g.ROW_EDGE, 'kRowEdge'),
                             (g.INSET, 'kInset'), (g.CREAM, 'kCream')):
            self.assertEqual(ours, menu[theirs], theirs)

    def test_folder_beside_its_exe(self):
        """A folder X with X.exe beside it: the folder is what opens (the shell's plain open of X ran X.exe, another
        launcher), on every button that opens a folder."""
        from unittest import mock
        from . import gui
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / 'Rekarina'
            folder.mkdir()
            (Path(tmp) / 'Rekarina.exe').write_bytes(b'MZ')
            with mock.patch.object(gui.os, 'name', 'nt'), mock.patch.object(gui.os, 'startfile', create=True) as start:
                gui.open_folder_window(folder)
                gui.open_folder_window(str(folder) + '\\')
            self.assertEqual(start.call_args_list, [mock.call(str(folder) + '\\', 'explore')] * 2)
            with mock.patch.object(gui.os, 'name', 'posix'), mock.patch.object(gui.subprocess, 'Popen') as popen:
                gui.open_folder_window(folder)
            self.assertEqual(popen.call_args[0][0], ['xdg-open', str(folder)])
        # every folder button of both windows goes through it: no plain startfile of a folder is left
        for name in ('gui.py', 'gui_oot.py'):
            text = (Path(gui.__file__).parent / name).read_text(encoding='utf-8')
            plain = [line.strip() for line in text.splitlines() if 'os.startfile(' in line and "'explore'" not in line
                     and 'ini_file' not in line]   # (the settings file is a file: the plain open is its editor)
            self.assertEqual(plain, [], name)

    def test_desktop_shortcut_row(self):
        """The form's desktop row: Yes (the default) adds nothing, No asks the setup for no desktop shortcut."""
        form = self.gui.OotForm(game='g', dest='d', lang='en-US')
        self.assertNotIn('--no-desktop-shortcut', form.command('python'))
        form.desktop = False
        self.assertIn('--no-desktop-shortcut', form.command('python'))

    def test_oot_languages(self):
        """OoT's list: Polish (its Mals/EUpl) and no Portugal's Portuguese; TotK's list stays as it was; every code
        has its name in every catalog."""
        from . import ini
        from .guilogic import UI_LANGUAGES, load_texts
        self.assertIn('pl', ini.LANGUAGES_OOT)
        self.assertNotIn('pt', ini.LANGUAGES_OOT)
        self.assertNotIn('pl', ini.LANGUAGES)
        self.assertEqual(self.gui.RekarinaApp.languages, ini.LANGUAGES_OOT)
        for lang in UI_LANGUAGES:
            texts = load_texts(lang)
            for code in ini.LANGUAGES_OOT:
                self.assertIn('lang.' + code, texts, lang)

    def test_background_job_follows_the_game_folder(self):
        """Since 1.2.8 the window runs the work the setup left (installer/oot.py background_main) while it is open and
        no game runs: wanted while the folder's background.json has work pending, with the command that runs it."""
        from types import SimpleNamespace
        with tempfile.TemporaryDirectory() as d:
            dest = Path(d)
            app = SimpleNamespace(shader_dest=lambda: dest, layout=SimpleNamespace(dev=False, python=Path('py.exe'),
                                                                                  root=Path('root')))
            want = lambda: self.gui.RekarinaApp.shader_wanted(app)   # noqa: E731
            self.assertFalse(want())                                   # no game, no list
            (dest / oot.GAME_EXE).write_bytes(b'MZ')
            self.assertFalse(want())
            oot.save_background(dest, {'format': 1, 'warm': {'key': 'k', 'state': 'pending', 'fails': 0},
                                       'textures': {'key': 't', 'state': 'done', 'fails': 0}})
            self.assertTrue(want())
            oot.save_background(dest, {'format': 1, 'warm': {'key': 'k', 'state': 'failed', 'fails': 2},
                                       'textures': {'key': 't', 'state': 'done', 'fails': 0}})
            self.assertFalse(want())                                   # failed twice under this key: left alone
            self.assertEqual(self.gui.RekarinaApp.shader_command(app),
                             ['py.exe', '-m', 'installer.oot', '--dest', str(dest), '--background'])
        cmd = self.gui.OotForm(game='game.nup', dest='game').command('python')
        self.assertIn('--all-shaders', cmd)
        self.assertNotIn('--shaders-later', cmd)
        self.assertIsNone(self.gui.RekarinaApp.shader_view(SimpleNamespace(   # no job, no row
            forced_shaders=None, shader_finished=None, shader_job=None, shader_wanted=lambda: False)))

    def test_log_lines_carry_the_runs_time(self):
        from .guilogic import Catalog, log_text
        cat = Catalog('en')
        self.assertEqual(log_text(cat, {'type': 'raw', 'text': 'a line', 't': 5547.0}), '[1:32:27] a line')
        line = log_text(cat, {'type': 'progress', 'step': 'oot_prepare', 'phase': 'translate', 'done': 40029,
                              'total': 72621, 't': 5547.2})
        self.assertTrue(line.startswith('[1:32:27] ') and '40' in line, line)
        self.assertEqual(log_text(cat, 'as it is'), 'as it is')
        self.assertEqual(log_text(cat, {'type': 'raw', 'text': 'no time'}), 'no time')

    def test_amount_of_a_download(self):
        from .guilogic import Catalog, amount
        cat = Catalog('en')
        self.assertEqual(amount(cat, 31_000_000, 79_000_000, 'bytes'), '31 of 79 MB')
        self.assertEqual(amount(cat, None, 561_000_000, 'bytes'), '0 of 561 MB')
        self.assertEqual(amount(cat, 6e9, 16e9, 'bytes'), '6.0 / 16.0 GB')
        self.assertEqual(amount(cat, 412, 681, 'objects'), '412 / 681 files')


class FormRowHoverTest(unittest.TestCase):
    """A row of the form is lit as a whole, and stays lit, while the pointer is anywhere on it (gui_oot.py
    row_pointer): its strip, its field and Browse, which are separate windows. The pointer's crossings are fed in as Tk
    makes them: a Leave of the window left, an Enter of the one reached, in one go. Needs a display (an unseen window
    on Windows)."""

    def setUp(self):
        try:
            import tkinter as tk
            from . import gui_oot, shots
            from .gui import fix_tcl_paths
            fix_tcl_paths()
            self.root = shots.unseen_root() if shots.AVAILABLE else tk.Tk()
        except Exception as e:   # no Tk, or no display
            self.skipTest(str(e))
        self.addCleanup(self.root.destroy)
        self.gui = gui_oot
        self.app = gui_oot.RekarinaApp(self.root, 'en', oot.find_layout(None, None))
        self.app.show('form')
        self.root.update()

    def crossings(self, path):
        """Moves the pointer along `path` (windows), each step a Leave and an Enter, the events through after each."""
        before = None
        for w in path:
            if before is not None:
                before.event_generate('<Leave>')
            w.event_generate('<Enter>')
            before = w
            self.root.update()
            yield w

    def lit(self, i):
        r = self.app.form_rows[i]
        image = self.app.stage.itemcget(r['img'], 'image')
        parts = [w.instate(['user1']) for w in (r['value'], r['browse']) if w is not None]
        return [image == str(self.app.art['form-row-hot'])] + parts

    def test_whole_row_steady(self):
        first, second = self.app.form_rows[0], self.app.form_rows[1]
        self.assertEqual(set(self.lit(0)), {False})
        for w in self.crossings([first['value'], first['browse'], first['value']]):
            self.assertEqual(set(self.lit(0)), {True}, w)
        for w in self.crossings([second['value']]):
            pass
        self.assertEqual(set(self.lit(0)), {False})
        self.assertEqual(set(self.lit(1)), {True})
        second['value'].event_generate('<Leave>')
        self.root.update()
        self.assertEqual(set(self.lit(1)), {False})

class SavesPageTest(unittest.TestCase):
    """The Saves page's playthroughs and game backups (gui_oot.py, section "saves") on a made-up game folder: what each
    view shows and what its plates do. Needs a display (an unseen window on Windows)."""

    def setUp(self):
        try:
            import tkinter as tk
            from . import gui_oot, shots
            from .gui import fix_tcl_paths
            fix_tcl_paths()
            self.root = shots.unseen_root() if shots.AVAILABLE else tk.Tk()
        except Exception as e:   # no Tk, or no display
            self.skipTest(str(e))
        self.addCleanup(self.root.destroy)
        from . import saves_test
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dest = Path(tmp.name) / 'game'
        self.profile = self.dest / 'profile'
        saves_test.put(self.profile / 'account.uid', saves_test.UID)
        self.own = self.profile / 'save' / saves_test.UID_NAME
        saves_test.make_save(self.own, slots=(0, 1), mark=b'o')
        saves_test.make_save(self.profile / 'save-backup' / '20261101-100000-000', mark=b'p')
        self.make_save, self.gui = saves_test.make_save, gui_oot
        self.app = gui_oot.RekarinaApp(self.root, 'en', oot.find_layout(None, None))
        self.app.vars['dest'].set(str(self.dest))
        self.app.open_saves()
        self.root.update()

    def shown(self):
        return [p.cget('text') for p in self.app.saves_plates_all if p.shown]

    def rows(self):
        c = self.app.stage
        return [c.itemcget(r[3], 'text') for i, r in enumerate(self.app.save_rows)
                if c.itemcget(f'saves:row{i}', 'state') != 'hidden']

    def mark(self):
        return (self.own / 'slot_00' / 'progress.sav').read_bytes()[:1]

    def name_it(self, start, text):
        start()
        self.assertEqual(self.app.stage.itemcget(self.app.save_name_item, 'state'), 'normal')
        self.app.save_name_var.set(text)
        self.assertTrue(self.app.save_name_entry.bind('<Return>'))   # Enter in the field takes the name: the same call
        self.app.confirm_name()   # (a key event needs the keyboard, which the unseen window never takes)
        self.root.update()

    def test_playthroughs(self):
        app, cat = self.app, self.app.cat
        self.assertEqual(self.rows(), ['First playthrough'])
        self.assertEqual(self.shown(), [cat('ui.saves_play_switch'), cat('ui.saves_play_new'), cat('ui.saves_play_rename'),
                                        cat('ui.saves_play_delete'), cat('ui.saves_backups'), cat('ui.saves_import_page'),
                                        cat('ui.back')])
        self.assertFalse(app.saves_switch.enabled or app.saves_delete.enabled)   # the active one: nothing to switch to
        self.assertEqual(app.stage.itemcget(app.save_name_item, 'state'), 'hidden')
        # New playthrough: the band asks for the name, offering one no playthrough has
        app.ask_new_play()
        self.assertEqual(app.save_name_var.get(), 'Playthrough 2')
        self.assertEqual(self.shown(), [cat('ui.saves_name_ok'), cat('ui.saves_name_cancel'), cat('ui.back')])
        app.panel_escape(None)   # Esc drops the question, the page stays
        self.assertEqual((app.screen, app.save_naming), ('saves', None))
        self.name_it(app.ask_new_play, 'Hard way')
        self.assertEqual(self.rows(), ['Hard way', 'First playthrough'])
        self.assertEqual(app.save_note[1], cat('ui.saves_play_created', name='Hard way'))
        self.assertFalse(self.own.exists())
        self.make_save(self.own, mark=b'h')   # the game saved the new one
        # a taken name is refused and the field stays for another
        app.step_save(1)
        self.name_it(app.ask_rename_play, 'hard WAY')
        self.assertEqual(app.save_note, (self.gui.RED, cat('saves.name_taken', name='hard WAY')))
        self.assertIsNotNone(app.save_naming)
        app.save_name_var.set('Main story')
        app.confirm_name()
        self.assertEqual(self.rows(), ['Hard way', 'Main story'])
        # Switch, by Enter on the chosen row
        app.step_save(1)
        app.press_saves_row()
        self.assertEqual(self.rows(), ['Main story', 'Hard way'])
        self.assertEqual(self.mark(), b'o')
        self.assertEqual(app.save_note[1], cat('ui.saves_play_switched', name='Main story'))
        # Delete asks once, then moves the playthrough aside
        app.step_save(1)
        app.ask_delete_play()
        self.assertIn(cat('ui.saves_play_delete_yes'), self.shown())
        self.assertNotIn(cat('ui.saves_play_delete'), self.shown())
        app.confirm_delete_play()
        self.assertEqual(self.rows(), ['Main story'])
        self.assertTrue((self.profile / 'playthroughs-deleted' / 'Hard way' / 'save' / 'slot_00').is_dir())

    def test_game_backups(self):
        app, cat = self.app, self.app.cat
        app.saves_to('backups')
        self.assertEqual(len(self.rows()), 1)
        self.assertEqual(self.shown(), [cat('ui.saves_backup_restore'), cat('ui.open_folder'), cat('ui.back')])
        self.assertEqual(app.stage.itemcget(app.saves_line, 'text'), cat('ui.saves_backups_hint', count=3))
        app.press_saves_row()   # asks once: the game folder has a save
        self.assertIn(cat('ui.saves_replace'), self.shown())
        self.assertEqual(self.mark(), b'o')
        app.press_saves_row()
        self.assertEqual(self.mark(), b'p')
        self.assertTrue(app.save_note[1].startswith(cat('ui.saves_backup_restored', when=app.when_text(
            app.backup_list[0].modified))))
        app.panel_escape(None)   # Esc: back to the playthroughs, then home
        self.assertEqual((app.screen, app.save_view), ('saves', 'play'))
        app.saves_to('import')
        self.assertIn(cat('ui.saves_restore'), self.shown())
        self.assertTrue(app.saves_restore.enabled)   # the save the backup replaced can come back
        app.saves_back_pressed()
        self.assertEqual(app.save_view, 'play')

    def test_nothing_while_the_game_runs(self):
        from . import saves
        app = self.app
        running, saves.game_running = saves.game_running, lambda dest: True
        try:
            self.name_it(app.ask_new_play, 'Another')
        finally:
            saves.game_running = running
        self.assertEqual(app.save_note, (self.gui.RED, app.cat('saves.playing')))
        self.assertEqual(self.rows(), ['First playthrough'])
        self.assertEqual(self.mark(), b'o')


class SetupTest(Sandbox):
    def test_steps_and_estimates(self):
        ids = [s.id for s in oot.all_steps()]
        self.assertEqual(ids, ['oot_check', 'oot_extract', 'oot_lift', 'oot_compile', 'oot_components', 'oot_prompts', 'oot_prepare',
                               'oot_package'])
        for i in ids:
            self.assertIn(i, eta.DEFAULTS)

    def test_tree_stamp_is_by_content(self):
        tree = self.dir / 'tree'
        (tree / 'sub').mkdir(parents=True)
        (tree / 'a.c').write_bytes(b'int a;\n')
        (tree / 'sub' / 'b.h').write_bytes(b'int b;\n')
        before = oot.tree_stamp(tree)
        os.utime(tree / 'a.c', (time.time() + 5000, time.time() + 5000))           # unpacked on another day
        self.assertEqual(oot.tree_stamp(tree), before)
        (tree / 'a.c').write_bytes(b'int A;\n')                                    # the same size, other bytes
        self.assertNotEqual(oot.tree_stamp(tree), before)
        (tree / 'a.c').write_bytes(b'int a;\n')
        (tree / 'sub' / 'b.h').rename(tree / 'b.h')                                # the same file in another place
        self.assertNotEqual(oot.tree_stamp(tree), before)

    def test_timed_reporter_records(self):
        rep = oot.TimedReporter(out=io.StringIO())
        rep.cases = {'oot_lift': 'first'}
        rep.step('oot_lift', 'started')
        rep.step('oot_lift', 'done', seconds=98.3)
        rep.step('oot_other', 'done', seconds=5.0)
        self.assertEqual(eta.load_timings(), {'oot_lift': {'first': 98.3}})


class AppImageTest(Sandbox):
    """Linux: the launcher run from an AppImage (APPIMAGE) downloads a version's AppImage beside itself, checked against the
    signed SHA256SUMS-linux, and restart() renames it over the file the player started (update.py, "On Linux")."""
    SEED = bytes(range(32))

    def setUp(self):
        super().setUp()
        update.SIGNING_KEYS = (ed25519.public_key(self.SEED).hex(),)
        self.env = {k: os.environ.get(k) for k in ('APPIMAGE', 'REKARINA_UPDATE_DOWNLOADS', 'REKARINA_UPDATE_TEST_DOWNLOADS')}
        self.apps = self.dir / 'apps'
        self.apps.mkdir()
        self.image = self.apps / 'Rekarina-2.0.5-rc.3-x86_64.AppImage'
        self.image.write_bytes(self.appimage_bytes(b'old'))
        os.environ.update(APPIMAGE=str(self.image), REKARINA_UPDATE_DOWNLOADS=self.server.url + '/rel',
                          REKARINA_UPDATE_TEST_DOWNLOADS=self.server.url + '/test')

    def tearDown(self):
        for k, v in self.env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        super().tearDown()

    @staticmethod
    def appimage_bytes(tag):
        return b'\x7fELF\x02\x01\x01\x00AI\x02' + b'\x00' * 5 + tag * 1000

    def serve(self, version, body, folder='test', seed=None, sums=None):
        name = update.appimage_name(version)
        self.server.routes[f'/{folder}/{version}/{name}'] = (200, {}, body)
        text = sums if sums is not None else f'{hashlib.sha256(body).hexdigest()}  {name}\n'.encode()
        self.server.routes[f'/{folder}/{version}/SHA256SUMS-linux'] = (200, {}, text)
        self.server.routes[f'/{folder}/{version}/SHA256SUMS-linux.sig'] = (200, {}, ed25519.sign(seed or self.SEED, text).hex().encode())
        return {'version': version, **update.linux_files(version)}

    def test_can_apply_from_an_appimage(self):
        self.assertTrue(update.can_apply(self.dir / 'anywhere'))
        os.environ.pop('APPIMAGE')
        self.assertEqual(update.can_apply(self.dir / 'anywhere'), False)

    def test_install_then_restart_swaps_the_file(self):
        new = self.appimage_bytes(b'new')
        info = self.serve('2.0.5-rc.4', new)
        got = update.install(info, self.dir / 'mount')
        self.assertEqual((got.read_bytes(), got.parent.name), (new, update.APPIMAGE_STAGE))
        self.assertEqual(update.staged_version(), '2.0.5-rc.4')
        self.assertEqual(self.image.read_bytes(), self.appimage_bytes(b'old'))   # nothing replaced before the restart
        with mock.patch.object(update.subprocess, 'Popen') as popen:
            self.assertTrue(update.restart(self.dir / 'mount'))
        self.assertEqual(self.image.read_bytes(), new)
        args, kw = popen.call_args
        self.assertEqual(args[0], [str(self.image), '--after-update'])
        self.assertNotIn('APPIMAGE', kw['env'])
        self.assertEqual(update.staged_version(), '')
        update.cleanup()
        self.assertFalse((self.apps / update.APPIMAGE_STAGE).exists())

    def test_restart_without_a_download_starts_the_same_file(self):
        with mock.patch.object(update.subprocess, 'Popen') as popen:
            self.assertTrue(update.restart())
        self.assertEqual(popen.call_args[0][0], [str(self.image)])
        self.assertEqual(self.image.read_bytes(), self.appimage_bytes(b'old'))

    def test_other_key_is_refused(self):
        info = self.serve('2.0.5-rc.4', self.appimage_bytes(b'new'), seed=b'x' * 32)
        with self.assertRaises(update.UpdateError) as e:
            update.install(info)
        self.assertEqual(e.exception.id, 'update.bad_signature')
        self.assertEqual(update.staged_version(), '')

    def test_wrong_bytes_are_refused(self):
        info = self.serve('2.0.5-rc.4', self.appimage_bytes(b'new'), sums=f'{"0" * 64}  {update.appimage_name("2.0.5-rc.4")}\n'.encode())
        with self.assertRaises(update.UpdateError):
            update.install(info)
        self.assertEqual(update.staged_version(), '')

    def test_not_an_appimage_is_refused(self):
        info = self.serve('2.0.5-rc.4', b'MZ' + b'\x00' * 2000)
        with self.assertRaises(update.UpdateError) as e:
            update.install(info)
        self.assertEqual(e.exception.id, 'update.bad_archive')
        self.assertEqual(update.staged_version(), '')

    def test_versions_before_signed_linux_builds_have_no_download(self):
        self.assertIsNone(update.linux_files('2.0.5-rc.3')['asset'])          # test builds: from rc.4
        self.assertIsNone(update.linux_files('2.0.4')['asset'])               # releases: from 2.0.5
        self.assertIsNone(update.linux_files('2.0.0-rc.8')['asset'])
        self.assertTrue(update.linux_files('2.0.5-rc.4')['asset']['url'].endswith('/test/2.0.5-rc.4/Rekarina-2.0.5-rc.4-x86_64.AppImage'))
        self.assertTrue(update.linux_files('2.0.5')['sig_url'].endswith('/rel/2.0.5/SHA256SUMS-linux.sig'))

    def test_check_names_the_appimage(self):
        self.serve_release('2.0.5')
        info = update.check(self.root('2.0.4'), force=True, now=1)
        self.assertTrue(info['available'])
        self.assertEqual((info['asset']['name'], info['can_apply']), ('Rekarina-2.0.5-x86_64.AppImage', True))


if __name__ == '__main__':
    unittest.main()
