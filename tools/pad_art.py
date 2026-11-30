"""The controller pictures of the pause screen's System page (tools/make_oot_pads.py puts them in the game): our own
drawings, made here as vectors and written to tools/data/pads/ as the setup's input. Run it after a change to a drawing.

Each picture is drawn on the canvas of the game's own picture (1160x680) from positions measured on a front view of the
real controller (the body's outline, sticks, direction pad, face and shoulder buttons, small buttons, touch pads or
screen), in greys (body 70, buttons 124, outlines 0, symbols 236, a button's rim 176), then given the page's browns
by TINT: darker browns for body and buttons, the menu text's cream for letters and symbols (the game's own pair of
pictures keeps everything in its darker browns, where the buttons' letters were hard to read: owner, 2026-11-28). The
Xbox pads' middle button carries its maker's mark, data/pads/mark_xbox.png (Kenney's Input Prompts, CC0:
THIRD_PARTY_NOTICES.md); the PlayStation pads' is drawn plain (upstream's mark_ps.png has no stated source). Each picture also lists the points its guide lines end on (parts.json): the sticks, the direction
pad, the face buttons (their centre, and ABXY_R: their distance from it and their radius), the small buttons and the
shoulder buttons' letters.

    python tools/pad_art.py              (Pillow and the system's Segoe UI font: a Windows checkout)

Writes tools/data/pads/<pad>.png (RGBA, the tinted picture, unfiltered rows so tools/make_oot_pads.py reads it with
zlib alone) and tools/data/pads/parts.json. The pads: xbox (Xbox Wireless Controller), ps5 (DualSense), ps4 (DualShock
4), deck (Steam Deck), sc (Steam Controller, 2026), sc1 (Steam Controller, 2015), elite (Xbox Elite Series 2).
"""
import json
import math
import struct
import sys
import zlib
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

OUT_DIR = Path(__file__).resolve().parent / 'data' / 'pads'
BODY, BTN, OUT, SYM, RECESS, PAD = 70, 124, 0, 236, 40, 58
RIM, LOW = 176, 92          # a round button's lit upper rim and its darker lower edge

W, H, SS = 1160, 680, 4
LINE = 2.4          # outline width at 1160 wide (the game's is ~2 px)
FONT = 'C:/Windows/Fonts/segoeui.ttf'   # a light sans like the game's letters on its buttons


def spline(points, closed=True, steps=14):
    """A Catmull-Rom curve through points (canvas units)."""
    pts = list(points)
    n = len(pts)
    out = []
    rng = range(n) if closed else range(n - 1)
    for i in rng:
        p0, p1 = pts[(i - 1) % n] if closed or i else pts[0], pts[i]
        p2 = pts[(i + 1) % n]
        p3 = pts[(i + 2) % n] if closed or i + 2 < n else pts[-1]
        for s in range(steps):
            t = s / steps
            t2, t3 = t * t, t * t * t
            out.append(tuple(0.5 * ((2 * p1[k]) + (-p0[k] + p2[k]) * t + (2 * p0[k] - 5 * p1[k] + 4 * p2[k] - p3[k]) * t2
                                     + (-p0[k] + 3 * p1[k] - 3 * p2[k] + p3[k]) * t3) for k in (0, 1)))
    if not closed:
        out.append(pts[-1])
    return out


