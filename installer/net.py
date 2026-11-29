"""HTTP for the launcher: what update.py and components.py ask the network for.

urllib only. Every request carries one header that says what is asking, `User-Agent: Rekarina-Launcher/<version>`
(the VERSION file beside installer/), and nothing about the player or the machine: no account, no folder name, no
cookie, no query string.

    open_url(url, timeout)                 the response, with the header above; when Python's certificate check fails,
                                           the same request through Windows' own TLS (windows_open)
    fetch_bytes(url, timeout, log)         a small file's bytes, retried; when Python's certificate check fails or
                                           every try fails, through Windows' own TLS: the caller checks what arrives
    fetch_file(url, path, size, sha256)    a file, retried with a growing pause, checked before it gets its name
    RemoteZip(url, size)                   single members of a zip on a server that answers range requests, so a 9 MiB
                                           library does not cost the 276 MiB archive around it

fetch_bytes, fetch_file and RemoteZip (and update.py's own requests) ask through open_url, so each takes the same
second way on the same rule: Windows checks the server's certificate against its own store, as every other program of
the PC does. Neither way ever skips the check.
"""
import hashlib
import http.client
import io
import json
import os
import re
import ssl
import struct
import subprocess
import threading
import time
import urllib.error
import urllib.request
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CHUNK = 1 << 18
TRIES = 4
# URLError and socket timeouts are OSErrors; a connection cut mid-file raises http.client.IncompleteRead, which is not
NET_ERRORS = (OSError, http.client.HTTPException)
pause = time.sleep   # the wait between two tries; the checks replace it


class DownloadError(Exception):
    """A download that did not arrive, or arrived as another file than the pinned one. certificate: its last try
    stopped on the certificate check, Python's and Windows' own (CertificateFailed)."""

    def __init__(self, text, certificate=False):
        super().__init__(text)
        self.certificate = certificate


class CertificateFailed(OSError):
    """Python's certificate check refused the server and the same request through Windows' own TLS failed too. An
    OSError, so every caller takes it as a failed try, as before; untrusted() tells it apart for the player's text."""

    certificate = True


def untrusted(error):
    """Whether error (CertificateFailed, or a DownloadError whose last try was one) is the certificate check failing
    both ways."""
    return bool(getattr(error, 'certificate', False))


class Cancelled(Exception):
    """The caller's cancel() said to stop."""


def local_version(root=None):
    """The release string of this folder: its VERSION file (a release folder's root, a checkout's src)."""
    try:
        return (Path(root or ROOT) / 'VERSION').read_text(encoding='utf-8').strip() or '0'
    except OSError:
        return '0'


def user_agent(root=None):
    return 'Rekarina-Launcher/' + (re.sub(r'[^0-9A-Za-z.+_-]', '', local_version(root)) or '0')


def open_url(url, timeout=30, headers=None, context=None, log=None, windows=None):
    """The response to a GET of url with the launcher's header and headers (a Range one included). Python's urllib
    first. When its certificate check fails (cert_failure), the same request goes through Windows' own TLS
    (windows_open; windows: a test's stand-in), which checks the certificate against the Windows store, and log(text)
    says so. When that fails too: CertificateFailed, with both reasons; an HTTP error of that second way (a 404) is
    raised as urllib's would be. Any other failure of Python's way is raised as it is: only the certificate check
    takes the second way. A response of the second way has way = 'windows'.

    A player's launcher stopped on Python's check at every optional library and at every Retry, because only
    fetch_bytes had the second way then; fetch_file and RemoteZip, which the libraries and the updates come through,
    did not."""
    headers = {'User-Agent': user_agent(), **(headers or {})}
    try:
        return urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=timeout, context=context)
    except NET_ERRORS as e:
        if not cert_failure(e):
            raise
        refused = getattr(e, 'reason', e)
    if log:
        log(f'{url}: Python\'s certificate check failed ({refused}): through Windows\' own TLS instead')
    try:
        response = (windows or windows_open)(url, timeout * 2, headers)   # twice the time: PowerShell starts first
        response.way = 'windows'
        return response
    except urllib.error.HTTPError:
        raise
    except NET_ERRORS as e:
        said = getattr(refused, 'verify_message', None) or str(refused)
        raise CertificateFailed(f'the certificate check failed: Python said "{said}", and the download through '
                                f'Windows failed too: {e}') from None


