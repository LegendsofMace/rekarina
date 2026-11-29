"""The System page's controller pictures for each kind of pad, in the game's own form: prompts-pads.bin.

The pause screen's System page (layout PaSystemController_00 of the common layout archive) shows a controller with
guide lines from its labels to the controls. The game draws the Switch Pro Controller on every PC, whatever pad is in
the player's hands. Its parts, all in UI/Layout2Archive/Common.Product.100.Nin_Ounce_NVN2.bntx.zs:
- the picture Controller_Pro1 (ASTC 4x4 sRGB, 1160x680: pane P_Controller_00 of the part PaController_00), or in the
  game's handheld mode Controller_Console1, each with its own shadow and masks as below (VARIANTS);
- its soft shadow ControllerSh_Pro1 (BC4, 440x580: the left half, which the pane P_ControllerSh_00 shows at 1.5 times
  its size and mirrored for the right half);
- the guide lines, five masks ControllerGuide_Pro_00..04 (BC4, 1555x1511, on the 1400x1360 pane P_ControllerGuide_00),
  each holding the lines of some labels: 00 the left trigger (Target), the left stick, Plus, the face buttons' frame and
  the right stick; 01 Minus; 02 the right trigger; 03 the direction pad's frame; 04 the two bumpers. The labels are
  text; the short upright bars the lines start from are in the masks.
The game shows mask 00 always and the others once the controls they name are in use.

Every pad of PADS gets its own seven images for each variant, from our drawing (tools/data/pads, made by
tools/pad_art.py) and made the way the game made its own:
- the picture: the drawing as ASTC 4x4 (astc_encode);
- the shadow: the drawing's silhouette blurred and clipped as the game's own shadow is its picture's (SHADOW_*: fitted
  on the game's own pair);
- the masks: the game's own bars kept, its lines taken out and ours drawn (guide_shapes: the approved mock-ups' routes
  on the game's label rows, the game's line width). The two variants have the same bars; ours leave them at the same
  rows, so the console's masks match the Pro Controller's.
prompts-pads.bin holds those images of every pad and, as the set "nintendo", the game's own, each exactly the bytes the
game holds in memory (the Switch 2's block-linear layout); runtime/romfs.c (the pad pictures) finds the images shown in
the running game and writes the wanted pad's over them, as it does the action hint's.

Format: "RKPD", u32 version 1, u32 sets, u32 images; per image a 32-byte texture name and u32 bytes; per set a 32-byte
name, u32 offset in the file and u32 length of its zstd frame, which holds the set's images one after the other.

    python tools/make_oot_pads.py --out <dir> [--nup <container>] [--preview <dir>]
"""
import argparse
import json
import struct
import sys
import zlib
from pathlib import Path

import numpy as np

try:
    import zstandard
except ImportError:   # the release's Python 3.14: its own compression.zstd behind the package's name (tools/py314)
    sys.path.insert(0, str(Path(__file__).resolve().parent / 'py314'))
    import zstandard

import button_icons as icons
from oot_romfs import NUP, RomFS

COMMON_BNTX = 'UI/Layout2Archive/Common.Product.100.Nin_Ounce_NVN2.bntx.zs'
# The game picks the picture by the controller it reads: the Pro Controller docked, the console's own controls in its
# handheld mode (REKARINA_OPERATION_MODE=handheld, the Steam Deck's and Windows handhelds' default). Both get ours.
VARIANTS = ('Pro', 'Console')


def variant_images(v):
    """The picture, the shadow and the five masks of a variant."""
    return (f'Controller_{v}1', f'ControllerSh_{v}1') + tuple(f'ControllerGuide_{v}_{i:02d}' for i in range(5))


IMAGES = tuple(n for v in VARIANTS for n in variant_images(v))
PADS = ('xbox', 'ps5', 'ps4', 'deck', 'sc', 'sc1', 'elite')
DATA = Path(__file__).resolve().parent / 'data' / 'pads'
BC4 = 0x1d01
FILE = 'prompts-pads.bin'


