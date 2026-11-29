"""Carry a patch file's sites (recomp/patches.py format) from one build of the game's main to another.

    python tools/port_sites.py <old main NSO> <new main NSO> <patch file> [--out <new patch file>] [--report <file>]

Each `site` and `spin` line names main offsets of the old build. Every offset is found in the new build by the
instructions around it: a window of words on both sides, with the fields that depend on where the code sits masked
(branch and call targets, ADR / ADRP pages, literal loads), grown until it matches one place only. When the masked
window matches nowhere, a second pass also masks the low 12 bits that ADD and the unsigned-offset loads and stores take
from an ADRP (data that moved). Each site keeps its replacement words, with those whose encoding depends on the site
re-encoded for the new address: a BL or B into the patch page (the first page after main's image, recomp/patches.py
load) keeps its place in the page, which moves with main's size; a branch into the game's code keeps its distance when
the target lies in the same window, and is reported otherwise. The original word is the new build's word there.

Run with the same file as old and new it checks that every site can be found again: each must match only itself.
Nothing is written for a site that is not found once; the report lists it.
"""
import argparse
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'recomp'))
from nso import Nso  # noqa: E402

PAGE = 0x1000
MAX_HALF = 64   # the most words on each side of a site a window grows to


def text_words(nso):
    off, size = nso.text
    return np.frombuffer(bytes(nso.image[off:off + size]), dtype='<u4').astype(np.uint32), off


def pcrel_masks(w):
    """For an array of instruction words: the mask that keeps what does not depend on the code's address."""
    m = np.full(w.shape, 0xFFFFFFFF, dtype=np.uint32)
    m[(w & 0x7C000000) == 0x14000000] = 0xFC000000   # B, BL
    m[(w & 0xFF000010) == 0x54000000] = 0xFF00001F   # B.cond
    m[(w & 0x7E000000) == 0x34000000] = 0xFF00001F   # CBZ, CBNZ
    m[(w & 0x7E000000) == 0x36000000] = 0xFFF8001F   # TBZ, TBNZ
    m[(w & 0x1F000000) == 0x10000000] = 0x9F00001F   # ADR, ADRP
    m[(w & 0x3B000000) == 0x18000000] = 0xFF00001F   # LDR (literal)
    return m


def data_masks(w):
    """pcrel_masks, and the imm12 of ADD (immediate) and of the unsigned-offset loads and stores (low bits of data)."""
    m = pcrel_masks(w)
    m[(w & 0x7F800000) == 0x11000000] &= 0xFFC003FF   # ADD (immediate), 32 and 64 bit
    m[(w & 0x3B000000) == 0x39000000] &= 0xFFC003FF   # LDR / STR (unsigned offset), every size
    return m


class Finder:
    def __init__(self, words, masks):
        self.words, self.masked = words, words & masks
        self.masks = masks

    def find(self, old_words, old_masks, i):
        """Places in this build where the window around old word i matches, growing it to MAX_HALF on each side.
        (places, half): one place when found once."""
        n = len(old_words)
        want = old_words & old_masks
        cand = np.nonzero(self.masked == want[i])[0]
        cand = cand[self.masks[cand] == old_masks[i]]
        half = 0
        while len(cand) > 1 and half < MAX_HALF:
            half += 1
            for d in (-half, half):
                j = i + d
                if j < 0 or j >= n:
                    continue
                k = cand + d
                ok = (k >= 0) & (k < len(self.words))
                cand, k = cand[ok], k[ok]
                cand = cand[(self.masked[k] == want[j]) & (self.masks[k] == old_masks[j])]
        if len(cand) == 1:   # a few more words each side, so that one match is not luck at the window's edge
            for d in list(range(-half - 4, -half)) + list(range(half + 1, half + 5)):
                j = i + d
                if 0 <= j < n and 0 <= cand[0] + d < len(self.words):
                    if self.masked[cand[0] + d] != want[j]:
                        return [], half
        return list(cand), half


def branch_target(w, pc):
    """Target of a B / BL at pc, else None."""
    if (w & 0x7C000000) == 0x14000000:
        imm = w & 0x03FFFFFF
        if imm & 0x02000000:
            imm -= 1 << 26
        return pc + imm * 4
    return None