class Pic:
    def __init__(self):
        self.img = Image.new('LA', (W * SS, H * SS), (0, 0))
        self.d = ImageDraw.Draw(self.img)
        self.parts = {}

    def s(self, pts):
        return [(x * SS, y * SS) for x, y in pts]

    def shape(self, pts, fill, width=LINE, outline=OUT):
        p = self.s(pts)
        self.d.polygon(p, fill=(fill, 255))
        if width:
            self.d.line(p + [p[0]], fill=(outline, 255), width=round(width * SS), joint='curve')

    def circle(self, cx, cy, r, fill, width=LINE, outline=OUT):
        b = [(cx - r) * SS, (cy - r) * SS, (cx + r) * SS, (cy + r) * SS]
        self.d.ellipse(b, fill=(fill, 255), outline=(outline, 255) if width else None, width=round(width * SS) if width else 0)
        if fill == BTN and r >= 9:   # a button: its bevel, the upper rim lit, the lower edge darker
            k = r * 0.86
            e = [(cx - k) * SS, (cy - k) * SS, (cx + k) * SS, (cy + k) * SS]
            self.d.arc(e, 200, 340, fill=(RIM, 255), width=max(1, round(1.6 * SS)))
            self.d.arc(e, 20, 160, fill=(LOW, 255), width=max(1, round(1.6 * SS)))

    def mark(self, name, cx, cy, height, shade=SYM):
        """A maker's mark (data/pads/mark_<name>.png, an alpha mask) height tall, its ink centred on (cx, cy)."""
        m = Image.open(OUT_DIR / f'mark_{name}.png').convert('L')
        h = round(height * SS)
        w = round(m.size[0] * h / m.size[1])
        m = m.resize((w, h), Image.LANCZOS)
        x, y = round(cx * SS - w / 2), round(cy * SS - h / 2)
        self.img.paste((shade, 255), (x, y, x + w, y + h), m)

    def ring(self, cx, cy, r, width, shade):
        b = [(cx - r) * SS, (cy - r) * SS, (cx + r) * SS, (cy + r) * SS]
        self.d.ellipse(b, outline=(shade, 255), width=round(width * SS))

    def rrect(self, x0, y0, x1, y1, r, fill, width=LINE, outline=OUT):
        self.d.rounded_rectangle([x0 * SS, y0 * SS, x1 * SS, y1 * SS], radius=r * SS, fill=(fill, 255),
                                 outline=(outline, 255) if width else None, width=round(width * SS) if width else 0)

    def image(self):
        return self.img.resize((W, H), Image.LANCZOS)

    def poly_line(self, pts, shade, width):
        self.d.line(self.s(pts), fill=(shade, 255), width=round(width * SS), joint='curve')

    def text(self, cx, cy, t, size, shade=SYM):
        f = ImageFont.truetype(FONT, round(size * SS))
        self.d.text((cx * SS, cy * SS), t, font=f, fill=(shade, 255), anchor='mm')

    def arrows(self, name, cx, cy, d=46, w=36, l=40):
        """Four separate direction buttons (the PlayStation pads), each pointing at the centre."""
        for dx, dy in ((0, -1), (0, 1), (-1, 0), (1, 0)):
            px, py = -dy, dx
            bx, by = cx + dx * (d + l / 2), cy + dy * (d + l / 2)   # outer end
            ix, iy = cx + dx * (d - l / 2), cy + dy * (d - l / 2)   # inner tip
            pts = [(bx + px * w / 2, by + py * w / 2), (bx - px * w / 2, by - py * w / 2),
                   (ix + dx * 10 - px * w / 2, iy + dy * 10 - py * w / 2), (ix, iy),
                   (ix + dx * 10 + px * w / 2, iy + dy * 10 + py * w / 2)]
            self.shape(pts, BTN)
            tx, ty = cx + dx * (d + 6), cy + dy * (d + 6)
            self.shape([(tx + dx * 7, ty + dy * 7), (tx - dx * 4 + px * 7, ty - dy * 4 + py * 7),
                        (tx - dx * 4 - px * 7, ty - dy * 4 - py * 7)], SYM, width=0)
        self.parts[name] = (cx, cy)

    def face(self, name, cx, cy, gap, r, labels):
        """Four face buttons: labels = (top, right, bottom, left), a letter or one of tri, circ, cross, square."""
        for (dx, dy), lab in zip(((0, -1), (1, 0), (0, 1), (-1, 0)), labels):
            bx, by = cx + dx * gap, cy + dy * gap
            self.circle(bx, by, r, BTN)
            if lab == 'tri':
                k = r * 0.5
                self.poly_line([(bx, by - k), (bx + k * 0.95, by + k * 0.6), (bx - k * 0.95, by + k * 0.6), (bx, by - k)], SYM, 3.2)
            elif lab == 'circ':
                self.ring(bx, by, r * 0.48, 3.2, SYM)
            elif lab == 'cross':
                k = r * 0.42
                self.poly_line([(bx - k, by - k), (bx + k, by + k)], SYM, 3.2)
                self.poly_line([(bx - k, by + k), (bx + k, by - k)], SYM, 3.2)
            elif lab == 'square':
                k = r * 0.4
                self.poly_line([(bx - k, by - k), (bx + k, by - k), (bx + k, by + k), (bx - k, by + k), (bx - k, by - k)], SYM, 3.2)
            else:
                self.text(bx, by + 1, lab, r * 1.05)
        self.parts[name] = (cx, cy)

    def small(self, name, cx, cy, r, icon=None):
        self.circle(cx, cy, r, BTN)
        if icon == 'view':
            self.rrect(cx - r * 0.5, cy - r * 0.35, cx + r * 0.15, cy + r * 0.2, 1, BTN, width=1.6, outline=SYM)
            self.rrect(cx - r * 0.15, cy - r * 0.15, cx + r * 0.5, cy + r * 0.4, 1, BTN, width=1.6, outline=SYM)
        elif icon == 'menu':
            for k in (-0.3, 0, 0.3):
                self.poly_line([(cx - r * 0.45, cy + k * r), (cx + r * 0.45, cy + k * r)], SYM, 1.8)
        elif icon == 'dots':
            for k in (-0.4, 0, 0.4):
                self.circle(cx + k * r, cy, r * 0.11, SYM, width=0)
        elif icon == 'ring':
            self.ring(cx, cy, r * 0.5, 2.2, SYM)
        self.parts[name] = (cx, cy)



# Each grey's colour in the picture the page shows, blended between them: the page's browns for body, fields and
# buttons, and for letters and symbols the cream of the menu's own text. (The game's own pair, Controller_Pro ->
# Controller_Pro1, puts every grey in darker browns: 51 (13, 10, 9), 100 (84, 73, 53), 203 (147, 123, 99).)
TINT = [(0, (14, 11, 8)), (70, (44, 37, 28)), (82, (54, 46, 35)), (92, (63, 54, 42)), (104, (72, 62, 48)),
        (124, (98, 85, 65)), (176, (152, 133, 104)), (236, (238, 226, 198)), (255, (250, 242, 218))]


def tint(img_la):
    lut = []
    for g in range(256):
        for (g0, c0), (g1, c1) in zip(TINT, TINT[1:]):
            if g0 <= g <= g1:
                t = (g - g0) / (g1 - g0) if g1 > g0 else 0
                lut.append(tuple(round(c0[k] + (c1[k] - c0[k]) * t) for k in range(3)))
                break
    L, A = img_la.split()
    px = [lut[v] for v in L.getdata()]
    rgb = Image.new('RGB', img_la.size)
    rgb.putdata(px)
    out = rgb.convert('RGBA')
    out.putalpha(A)
    return out