# ---- images in the Switch 2's block-linear layout
def block_offsets(w, h, bpb, block_height):
    """The byte offset of every 4x4 block of a w x h block-compressed image ((rows, columns) of blocks) in the Switch 2's
    block-linear layout: button_icons.gob_offset with ns2, for every block at once."""
    nbx, nby = (w + 3) // 4, (h + 3) // 4
    wg, bh = (nbx * bpb + 63) // 64, block_height
    x = (np.arange(nbx, dtype=np.int64) * bpb)[None, :]
    y = np.arange(nby, dtype=np.int64)[:, None]
    o = ((y // (8 * bh)) * 512 * bh * wg + (x // 64) * 512 * bh + ((y % (8 * bh)) // 8) * 512 + ((x % 64) // 32) * 256
         + ((y % 8) // 2) * 64 + ((x % 32) // 16) * 32 + (y % 2) * 16 + (x % 16))
    return (o & ~0x60) | ((o & 0x20) << 1) | ((o & 0x40) >> 1)


def blocks_of(image, offs, bpb):
    """The blocks of an image's bytes in rows of blocks: (rows, columns, bpb)."""
    a = np.frombuffer(image, np.uint8)
    return a[offs[..., None] + np.arange(bpb)]


def with_blocks(image, offs, blocks):
    """The image's bytes with every block replaced (the padding between them as it was)."""
    a = np.frombuffer(image, np.uint8).copy()
    a[offs[..., None] + np.arange(blocks.shape[-1])] = blocks
    return a.tobytes()


# ---- BC4
def bc4_decode(blocks):
    """(n, 8) BC4 blocks -> (n, 16) values, rows top down."""
    e0, e1 = blocks[:, 0].astype(np.int32), blocks[:, 1].astype(np.int32)
    bits = np.zeros(len(blocks), np.uint64)
    for i in range(6):
        bits |= blocks[:, 2 + i].astype(np.uint64) << np.uint64(8 * i)
    idx = ((bits[:, None] >> (np.arange(16, dtype=np.uint64) * np.uint64(3))) & np.uint64(7)).astype(np.int32)
    i = np.arange(8)[None, :]
    eight = np.where(i == 0, e0[:, None], np.where(i == 1, e1[:, None],
                                                   ((8 - i) * e0[:, None] + (i - 1) * e1[:, None] + 3) // 7))
    six = np.where(i == 0, e0[:, None], np.where(i == 1, e1[:, None], np.where(
        i < 6, ((6 - i) * e0[:, None] + (i - 1) * e1[:, None] + 2) // 5, np.where(i == 6, 0, 255))))
    pal = np.where((e0 > e1)[:, None], eight, six)
    return np.take_along_axis(pal, idx, 1).astype(np.uint8)


def bc4_encode(px):
    """(n, 16) values -> (n, 8) BC4 blocks: the largest and the smallest value as the ends and each value its nearest of
    the eight steps, as button_icons.bc4_block does one block."""
    px = px.astype(np.int32)
    hi, lo = px.max(1), px.min(1)
    i = np.arange(1, 7)[None, :]
    steps = np.concatenate([hi[:, None], lo[:, None], ((7 - i) * hi[:, None] + i * lo[:, None] + 3) // 7], 1)
    idx = np.abs(px[:, :, None] - steps[:, None, :]).argmin(2).astype(np.uint64)
    bits = (idx << (np.arange(16, dtype=np.uint64) * np.uint64(3))).sum(1, dtype=np.uint64)
    out = np.zeros((len(px), 8), np.uint8)
    out[:, 0], out[:, 1] = hi, lo
    for k in range(6):
        out[:, 2 + k] = (bits >> np.uint64(8 * k)) & np.uint64(0xff)
    return out


def image_to_blocks(img):
    """(h, w) or (h, w, c) -> (rows * columns, 16 [, c]) texels of its 4x4 blocks (the edge repeated past the image)."""
    h, w = img.shape[:2]
    ph, pw = -h % 4, -w % 4
    if ph or pw:
        img = np.pad(img, ((0, ph), (0, pw)) + ((0, 0),) * (img.ndim - 2), mode='edge')
    nby, nbx = img.shape[0] // 4, img.shape[1] // 4
    b = img.reshape(nby, 4, nbx, 4, *img.shape[2:]).swapaxes(1, 2)
    return b.reshape(nby * nbx, 16, *img.shape[2:])


def blocks_to_image(b, w, h):
    nbx, nby = (w + 3) // 4, (h + 3) // 4
    img = b.reshape(nby, nbx, 4, 4, *b.shape[2:]).swapaxes(1, 2).reshape(nby * 4, nbx * 4, *b.shape[2:])
    return img[:h, :w]


# ---- ASTC 4x4, LDR sRGB, one partition, a 4x4 grid of weights
# A block of one colour is a void extent. An opaque block is RGB direct (colour endpoint mode 8) with 3-bit weights,
# both ends at 8 bits. A block with transparent texels takes whichever of three decodes closest: RGBA direct (mode 12)
# with 2-bit weights; RGB scale with two alphas (mode 10) with 3-bit weights; or mode 12 with two planes of 2-bit
# weights, the alpha on its own (ends at 48 levels, a trit and 4 bits each), which keeps an outline that is darker than
# both the transparent side and the fill next to it (the shoulder buttons' edges). RGBA at 3-bit weights leaves 63
# bits for its eight values, short of the 64 that 8-bit ends need. Endpoints come from the block's principal axis and
# one least-squares pass; the steps are computed as an sRGB decode makes them (runtime/tex_astc.c: ends widened to 16
# bits with 0x80 below, the top 8 bits of the interpolation), the 48 levels by its unquantization table.
W3 = np.array([0, 9, 18, 27, 37, 46, 55, 64])   # 3-bit weights as a decoder widens them
W2 = np.array([0, 21, 43, 64])                  # 2-bit
MODE_W3, MODE_W2 = 0x53, 0x42   # block modes: a 4x4 grid of 3-bit (2-bit) weights, one plane
MODE_W2_DUAL = 0x442            # ... 2-bit weights, two planes
VOID_LOW = 0xFFFFFFFFFFFFFDFC   # void extent, LDR, no extent coordinates
# A colour end at 48 levels (a trit and 4 bits: raw t << 4 | m) as a decoder widens it (runtime/tex_astc.c cunq_data)
CQ48 = np.array([0, 255, 16, 239, 32, 223, 48, 207, 65, 190, 81, 174, 97, 158, 113, 142, 5, 250, 21, 234, 38, 217, 54,
                 201, 70, 185, 86, 169, 103, 152, 119, 136, 11, 244, 27, 228, 43, 212, 59, 196, 76, 179, 92, 163, 108,
                 147, 124, 131])
Q48 = np.array([int(np.abs(CQ48 - v).argmin()) for v in range(256)])   # the raw value nearest each 8-bit level


def trits_of(T):
    """Five trits from their 8-bit packing (the decoder's trits_of)."""
    if (T >> 2 & 7) == 7:
        C, t4, t3 = (T >> 5 & 7) << 2 | (T & 3), 2, 2
    else:
        C = T & 0x1F
        t4, t3 = (2, T >> 7 & 1) if (T >> 5 & 3) == 3 else (T >> 7 & 1, T >> 5 & 3)
    if (C & 3) == 3:
        t2, t1, t0 = 2, C >> 4 & 1, (C >> 3 & 1) << 1 | ((C >> 2 & 1) & ~(C >> 3) & 1)
    elif (C >> 2 & 3) == 3:
        t2, t1, t0 = 2, 2, C & 3
    else:
        t2, t1, t0 = C >> 4 & 1, C >> 2 & 3, (C >> 1 & 1) << 1 | ((C & 1) & ~(C >> 1) & 1)
    return t0, t1, t2, t3, t4


TRIT_PACK = np.zeros(243, np.int64)   # t0 + 3 t1 + 9 t2 + 27 t3 + 81 t4 -> its packing (the smallest that decodes so)
for _T in range(255, -1, -1):
    _t = trits_of(_T)
    TRIT_PACK[_t[0] + 3 * _t[1] + 9 * _t[2] + 27 * _t[3] + 81 * _t[4]] = _T


def astc_interp(e0, e1, w):
    """The decoded 8-bit value between ends e0 and e1 (8-bit) at weight w (0..64), sRGB."""
    return ((e0 * 256 + 128) * (64 - w) + (e1 * 256 + 128) * w + 32) >> 14


def assign(X, e0, e1, wts, cw):
    """Each texel's nearest step: (indices (n, 16), error (n,)). X (n, 16, c); e0, e1 (n, c); cw: (n, 16, c) weights."""
    pal = astc_interp(e0[:, None, :], e1[:, None, :], wts[None, :, None])   # (n, levels, c)
    d = (((X[:, :, None, :] - pal[:, None, :, :]) ** 2) * cw[:, :, None, :]).sum(3)
    idx = d.argmin(2)
    return idx, np.take_along_axis(d, idx[..., None], 2)[..., 0].sum(1)


def fit_ends(X, wts, cw):
    """Two 8-bit ends per block along the block's principal axis, then one least-squares pass: (e0, e1, indices,
    error)."""
    n, _, c = X.shape
    m = (X * cw).sum(1) / np.maximum(cw.sum(1), 1e-9)
    D = (X - m[:, None, :]) * np.sqrt(cw)
    cov = np.einsum('nki,nkj->nij', D, D)
    v = np.ones((n, c)) / np.sqrt(c)
    for _ in range(12):
        v = np.einsum('nij,nj->ni', cov, v)
        v /= np.maximum(np.linalg.norm(v, axis=1, keepdims=True), 1e-9)
    t = np.einsum('nkc,nc->nk', X - m[:, None, :], v)
    e0 = np.clip(np.rint(m + t.min(1)[:, None] * v), 0, 255).astype(np.int64)
    e1 = np.clip(np.rint(m + t.max(1)[:, None] * v), 0, 255).astype(np.int64)
    idx, err = assign(X, e0, e1, wts, cw)
    # least squares for the ends with the steps fixed, per channel (texels weighed by cw)
    f = wts[idx] / 64.0
    a, b = 1 - f, f
    s_aa, s_ab, s_bb = (a * a)[..., None] * cw, (a * b)[..., None] * cw, (b * b)[..., None] * cw
    r0, r1 = (a[..., None] * X * cw).sum(1), (b[..., None] * X * cw).sum(1)
    s_aa, s_ab, s_bb = s_aa.sum(1), s_ab.sum(1), s_bb.sum(1)
    det = s_aa * s_bb - s_ab * s_ab
    ok = np.abs(det) > 1e-6
    sd = np.where(ok, det, 1)
    n0 = np.clip(np.rint(np.where(ok, (r0 * s_bb - r1 * s_ab) / sd, e0)), 0, 255).astype(np.int64)
    n1 = np.clip(np.rint(np.where(ok, (r1 * s_aa - r0 * s_ab) / sd, e1)), 0, 255).astype(np.int64)
    idx2, err2 = assign(X, n0, n1, wts, cw)
    better = err2 < err
    return (np.where(better[:, None], n0, e0), np.where(better[:, None], n1, e1), np.where(better[:, None], idx2, idx),
            np.where(better, err2, err))


def order_rgb(e0, e1, idx, levels):
    """Ends whose first has the larger RGB sum are swapped (and the weights mirrored): a decoder reads that order as
    blue contraction in modes 8 and 12."""
    swap = e0[:, :3].sum(1) > e1[:, :3].sum(1)
    return (np.where(swap[:, None], e1, e0), np.where(swap[:, None], e0, e1),
            np.where(swap[:, None], levels - 1 - idx, idx))


def pack_blocks(mode, cem, values, idx, wbits):
    """(n, 16) bytes of blocks: block mode, one partition, colour endpoint mode cem, 8-bit values from bit 17, and the
    16 weights of wbits each from bit 127 down."""
    n = len(values)
    bits = np.zeros((n, 128), np.uint8)
    for b in range(11):
        bits[:, b] = mode >> b & 1
    for b in range(4):
        bits[:, 13 + b] = cem >> b & 1
    for i in range(values.shape[1]):
        for b in range(8):
            bits[:, 17 + 8 * i + b] = values[:, i] >> b & 1
    for t in range(16):
        for b in range(wbits):
            bits[:, 127 - (wbits * t + b)] = idx[:, t] >> b & 1
    return np.packbits(bits, axis=1, bitorder='little')


def pack_dual(raw, idx_c, idx_a):
    """(n, 16) bytes of mode 12 blocks with two planes of 2-bit weights (the second for alpha): raw (n, 8) ends at 48
    levels (r0 r1 g0 g1 b0 b1 a0 a1), integer-sequence coded from bit 17 (two groups of five and three values, each
    value's 4 bits followed by pieces of its group's trit packing), the plane selector (3: alpha) in bits 62-63, the 32
    weights (each texel's colour weight, then its alpha weight) from bit 127 down."""
    n = len(raw)
    bits = np.zeros((n, 128), np.uint8)

    def put(pos, val, width):
        for b in range(width):
            bits[:, pos + b] = val >> b & 1
    for b in range(11):
        bits[:, b] = MODE_W2_DUAL >> b & 1
    put(13, np.full(n, 12), 4)
    pos = 17
    for group in ((0, 1, 2, 3, 4), (5, 6, 7)):
        t = [raw[:, i] >> 4 for i in group] + [0] * (5 - len(group))
        T = TRIT_PACK[t[0] + 3 * t[1] + 9 * t[2] + 27 * t[3] + 81 * t[4]]
        for k, i in enumerate(group):
            put(pos, raw[:, i] & 15, 4)
            pos += 4
            lo, width = ((0, 2), (2, 2), (4, 1), (5, 2), (7, 1))[k]
            put(pos, T >> lo, width)
            pos += width
    assert pos == 62
    put(62, np.full(n, 3), 2)
    for texel in range(16):
        for plane, idx in ((0, idx_c), (1, idx_a)):
            j = 2 * texel + plane
            for b in range(2):
                bits[:, 127 - (2 * j + b)] = idx[:, texel] >> b & 1
    return np.packbits(bits, axis=1, bitorder='little')


def fit_dual(X, cw):
    """Mode 12 with the alpha on its own plane: (blocks, decoded (n, 16, 4), error)."""
    rgb_w = cw[:, :, :3]
    e0, e1, _, _ = fit_ends(X[:, :, :3], W2, rgb_w)
    a = X[:, :, 3]
    ends = np.concatenate([e0, a.min(1)[:, None], e1, a.max(1)[:, None]], 1).astype(np.int64)   # r0 g0 b0 a0 r1 g1 b1 a1
    q = Q48[np.clip(np.rint(ends), 0, 255).astype(np.int64)]
    u = CQ48[q]
    swap = u[:, 0:3].sum(1) > u[:, 4:7].sum(1)   # read as blue contraction: the ends swapped, the weights mirrored
    q = np.where(swap[:, None], np.concatenate([q[:, 4:], q[:, :4]], 1), q)
    u = CQ48[q]
    c0, c1 = u[:, 0:3], u[:, 4:7]
    idx_c, _ = assign(X[:, :, :3], c0, c1, W2, rgb_w)
    idx_a, _ = assign(X[:, :, 3:], u[:, 3:4], u[:, 7:8], W2, cw[:, :, 3:])
    dec = np.concatenate([astc_interp(c0[:, None, :], c1[:, None, :], W2[idx_c][..., None]),
                          astc_interp(u[:, None, 3:4], u[:, None, 7:8], W2[idx_a][..., None])], 2)
    err = (((X - dec) ** 2) * cw).sum((1, 2))
    raw = np.stack([q[:, 0], q[:, 4], q[:, 1], q[:, 5], q[:, 2], q[:, 6], q[:, 3], q[:, 7]], 1)
    return pack_dual(raw, idx_c, idx_a), dec, err


def astc_encode(rgba):
    """An (h, w, 4) uint8 image -> ((rows * columns, 16) uint8 ASTC 4x4 blocks, decoded (h, w, 4) for checking)."""
    h, w = rgba.shape[:2]
    T = image_to_blocks(rgba).astype(np.int64)                     # (n, 16, 4)
    n = len(T)
    out = np.zeros((n, 16), np.uint8)
    dec = np.zeros((n, 16, 4), np.int64)
    alpha = T[:, :, 3]
    const = (T == T[:, :1, :]).all((1, 2))
    opaque = ~const & (alpha == 255).all(1)
    clear = ~const & ~opaque
    # one colour: void extent, the colour as UNORM16 (v * 257)
    if const.any():
        low = np.frombuffer(struct.pack('<Q', VOID_LOW), np.uint8)
        c = T[const, 0, :].astype(np.uint16) * 257
        out[const, :8] = low
        out[const, 8:] = c.astype('<u2').view(np.uint8).reshape(-1, 8)
        dec[const] = T[const, :1, :]
    if opaque.any():
        X = T[opaque, :, :3]
        cw = np.ones(X.shape)
        e0, e1, idx, _ = fit_ends(X, W3, cw)
        e0, e1, idx = order_rgb(e0, e1, idx, 8)
        vals = np.stack([e0[:, 0], e1[:, 0], e0[:, 1], e1[:, 1], e0[:, 2], e1[:, 2]], 1)
        out[opaque] = pack_blocks(MODE_W3, 8, vals, idx, 3)
        w_ = W3[idx][..., None]
        d = np.concatenate([astc_interp(e0[:, None, :], e1[:, None, :], w_), np.full(idx.shape + (1,), 255)], 2)
        dec[opaque] = d
    if clear.any():
        X = T[clear].astype(np.float64)
        a = X[:, :, 3:] / 255.0
        cw = np.concatenate([np.repeat(a * a, 3, 2), np.ones(a.shape)], 2)   # colour counts as much as it shows
        # the colour under a transparent texel never shows: the block's mean colour, so it adds nothing to the axis
        mean = (X[:, :, :3] * a).sum(1) / np.maximum(a.sum(1), 1e-9)
        X[:, :, :3] = np.where(a > 0, X[:, :, :3], mean[:, None, :])
        # mode 12, 2-bit weights
        e0, e1, idx, err12 = fit_ends(X, W2, cw)
        e0, e1, idx = order_rgb(e0, e1, idx, 4)
        vals12 = np.stack([e0[:, 0], e1[:, 0], e0[:, 1], e1[:, 1], e0[:, 2], e1[:, 2], e0[:, 3], e1[:, 3]], 1)
        blk12 = pack_blocks(MODE_W2, 12, vals12, idx, 2)
        dec12 = astc_interp(e0[:, None, :], e1[:, None, :], W2[idx][..., None])
        _, err12 = assign(X, e0, e1, W2, cw)
        # mode 10, 3-bit weights: one colour scaled for the darker end, alpha free at both
        f0, f1, fidx, _ = fit_ends(X, W3, cw)
        lum0, lum1 = f0[:, :3].sum(1), f1[:, :3].sum(1)
        bright = np.where((lum1 >= lum0)[:, None], f1, f0)[:, :3]
        dark = np.where((lum1 >= lum0)[:, None], f0, f1)[:, :3]
        s = np.clip(np.rint(256 * (dark * bright).sum(1) / np.maximum((bright * bright).sum(1), 1)), 0, 255)
        s = s.astype(np.int64)
        a_b = np.where(lum1 >= lum0, f1[:, 3], f0[:, 3])   # the alpha at the bright end
        a_d = np.where(lum1 >= lum0, f0[:, 3], f1[:, 3])
        g0 = np.concatenate([(bright * s[:, None]) >> 8, a_d[:, None]], 1)
        g1 = np.concatenate([bright, a_b[:, None]], 1)
        gidx, err10 = assign(X, g0, g1, W3, cw)
        vals10 = np.stack([bright[:, 0], bright[:, 1], bright[:, 2], s, a_d, a_b], 1)
        blk10 = pack_blocks(MODE_W3, 10, vals10, gidx, 3)
        dec10 = astc_interp(g0[:, None, :], g1[:, None, :], W3[gidx][..., None])
        blk2p, dec2p, err2p = fit_dual(X, cw)
        best = np.argmin(np.stack([err12, err10, err2p], 1), 1)
        out[clear] = np.where((best == 0)[:, None], blk12, np.where((best == 1)[:, None], blk10, blk2p))
        dec[clear] = np.where((best == 0)[:, None, None], dec12, np.where((best == 1)[:, None, None], dec10, dec2p))
    return out, blocks_to_image(dec.astype(np.uint8), w, h)


# ---- PNG (the drawings: tools/pad_art.py writes RGBA with every row unfiltered)
def read_png(path):
    data = Path(path).read_bytes()
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError(f'{path}: not a PNG')
    pos, idat, size = 8, [], None
    while pos < len(data):
        n, kind = struct.unpack_from('>I4s', data, pos)
        body = data[pos + 8:pos + 8 + n]
        if kind == b'IHDR':
            w, h, depth, ctype, _, _, inter = struct.unpack('>IIBBBBB', body)
            if (depth, ctype, inter) != (8, 6, 0):
                raise ValueError(f'{path}: not 8-bit RGBA without interlace')
            size = (w, h)
        elif kind == b'IDAT':
            idat.append(body)
        pos += 12 + n
    w, h = size
    rows = np.frombuffer(zlib.decompress(b''.join(idat)), np.uint8).reshape(h, 1 + 4 * w)
    if rows[:, 0].any():
        raise ValueError(f'{path}: filtered rows (write it with tools/pad_art.py)')
    return rows[:, 1:].reshape(h, w, 4)


def write_png(path, img):
    """A grey (h, w) or RGBA (h, w, 4) uint8 image as a PNG (previews)."""
    h, w = img.shape[:2]
    ctype = 0 if img.ndim == 2 else 6
    rows = np.concatenate([np.zeros((h, 1), np.uint8), img.reshape(h, -1)], 1).tobytes()

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    Path(path).write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, ctype, 0, 0, 0)) +
                           chunk(b'IDAT', zlib.compress(rows, 6)) + chunk(b'IEND', b''))


# ---- the shadow
# The game's shadow of its picture, as its own pair shows it on the page: the picture's silhouette blurred by a
# Gaussian of 78 picture pixels, 0.10..0.38 of that stretched to 0..172, sampled on the shadow's texels (texel x covers
# picture x = 1.5 * x - 80: the pane shows the 440 texels at 1.5 times their size and mirrored, its middle on the
# picture's; y = 1.5 * y - 97: the shadow's node sits 2 units under the picture's, its 870 units on the picture's 680).
# Fitted on the shadow's value against the distance from the outline on the page, the game's own shadow of its own
# picture the bound: ours is nowhere darker and no wider (at 1440p, 4-16 px out 163-147 against the game's 169-149,
# 50-60 px 12 against 18, 60-75 px 1.4 against 1.7). An earlier fit on the texels alone (48, 0.01..0.30, 183) was up
# to 4 points of darkening darker within 24 px of the outline and fell off sooner (in-game shots, 2026-11-24).
SHADOW_SIGMA, SHADOW_LO, SHADOW_HI, SHADOW_MAX = 78.0, 0.10, 0.38, 172
# Each pad's shadow so made, measured on the page at 1440p (the parchment's darkening against the distance from the
# outline, in-game shots of 2026-11-24), against the game's own shadow of its own picture: the straighter edges of ours
# hold a little more of it within 8-24 px of the outline (up to 1.8 points of darkening of the game's 16.7-19.3 %, the
# Steam Deck's long edges 2.7, and 11.6 % against 10.4 % within 60 px). Each is that much lighter, so none is darker
# than the game's at any distance.
SHADOW_STRENGTH = {'xbox': 0.89, 'ps5': 0.90, 'ps4': 0.94, 'deck': 0.88, 'sc': 0.93, 'sc1': 0.93, 'elite': 0.89}
SHADOW_SCALE, SHADOW_X0, SHADOW_Y0 = 1.5, -80.0, -97.0


def make_shadow(alpha, w, h, strength=1.0):
    """(h, w) shadow values from the picture's (680, 1160) alpha (0..1), times strength."""
    pad = 256
    big = np.zeros((alpha.shape[0] + 2 * pad, alpha.shape[1] + 2 * pad))
    big[pad:pad + alpha.shape[0], pad:pad + alpha.shape[1]] = alpha
    fy = np.fft.fftfreq(big.shape[0])[:, None]
    fx = np.fft.rfftfreq(big.shape[1])[None, :]
    blur = np.fft.irfft2(np.fft.rfft2(big) * np.exp(-2 * (np.pi * SHADOW_SIGMA) ** 2 * (fx ** 2 + fy ** 2)), s=big.shape)
    acc = np.zeros((h, w))
    for dy in (-0.25, 0.25):   # 2x2 samples a texel, each bilinear
        for dx in (-0.25, 0.25):
            ys = (np.arange(h) + 0.5 + dy) * SHADOW_SCALE + SHADOW_Y0 + pad - 0.5
            xs = (np.arange(w) + 0.5 + dx) * SHADOW_SCALE + SHADOW_X0 + pad - 0.5
            y0, x0 = np.floor(ys).astype(int), np.floor(xs).astype(int)
            ty, tx = (ys - y0)[:, None], (xs - x0)[None, :]
            acc += ((blur[y0][:, x0] * (1 - tx) + blur[y0][:, x0 + 1] * tx) * (1 - ty) +
                    (blur[y0 + 1][:, x0] * (1 - tx) + blur[y0 + 1][:, x0 + 1] * tx) * ty)
    v = np.clip((acc / 4 - SHADOW_LO) / (SHADOW_HI - SHADOW_LO), 0, 1) * SHADOW_MAX * strength
    return np.rint(v).astype(np.uint8)


# ---- the guide lines
# Picture pixel -> mask texel, from the layouts: the picture's pane (1160x680, its centre at (0, -18) in page units:
# P_Controller_00 at (0, -42) in the part PaController_00, placed at (0, 24)) and the masks' pane (1400x1360 at (0, 64),
# 1555x1511 texels) in the page's units, y up. Checked on the game's own pair: its stick lines end on the sticks.
def to_mask(px, py):
    return (px - 580 + 700) * 1555 / 1400, (744 - (322 - py)) * 1511 / 1360


# The approved mock-ups were drawn on a 2560x1440 shot of the page, where the picture's pixel (x, y) lands on
# (1254.7 + 0.664 x, 599.4 + 0.664 y); their few fixed turns are given in those shot pixels (frame()).
MOCK_X0, MOCK_Y0, MOCK_S = 1254.7, 599.4, 0.664


def frame(xf, yf):
    return to_mask((xf - MOCK_X0) / MOCK_S, (yf - MOCK_Y0) / MOCK_S)


MOCK_PX = to_mask(1 / MOCK_S, 0)[0] - to_mask(0, 0)[0]   # mask texels per shot pixel (1.67)
# The game's bars: their middle column on each side, and the rows its lines leave them at (measured on its masks);
# mask: the mask that line belongs to. Actions leaves its tall bar at the label's row as the mock-ups have it (the
# game's line meets that bar 31 texels lower, beside nothing).
BAR_L, BAR_R = 144, 1410
ROWS = {'target': (0, 335.5), 'move': (0, 669.5), 'menu': (0, 560.5), 'actions': (0, frame(0, 728)[1]),
        'camera': (0, 1227.5), 'map': (1, 563.5), 'zr': (2, 335.0), 'dpad': (3, 1019.0), 'l': (4, 448.5), 'r': (4, 448.5)}
KEEP_L, KEEP_R = 150, 1403   # columns outside these are the bars, kept as the game has them
LINE_W = 6.5                 # the game's line, measured across its masks (5.2 to 7.1 texels)
DOT_R = 7 * MOCK_PX          # the mock-ups' dot: a regular pentagon, point up, of radius 7 shot pixels
JOG = 12 / MOCK_S            # the mock-ups' step out of the face buttons' frame, picture pixels
# Each pad's controls by the game's names: the left and right trigger, bumper, Minus and Plus
CONTROLS = {
    'xbox': ('LT', 'RT', 'LB', 'RB', 'VIEW', 'MENU'), 'ps5': ('L2', 'R2', 'L1', 'R1', 'CREATE', 'OPTIONS'),
    'ps4': ('L2', 'R2', 'L1', 'R1', 'SHARE', 'OPTIONS'), 'deck': ('L2', 'R2', 'L1', 'R1', 'VIEW', 'MENU'),
    'sc': ('L2', 'R2', 'L1', 'R1', 'VIEW', 'MENU'), 'sc1': ('L2', 'R2', 'L1', 'R1', 'VIEW', 'MENU'),
    'elite': ('LT', 'RT', 'LB', 'RB', 'VIEW', 'MENU')}
# The direction pad's frame: the radius (picture pixels, corner to centre) of a diamond around the pad's arms, a little
# wider than the farthest corner of an arm (tools/pad_art.py: the cross's arm and length, or the four buttons' reach),
# and clear of the left stick's line where that passes under it (the Steam Deck: a hair inside the arms' corners; the
# first Steam Controller: the middle of the cross pressed into its track pad; the Xbox Elite: round its dish's tick ring)
DPAD_R = {'xbox': 93.4, 'ps5': 86.1, 'ps4': 92.0, 'deck': 47.0, 'sc': 88.0, 'sc1': 80.0, 'elite': 121.0}
# Where a bumper's line ends, picture pixels from its letter (the left one; the right one mirrored): out along the
# bumper, so the line stands apart from the trigger's, which ends on the trigger's letter right above
BUMPER = {'xbox': (-44, 2), 'ps5': (-40, 2), 'ps4': (-40, 3), 'deck': (-60, 0), 'sc': (-44, 4), 'sc1': (-44, 4),
          'elite': (-44, 2)}


def diamond(cx, cy, r):
    """The mock-ups' frame (picture pixels): a diamond with its corners cut a little, as a closed polyline."""
    k = 0.16
    corners = [(cx, cy - r), (cx + r, cy), (cx, cy + r), (cx - r, cy)]
    pts = []
    for i, (vx, vy) in enumerate(corners):
        px, py = corners[i - 1]
        nx, ny = corners[(i + 1) % 4]
        a, b = ((px - vx) * k, (py - vy) * k), ((nx - vx) * k, (ny - vy) * k)
        pts += [(vx + a[0], vy + a[1]), (vx + (a[0] + b[0]) * 0.25, vy + (a[1] + b[1]) * 0.25), (vx + b[0], vy + b[1])]
    return pts + [pts[0]]


def guide_shapes(pad, parts):
    """{mask: [(points in mask texels, dot at the end)]}: every line of the pad's page, as the mock-ups route them."""
    P = {k: to_mask(*v[:2]) for k, v in parts.items()}
    lt, rt, lb, rb, minus, plus = CONTROLS[pad]
    out = {m: [] for m in range(5)}

    def add(label, pts, dot=True):
        out[ROWS[label][0]].append((pts, dot))

    def row(label):
        return ROWS[label][1]

    def down(bar, label, part):   # out of the bar along the label's row, then up or down onto the control
        x, y = P[part]
        r = row(label)
        return [(bar, r), (x, r), (x, y)]

    add('target', down(BAR_L, 'target', lt))
    add('zr', down(BAR_R, 'zr', rt))
    # Map: straight in when the button is on the row (within 5 shot pixels)
    x, y = P[minus]
    r = row('map')
    if pad == 'sc1':   # over the top of the left track pad
        tx, ty = frame(1300, 634)
        add('map', [(BAR_L, r), (tx, r), (tx, ty), (x, ty), (x, y)])
    else:
        add('map', [(BAR_L, r), (x, r), (x, y)] if abs(y - r) > 5 * MOCK_PX else [(BAR_L, r), (x, r)])
    x, y = P[plus]
    r = row('menu')
    add('menu', [(BAR_R, r), (x, r), (x, y)] if abs(y - r) > 5 * MOCK_PX else [(BAR_R, r), (x, r)])
    # Move: round the direction pad where it sits beside the stick
    x, y = P['LS']
    r = row('move')
    turns = {'deck': (1286, 772), 'sc': (1290, 768), 'sc1': (1290, 818)}
    if pad in ('xbox', 'elite'):
        add('move', [(BAR_L, r), (x, r), (x, y)])
    elif pad in turns:
        tx, ty = frame(*turns[pad])
        add('move', [(BAR_L, r), (tx, r), (tx, ty), (x, ty), (x, y)])
    else:
        tx = frame(1304, 0)[0]
        add('move', [(BAR_L, r), (tx, r), (tx, y), (x, y)])
    # Rotate Camera
    x, y = P['RS']
    r = row('camera')
    turns = {'deck': (1996, 773), 'sc': (1990, 768)}
    if pad in turns:
        tx, ty = frame(*turns[pad])
        add('camera', [(BAR_R, r), (tx, r), (tx, ty), (x, ty), (x, y)])
    else:
        add('camera', [(BAR_R, r), (x, r), (x, y)])
    # Actions: the face buttons' frame, and a line from its right corner to the bar
    cx, cy = parts['ABXY'][:2]
    gap, btn = parts['ABXY_R'][:2]
    fr = gap + btn * 1.95
    add('actions', [to_mask(*p) for p in diamond(cx, cy, fr)], dot=False)
    (ex, ey), r = to_mask(cx + fr, cy), row('actions')
    jx = to_mask(cx + fr + JOG, cy)[0]
    add('actions', [(ex, ey), (jx, ey), (jx, r), (BAR_R, r)] if abs(ey - r) > 4 * MOCK_PX else [(ex, ey), (BAR_R, ey)],
        dot=False)
    # the direction pad's frame and a line from its lower corner down to the row, then to the bar (as the game's)
    cx, cy = parts['DPAD'][:2]
    R = DPAD_R[pad]
    add('dpad', [to_mask(*p) for p in diamond(cx, cy, R)], dot=False)
    (bx, by), r = to_mask(cx, cy + R), row('dpad')
    add('dpad', [(bx, by), (bx, r), (BAR_L, r)], dot=False)
    # the bumpers: down from the row, out along the bumper from its letter
    dx, dy = BUMPER[pad]
    for label, part, bar, s in (('l', lb, BAR_L, 1), ('r', rb, BAR_R, -1)):
        px, py = parts[part][:2]
        x, y = to_mask(px + s * dx, py + dy)
        add(label, [(bar, row(label)), (x, row(label)), (x, y)])
    return out


def draw_lines(img, pts, width):
    """Anti-aliased polyline of width texels (round ends and joints) into img (float 0..1, max-combined)."""
    h, w = img.shape
    rad = width / 2
    for (x0, y0), (x1, y1) in zip(pts, pts[1:]):
        lx0, lx1 = int(max(0, np.floor(min(x0, x1) - rad - 2))), int(min(w, np.ceil(max(x0, x1) + rad + 2)))
        ly0, ly1 = int(max(0, np.floor(min(y0, y1) - rad - 2))), int(min(h, np.ceil(max(y0, y1) + rad + 2)))
        if lx1 <= lx0 or ly1 <= ly0:
            continue
        ys, xs = np.mgrid[ly0:ly1, lx0:lx1] + 0.5
        dx, dy = x1 - x0, y1 - y0
        ll = dx * dx + dy * dy
        t = np.clip(((xs - x0) * dx + (ys - y0) * dy) / ll, 0, 1) if ll else np.zeros(xs.shape)
        d = np.hypot(xs - (x0 + t * dx), ys - (y0 + t * dy))
        cov = np.clip(rad + 0.5 - d, 0, 1)
        img[ly0:ly1, lx0:lx1] = np.maximum(img[ly0:ly1, lx0:lx1], cov)


def draw_dot(img, x, y, r):
    """A regular pentagon of radius r, point up and flat at the bottom (as Pillow draws regular_polygon(..., 5)),
    centred on (x, y), anti-aliased by 4x4 samples a texel."""
    ang = np.radians([234, 306, 18, 90, 162])
    vx, vy = x + r * np.cos(ang), y - r * np.sin(ang)
    x0, x1 = int(np.floor(x - r - 1)), int(np.ceil(x + r + 1))
    y0, y1 = int(np.floor(y - r - 1)), int(np.ceil(y + r + 1))
    sub = (np.arange(4) + 0.5) / 4
    ys = (np.arange(y0, y1)[:, None] + sub[None, :]).reshape(-1)
    xs = (np.arange(x0, x1)[:, None] + sub[None, :]).reshape(-1)
    X, Y = np.meshgrid(xs, ys)
    inside = np.ones(X.shape, bool)
    for i in range(5):   # convex, the vertices anticlockwise on screen: inside is on the left of each edge
        ax, ay, bx, by = vx[i], vy[i], vx[(i + 1) % 5], vy[(i + 1) % 5]
        inside &= (bx - ax) * (Y - ay) - (by - ay) * (X - ax) <= 0
    cov = inside.reshape(y1 - y0, 4, x1 - x0, 4).mean((1, 3))
    img[y0:y1, x0:x1] = np.maximum(img[y0:y1, x0:x1], cov)


def make_mask(game, shapes):
    """The mask: the game's bars (columns outside KEEP_L..KEEP_R) and our lines."""
    out = np.zeros(game.shape)
    out[:, :KEEP_L] = game[:, :KEEP_L] / 255
    out[:, KEEP_R + 1:] = game[:, KEEP_R + 1:] / 255
    for pts, dot in shapes:
        draw_lines(out, pts, LINE_W)
        if dot:
            draw_dot(out, *pts[-1], DOT_R)
    return np.rint(out * 255).astype(np.uint8)


def check_rows(guides):
    """Each line of ROWS leaves a bar of the game's mask (another version of the game: the pictures stay the game's).
    The bars are the labels' and the same for every variant; the game's own lines leave them a few rows apart from one
    variant to the other (the left stick's 669.5 for the Pro Controller, 655 for the console), ours at the same rows."""
    for label, (m, r) in ROWS.items():
        x = BAR_L if label in ('target', 'move', 'map', 'dpad', 'l') else BAR_R
        y = int(round(r))
        if guides[m][y - 3:y + 4, x].min() < 128:
            raise ValueError(f'mask {m} of the game has no bar at row {r} ({label})')


def unique_variant(vi, pic, shadow, masks):
    """Variant vi's images made unlike variant 0's, byte for byte, where nothing shows: runtime/romfs.c finds the shown
    images in memory by their bytes, and the console's picture and shadow, the same drawing as the Pro Controller's,
    were found at each other's places too (a search with our pad shown, then the game's own written back, put the
    console's picture in the Pro Controller's place). The top left block of the picture (transparent, a void extent)
    gets another colour under its zero alpha; the shadow's and each mask's top left block (empty) a value of vi."""
    if not vi:
        return
    b = pic[0, 0]
    if bytes(b[:8]) != struct.pack('<Q', VOID_LOW) or b[14] or b[15]:
        raise ValueError('the picture\'s top left block is not a transparent void extent')
    b[12] = b[13] = (int(b[12]) + vi) & 0xff   # blue, as UNORM16, under alpha 0
    for blk in [shadow[0, 0]] + [m[0, 0] for m in masks]:
        if blk.any():
            raise ValueError('a top left block that is not empty')
        blk[0] = blk[1] = vi   # every texel vi of 255


# ---- the whole file
def texture(images, data, name):
    shape, start, size, fmt, mips, w, h, block = images[name]
    return bytes(data[start:start + size]), fmt, w, h, block


def build(fs, out, preview=None):
    data = fs.read(COMMON_BNTX, unzs=True)
    images = icons.bntx_images(data, 0)
    missing = [n for n in IMAGES if n not in images]
    if missing:
        raise ValueError(f'not in the layout images: {missing}')
    own = {n: texture(images, data, n) for n in IMAGES}
    # per variant: the offsets of its images' blocks and its masks as the game has them (decoded once)
    var = {}
    for v in VARIANTS:
        pic_n, sh_n, *guide_n = variant_images(v)
        _, fmt, pw, ph, pblock = own[pic_n]
        if fmt != icons.ASTC_4X4_SRGB or (pw, ph) != (1160, 680):
            raise ValueError(f'{pic_n}: format {fmt:#x}, {pw}x{ph}')
        for n in [sh_n] + guide_n:
            if own[n][1] != BC4:
                raise ValueError(f'{n}: format {own[n][1]:#x}')
        _, _, sw, sh, sblock = own[sh_n]
        gw, gh, gblock = own[guide_n[0]][2:5]
        goffs = block_offsets(gw, gh, 8, gblock)
        guides = [blocks_to_image(bc4_decode(blocks_of(own[n][0], goffs, 8).reshape(-1, 8)).reshape(-1, 16), gw, gh)
                  for n in guide_n]
        check_rows(guides)
        var[v] = dict(names=(pic_n, sh_n, guide_n), poffs=block_offsets(pw, ph, 16, pblock),
                      soffs=block_offsets(sw, sh, 8, sblock), size=(sw, sh), goffs=goffs, guides=guides)
    parts = json.loads((DATA / 'parts.json').read_text(encoding='utf-8'))
    sets = {'nintendo': b''.join(own[n][0] for n in IMAGES)}
    report = {}
    for pad in PADS:
        rgba = read_png(DATA / f'{pad}.png')
        if rgba.shape != (680, 1160, 4):
            raise ValueError(f'{pad}.png is {rgba.shape[1]}x{rgba.shape[0]}, the picture 1160x680')
        blocks, decoded = astc_encode(rgba)
        err = np.abs(decoded.astype(int) - rgba.astype(int))
        err[..., :3] = err[..., :3] * rgba[..., 3:].astype(int) // 255   # a colour counts as much as it shows
        shapes = guide_shapes(pad, parts[pad])
        blob = b''
        for vi, v in enumerate(VARIANTS):
            V = var[v]
            pic_n, sh_n, guide_n = V['names']
            pic_blocks = blocks.reshape(V['poffs'].shape + (16,)).copy()
            shadow = make_shadow(rgba[..., 3] / 255.0, *V['size'], SHADOW_STRENGTH.get(pad, 1.0))
            sh_blocks = bc4_encode(image_to_blocks(shadow)).reshape(V['soffs'].shape + (8,))
            masks = [make_mask(V['guides'][m], shapes[m]) for m in range(5)]
            mask_blocks = [bc4_encode(image_to_blocks(masks[m])).reshape(V['goffs'].shape + (8,)) for m in range(5)]
            unique_variant(vi, pic_blocks, sh_blocks, mask_blocks)
            picture = with_blocks(own[pic_n][0], V['poffs'], pic_blocks)
            shadow_b = with_blocks(own[sh_n][0], V['soffs'], sh_blocks)
            mask_b = [with_blocks(own[guide_n[m]][0], V['goffs'], mask_blocks[m]) for m in range(5)]
            blob += picture + shadow_b + b''.join(mask_b)
            if preview:
                p = Path(preview)
                p.mkdir(parents=True, exist_ok=True)
                if v == VARIANTS[0]:
                    write_png(p / f'{pad}_picture.png', decoded)
                    write_png(p / f'{pad}_shadow.png', shadow)
                for m in range(5):
                    write_png(p / f'{pad}_{v}_guide{m}.png', masks[m])
        sets[pad] = blob
        report[pad] = dict(picture_err_mean=round(float(err.mean()), 3), picture_err_max=int(err.max()),
                           lines=sum(len(s) for s in shapes.values()))
    if preview:
        for v in VARIANTS:
            for m in range(5):
                write_png(Path(preview) / f'nintendo_{v}_guide{m}.png', var[v]['guides'][m])
    sizes = [len(own[n][0]) for n in IMAGES]
    cctx = zstandard.ZstdCompressor(level=12)
    frames = {name: cctx.compress(blob) for name, blob in sets.items()}
    head = b'RKPD' + struct.pack('<III', 1, len(sets), len(IMAGES))
    head += b''.join(n.encode().ljust(32, b'\0') + struct.pack('<I', s) for n, s in zip(IMAGES, sizes))
    at = len(head) + len(sets) * 40
    table, body = b'', b''
    for name, z in frames.items():
        table += name.encode().ljust(32, b'\0') + struct.pack('<II', at + len(body), len(z))
        body += z
    Path(out).mkdir(parents=True, exist_ok=True)
    (Path(out) / FILE).write_bytes(head + table + body)
    report['file'] = dict(sets=len(sets), images=len(IMAGES), bytes=len(head) + len(table) + len(body),
                          set_bytes=sum(sizes))
    return report


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--nup', default=NUP)
    ap.add_argument('--preview', type=Path, help='also write each image as a PNG here (a check of the drawing)')
    a = ap.parse_args()
    print(json.dumps(build(RomFS(a.nup), a.out, a.preview), indent=1))


if __name__ == '__main__':
    main()