def cert_failure(error):
    """Whether error is Python's TLS certificate check failing: an antivirus or a proxy that scans HTTPS with a root of
    its own, or a server chain without its intermediate (Windows fetches a missing one, Python's OpenSSL does not).
    A player's setup stopped there at its first download (CERTIFICATE_VERIFY_FAILED, unable to get local issuer
    certificate)."""
    e = getattr(error, 'reason', error)
    return isinstance(e, ssl.SSLCertVerificationError) or (isinstance(e, ssl.SSLError) and
                                                           'CERTIFICATE_VERIFY_FAILED' in str(e))


# .NET's HttpWebRequest in Windows PowerShell (the class Invoke-WebRequest is built on): SChannel, which checks the
# certificate against the Windows store the way every other program of the PC does; nothing here touches that check
# (no ServerCertificateValidationCallback). The address, the headers and the byte range go in through the environment,
# so nothing is quoted into the command. What comes back on stdout, raw: a line "REKARINA-HTTP <status> <reason>", the
# response's headers and a blank line, then the body as it arrives; or one line "REKARINA-ERROR <message>" when there
# was no response. A body cut short ends the process with exit code 2. One line without a double quote, as the command
# line carries it unchanged.
WIN_OPEN = ' '.join(r"""
$ProgressPreference = 'SilentlyContinue';
$ErrorActionPreference = 'Stop';
$nl = [string][char]13 + [char]10;
$o = [Console]::OpenStandardOutput();
function Say([string]$t) { $b = [Text.Encoding]::UTF8.GetBytes($t); $o.Write($b, 0, $b.Length); $o.Flush() };
try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor
        [Net.SecurityProtocolType]::Tls12;
    $q = [Net.HttpWebRequest]::Create($env:REKARINA_FETCH_URL);
    $q.Timeout = 1000 * [int]$env:REKARINA_FETCH_TIMEOUT;
    $q.ReadWriteTimeout = $q.Timeout;
    foreach ($h in ($env:REKARINA_FETCH_HEADERS | ConvertFrom-Json).PSObject.Properties) {
        if ($h.Name -eq 'User-Agent') { $q.UserAgent = $h.Value }
        elseif ($h.Name -eq 'Accept') { $q.Accept = $h.Value }
        else { $q.Headers.Add($h.Name, $h.Value) }
    };
    if ($env:REKARINA_FETCH_FIRST) {
        if ($env:REKARINA_FETCH_LAST) { $q.AddRange([long]$env:REKARINA_FETCH_FIRST, [long]$env:REKARINA_FETCH_LAST) }
        else { $q.AddRange([long]$env:REKARINA_FETCH_FIRST) }
    };
    try { $r = $q.GetResponse() }
    catch {
        $w = $_.Exception;
        while ($w -and -not ($w -is [Net.WebException])) { $w = $w.InnerException };
        if ($w -and $w.Response) { $r = $w.Response } else { throw }
    }
} catch {
    $w = $_.Exception;
    while ($w.InnerException -and -not ($w -is [Net.WebException])) { $w = $w.InnerException };
    Say ('REKARINA-ERROR ' + ($w.Message -replace '\s+', ' ') + $nl);
    exit 1
};
Say ('REKARINA-HTTP ' + [int]$r.StatusCode + ' ' + $r.StatusDescription + $nl);
foreach ($k in $r.Headers.AllKeys) { Say ($k + ': ' + $r.Headers[$k] + $nl) };
Say $nl;
try { $r.GetResponseStream().CopyTo($o, 262144); $o.Flush() } catch { exit 2 };
exit 0
""".split())