CX = 580
SEAM = 104         # panel lines on the body
FIELD = 82         # round fields, stick wells
GLASS = 92         # touch pads, the screen
MID = 80           # the DualSense's middle piece


class Map:
    """Frame (photo) coordinates about the controller's axis -> canvas."""
    def __init__(self, axis, ytop, sx, sy, y0):
        self.axis, self.ytop, self.sx, self.sy, self.y0 = axis, ytop, sx, sy, y0

    def d(self, dx, y):                      # dx from the axis
        return CX + dx * self.sx, self.y0 + (y - self.ytop) * self.sy

    def r(self, n):
        return n * self.sx

    def half(self, pts):
        """A closed outline from its right half given as (dx, y), top centre first, bottom centre last."""
        right = [self.d(dx, y) for dx, y in pts]
        left = [(2 * CX - x, y) for x, y in reversed(right[1:-1])]
        return spline(right + left, closed=True, steps=18)

    def both(self, pts):
        """A closed shape on the right (dx, y) and its mirror on the left: two point lists."""
        a = [self.d(dx, y) for dx, y in pts]
        b = [(2 * CX - x, y) for x, y in a]
        return spline(a, closed=True, steps=14), spline(b, closed=True, steps=14)


def seam(p, pts, width=1.8, shade=SEAM, closed=False):
    p.poly_line(spline(pts, closed=closed, steps=16), shade, width)


def seam_pair(p, m, pts, width=1.8):
    a = [m.d(dx, y) for dx, y in pts]
    b = [(2 * CX - x, y) for x, y in a]
    seam(p, a, width)
    seam(p, b, width)


def stick(p, name, cx, cy, cap, well, ring=None):
    p.circle(cx, cy, well, FIELD, width=1.8)
    p.circle(cx, cy, cap, BTN)
    p.ring(cx, cy, ring or cap * 0.72, 2.0, OUT)
    p.parts[name] = (cx, cy)


def cross(p, name, cx, cy, arm, length, arrows=True):
    """A one-piece direction pad: arm = its arms' width, length = centre to an arm's end."""
    a, l, k = arm / 2, length, arm * 0.16
    pts = [(cx - a, cy - l), (cx + a, cy - l), (cx + a, cy - a), (cx + l, cy - a), (cx + l, cy + a), (cx + a, cy + a),
           (cx + a, cy + l), (cx - a, cy + l), (cx - a, cy + a), (cx - l, cy + a), (cx - l, cy - a), (cx - a, cy - a)]
    p.shape(pts, BTN, width=2.0)
    if arrows:
        t = max(3.0, arm * 0.2)
        for dx, dy in ((0, -1), (0, 1), (-1, 0), (1, 0)):
            tx, ty = cx + dx * (l - t * 1.9), cy + dy * (l - t * 1.9)
            px, py = -dy, dx
            p.shape([(tx + dx * t, ty + dy * t), (tx + px * t, ty + py * t), (tx - px * t, ty - py * t)], SYM, width=0)
    p.parts[name] = (cx, cy)


def dots(p, cx, cy, cols, rows, step, r, shade=OUT):
    for j in range(rows):
        n = cols - (j % 2)
        for i in range(n):
            x = cx + (i - (n - 1) / 2) * step
            y = cy + (j - (rows - 1) / 2) * step * 0.85
            p.circle(x, y, r, shade, width=0)


def pill(p, name, cx, cy, w, h, tilt=0.0, fill=BTN):
    """A capsule, tilted by tilt radians."""
    r = min(w, h) / 2
    pts = []
    long_x = w >= h
    half = (max(w, h) / 2) - r
    for k in range(24):
        a = 2 * math.pi * k / 24
        ox = half if math.cos(a) >= 0 else -half
        if long_x:
            x, y = ox + r * math.cos(a), r * math.sin(a)
        else:
            oy = half if math.sin(a) >= 0 else -half
            x, y = r * math.cos(a), oy + r * math.sin(a)
        pts.append((cx + x * math.cos(tilt) - y * math.sin(tilt), cy + x * math.sin(tilt) + y * math.cos(tilt)))
    p.shape(pts, fill, width=2.0)
    if name:
        p.parts[name] = (cx, cy)


