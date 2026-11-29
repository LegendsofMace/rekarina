"""The pictures of Rekarina's launcher window (installer/gui_oot.py), written to installer/art/.

    python tools/make_launcher_art.py

The look is the "night forest" of the 2.0 redesign: our own painting of a forest clearing at night with a clay ocarina
on a mossy stone behind everything, dark glass for what sits over it (plates, rows, cards, the lists that open), amber
for the one thing to press next and for progress, cream text, and the in-game menu's white cursor with its pale glow.
Nothing here comes from the game: the painting (tools/data/launcher-night.jpg) was made for this port with an image
generator from our own sketch, and the logo is tools/make_rekarina_logo.py's.

Every shape is drawn at four times its size and scaled down, so the rounded corners are smooth: the window's toolkit
draws no rounded or soft shape itself. The plates are strips 600 pixels wide; the window cuts one to the width a
button needs and keeps the strip's right end, its rounded corners included, as its edge (gui_oot.py plate_image).
Cards and lists are made as tall as their text by repeating a band of their middle (gui_oot.py tall_plate). Sizes are
those of the 1120 x 700 window (STAGE in gui_oot.py).
"""
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter

import make_rekarina_logo as logo_tool

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'installer' / 'art'
W, H, BAR, STATUS = 1120, 700, 64, 46   # the window, its top bar, the status line along its bottom
STRIP = 600
SS = 4                                  # drawn at this many times the size, then scaled down

NIGHT = (11, 16, 12)
GLASS = (12, 17, 13)                    # the dark glass over the painting
CLAY = (232, 219, 189)                  # the ocarina's cream: text and hairlines
AMBER, AMBER_HOT, AMBER_EDGE = (238, 164, 58), (246, 181, 83), (245, 192, 106)
MOSS = (167, 192, 140)
ON_AMBER, OFF_TEXT = (31, 20, 6), (111, 108, 92)   # the words on an amber plate; on a plate that cannot be pressed
DIM = (157, 154, 132)
RED = (184, 67, 47)


def cover(im, size, focus=(0.5, 0.5)):
    k = max(size[0] / im.width, size[1] / im.height)
    im = im.resize((round(im.width * k) + 1, round(im.height * k) + 1), Image.LANCZOS)
    x = round((im.width - size[0]) * focus[0])
    y = round((im.height - size[1]) * focus[1])
    return im.crop((x, y, x + size[0], y + size[1]))


def gradient(size, stops, horizontal=False):
    """A gradient of RGBA stops [(t, (r, g, b, a)), ...] along x (horizontal) or y."""
    n = size[0] if horizontal else size[1]
    line = Image.new('RGBA', (n, 1) if horizontal else (1, n))
    px = line.load()
    for i in range(n):
        t = i / max(1, n - 1)
        for (t0, c0), (t1, c1) in zip(stops, stops[1:]):
            if t0 <= t <= t1:
                k = (t - t0) / max(1e-6, t1 - t0)
                c = tuple(round(a + (b - a) * k) for a, b in zip(c0, c1))
                px[(i, 0) if horizontal else (0, i)] = c
                break
    return line.resize(size, Image.NEAREST)


def rounded(size, radius, fill, edge=None, edge_w=1):
    """A rounded box of `size` with a hairline edge, drawn large and scaled down so its corners are smooth."""
    big = Image.new('RGBA', (size[0] * SS, size[1] * SS), (0, 0, 0, 0))
    d = ImageDraw.Draw(big)
    box = (0, 0, size[0] * SS - 1, size[1] * SS - 1)
    d.rounded_rectangle(box, radius * SS, fill=fill)
    if edge:
        d.rounded_rectangle(box, radius * SS, outline=edge, width=edge_w * SS)
    return big.resize(size, Image.LANCZOS)


def glass(size, radius, alpha=205, edge_alpha=40, hot=False):
    a = min(255, alpha + (20 if hot else 0))
    fill = (GLASS[0] + (14 if hot else 0), GLASS[1] + (16 if hot else 0), GLASS[2] + (13 if hot else 0), a)
    return rounded(size, radius, fill, CLAY + (edge_alpha + (40 if hot else 0),))


def amber(size, radius, hot=False):
    return rounded(size, radius, (AMBER_HOT if hot else AMBER) + (255,), (AMBER_EDGE if not hot else (255, 222, 160)) + (255,))


