"""Give the menu's typefaces lining figures: the digits' character map entries point at the fonts' own lining forms.

Alegreya and Alegreya Sans draw old-style figures by default (a "1" and a "0" as tall as a small letter, a "6" rising
above them), and their lining figures ("zero.lf" ...) are alternates an application reaches through the OpenType
feature lnum. Neither ImGui (the in-game menu, runtime/ui/menu.cpp) nor Tk on Windows (the launcher,
installer/gui_oot.py) applies OpenType features, so a frame rate read "106" with a small "10" and a tall "6". This
changes only the cmap: U+0030-0039 name the lining glyphs, which the fonts already hold; the outlines are untouched.

The SIL Open Font License allows a modified version under the same name when the copyright statement reserves none,
as Alegreya's does not (runtime/ui/fonts/LICENSE-Alegreya.txt); THIRD_PARTY_NOTICES.md says what was changed.

Run from the repository's root with fontTools: python tools/font_lining_figures.py. Running it again changes nothing.
"""
from pathlib import Path

from fontTools.ttLib import TTFont

FONTS = ('AlegreyaSans-Regular.ttf', 'AlegreyaSans-Medium.ttf', 'AlegreyaSans-Bold.ttf', 'AlegreyaSC-ExtraBold.ttf')
DIGITS = ('zero', 'one', 'two', 'three', 'four', 'five', 'six', 'seven', 'eight', 'nine')


def lining(path):
    font = TTFont(path)
    glyphs = set(font.getGlyphOrder())
    missing = [d for d in DIGITS if d + '.lf' not in glyphs]
    if missing:
        raise SystemExit(f'{path.name}: no lining form of {", ".join(missing)}')
    changed = 0
    for table in font['cmap'].tables:
        for i, name in enumerate(DIGITS):
            code = 0x30 + i
            if code in table.cmap and table.cmap[code] != name + '.lf':
                table.cmap[code] = name + '.lf'
                changed += 1
    if changed:
        font.save(path)
    return changed


def main():
    folder = Path(__file__).resolve().parent.parent / 'runtime' / 'ui' / 'fonts'
    for name in FONTS:
        n = lining(folder / name)
        print(f'{name}: {n} map entries changed' if n else f'{name}: lining figures already')


if __name__ == '__main__':
    main()