# ---------------------------------------------------------------------------------------------------------------------
def xbox(elite=False):
    """The Xbox Wireless Controller; elite: the Elite Series 2 on the same body (owner, 2026-11-28, a player's request):
    the faceted metal dish with its tick ring in place of the cross, the profile button and its three lights where the
    newer pad has its share button, the grips' rubber panels and the sticks' wider metal rims."""
    p = Pic()
    m = Map(axis=414, ytop=117, sx=1.449, sy=1.449, y0=66)
    for tr in m.both([(108, 112), (116, 96), (140, 90), (164, 93), (180, 104), (190, 122), (150, 114)]):
        p.shape(tr, BTN, width=2.0)
    # the bumpers that wrap the top corners
    for bu in m.both([(92, 118), (106, 110.5), (130, 108), (158, 110), (180, 120), (195, 139), (203, 156), (192, 150),
                      (176, 134), (150, 124), (120, 120)]):
        p.shape(bu, BTN)
    body = m.half([(0, 117), (60, 117), (98, 117.5), (134, 120), (164, 128), (189, 145), (209, 170), (229, 210),
                   (249, 260), (265, 320), (276, 380), (280, 430), (276, 468), (263, 492), (243, 504), (222, 503),
                   (204, 490), (186, 468), (166, 442), (148, 422), (130, 410), (108, 405), (62, 403.5), (0, 403)])
    p.shape(body, BODY)
    if elite:   # the grips' rubber panels
        seam_pair(p, m, [(206, 232), (230, 290), (248, 360), (256, 430), (252, 478)], width=2.0)
    # the face plate's lower edge: a panel line from each side across under the pad and the stick
    p.parts['LB'], p.parts['RB'] = m.d(-150, 112), m.d(150, 112)
    p.parts['LT'], p.parts['RT'] = m.d(-140, 110), m.d(140, 110)
    # home, small buttons
    hx, hy = m.d(0, 156)
    p.circle(hx, hy, m.r(24), BTN)
    p.mark('xbox', hx, hy, m.r(24) * 1.5)
    p.parts['HOME'] = (hx, hy)
    vx, vy = m.d(-46, 214)
    p.small('VIEW', vx, vy, m.r(14), 'view')
    p.small('MENU', 2 * CX - vx, vy, m.r(14), 'menu')
    sx, sy = m.d(0, 250)
    if elite:   # the profile button, its three lights in a row under it
        p.circle(sx, sy - m.r(4), m.r(9), BTN, width=2.0)
        for j in (-1, 0, 1):
            p.circle(sx + j * m.r(9), sy + m.r(12), 2.8, SYM, width=0)
    else:
        pill(p, 'SHARE', sx, sy, m.r(34), m.r(19))
        k = m.r(5)
        p.poly_line([(sx - k * 1.5, sy - k * 0.1), (sx - k * 1.5, sy + k * 1.0), (sx + k * 1.5, sy + k * 1.0),
                     (sx + k * 1.5, sy - k * 0.1)], SYM, 1.8)
        p.poly_line([(sx, sy + k * 0.4), (sx, sy - k * 1.1)], SYM, 1.8)
        p.poly_line([(sx - k * 0.7, sy - k * 0.5), (sx, sy - k * 1.2), (sx + k * 0.7, sy - k * 0.5)], SYM, 1.8)
    # left stick up, direction pad low; face buttons up, right stick low
    lx, ly = m.d(-162, 214)
    rim = m.r(35) * 0.86 if elite else None
    stick(p, 'LS', lx, ly, m.r(35), m.r(44), ring=rim)
    stick(p, 'RS', *m.d(87, 316), m.r(35), m.r(44), ring=rim)
    dx, dy = m.d(-85, 320)
    if elite:
        r = m.r(46)
        p.circle(dx, dy, r, BTN, width=2.0)   # the dish
        a, ln = r * 0.34, r * 0.84            # the cross of facets on it, and its centre square
        pts = [(dx - a, dy - ln), (dx + a, dy - ln), (dx + a, dy - a), (dx + ln, dy - a), (dx + ln, dy + a), (dx + a, dy + a),
               (dx + a, dy + ln), (dx - a, dy + ln), (dx - a, dy + a), (dx - ln, dy + a), (dx - ln, dy - a), (dx - a, dy - a)]
        p.poly_line(pts + pts[:1], RIM, 1.8)
        for s in (-1, 1):
            p.poly_line([(dx + s * a, dy - a), (dx + s * a, dy + a)], RIM, 1.4)
            p.poly_line([(dx - a, dy + s * a), (dx + a, dy + s * a)], RIM, 1.4)
        for k in range(16):                    # the tick ring around the dish
            t = math.radians(k * 22.5)
            p.poly_line([(dx + math.cos(t) * r * 1.13, dy + math.sin(t) * r * 1.13),
                         (dx + math.cos(t) * r * 1.25, dy + math.sin(t) * r * 1.25)], SYM, 1.4)
        p.parts['DPAD'] = (dx, dy)
    else:
        p.circle(dx, dy, m.r(50), FIELD, width=2.0)
        cross(p, 'DPAD', dx, dy, arm=m.r(31), length=m.r(42))
    fx, fy = m.d(160, 219)
    p.face('ABXY', fx, fy, m.r(38.5), m.r(20.5), ('Y', 'B', 'A', 'X'))
    p.parts['ABXY_R'] = (m.r(38.5), m.r(20.5))
    for s, lb, lt in ((-1, 'LB', 'LT'), (1, 'RB', 'RT')):
        p.text(*m.d(s * 146, 116), lb, 15)
        p.text(*m.d(s * 141, 99.5), lt, 17)
    p.parts['LB'], p.parts['RB'] = m.d(-146, 116), m.d(146, 116)
    p.parts['LT'], p.parts['RT'] = m.d(-141, 99.5), m.d(141, 99.5)
    return p