class WindowsResponse:
    """A response through windows_open: status, reason, headers (http.client.HTTPMessage), read([n]), getcode(), and
    close(), also as a context manager, which ends the PowerShell behind it. A body that stops short of its
    Content-Length, or with an error, raises ConnectionError at its end, as a cut connection does through urllib (.NET
    ends a body the server cut without a word)."""

    def __init__(self, process, url, status, reason, headers):
        self.process, self.url, self.status, self.reason, self.headers = process, url, status, reason, headers
        length = headers.get('Content-Length') or ''
        self.length, self.done = int(length) if length.isdigit() else None, 0

    def getcode(self):
        return self.status

    def read(self, n=-1):
        data = self.process.stdout.read() if n is None or n < 0 else self.process.stdout.read(n)
        self.done += len(data)
        if n is None or n < 0 or not data:   # the end of the body
            try:
                code = self.process.wait(30)
            except subprocess.TimeoutExpired:
                code = 'none'
            if code or (self.length is not None and self.done < self.length):
                raise ConnectionError(f'{self.url}: the download through Windows stopped after {self.done} bytes '
                                      f'(exit code {code})')
        return data

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
        self.process.stdout.close()
        self.process.wait()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


def windows_open(url, timeout=60, headers=None):
    """The response to a GET of url through Windows' own TLS stack and certificate store (WIN_OPEN), its body streamed
    as it arrives, so a large file keeps its progress and its cancel and a cut one resumes with a Range header as
    through urllib. urllib.error.HTTPError for an HTTP error, OSError when there is no response or no Windows."""
    if os.name != 'nt':
        raise OSError('no other TLS stack than Python\'s here')
    headers = {'User-Agent': user_agent(), **(headers or {})}
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith('REKARINA_FETCH_')}
    env.update(REKARINA_FETCH_URL=url, REKARINA_FETCH_TIMEOUT=str(max(1, int(timeout))))
    span = headers.pop('Range', None)
    if span:
        m = re.fullmatch(r'\s*bytes=(\d+)-(\d*)\s*', span)
        if not m:
            raise ValueError(f'a range windows_open does not ask for: {span}')
        env['REKARINA_FETCH_FIRST'] = m.group(1)
        if m.group(2):
            env['REKARINA_FETCH_LAST'] = m.group(2)
    env['REKARINA_FETCH_HEADERS'] = json.dumps(headers)
    process = subprocess.Popen(['powershell.exe', '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass',
                                '-Command', WIN_OPEN], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                               stderr=subprocess.DEVNULL, env=env, creationflags=0x08000000)   # CREATE_NO_WINDOW
    timer = threading.Timer(timeout + 30, process.kill)   # no answer at all, PowerShell's start included
    timer.start()
    try:
        line = process.stdout.readline(8192)
        m = re.fullmatch(rb'REKARINA-HTTP (\d{3}) ?(.*?)\s*', line)
        if not m:
            said = line[15:] if line.startswith(b'REKARINA-ERROR ') else line[:300]
            raise OSError(said.decode('utf-8', 'replace').strip() or f'PowerShell gave no answer (exit code {process.wait()})')
        reason = m.group(2).decode('utf-8', 'replace')
        response = WindowsResponse(process, url, int(m.group(1)), reason, http.client.parse_headers(process.stdout))
    except BaseException:
        timer.cancel()
        if process.poll() is None:
            process.kill()
        process.stdout.close()
        process.wait()
        raise
    timer.cancel()
    if response.status >= 400:
        response.close()
        raise urllib.error.HTTPError(url, response.status, reason, response.headers, io.BytesIO())
    return response


def fetch_bytes(url, timeout=30, log=None, context=None, windows=None, tries=3):
    """(the bytes at url, 'python' or 'windows'): open_url, read whole. When Python's certificate check fails, the
    file comes through Windows' own TLS at once (open_url), and log(text) says so; when that fails too,
    CertificateFailed. Any other failure but an answer that will not change (a 404) is tried again after 1, 2...
    seconds, tries times in all, and then once through Windows' own TLS: a player's first download stopped on a
    connection the far side cut (WinError 10054) and went through on a second try. When that fails too, the last error
    of Python's tries is raised. Only for what the caller checks itself (a checksum it trusts), as it does for anything
    it downloads. context: urllib's SSL context (a test's); windows: windows_open's stand-in (a test's)."""
    last = None
    for attempt in range(max(1, tries)):
        try:
            with open_url(url, timeout, context=context, log=log, windows=windows) as r:
                return r.read(), getattr(r, 'way', 'python')
        except CertificateFailed:
            raise
        except NET_ERRORS as e:
            if permanent(e):
                raise
            last = e
            if attempt + 1 < tries:
                pause(1 << attempt)
    if log:
        log(f'{url}: {tries} tries through Python failed ({getattr(last, "reason", last)}): trying Windows\' own TLS')
    try:
        with (windows or windows_open)(url, timeout * 2, {'User-Agent': user_agent()}) as r:
            return r.read(), 'windows'
    except NET_ERRORS:
        raise last from None


