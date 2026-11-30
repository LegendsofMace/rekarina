"""Publish the Linux setup of a release or a test build: its files beside the Windows ones, and a Linux button on the
front page.

    python publish_linux.py <folder> <version> [--channel test|stable] [--sign <key file>] [--dry-run] [--deploy]

<folder> is what tools/make_rekarina_release.py --appimage (and tools/pack_linux_release.sh) wrote on Linux:
Rekarina-<version>-x86_64.AppImage and SHA256SUMS, perhaps Rekarina-Setup-<version>-linux-x86_64.tar.gz beside them. No
record is written for launchers: a launcher run from an AppImage learns the versions from the Windows build's records
(latest.json, releases.json, test.json) and takes the AppImage of the version by its name (installer/update.py, "On
Linux"), so the files go beside the Windows build of the same version (https://dl.rekarina.dev/test/<version>/ for a test build, the default channel, and
https://dl.rekarina.dev/releases/<version>/ for a release, --channel stable) under their own names, with
SHA256SUMS-linux (the uploaded files' lines) beside the Windows build's SHA256SUMS, are read back, and the front page's
block between <!-- release:linux --> and <!-- /release:linux --> holds a "Download for Linux" button under the Windows
one (the same plate, without the Windows button's glow) and its line of facts. Once a release has the button, a test
build leaves it alone: the front page offers what the stable channel offers, and test builds are on the test list.
The archive goes up only when it fits wrangler's 300 MiB limit for one file; the AppImage is the download either way.
A version whose Linux files are already up is refused unless they are the same files. Without --deploy the deploy
command is printed.

--sign <key file> signs SHA256SUMS-linux with the release key (tools/release_sign.py, the same key as the Windows
build's SHA256SUMS; only the path is passed) and uploads SHA256SUMS-linux.sig beside it, checked against the keys every
launcher carries before it goes up. A launcher installs an AppImage only when that signature is there; a version whose
Linux files are up unsigned gets its signature added the same way, once its listing is the one made here.
"""
import subprocess
import argparse
import sys
import urllib.request
from pathlib import Path

import publish_release as P

DOWNLOADS = {'test': ('https://dl.rekarina.dev/test', 'test'),
             'stable': ('https://dl.rekarina.dev/releases', P.PREFIX)}
WRANGLER_MAX = 300 * 1048576