def dualsense():
    p = Pic()
    m = Map(axis=408, ytop=93, sx=1.424, sy=1.424, y0=46)
    for tr in m.both([(146, 96), (158, 80), (186, 74), (214, 78), (232, 90), (242, 110), (196, 100)]):
        p.shape(tr, BTN, width=2.0)
    body = m.half([(0, 93), (60, 93), (118, 93.5), (160, 96), (208, 100), (238, 112), (258, 135), (278, 180),
                   (293, 250), (302, 330), (305, 410), (301, 452), (288, 482), (262, 497), (230, 508), (217, 500),
                   (206, 472), (190, 428), (172, 386), (157, 358), (143, 347), (100, 345), (0, 346.5)])
    p.shape(body, BODY)
    for bu in m.both([(140, 97), (170, 93.5), (206, 96), (232, 106), (246, 122), (218, 110), (190, 104), (160, 102)]):
        p.shape(bu, BTN, width=2.0)
    p.parts['L1'], p.parts['R1'] = m.d(-196, 100), m.d(196, 100)
    p.parts['L2'], p.parts['R2'] = m.d(-190, 97), m.d(190, 97)
    # the middle piece between the shell's two wings, a shade apart
    sl = [(121, 150), (116, 186), (128, 208), (146, 228), (160, 262), (172, 320), (188, 390), (206, 455), (222, 504)]
    inner = [(230, 508), (217, 500), (206, 472), (190, 428), (172, 386), (157, 358), (143, 347), (100, 345), (0, 346.5)]
    rs = spline([m.d(dx, y) for dx, y in sl], closed=False, steps=16)
    ri = spline([m.d(dx, y) for dx, y in inner], closed=False, steps=16)
    right = rs + ri
    left = [(2 * CX - x, y) for x, y in reversed(right)]
    p.shape(right + left, MID, width=0)
    # the shell's inner edge: from beside the touch pad out around the stick and down the grip
    seam_pair(p, m, [(121, 150), (116, 186), (128, 208), (146, 228), (160, 262), (172, 320), (188, 390), (206, 455),
                     (222, 504)], width=2.0)
    # touch pad
    tp = [m.d(-119, 93), m.d(119, 93), m.d(110, 150), m.d(103, 184), m.d(94, 199), m.d(78, 205), m.d(-78, 205),
          m.d(-94, 199), m.d(-103, 184), m.d(-110, 150)]
    p.shape(tp, GLASS, width=2.2)
    p.parts['PAD'] = m.d(0, 150)
    # create / options beside it
    pill(p, 'CREATE', *m.d(-139, 123), m.r(13), m.r(29), tilt=-0.12)
    pill(p, 'OPTIONS', *m.d(139, 123), m.r(13), m.r(29), tilt=0.12)
    # four direction buttons, four face buttons
    dx, dy = m.d(-184, 174)
    p.arrows('DPAD', dx, dy, d=m.r(27), w=m.r(27), l=m.r(27))
    fx, fy = m.d(184, 180)
    p.face('ABXY', fx, fy, m.r(43), m.r(19.5), ('tri', 'circ', 'cross', 'square'))
    p.parts['ABXY_R'] = (m.r(43), m.r(19.5))
    # sticks side by side, low; speaker, home, mute between and below
    stick(p, 'LS', *m.d(-95, 250), m.r(31), m.r(44), ring=m.r(20))
    stick(p, 'RS', *m.d(95, 250), m.r(31), m.r(44), ring=m.r(20))
    dots(p, *m.d(0, 219), 5, 2, m.r(10.5), m.r(2.6))
    hx, hy = m.d(0, 257)
    p.circle(hx, hy, m.r(10), BTN, width=2.0)   # upstream draws its maker's mark as the button: a plain one here
    p.parts['HOME'] = (hx, hy)
    cx, cy = m.d(-139, 123)
    for dx, dy in ((-6, -7), (0, -9), (6, -7)):   # create: three rays
        p.poly_line([(cx + dx * 0.35, cy - 24 + dy * 0.35), (cx + dx, cy - 24 + dy)], SYM, 1.6)
    ox, oy = m.d(139, 123)
    for k in (-3.2, 0, 3.2):                      # options: three lines
        p.poly_line([(ox - 5, oy - 30 + k), (ox + 5, oy - 30 + k)], SYM, 1.5)
    pill(p, 'MUTE', *m.d(0, 291), m.r(28), m.r(8.5))
    for s, lb, lt in ((-1, 'L1', 'L2'), (1, 'R1', 'R2')):
        p.text(*m.d(s * 196, 100.3), lb, 12)
        p.text(*m.d(s * 188, 84.5), lt, 17)
    p.parts['L1'], p.parts['R1'] = m.d(-196, 100.3), m.d(196, 100.3)
    p.parts['L2'], p.parts['R2'] = m.d(-188, 84.5), m.d(188, 84.5)
    return p