def permanent(error):
    """An answer that the same request will get again: a missing file, a refused one. An HTTP error is a response of
    its own: it is closed here, where every failed request passes."""
    if not isinstance(error, urllib.error.HTTPError):
        return False
    error.close()
    return 400 <= error.code < 500 and error.code not in (408, 429)


def fetch_file(url, path, size=None, sha256=None, progress=None, cancel=None, tries=TRIES, timeout=30, sleep=None,
               log=None):
    """Download url to path. The bytes go to <path>.part and get the name only when the size and the SHA-256 (each
    checked when given) are right, so a file under its name is always whole. A failed try is repeated after 1, 2, 4...
    seconds, tries times in all; an answer that will not change (404) is not. A try that ends early (the connection
    cut, or the server ending the file short of its size) keeps its bytes, and the next try asks only for the rest with
    an HTTP Range request: a player whose line cut every library short at the same few megabytes got none of them,
    each try starting from the first byte again. A server that answers the range with the whole file, or another part
    of it, starts the file again. Each request is open_url's, so it goes through Windows' own TLS when Python's
    certificate check fails, the resume included. progress(done, total) and cancel() are called per block; log(text)
    is open_url's. Returns the SHA-256 of the file; DownloadError when it could not be had."""
    path = Path(path)
    part = path.with_name(path.name + '.part')
    path.parent.mkdir(parents=True, exist_ok=True)
    part.unlink(missing_ok=True)   # bytes of an earlier run were never checked against anything: not taken
    reason, certificate = 'no try was made', False
    keep = False                   # the .part holds the first bytes of the file, worth resuming from
    for attempt in range(tries):
        if attempt:
            (sleep or pause)(2 ** (attempt - 1))
        try:
            h, done = hashlib.sha256(), 0
            if keep and part.is_file():
                with open(part, 'rb') as f:   # the hash over what is there, read back rather than trusted
                    while block := f.read(CHUNK):
                        h.update(block)
                        done += len(block)
            keep = False
            with open_url(url, timeout, {'Range': f'bytes={done}-'} if done else None, log=log) as r:
                if done and not resumes_at(r, done):
                    h, done = hashlib.sha256(), 0   # the whole file (or another part of it) came: start again
                with open(part, 'ab' if done else 'wb') as f:
                    length = int(r.headers.get('Content-Length') or 0)
                    total = size or (done + length if length else None)
                    while block := r.read(CHUNK):
                        if cancel and cancel():
                            raise Cancelled
                        f.write(block)
                        h.update(block)
                        done += len(block)
                        if progress:
                            progress(done, total)
            if size is not None and done < size:
                keep = done > 0
                raise DownloadError(f'{done} bytes arrived, {size} expected')
            if size is not None and done != size:
                raise DownloadError(f'{done} bytes arrived, {size} expected')
            if sha256 and h.hexdigest() != sha256.lower():
                raise DownloadError(f'the SHA-256 is {h.hexdigest()}, not the expected {sha256.lower()}')
            part.replace(path)
            return h.hexdigest()
        except Cancelled:
            part.unlink(missing_ok=True)
            raise
        except (DownloadError, *NET_ERRORS) as e:
            if isinstance(e, NET_ERRORS) and not permanent(e) and getattr(e, 'code', None) != 416:
                keep = part.is_file() and part.stat().st_size > 0   # cut mid-file: the next try resumes
            if not keep:
                part.unlink(missing_ok=True)
            reason, certificate = str(e) or type(e).__name__, untrusted(e)
            if permanent(e):
                break
    part.unlink(missing_ok=True)
    raise DownloadError(f'{url}: {reason}', certificate)


def resumes_at(response, offset):
    """True when response is the partial content (206) that begins at byte offset, as a resumed download asked for."""
    if (getattr(response, 'status', None) or response.getcode()) != 206:
        return False
    m = re.match(r'\s*bytes\s+(\d+)-', response.headers.get('Content-Range') or '')
    return bool(m) and int(m.group(1)) == offset