def sums_of(folder):
    out = {}
    for line in (folder / 'SHA256SUMS').read_text(encoding='ascii').split('\n'):
        if line.strip():
            digest, name = line.split(None, 1)
            out[name.lstrip('*').strip()] = digest.lower()
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('folder', type=Path)
    ap.add_argument('version')
    ap.add_argument('--channel', choices=('test', 'stable'), default='test',
                    help='stable: a release, beside its Windows files in dl.rekarina.dev/releases')
    ap.add_argument('--sign', type=Path, help='the release key file: SHA256SUMS-linux.sig is made and uploaded')
    ap.add_argument('--dry-run', action='store_true')
    ap.add_argument('--deploy', action='store_true')
    a = ap.parse_args()
    v = a.version.lstrip('vV')
    test_build = '-' in v
    if a.channel == 'stable' and test_build:
        P.fail(f'{v} is a test build: publish it on the test channel')
    if a.channel == 'test' and not test_build:
        P.fail(f'{v} is a release: publish it with --channel stable')
    base, prefix = DOWNLOADS[a.channel]
    image, tar = f'Rekarina-{v}-x86_64.AppImage', f'Rekarina-Setup-{v}-linux-x86_64.tar.gz'
    sums = sums_of(a.folder)
    files = [image] + ([tar] if (a.folder / tar).is_file() and (a.folder / tar).stat().st_size <= WRANGLER_MAX else [])
    if (a.folder / tar).is_file() and tar not in files:
        print(f'publish_linux: {tar} is over 300 MiB, which wrangler cannot upload: the AppImage alone goes up')
    for name in files:
        f = a.folder / name
        if not f.is_file():
            P.fail(f'{f} is missing')
        if sums.get(name) != P.sha256(f):
            P.fail(f'{name}: its SHA-256 is not its line in SHA256SUMS')
    if P.head(f'{base}/{v}/SHA256SUMS') is None:
        P.fail(f'{base}/{v}/ has no Windows build: publish that first (publish_release.py'
               f'{" --channel test" if a.channel == "test" else ""})')
    listing = ''.join(f'{sums[n]}  {n}\n' for n in files).encode('ascii')
    size = {n: (a.folder / n).stat().st_size for n in files}
    there = P.head(f'{base}/{v}/SHA256SUMS-linux')
    signature = b''
    if a.sign:   # the launchers' AppImage update installs only a signed listing (installer/update.py, "On Linux")
        work = a.folder / 'SHA256SUMS-linux'
        work.write_bytes(listing)
        (a.folder / 'SHA256SUMS-linux.sig').unlink(missing_ok=True)
        if subprocess.run([sys.executable, str(P.SRC / 'tools' / 'release_sign.py'), 'sign', str(a.sign), str(work)]).returncode:
            P.fail('release_sign.py could not sign SHA256SUMS-linux')
        signature = (a.folder / 'SHA256SUMS-linux.sig').read_bytes()
        sys.path.insert(0, str(P.SRC))
        from installer import update  # the keys every launcher carries
        if not update.signed_by_us(listing, signature.decode('ascii', 'replace')):
            P.fail("SHA256SUMS-linux.sig is not a project key's signature over SHA256SUMS-linux: no launcher would install it")
    else:
        print('publish_linux: unsigned (no --sign): launchers link this AppImage instead of installing it')
    if a.dry_run:
        for n in files:
            print(f'  would upload {n} ({size[n] / 1e6:.1f} MB) to {base}/{v}/{n}')
        print(f'  would upload SHA256SUMS-linux ({len(files)} lines)' + (' and SHA256SUMS-linux.sig' if signature else ''))
    elif there is not None:
        with urllib.request.urlopen(urllib.request.Request(f'{base}/{v}/SHA256SUMS-linux', headers=P.AGENT), timeout=30) as r:
            if r.read() != listing:
                P.fail(f'{v}\'s Linux files are already up and differ: a published file is not replaced')
        print(f'publish_linux: {v}\'s Linux files are up already, the same ones')
        if signature and P.head(f'{base}/{v}/SHA256SUMS-linux.sig') is None:
            P.wrangler('r2', 'object', 'put', f'{P.BUCKET}/{prefix}/{v}/SHA256SUMS-linux.sig', '--file',
                       str(a.folder / 'SHA256SUMS-linux.sig'), '--remote', '--content-type', 'text/plain',
                       '--cache-control', 'public, max-age=31536000, immutable')
            print('publish_linux: its signature added')
    else:
        work = a.folder / 'SHA256SUMS-linux'
        work.write_bytes(listing)
        for n in files + ['SHA256SUMS-linux'] + (['SHA256SUMS-linux.sig'] if signature else []):
            P.wrangler('r2', 'object', 'put', f'{P.BUCKET}/{prefix}/{v}/{n}', '--file', str(a.folder / n), '--remote',
                       '--content-type', 'application/gzip' if n.endswith('.gz') else
                       'application/vnd.appimage' if n.endswith('.AppImage') else 'text/plain',
                       '--cache-control', 'public, max-age=31536000, immutable')
    if not a.dry_run:
        for n in files:
            got = P.head(f'{base}/{v}/{n}')
            if got != size[n]:
                P.fail(f'{base}/{v}/{n} answers {got} bytes, the file has {size[n]}')
        with urllib.request.urlopen(urllib.request.Request(f'{base}/{v}/SHA256SUMS-linux', headers=P.AGENT), timeout=30) as r:
            if r.read() != listing:
                P.fail('the SHA256SUMS-linux on the download host is not the one made here')
        if signature:
            with urllib.request.urlopen(urllib.request.Request(f'{base}/{v}/SHA256SUMS-linux.sig', headers=P.AGENT),
                                        timeout=30) as r:
                if r.read() != signature:
                    P.fail('the SHA256SUMS-linux.sig on the download host is not the one made here')
        print('publish_linux: the files are up and read back')
    page = P.PUBLIC / 'index.html'
    text = page.read_text(encoding='utf-8')
    if '<!-- release:linux -->' not in text:
        P.fail('public/index.html has no <!-- release:linux --> block')
    current = text.split('<!-- release:linux -->', 1)[1].split('<!-- /release:linux -->', 1)[0]
    if a.channel == 'test' and DOWNLOADS['stable'][0] + '/' in current:
        print('publish_linux: the front page offers a release for Linux: a test build leaves its button alone')
        if a.deploy and not a.dry_run:
            P.wrangler('deploy')
        return
    mb = lambda n: f'{size[n] / 1048576:.0f} MB'
    extra = f' &middot; <a href="{base}/{v}/{tar}">tar.gz</a> ({mb(tar)})' if tar in files else ''
    label = f'test build {v}' if a.channel == 'test' else f'version {v}'
    block = (f'        <a class="plate play" href="{base}/{v}/{image}">Download for Linux</a>\n'
             f'        <span class="meta">AppImage &middot; {label} &middot; {mb(image)} &middot; Linux and Steam Deck, '
             f'64-bit{extra} &middot; <a href="{base}/{v}/SHA256SUMS-linux">SHA-256</a></span>')
    new = P.between(text, 'linux', block)
    # the Known problems list's line on Linux says where the Linux setup is now
    old_line = ('Releases are Windows only for now. A native Linux build is in development; it has not run on a Linux PC '
                'with a graphics card or on a Steam Deck yet.')
    test_line = ('Linux and Steam Deck have test builds: the Download for Linux button. They are new: a '
                 'tester\'s Steam Deck ran the setup and the forest; tell us how it runs on yours.')
    stable_line = ('Linux and Steam Deck are new: the Download for Linux button. With an NVIDIA card on Linux the game '
                   'can freeze while the castle town loads, and on a Steam Deck the forest runs at 20 to 30 fps; tell '
                   'us how it runs on yours.')
    new = new.replace(old_line, test_line)
    if a.channel == 'stable':
        new = new.replace(test_line, stable_line)
    if a.dry_run:
        print('  would write the front page\'s Linux block:\n' + block)
        return
    page.write_text(new, encoding='utf-8', newline='\n')
    print('publish_linux: the front page has the Linux button')
    if a.deploy:
        P.wrangler('deploy')
        print('publish_linux: the site is live')
    else:
        print(f'publish_linux: deploy from {P.SITE}: npx wrangler deploy')


if __name__ == '__main__':
    sys.exit(main())