def dualshock4():
    p = Pic()
    m = Map(axis=408, ytop=163, sx=1.83, sy=1.83, y0=62)
    for tr in m.both([(106, 169), (114, 153), (138, 147), (162, 150), (177, 163), (170, 174), (138, 166)]):
        p.shape(tr, BTN, width=2.0)
    body = m.half([(0, 174), (78, 174), (100, 172), (118, 166.5), (138, 163.5), (160, 165), (181, 178), (198, 200),
                   (210, 232), (220, 290), (228, 345), (232, 395), (229, 430), (216, 453), (196, 466), (174, 465),
                   (156, 452), (141, 428), (128, 398), (118, 370), (110, 353), (96, 347.5), (50, 348), (0, 349)])
    p.shape(body, BODY)
    for bu in m.both([(104, 171), (120, 164.5), (138, 162), (158, 164), (176, 175), (160, 173), (140, 171), (120, 172)]):
        p.shape(bu, BTN, width=2.0)
    p.parts['L1'], p.parts['R1'] = m.d(-140, 167), m.d(140, 167)
    p.parts['L2'], p.parts['R2'] = m.d(-140, 165), m.d(140, 165)
    # touch pad, share / options
    x0, y0 = m.d(-78, 176)
    x1, y1 = m.d(78, 248)
    p.rrect(x0, y0, x1, y1, m.r(5), GLASS, width=2.2)
    p.parts['PAD'] = m.d(0, 212)
    pill(p, 'SHARE', *m.d(-95, 190), m.r(11), m.r(25))
    pill(p, 'OPTIONS', *m.d(95, 190), m.r(11), m.r(25))
    # the two round fields: direction buttons left, face buttons right
    dx, dy = m.d(-150, 232)
    fx, fy = m.d(147, 232)
    p.circle(dx, dy, m.r(50), FIELD, width=1.8)
    p.circle(fx, fy, m.r(50), FIELD, width=1.8)
    p.arrows('DPAD', dx, dy, d=m.r(25), w=m.r(24), l=m.r(25))
    p.face('ABXY', fx, fy, m.r(36), m.r(16), ('tri', 'circ', 'cross', 'square'))
    p.parts['ABXY_R'] = (m.r(36), m.r(16))
    # sticks side by side under the pad; speaker, home
    stick(p, 'LS', *m.d(-81, 290), m.r(27), m.r(38), ring=m.r(19))
    stick(p, 'RS', *m.d(81, 290), m.r(27), m.r(38), ring=m.r(19))
    dots(p, *m.d(0, 266), 5, 3, m.r(6.5), m.r(1.9))
    hx, hy = m.d(0, 300)
    p.circle(hx, hy, m.r(11), BTN, width=2.0)   # without upstream's maker's mark on it
    p.parts['HOME'] = (hx, hy)
    for part, word in (('SHARE', 'SHARE'), ('OPTIONS', 'OPTIONS')):
        bx, by = p.parts[part]
        p.text(bx, by - 30, word, 10)
    # the grips' seams
    seam_pair(p, m, [(208, 262), (196, 300), (176, 322), (150, 336), (120, 344)], width=1.6)
    for s, lb, lt in ((-1, 'L1', 'L2'), (1, 'R1', 'R2')):
        p.text(*m.d(s * 140, 167.3), lb, 13)
        p.text(*m.d(s * 139, 155), lt, 17)
    p.parts['L1'], p.parts['R1'] = m.d(-140, 167.3), m.d(140, 167.3)
    p.parts['L2'], p.parts['R2'] = m.d(-139, 155), m.d(139, 155)
    return p


def deck():
    """Measured on the maker's own front picture (1280 wide: body 2..1276 x 389..892, axis 639)."""
    p = Pic()
    m = Map(axis=639, ytop=389, sx=0.785, sy=0.785, y0=142)
    body = m.half([(0, 389), (250, 389), (500, 389.5), (575, 392), (608, 400), (627, 416), (635, 440), (637, 480),
                   (637, 600), (637, 720), (635, 790), (628, 830), (610, 862), (580, 882), (540, 891), (480, 892),
                   (380, 889), (200, 887), (0, 886)])
    p.shape(body, BODY)
    # nothing of the shoulder buttons shows from the front: their guide line ends on the top edge above the pad
    p.parts['L1'], p.parts['R1'] = m.d(-560, 391), m.d(560, 391)
    p.parts['L2'], p.parts['R2'] = m.d(-452, 390), m.d(452, 390)
    # the grips: a panel line in from the side, down, then slanting to the lower edge
    for s in (-1, 1):
        pts = [m.d(s * 636, 562), m.d(s * 585, 563), m.d(s * 568, 572), m.d(s * 565, 600), m.d(s * 565, 690),
               m.d(s * 556, 716), m.d(s * 500, 800), m.d(s * 452, 884)]
        p.poly_line(pts, SEAM, 1.6)
    # screen: the glass and the picture inside it
    x0, y0 = m.d(-376, 408)
    x1, y1 = m.d(377, 868)
    p.rrect(x0, y0, x1, y1, 5, FIELD, width=2.2)
    a0, b0 = m.d(-326, 436)
    a1, b1 = m.d(328, 843)
    p.rrect(a0, b0, a1, b1, 2, GLASS, width=0)
    # direction pad and stick left, stick and face buttons right; the two small buttons above the sticks
    cross(p, 'DPAD', *m.d(-568, 467), arm=m.r(30), length=m.r(48), arrows=False)
    stick(p, 'LS', *m.d(-447, 487), m.r(33), m.r(54), ring=m.r(22))
    stick(p, 'RS', *m.d(447, 487), m.r(33), m.r(54), ring=m.r(22))
    fx, fy = m.d(568, 467)
    p.face('ABXY', fx, fy, m.r(37), m.r(19.5), ('Y', 'B', 'A', 'X'))
    p.parts['ABXY_R'] = (m.r(37), m.r(19.5))
    vx, vy = m.d(-496, 414)
    pill(p, 'VIEW', vx, vy, m.r(38), m.r(17))
    pill(p, 'MENU', 2 * CX - vx, vy, m.r(38), m.r(17))
    p.rrect(vx - 4, vy - 2.5, vx + 4, vy + 2.5, 1, SYM, width=0)
    for k in (-2.4, 0, 2.4):
        p.poly_line([(2 * CX - vx - 5, vy + k), (2 * CX - vx + 5, vy + k)], SYM, 1.2)
    # track pads, the two system buttons, speakers
    for s in (-1, 1):
        cx, cy = m.d(s * 457, 632.5)
        h = m.r(70.5)
        p.rrect(cx - h, cy - h, cx + h, cy + h, m.r(13), GLASS, width=2.0)
        bx, by = m.d(s * 423, 741)
        pill(p, 'STEAM' if s < 0 else 'QAM', bx, by, m.r(70), m.r(30))
        if s > 0:
            for k in (-1, 0, 1):
                p.circle(bx + k * m.r(15), by, m.r(4), SYM, width=0)
        else:
            p.poly_line([(bx - m.r(18), by), (bx + m.r(18), by)], SYM, 2.0)
        for j in range(3):
            y = by + m.r(42 + j * 15)
            for k in (-1.5, -0.5, 0.5, 1.5):
                x = bx + k * m.r(19)
                p.poly_line([(x - m.r(6.5), y), (x + m.r(6.5), y)], SEAM, 2.2)
    return p