def branch_to(w, pc, target):
    imm = (target - pc) >> 2
    if not -(1 << 25) <= imm < (1 << 25):
        raise ValueError(f'{pc:#x}: branch to {target:#x} out of range')
    return (w & 0xFC000000) | (imm & 0x03FFFFFF)


def adrp_pairs(words, base, want=None):
    """{data address: [text offset of the ADRP]} for ADRP x, page followed within 4 words by an ADD (immediate) or an
    unsigned-offset load / store with the same base register; want limits it to those addresses."""
    out = {}
    is_adrp = np.nonzero((words & 0x9F000000) == 0x90000000)[0]
    for i in is_adrp:
        w = int(words[i])
        rd = w & 31
        imm = ((w >> 29) & 3) | (((w >> 5) & 0x7FFFF) << 2)
        if imm & (1 << 20):
            imm -= 1 << 21
        page = ((base + int(i) * 4) & ~0xFFF) + (imm << 12)
        for j in range(int(i) + 1, min(int(i) + 5, len(words))):
            v = int(words[j])
            if (v >> 5) & 31 != rd:
                continue
            if (v & 0x7F800000) == 0x11000000 and not v >> 22 & 1:   # ADD (immediate), no shift
                addr = page + ((v >> 10) & 0xFFF)
            elif (v & 0x3B000000) == 0x39000000:   # LDR / STR (unsigned offset): imm12 scaled by the size
                addr = page + (((v >> 10) & 0xFFF) << ((v >> 30) & 3 if not (v >> 26) & 1 else 0))
            else:
                continue
            if want is None or addr in want:
                out.setdefault(addr, []).append(base + int(i) * 4)
            break
    return out