def pill(size, alpha):
    return rounded(size, size[1] // 2, CLAY + (alpha,)) if alpha else Image.new('RGBA', size, (0, 0, 0, 0))


def cursor(size, radius=12, margin=14):
    """The game's cursor for a box of `size`: a white rounded frame with a pale glow outside it, on a picture `margin`
    larger on every side."""
    w, h = size[0] + margin * 2, size[1] + margin * 2
    glow = Image.new('RGBA', (w * SS, h * SS), (0, 0, 0, 0))
    ImageDraw.Draw(glow).rounded_rectangle(((margin - 5) * SS, (margin - 5) * SS, (margin + size[0] + 5) * SS,
                                            (margin + size[1] + 5) * SS), (radius + 5) * SS,
                                           outline=(200, 220, 255, 200), width=6 * SS)
    glow = glow.resize((w, h), Image.LANCZOS).filter(ImageFilter.GaussianBlur(5))
    frame = Image.new('RGBA', (w * SS, h * SS), (0, 0, 0, 0))
    ImageDraw.Draw(frame).rounded_rectangle(((margin - 3) * SS, (margin - 3) * SS, (margin + size[0] + 2) * SS,
                                             (margin + size[1] + 2) * SS), (radius + 3) * SS,
                                            outline=(255, 255, 255, 255), width=2 * SS)
    glow.alpha_composite(frame.resize((w, h), Image.LANCZOS))
    return glow


def tinted_logo(height, colour):
    font = logo_tool.default_font()
    im = logo_tool.logo(font, 300)
    im = im.crop(im.getbbox())
    im = im.resize((round(im.width * height / im.height), height), Image.LANCZOS)
    out = Image.new('RGBA', im.size, colour + (0,))
    out.putalpha(im.getchannel('A'))
    return out


BIG_W, BIG_H = 1920, 1200   # the painting's size: a window up to this size shows it whole; beyond, its edges fade to night


def painting(size, focus):
    return cover(Image.open(ROOT / 'tools' / 'data' / 'launcher-night.jpg').convert('RGB'), size, focus).convert('RGBA')


def vignette(im, depth):
    """The picture's edges faded to the night colour over `depth` pixels, so a window larger than the picture shows no
    edge where it ends."""
    w, h = im.size
    mask = Image.new('L', (w, h), 255)
    d = ImageDraw.Draw(mask)
    for i in range(depth):
        v = round(255 * (i / depth) ** 1.6)
        d.rectangle((i, i, w - 1 - i, h - 1 - i), outline=v)
    night = Image.new('RGBA', (w, h), NIGHT + (255,))
    return Image.composite(im, night, mask)


def background(page):
    """The painting behind the window, larger than the window so it can be resized (gui_oot.py on_resize keeps the
    1120 x 700 layout in its middle). Home: the clearing with the ocarina at the right, sharp. A page (Mods, Saves,
    the step list): the same painting much darker and soft, made at half size (the window doubles it): the rows read
    over it. The shades that belong to the window's edges (the dark left under the home screen's text, the top bar,
    the status line) are pictures of their own (main)."""
    if page:
        im = painting((BIG_W // 2, BIG_H // 2), (0.62, 0.55)).filter(ImageFilter.GaussianBlur(3))
        im.alpha_composite(Image.new('RGBA', im.size, NIGHT + (176,)))
        return vignette(im, 120).convert('RGB')
    im = painting((BIG_W, BIG_H), (0.62, 0.55))
    im.alpha_composite(gradient((BIG_W, BIG_H), [(0, NIGHT + (60,)), (0.35, NIGHT + (0,)), (0.8, NIGHT + (0,)),
                                                 (1, NIGHT + (90,))]))
    return vignette(im, 260).convert('RGB')


def strips(im, n):
    w = im.width // n
    return [im.crop((i * w, 0, (i + 1) * w, im.height)) for i in range(n)]


def shade_left():
    """The dark at the window's left, under the home screen's text: anchored to the window's left edge."""
    return gradient((820, BIG_H), [(0, NIGHT + (238,)), (0.6, NIGHT + (158,)), (0.88, NIGHT + (30,)), (1, NIGHT + (0,))], True)


def shade_right():
    return gradient((420, BIG_H), [(0, NIGHT + (0,)), (1, NIGHT + (90,))], True)


def top_bar():
    """A soft dark band along the window's top, which the window is dragged by."""
    return gradient((2560, BAR + 24), [(0, NIGHT + (170,)), (0.7, NIGHT + (90,)), (1, NIGHT + (0,))])


def status_bar():
    """The status line along the home screen's bottom, with the dark rising into the picture above it."""
    im = Image.new('RGBA', (2560, 180 + STATUS), (0, 0, 0, 0))
    im.alpha_composite(gradient((2560, 180), [(0, NIGHT + (0,)), (1, NIGHT + (150,))]), (0, 0))
    band = Image.new('RGBA', (2560, STATUS), NIGHT + (220,))
    ImageDraw.Draw(band).line((0, 0, 2560, 0), fill=CLAY + (28,))
    im.alpha_composite(band, (0, 180))
    return im


def step_row(width, cell, dim, hot=False):
    """A row of a list (the steps, the mods, the saves): dark glass with the value's darker cell at its right."""
    im = glass((width, 46), 11, 190 if dim else 214, 30 if dim else 40, hot=hot)
    im.alpha_composite(rounded((cell, 38), 8, (4, 7, 5, 200)), (width - cell - 4, 4))
    return im


def icon(name, colour, size=20):
    """The small stroke pictures of the window: drawn on a 24-unit grid, large, then scaled down."""
    k = size * SS / 24
    im = Image.new('RGBA', (size * SS, size * SS), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    w = round(1.8 * k)
    p = lambda *pts: [(x * k, y * k) for x, y in pts]   # noqa: E731
    line = lambda *pts: d.line(p(*pts), fill=colour, width=w, joint='curve')   # noqa: E731
    if name == 'folder':
        line((3, 7), (3, 18), (21, 18), (21, 9), (11.5, 9), (9.5, 6.5), (3, 6.5), (3, 7))
    elif name == 'report':
        line((12, 3.5), (21, 19.5), (3, 19.5), (12, 3.5))
        line((12, 10), (12, 14))
        d.ellipse([(11 * k, 16.2 * k), (13 * k, 18.2 * k)], fill=colour)
    elif name == 'globe':
        d.ellipse(p((3, 3), (21, 21)), outline=colour, width=w)
        line((3, 12), (21, 12))
        d.ellipse(p((8, 3), (16, 21)), outline=colour, width=w)
    elif name == 'chev':
        line((6, 9.5), (12, 15.5), (18, 9.5))
    elif name == 'dots':
        for x in (5, 12, 19):
            d.ellipse([((x - 1.9) * k, 10.1 * k), ((x + 1.9) * k, 13.9 * k)], fill=colour)
    elif name == 'min':
        line((6, 12.5), (18, 12.5))
    elif name == 'close':
        line((7, 7), (17, 17))
        line((17, 7), (7, 17))
    elif name == 'card':
        line((4, 7), (20, 7), (20, 17), (4, 17), (4, 7))
        for x in (8, 12, 16):
            line((x, 7), (x, 4))
            line((x, 17), (x, 20))
    elif name == 'picture':
        line((3, 5), (21, 5), (21, 19), (3, 19), (3, 5))
        line((3, 15), (8, 10), (13, 15), (16, 12), (21, 17))
    elif name == 'layers':
        line((12, 3), (21, 8), (12, 13), (3, 8), (12, 3))
        line((3, 13), (12, 18), (21, 13))
    elif name == 'mods':
        line((9, 3), (15, 3), (15, 7), (19, 7), (19, 13), (15, 13), (15, 17), (9, 17), (9, 13), (5, 13), (5, 7), (9, 7),
             (9, 3))
    elif name == 'file':
        line((6, 3), (14, 3), (18, 7), (18, 21), (6, 21), (6, 3))
        line((9, 12), (15, 12))
        line((9, 16), (15, 16))
    elif name == 'rebuild':
        d.arc(p((4, 4), (20, 20)), 200, 340, fill=colour, width=w)
        d.arc(p((4, 4), (20, 20)), 20, 160, fill=colour, width=w)
        line((4, 6), (4.3, 10.2), (8.5, 9.6))
        line((20, 18), (19.7, 13.8), (15.5, 14.4))
    elif name == 'trash':
        line((4, 7), (20, 7))
        line((9, 7), (9, 4), (15, 4), (15, 7))
        line((6, 7), (7, 20), (17, 20), (18, 7))
    elif name == 'play':
        d.polygon(p((8, 5), (19, 12), (8, 19)), fill=colour)
    elif name == 'up':
        line((12, 19.5), (12, 5))
        line((6, 11), (12, 5), (18, 11))
    elif name == 'down':
        line((12, 4.5), (12, 19))
        line((6, 13), (12, 19), (18, 13))
    elif name == 'back':
        line((19.5, 12), (5, 12))
        line((11, 6), (5, 12), (11, 18))
    elif name == 'pencil':
        line((4, 20), (4.5, 15.5), (15.5, 4.5), (19.5, 8.5), (8.5, 19.5), (4, 20))
        line((13, 7), (17, 11))
    elif name == 'plus':
        line((12, 5), (12, 19))
        line((5, 12), (19, 12))
    elif name == 'zip':
        line((6, 3), (18, 3), (18, 21), (6, 21), (6, 3))
        for y in (5.5, 8.5):
            line((11, y), (13, y))
        line((10.5, 11.5), (13.5, 11.5), (13.5, 16), (10.5, 16), (10.5, 11.5))
    elif name == 'folder-plus':
        line((3, 7), (3, 18), (21, 18), (21, 9), (11.5, 9), (9.5, 6.5), (3, 6.5), (3, 7))
        line((12, 11), (12, 16))
        line((9.5, 13.5), (14.5, 13.5))
    elif name == 'history':
        d.arc(p((4, 4), (20, 20)), 150, 450, fill=colour, width=w)
        line((4.2, 7), (4.6, 11.4), (8.8, 10.6))
        line((12, 8), (12, 12), (15, 14))
    elif name == 'import':
        line((4, 14), (4, 20), (20, 20), (20, 14))
        line((12, 3.5), (12, 15))
        line((7.5, 10.5), (12, 15), (16.5, 10.5))
    elif name == 'download':
        line((12, 3.5), (12, 15))
        line((7.5, 10.5), (12, 15), (16.5, 10.5))
        line((5, 20), (19, 20))
    elif name == 'log':
        line((5, 6.5), (19, 6.5))
        line((5, 12), (19, 12))
        line((5, 17.5), (13, 17.5))
    elif name == 'swap':
        line((4, 8), (18, 8))
        line((14.5, 4.5), (18, 8), (14.5, 11.5))
        line((20, 16), (6, 16))
        line((9.5, 12.5), (6, 16), (9.5, 19.5))
    elif name == 'check':
        line((5, 12.5), (10, 17.5), (19.5, 7))
    elif name == 'external':
        line((14, 4), (20, 4), (20, 10))
        line((20, 4), (11, 13))
        line((18, 14), (18, 20), (4, 20), (4, 6), (10, 6))
    return im.resize((size, size), Image.LANCZOS)


def step_mark(state, size=22):
    """The mark of a step in the list: done (a moss disc with a check), running (an amber ring round an amber dot),
    failed (a red disc with a cross), waiting (a faint ring)."""
    big = Image.new('RGBA', (size * SS, size * SS), (0, 0, 0, 0))
    d = ImageDraw.Draw(big)
    s, k = size * SS, size * SS / 22
    w = round(2 * k)
    if state == 'done':
        d.ellipse((0, 0, s - 1, s - 1), fill=MOSS + (255,))
        d.line([(6 * k, 11.5 * k), (9.5 * k, 15 * k), (16 * k, 7.5 * k)], fill=NIGHT + (255,), width=round(2.4 * k), joint='curve')
    elif state == 'running':
        d.ellipse((w, w, s - 1 - w, s - 1 - w), outline=AMBER + (255,), width=w)
        d.ellipse((7 * k, 7 * k, 15 * k, 15 * k), fill=AMBER + (255,))
    elif state == 'failed':
        d.ellipse((0, 0, s - 1, s - 1), fill=(231, 160, 143, 255))
        d.line([(7.5 * k, 7.5 * k), (14.5 * k, 14.5 * k)], fill=NIGHT + (255,), width=round(2.4 * k))
        d.line([(14.5 * k, 7.5 * k), (7.5 * k, 14.5 * k)], fill=NIGHT + (255,), width=round(2.4 * k))
    else:
        d.ellipse((w, w, s - 1 - w, s - 1 - w), outline=DIM + (150,), width=w)
    return big.resize((size, size), Image.LANCZOS)


def dot(colour, size=14, hollow=False):
    big = Image.new('RGBA', (size * SS, size * SS), (0, 0, 0, 0))
    d = ImageDraw.Draw(big)
    if hollow:
        d.ellipse((SS, SS, size * SS - SS - 1, size * SS - SS - 1), outline=colour + (255,), width=2 * SS)
    else:
        d.ellipse((0, 0, size * SS - 1, size * SS - 1), fill=colour + (255,))
    return big.resize((size, size), Image.LANCZOS)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    for old in ('sheet', 'logo-ink', 'play76', 'play76-hot', 'cursor-play', 'fill', 'bar', 'bg'):   # pictures of the look before 2.0
        (OUT / f'{old}.png').unlink(missing_ok=True)
    pictures = {
        # the home screen's painting in three strips of 640: one file of it would be over the repository's limit
        **{f'bg-{i}': strip for i, strip in enumerate(strips(background(False), 3))},
        'bg-page': background(True),
        'shade-left': shade_left(), 'shade-right': shade_right(), 'top-bar': top_bar(), 'status-bar': status_bar(),
        'logo': tinted_logo(28, CLAY),
        # what is pressed: dark glass plates, lighter under the pointer
        'plate46': glass((STRIP, 46), 12), 'plate46-hot': glass((STRIP, 46), 12, hot=True),
        'plate40': glass((STRIP, 40), 10), 'plate40-hot': glass((STRIP, 40), 10, hot=True),
        # the one thing to press next: amber
        'play': amber((STRIP, 62), 14), 'play-hot': amber((STRIP, 62), 14, True),
        'play-off': rounded((STRIP, 62), 14, (12, 17, 13, 150), CLAY + (70,)),
        'go40': amber((STRIP, 40), 10), 'go40-hot': amber((STRIP, 40), 10, True),
        # the top bar's pages: a pill behind the open one, a fainter one under the pointer
        'nav': pill((STRIP, 36), 0), 'nav-hot': pill((STRIP, 36), 20),
        'navon': pill((STRIP, 36), 38), 'navon-hot': pill((STRIP, 36), 50),
        # the window's own minimise and close (Windows): nothing until the pointer is over them; close turns red
        'wc': pill((STRIP, 32), 0), 'wc-hot': rounded((STRIP, 32), 9, CLAY + (30,)),
        'wcx': pill((STRIP, 32), 0), 'wcx-hot': rounded((STRIP, 32), 9, RED + (255,)),
        # a choice in an opened list (the language, the "more" list): lit under the pointer
        'item': pill((STRIP, 38), 0), 'item-hot': rounded((STRIP, 38), 10, CLAY + (26,)),
        'row': step_row(1052, 327, False), 'row-dim': step_row(1052, 327, True),
        'row-hot': step_row(1052, 327, False, hot=True),   # the step that runs
        # a progress bar: its track and its amber fill, cut to the share done (gui_oot.py bar_image)
        'bar-track': rounded((1100, 6), 3, CLAY + (40,)), 'bar-fill': rounded((1100, 6), 3, AMBER + (255,)),
        'step-done': step_mark('done'), 'step-running': step_mark('running'), 'step-failed': step_mark('failed'),
        'step-waiting': step_mark('waiting'),
        'form-row': step_row(1052, 480, False),   # a row of the setup's form: a wider cell for its field
        'form-row-hot': step_row(1052, 480, False, hot=True),
        'total': glass((1052, 44), 12, 228, 34),
        'card': glass((322, 160), 16, 214, 36),
        'card-steps': glass((380, 160), 16, 214, 36),   # the finish screen's list of steps
        'card-amber': rounded((322, 160), 16, GLASS + (222,), AMBER + (150,)),
        'pop': rounded((380, 160), 14, (13, 19, 14, 255), CLAY + (56,)),   # opaque: nothing under a list shows through
        'tip': rounded((STRIP, 28), 8, (13, 19, 14, 255), CLAY + (70,)),   # a picture plate's name over it
        'cursor-cell': cursor((329, 46)),
        'dot-moss': dot(MOSS), 'dot-amber': dot(AMBER), 'dot-off': dot(DIM, hollow=True), 'dot-red': dot((231, 160, 143)),
        'pick-on': dot(AMBER, 10), 'pick-off': dot(DIM, 10, True),
    }
    for name, colour in (('folder', AMBER), ('report', AMBER), ('play', AMBER), ('globe', DIM), ('chev', DIM), ('dots', CLAY),
                         ('min', DIM), ('close', DIM), ('card', DIM), ('picture', DIM), ('layers', DIM), ('mods', AMBER),
                         ('file', DIM), ('rebuild', DIM), ('trash', (231, 160, 143))):
        pictures['ic-' + name] = icon(name, colour + (255,), 18 if name in ('card', 'picture', 'layers', 'mods') else 20)
    # a button's picture beside or instead of its words (gui_oot.py Plate.give_icon): cream on the glass plates, dark on
    # the amber ones, dim while the button cannot be pressed
    for name in ('up', 'down', 'back', 'pencil', 'plus', 'zip', 'folder', 'folder-plus', 'trash', 'history', 'import',
                 'download', 'log', 'report', 'swap', 'check', 'close', 'external', 'rebuild', 'play'):
        for variant, colour in (('', CLAY), ('-dark', ON_AMBER), ('-off', OFF_TEXT)):
            pictures[f'b-{name}{variant}'] = icon(name, colour + (255,), 18)
    for name, im in pictures.items():
        im.save(OUT / f'{name}.png')
    print(f'wrote {len(pictures)} pictures to {OUT}')


if __name__ == '__main__':
    main()