def steam_controller():
    """The 2026 Steam Controller, measured on a front picture (447 wide: body 2..445 x 61..385, axis 223)."""
    p = Pic()
    m = Map(axis=223, ytop=63, sx=1.9, sy=1.9, y0=44)
    for tr in m.both([(104, 58), (112, 46), (138, 41), (160, 45), (173, 57), (177, 74), (140, 58)]):
        p.shape(tr, BTN, width=2.0)
    # the bumpers: bands that wrap the top corners, a little proud of the body's outline (the body, drawn next,
    # covers their inner part)
    for bu in m.both([(100, 58), (118, 55), (140, 55), (156, 59.5), (168, 71.5), (176, 84), (170, 96),
                      (150, 82), (122, 74), (100, 72)]):
        p.shape(bu, BTN, width=2.0)
    body = m.half([(0, 63), (60, 63), (103, 63.5), (128, 64.5), (148, 70), (163, 80), (179, 100), (186, 118),
                   (193, 150), (203, 200), (213, 250), (219, 290), (221, 318), (219, 345), (210, 364), (194, 377),
                   (172, 384), (155, 382), (144, 374), (137, 360), (131, 345), (122, 327), (110, 316), (90, 312.5),
                   (0, 312)])
    p.shape(body, BODY)
    p.parts['L1'], p.parts['R1'] = m.d(-140, 62), m.d(140, 62)
    p.parts['L2'], p.parts['R2'] = m.d(-140, 62), m.d(140, 62)
    # the lower panel the track pads sit in, a step down from the upper face
    seam_pair(p, m, [(0, 163), (100, 164), (124, 169), (146, 186), (152, 222), (152, 270), (147, 300)], width=1.8)
    # direction pad, sticks, Steam button, the two small buttons, face buttons
    cross(p, 'DPAD', *m.d(-138, 120), arm=m.r(25), length=m.r(33), arrows=False)
    stick(p, 'LS', *m.d(-66, 148), m.r(23), m.r(30), ring=m.r(15))
    stick(p, 'RS', *m.d(66, 148), m.r(23), m.r(30), ring=m.r(15))
    hx, hy = m.d(0, 118)
    p.circle(hx, hy, m.r(15), BTN, width=2.0)
    p.ring(hx, hy, m.r(8), 2.0, SYM)
    p.parts['HOME'] = (hx, hy)
    p.circle(*m.d(0, 89), m.r(2.2), SYM, width=0)
    vx, vy = m.d(-80, 89)
    pill(p, 'VIEW', vx, vy, m.r(29), m.r(11))
    pill(p, 'MENU', 2 * CX - vx, vy, m.r(29), m.r(11))
    p.rrect(vx - 5, vy - 3, vx + 5, vy + 3, 1, SYM, width=0)
    for k in (-3, 0, 3):
        p.poly_line([(2 * CX - vx - 6, vy + k), (2 * CX - vx + 6, vy + k)], SYM, 1.4)
    fx, fy = m.d(140, 120)
    p.face('ABXY', fx, fy, m.r(25.5), m.r(12.5), ('Y', 'B', 'A', 'X'))
    p.parts['ABXY_R'] = (m.r(25.5), m.r(12.5))
    # the two track pads, turned a little toward the middle, and the quick access button between them
    for s in (-1, 1):
        cx, cy = m.d(s * 88, 238)
        h, rr, ang = m.r(46), m.r(10), s * -0.10
        pts = []
        for qx, qy in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
            # a rounded square: each corner an arc of radius rr, then turned by ang about the pad's centre
            for k in range(9):
                t = (k / 8) * (math.pi / 2)
                base = {(-1, -1): math.pi, (1, -1): 1.5 * math.pi, (1, 1): 0.0, (-1, 1): 0.5 * math.pi}[(qx, qy)]
                ox = qx * (h - rr) + rr * math.cos(base + t)
                oy = qy * (h - rr) + rr * math.sin(base + t)
                pts.append((cx + ox * math.cos(ang) - oy * math.sin(ang), cy + ox * math.sin(ang) + oy * math.cos(ang)))
        p.shape(pts, GLASS, width=2.0)
        p.parts['PAD_L' if s < 0 else 'PAD_R'] = (cx, cy)
    qx_, qy_ = m.d(0, 237)
    pill(p, 'QAM', qx_, qy_, m.r(37), m.r(16))
    for k in (-1, 0, 1):
        p.circle(qx_ + k * m.r(7), qy_, m.r(1.8), SYM, width=0)
    for s, lb, lt in ((-1, 'LB', 'LT'), (1, 'RB', 'RT')):
        p.text(*m.d(s * 136, 60.3), lb, 15)
        p.text(*m.d(s * 138, 48.3), lt, 17)
    p.parts['L1'], p.parts['R1'] = m.d(-136, 60.3), m.d(136, 60.3)
    p.parts['L2'], p.parts['R2'] = m.d(-138, 48.3), m.d(138, 48.3)
    return p