class RemoteZip:
    """Members of a zip file read with range requests: the directory at its end first, then one member at a time.
    RangeUnsupported when the server answers a range with the whole file, or the archive is a zip64 one (the caller
    then downloads the archive). Each request is open_url's, so it goes through Windows' own TLS when Python's
    certificate check fails; log(text) is open_url's."""

    class RangeUnsupported(Exception):
        pass

    def __init__(self, url, size, timeout=30, tries=TRIES, sleep=None, log=None):
        self.url, self.size, self.timeout, self.tries, self.sleep, self.log = url, size, timeout, tries, sleep, log
        self.members = None

    def span(self, first, last):
        """Bytes first..last of the archive; a failed request is repeated like fetch_file's."""
        certificate = False
        for attempt in range(self.tries):
            if attempt:
                (self.sleep or pause)(2 ** (attempt - 1))
            try:
                with open_url(self.url, self.timeout, {'Range': f'bytes={first}-{last}'}, log=self.log) as r:
                    if getattr(r, 'status', None) != 206:
                        raise self.RangeUnsupported('the server sent no partial content')
                    data = r.read()
                if len(data) == last - first + 1:
                    return data
                reason, certificate = f'{len(data)} bytes of a {last - first + 1} byte range arrived', False
            except NET_ERRORS as e:
                reason, certificate = str(e) or type(e).__name__, untrusted(e)
                if permanent(e):
                    break
        raise DownloadError(f'{self.url}: {reason}', certificate)

    def directory(self):
        """{member name: (method, compressed size, size, offset of its local header)}"""
        if self.members is None:
            tail_at = max(0, self.size - 65557)   # the end record and the longest comment it may carry
            tail = self.span(tail_at, self.size - 1)
            end = tail.rfind(b'PK\x05\x06')
            if end < 0:
                raise DownloadError(f'{self.url}: no zip directory at its end')
            count, cd_size, cd_at = struct.unpack_from('<HII', tail, end + 10)
            if count == 0xffff or cd_at == 0xffffffff or cd_size == 0xffffffff:
                raise self.RangeUnsupported('a zip64 archive')
            cd = tail[cd_at - tail_at:cd_at - tail_at + cd_size] if cd_at >= tail_at else self.span(cd_at, cd_at + cd_size - 1)
            members, p = {}, 0
            while p + 46 <= len(cd) and cd[p:p + 4] == b'PK\x01\x02':
                method, = struct.unpack_from('<H', cd, p + 10)
                packed, size = struct.unpack_from('<II', cd, p + 20)
                name_len, extra_len, comment_len = struct.unpack_from('<HHH', cd, p + 28)
                header_at, = struct.unpack_from('<I', cd, p + 42)
                members[cd[p + 46:p + 46 + name_len].decode('utf-8', 'replace')] = (method, packed, size, header_at)
                p += 46 + name_len + extra_len + comment_len
            self.members = members
        return self.members

    def read(self, name):
        """The bytes of one member."""
        if name not in self.directory():
            raise DownloadError(f'{self.url}: no member {name}')
        method, packed, size, at = self.members[name]
        # the local header repeats the name and has an extra field of its own length: read past both in one request
        slack = 30 + len(name.encode()) + 1024
        blob = self.span(at, min(self.size - 1, at + slack + packed - 1))
        if blob[:4] != b'PK\x03\x04':
            raise DownloadError(f'{self.url}: {name} has no local header where the directory points')
        name_len, extra_len = struct.unpack_from('<HH', blob, 26)
        start = 30 + name_len + extra_len
        if start + packed > len(blob):
            blob += self.span(at + len(blob), at + start + packed - 1)
        raw = blob[start:start + packed]
        if method == 0:
            data = raw
        elif method == 8:
            try:
                data = zlib.decompressobj(-15).decompress(raw)
            except zlib.error as e:
                raise DownloadError(f'{self.url}: {name} does not unpack: {e}') from None
        else:
            raise DownloadError(f'{self.url}: {name} is packed with method {method}')
        if len(data) != size:
            raise DownloadError(f'{self.url}: {name} unpacked to {len(data)} bytes, not {size}')
        return data