def port_data(a, old, new, ow, obase, nw, nbase, port):
    """--data: each data offset of the old build, found in the new one through the code that addresses it (its ADRP)."""
    want = {int(x, 16) for x in a.data.split(',')}
    refs = adrp_pairs(ow, obase, want | {d + 16 for d in want})
    lost = 0
    for d in sorted(want):
        votes = {}
        # a class's vtable is addressed at its address point, 16 bytes in, where the code stores it in an object
        skew = 0 if refs.get(d) else 16
        for site in refs.get(d + skew, [])[:12]:
            noff, _ = port(site)
            if noff is None:
                continue
            got = adrp_pairs(nw[(noff - nbase) // 4:(noff - nbase) // 4 + 5], noff)
            for addr in got:
                votes[addr - skew] = votes.get(addr - skew, 0) + 1
        if not votes:   # held in a slot the code loads (a GOT entry: the vtable's start, RELR keeps it in place)
            oimg = np.frombuffer(bytes(old.image[:len(old.image) // 8 * 8]), dtype='<u8')
            for start in (d, d - 16):
                for slot in np.nonzero(oimg == start)[0][:4]:
                    slot = int(slot) * 8
                    for site in adrp_pairs(ow, obase, {slot}).get(slot, [])[:12]:
                        noff, _ = port(site)
                        if noff is None:
                            continue
                        for nslot in adrp_pairs(nw[(noff - nbase) // 4:(noff - nbase) // 4 + 5], noff):
                            if nslot + 8 <= len(new.image):
                                v = int.from_bytes(new.image[nslot:nslot + 8], 'little') + (d - start)
                                votes[v] = votes.get(v, 0) + 1
                    skew = -1 if votes else skew
        if not votes:
            lost += 1
            print(f'data main+{d:x}: {len(refs.get(d, []))} references, none found in the new build')
            continue
        best = max(votes, key=votes.get)
        how = {16: ', at its address point +16', -1: ', through a slot the code loads'}.get(skew, '')
        print(f'data main+{d:x} -> main+{best:x} ({votes[best]} of {sum(votes.values())} references agree, '
              f'{len(refs.get(d + max(skew, 0), []))} in the old build{how})')
    return 1 if lost else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('old')
    ap.add_argument('new')
    ap.add_argument('patches')
    ap.add_argument('--out')
    ap.add_argument('--report')
    ap.add_argument('--data', help='comma-separated data offsets of the old main (hex) to find in the new one')
    a = ap.parse_args()
    old, new = Nso(a.old), Nso(a.new)
    ow, obase = text_words(old)
    nw, nbase = text_words(new)
    opage, npage = (old.size + PAGE - 1) & ~(PAGE - 1), (new.size + PAGE - 1) & ~(PAGE - 1)
    finders = [(Finder(nw, pcrel_masks(nw)), pcrel_masks(ow), 'code'),
               (Finder(nw, data_masks(nw)), data_masks(ow), 'data moved')]
    cache = {}

    def port(off):
        """New offset of old main offset off: (new offset or None, note)."""
        if off in cache:
            return cache[off]
        i = (off - obase) // 4
        if off % 4 or not 0 <= i < len(ow):
            cache[off] = (None, 'outside .text')
            return cache[off]
        note = 'not found'
        for f, om, kind in finders:
            places, half = f.find(ow, om, i)
            if len(places) == 1:
                cache[off] = (nbase + int(places[0]) * 4, f'{kind}, window {2 * half + 1} words')
                return cache[off]
            if len(places) > 1:
                note = f'{len(places)} places ({kind})'
        cache[off] = (None, note)
        return cache[off]

    if a.data:
        return port_data(a, old, new, ow, obase, nw, nbase, port)
    out, report, moved, lost = [], [], 0, 0
    for raw in Path(a.patches).read_text().splitlines():
        f = raw.split('#', 1)[0].split()
        comment = raw[raw.index('#'):] if '#' in raw else ''
        if f and f[0] == 'site' and len(f) >= 6 and f[2] == 'main':
            off = int(f[3], 16)
            noff, note = port(off)
            if noff is None:
                lost += 1
                report.append(f'LOST  site {f[1]} main+{off:x}: {note}')
                out.append('# PORT: not found: ' + raw)
                continue
            orig = int(new.u32(noff))
            repl, bad = [], []
            for w in f[5:]:
                if w.startswith('@'):
                    repl.append(w)
                    continue
                v = int(w, 16)
                t = branch_target(v, off)
                if t is not None:
                    if t >= opage:   # into the patch page: the same place in the new one
                        v = branch_to(v, noff, npage + (t - opage))
                    elif abs(t - off) <= 4 * MAX_HALF:   # near: the same distance
                        v = branch_to(v, noff, noff + (t - off))
                    else:
                        nt, _ = port(t)
                        if nt is None:
                            bad.append(f'branch to main+{t:x} not found')
                        else:
                            v = branch_to(v, noff, nt)
                repl.append(f'{v:08x}')
            if orig != int(f[4], 16):
                report.append(f'NOTE  site {f[1]} main+{off:x} -> {noff:x}: the original word is {orig:08x} there, '
                              f'{f[4]} in the old build')
            if bad:
                lost += 1
                report.append(f'LOST  site {f[1]} main+{off:x} -> {noff:x}: ' + '; '.join(bad))
                out.append('# PORT: ' + '; '.join(bad) + ': ' + raw)
                continue
            moved += noff != off
            report.append(f'ok    site {f[1]} main+{off:x} -> {noff:x} ({note})')
            out.append(' '.join(['site', f[1], 'main', f'{noff:x}', f'{orig:08x}'] + repl) + ('   ' + comment if comment else ''))
        elif f and f[0] == 'spin' and len(f) >= 4 and f[1] == 'main':
            offs = [int(x, 16) for x in f[2:]]
            ported = [port(x) for x in offs]
            if any(p is None for p, _ in ported):
                lost += 1
                report.append(f'LOST  spin main+{offs[0]:x}: ' + ', '.join(n for p, n in ported if p is None))
                out.append('# PORT: not found: ' + raw)
                continue
            report.append(f'ok    spin main+{offs[0]:x} -> {ported[0][0]:x}')
            out.append(' '.join(['spin', 'main'] + [f'{p:x}' for p, _ in ported]) + ('   ' + comment if comment else ''))
        else:
            out.append(raw)
    head = (f'old main {Path(a.old).name} (build {old.build_id[:16]}, page main+{opage:x}), new main {Path(a.new).name} '
            f'(build {new.build_id[:16]}, page main+{npage:x}): {sum(1 for r in report if r.startswith("ok"))} found, '
            f'{moved} moved, {lost} lost')
    print(head)
    for r in report:
        if not r.startswith('ok'):
            print(r)
    if a.report:
        Path(a.report).write_text(head + '\n' + '\n'.join(report) + '\n')
    if a.out:
        Path(a.out).write_bytes(('\n'.join(out) + '\n').encode())
    return 1 if lost else 0


if __name__ == '__main__':
    sys.exit(main())