def steam_controller_2015():
    """The first Steam Controller (2015), measured on a front picture (800 wide: body 45..773 x 146..665,
    axis 409): two round track pads up top, one stick low on the left, the face buttons low on the right."""
    p = Pic()
    m = Map(axis=409, ytop=146, sx=1.235, sy=1.235, y0=36)
    for tr in m.both([(160, 137), (176, 125), (212, 119), (248, 122), (272, 135), (286, 158), (230, 142)]):
        p.shape(tr, BTN, width=2.0)
    for bu in m.both([(150, 136), (200, 133), (240, 133.5), (262, 139), (282, 161), (293, 180), (288, 196),
                      (258, 170), (212, 160), (150, 157)]):
        p.shape(bu, BTN, width=2.0)
    body = m.half([(0, 146), (150, 146), (249, 147), (269, 154), (284, 175), (309, 250), (334, 350), (354, 450),
                   (364, 525), (363, 575), (349, 625), (319, 650), (279, 665), (239, 656), (209, 622), (184, 575),
                   (159, 530), (137, 510), (109, 504), (0, 504)])
    p.shape(body, BODY)
    p.parts['L1'], p.parts['R1'] = m.d(-250, 147), m.d(250, 147)
    p.parts['L2'], p.parts['R2'] = m.d(-250, 147), m.d(250, 147)
    # the lighter middle panel between the pads, under the buttons
    panel = [m.d(dx, y) for dx, y in ((-130, 207), (130, 207), (200, 330), (196, 392), (114, 472), (-114, 472),
                                      (-196, 392), (-200, 330))]
    p.shape(panel, MID, width=1.6)   # straight edges and corners, as the real panel's
    # the two round track pads; the left one carries the direction cross pressed into it
    for s in (-1, 1):
        cx, cy = m.d(s * 207, 287)
        p.circle(cx, cy, m.r(92), GLASS, width=2.2)
        p.parts['PAD_L' if s < 0 else 'PAD_R'] = (cx, cy)
    cx, cy = m.d(-207, 287)
    a, l = m.r(17), m.r(76)
    cross_pts = [(cx - a, cy - l), (cx + a, cy - l), (cx + a, cy - a), (cx + l, cy - a), (cx + l, cy + a), (cx + a, cy + a),
                 (cx + a, cy + l), (cx - a, cy + l), (cx - a, cy + a), (cx - l, cy + a), (cx - l, cy - a), (cx - a, cy - a)]
    p.poly_line(cross_pts + [cross_pts[0]], SEAM, 2.0)
    p.parts['DPAD'] = (cx, cy)
    # the right pad stands in for the camera stick on this controller
    p.parts['RS'] = m.d(207, 287)
    # Steam button between the two arrow buttons
    hx, hy = m.d(0, 270)
    p.circle(hx, hy, m.r(28), BTN, width=2.0)
    p.ring(hx, hy, m.r(14), 2.2, SYM)
    p.parts['HOME'] = (hx, hy)
    for s, name in ((-1, 'VIEW'), (1, 'MENU')):
        bx, by = m.d(s * 64, 281)
        pill(p, name, bx, by, m.r(42), m.r(22))
        t = m.r(6)
        p.shape([(bx + s * t, by), (bx - s * t * 0.8, by - t * 0.9), (bx - s * t * 0.8, by + t * 0.9)], SYM, width=0)
    # one stick, low on the left; the face buttons low on the right
    stick(p, 'LS', *m.d(-87, 395), m.r(45), m.r(62), ring=m.r(30))
    fx, fy = m.d(90, 395)
    p.face('ABXY', fx, fy, m.r(42.5), m.r(20), ('Y', 'B', 'A', 'X'))
    p.parts['ABXY_R'] = (m.r(42.5), m.r(20))
    for s, lb, lt in ((-1, 'LB', 'LT'), (1, 'RB', 'RT')):
        p.text(*m.d(s * 214, 139.5), lb, 14)
        p.text(*m.d(s * 212, 126.3), lt, 16)
    p.parts['L1'], p.parts['R1'] = m.d(-214, 139.5), m.d(214, 139.5)
    p.parts['L2'], p.parts['R2'] = m.d(-212, 126.3), m.d(212, 126.3)
    return p


PADS = (('xbox', xbox), ('ps5', dualsense), ('ps4', dualshock4), ('deck', deck), ('sc', steam_controller),
        ('sc1', steam_controller_2015), ('elite', lambda: xbox(elite=True)))


def write_png(path, rgba):
    """An RGBA image as a PNG whose rows are all unfiltered (filter type 0)."""
    w, h = rgba.size
    raw = rgba.tobytes()
    rows = b''.join(b'\0' + raw[y * w * 4:(y + 1) * w * 4] for y in range(h))

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    png = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) +
           chunk(b'IDAT', zlib.compress(rows, 9)) + chunk(b'IEND', b''))
    Path(path).write_bytes(png)


def main():
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    parts = {}
    for name, make in PADS:
        p = make()
        write_png(OUT_DIR / f'{name}.png', tint(p.image()))
        parts[name] = {k: [round(float(c), 2) for c in v] for k, v in sorted(p.parts.items())}
        print(name, sorted(p.parts))
    (OUT_DIR / 'parts.json').write_text(json.dumps(parts, indent=1) + '\n', encoding='utf-8', newline='\n')


if __name__ == '__main__':
    sys.exit(main())
