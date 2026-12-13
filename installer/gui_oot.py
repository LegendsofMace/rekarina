"""The Rekarina launcher and setup window: python -m installer.gui_oot

The player's whole path in one window: choose the folder with the OoT dump, choose where the game goes,
press Start, watch the steps, press Play. Once the game is built the window opens on its home screen instead: Play, the
mods (a page of its own: the list of the mods folder with a switch per mod, their order, adding and taking out, and the
rebuild a mod's code patch asks for; mods.py), the saves (a page of the game folder's playthroughs, to switch between
them and start a new one, the game's own backups of the save, and the saves of this game found in the emulators' and
the other ports' folders, copied into the game folder keeping the one they replace; saves.py), the settings file, the
game's folder, the way back to the form for a rebuild, and three lines about this machine: the graphics card the setup
found and the first settings it chose for it (components.py), the optional libraries that are still missing with a
Retry, and whether a newer Rekarina is out, with Update now and its release notes (update.py).
The folders are remembered between runs (launcher.json in the user's application data). A front end over
`python -m installer.oot` (oot.py), built on the TotK window (gui.py: the run of the setup, the
language switch and the event model are its); this file adds the home screen, the launcher's own jobs (the update, the
component download: they run in a thread and feed the same step list), the time column of the step list (eta.py) and
replaces the form, the finish screen and the look. Text: installer/text/<lang>.json, ids "ui.oot_*", "step.oot_*",
"oot.*", "update.*", "preset.*", "comp.*", "eta.*", "ui.mods_*", "mods.*", "ui.saves_*", "saves.*".

The look is the in-game menu's (runtime/ui/menu.cpp): its colours, its typeface, its rows with a dark value cell, its
white cursor. The keyboard works as in the game's menus: on the drawn screens the arrow keys and Tab move the cursor
over the plates and Enter or the space bar presses the one it is on; on the form and the finish screen Tab walks the
fields and buttons, Enter presses the button it is on (in a field: Start) and Esc goes back. On the Mods page Up and
Down walk the list, Enter or the space bar switches the mod, Left, Right and Tab reach the plates; the Saves page
works the same way, with Enter acting on the chosen row (Switch, Restore, Import).

    --lang <code>                window language, one of guilogic.UI_LANGUAGES (default: the Windows display language)
    --game DIR --dest DIR        fill the form (a shortcut or a test)
    --toolchain DIR              passed on to installer.oot (a checkout has no compiler of its own)
    --rebuild DIR                the game passes it at its start when the mods of game folder DIR hold code patches it
                                 was built without (build-cache/rebuild.txt, installer/oot.py): the build starts at once
    --after-update               the launcher exe passes it after swapping an update in: the leftovers are removed and
                                 the setup runs on the remembered game folder
    --selftest [--shots DIR]     draw every screen in English and Russian with sample events and close; on Windows
                                 the window is never seen and never takes the keyboard (shots.py)
"""
import argparse
import json
import os
import queue
import re
import shutil
import subprocess
import sys
import threading
import time
import tkinter as tk
import webbrowser
from dataclasses import dataclass
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

from . import components, eta, fgmod, ini, mods, net, oot, saves, setup_report, shaderjob, uninstall, update
from . import shots as screenshots
from . import state as statefile
from tkinter import font as tkfont

from .gui import App, GLYPH, POLL_MS, fix_tcl_paths, grab, open_folder_window
from .guilogic import UI_LANGUAGES, Model, amount, describe_event, parse_line, system_language, windows_ui_language

# ---- theme ---------------------------------------------------------------------------------------------------------
# Everything about the look is in this block: the colours, the fonts, and how each kind of widget is drawn. The rest
# of the file only names a colour, a font ('RekText', 'RekTitle', ...) or a style ('Go.TButton', 'Row.TLabel', ...) of
# it, so a new look is a change to this block alone.
#
# The look is the "night forest" of the 2.0 redesign (design/redesign-2.0): our painting of a forest clearing at night
# with a clay ocarina behind everything, dark glass over it for what is pressed and read, amber for the one thing to
# press next and for progress, cream text, and the in-game menu's white cursor with its pale glow. The pictures are
# tools/make_launcher_art.py's; the colours below are theirs, for what the toolkit paints itself (the form, the finish
# screen, the log).
NIGHT = '#0b100c'                                      # the window behind the picture
PANEL, PANEL_EDGE = '#111813', '#2c382d'               # dark glass: the form's and the finish screen's panel and its edge
DESC = '#18201a'                                       # a notice on the panel (the total line's picture)
BAND = '#0f1510'                                       # the top bar, where the toolkit has to paint a piece of it
ROW, ROW_HOT, ROW_EDGE = '#18211a', '#223024', '#36463a'   # a row of the form, under the pointer, its edge
INSET, INSET_HOT = '#080b09', '#131a15'                # the value cell of a row, entry fields; under the pointer
AMBER, AMBER_HOT, AMBER_EDGE = '#eea43a', '#f6b553', '#f5c06a'
ON_AMBER = '#1f1406'                                   # text on amber
AMBER_DEEP = '#9a6418'                                 # amber under cream text: a running step's bar, a selection
CREAM, SOFT, DIM = '#e8dbbd', '#cfc8ae', '#9d9a84'     # the ocarina's cream; small print; what waits
MOSS = '#a7c08c'                                       # ready, done
OFF_PLATE, OFF_TEXT = '#141a15', '#6f6c5c'             # a button that cannot be pressed now
PLATE_SHADE = '#050806'                                # the soft shadow under a plate's text
DONE_TEXT, RED, NOTE = MOSS, '#e7a08f', AMBER
FORM_W, FINISH_W, PANEL_PAD = 880, 860, 24             # the panel's width on the form and on the finish screen
WRAP = FORM_W - 2 * PANEL_PAD - 4                      # the width text is wrapped to on the form, in pixels
FINISH_WRAP = FINISH_W - 2 * PANEL_PAD - 4

# The typefaces are Alegreya Sans for what is read and Alegreya SC for titles and what is pressed (SIL Open Font
# License, runtime/ui/fonts/LICENSE-Alegreya.txt), loaded from the runtime's sources (a release carries them) for this
# process alone. A language they have no letters for takes the Windows interface face of its script. Off Windows a
# process cannot load a font file of its own: the window takes the system's faces there.
TEXT_FONT, TEXT_FONT_MEDIUM, HEAD_FONT = 'Alegreya Sans', 'Alegreya Sans Medium', 'Alegreya SC ExtraBold'
FONT_FILES = ('AlegreyaSans-Regular.ttf', 'AlegreyaSans-Medium.ttf', 'AlegreyaSans-Bold.ttf', 'AlegreyaSC-ExtraBold.ttf')
FONT_DIR = ('ui', 'fonts')   # under runtime/
SCRIPT_FONTS = {'ja': 'Yu Gothic UI', 'ko': 'Malgun Gothic', 'zh-Hans': 'Microsoft YaHei UI',
                'zh-Hant': 'Microsoft JhengHei UI'}
# name: (points, set in bold, the heading face)
FONTS = {'RekText': (11, False, False), 'RekSmall': (10, False, False), 'RekBody': (12, False, False),
         'RekStrong': (11, True, False), 'RekPlate': (13, False, True), 'RekPlay': (19, False, True),
         'RekTitle': (19, False, True), 'RekTitleSmall': (15, False, True), 'RekHead': (17, False, True),
         'RekHero': (34, False, True), 'RekNav': (13, False, True)}
MARK_FONT = 'Segoe UI Symbol'   # the step marks (gui.py GLYPH): named, or Tk takes them from whatever face it finds first


def load_menu_font(runtime):
    """Make the window's typefaces known to this process (Windows: private fonts, gone with the process). True when
    they can be used."""
    if os.name != 'nt':
        return False
    ok = True
    for name in FONT_FILES:
        path = Path(runtime).joinpath(*FONT_DIR, name)
        try:
            import ctypes
            ok = path.is_file() and ctypes.windll.gdi32.AddFontResourceExW(str(path), 0x10, 0) > 0 and ok   # FR_PRIVATE
        except (OSError, AttributeError):
            ok = False
    return ok


def set_fonts(root, lang, menu_font, base):
    """The window's named fonts for a window language, made or changed in place: every widget and every line on the
    stage names one of them, so a language switch reaches all of them at once. Returns {name: font}; the caller
    keeps it (Tk drops a named font nobody holds)."""
    known = set(tkfont.families(root))
    script = SCRIPT_FONTS.get(lang)
    if script and script in known:          # Japanese, Korean, Chinese: the script's own face for everything
        text, strong, head, head_weight = script, script, script, 'bold'
    elif menu_font and TEXT_FONT in known:  # Alegreya, loaded from the runtime's sources
        text = TEXT_FONT_MEDIUM if TEXT_FONT_MEDIUM in known else TEXT_FONT
        strong, head, head_weight = TEXT_FONT, HEAD_FONT if HEAD_FONT in known else TEXT_FONT, 'normal'
    else:                                   # the system's faces (Linux, or the files are missing)
        serif = next((f for f in ('DejaVu Serif', 'Georgia', 'Noto Serif') if f in known), base)
        text, strong, head, head_weight = base, base, serif, 'bold'
    fonts = {}
    marks = MARK_FONT if MARK_FONT in known else base
    # The objects that made the fonts stay with the window: a tkinter Font made by name deletes its Tk font when it is
    # collected, so the first call's objects, dropped when a language switch replaced the caller's dict with objects
    # found by name, took the fonts out of Tk with them, and the next lookup by name failed ("named font RekText does
    # not already exist": the launcher closed at a language switch on Linux, a tester's rc.30, 2026-11-29).
    held = getattr(root, '_rek_fonts', None)
    if held is None:
        held = root._rek_fonts = {}
    for name, (size, bold, heading) in list(FONTS.items()) + [('RekMark', (11, False, None))]:
        if heading is None:
            options = {'family': marks, 'size': size, 'weight': 'normal'}
        elif heading:
            options = {'family': head, 'size': size, 'weight': head_weight}
        else:
            options = {'family': strong if bold else text, 'size': size, 'weight': 'bold' if bold else 'normal'}
        font = held.get(name)
        if font is not None:
            try:
                font.configure(**options)
            except tk.TclError:   # gone from Tk all the same: made again below
                font = None
        if font is None:
            try:
                font = tkfont.nametofont(name, root=root)
                font.configure(**options)
            except tk.TclError:
                font = tkfont.Font(root=root, name=name, **options)
            held[name] = font
        fonts[name] = font
    return fonts


def text_lift(root, font):
    """How many pixels a one-line text in `font` set by its middle (a canvas text anchored 'w', 'e' or 'center'; the
    text of a ttk field or button, which ttk sets the same way) has to go up for its letters to look centred on that
    middle. Tk centres the line's whole height on it, the part under the baseline (the descent) included, and
    Alegreya's descent is deep: its letters came out 2 pixels low at the text's sizes and 3 at the larger ones, under
    the middle of the plate, the row or the picture beside them. The letters' optical middle is taken halfway between
    the middles of the capitals and of the small letters: 0.3 of the size above the baseline, as measured on the
    window's pictures of Alegreya (its drawn capitals and small letters come out a little taller than the font's 0.64
    and 0.46 em say) and as the system's faces give it (about 0.7 and 0.5 em)."""
    f = tkfont.nametofont(font, root=root)
    ascent, descent = f.metrics('ascent'), f.metrics('descent')
    size = f.actual('size')
    px = -size if size < 0 else size * root.winfo_fpixels('1p')
    return max(0, round(ascent - (ascent + descent) // 2 - 0.3 * px))


def lift_field_text(root):
    """The text of the fields, the drop-downs and the Browse cells up by its font's text_lift, as the canvas's text:
    ttk sets it in the middle of what the padding leaves, descent included. The padding's top gives the lift to its
    bottom, so a field keeps its height. Again after the fonts change (a language with its own face)."""
    s = ttk.Style(root)
    t = text_lift(root, 'RekText')
    for style in ('TEntry', 'TCombobox'):
        s.configure(style, padding=(8, 5 - t, 8, 5 + t))
    s.configure('Cell.TButton', padding=(12, max(0, 2 - t), 12, 2 + t))


def theme(root):
    """ttk's clam theme recoloured; the native Windows theme draws its own buttons and takes no colours."""
    root.configure(background=NIGHT)
    s = ttk.Style(root)
    s.theme_use('clam')
    s.configure('.', background=PANEL, foreground=CREAM, fieldbackground=INSET, bordercolor=ROW_EDGE, lightcolor=ROW_EDGE,
                darkcolor=ROW_EDGE, troughcolor=INSET, focuscolor=CREAM, font='RekText')
    s.configure('TFrame', background=PANEL)
    s.configure('TLabel', background=PANEL, foreground=CREAM)
    s.configure('Band.TFrame', background=BAND)
    s.configure('Panel.TFrame', background=PANEL, bordercolor=PANEL_EDGE, lightcolor=PANEL_EDGE, darkcolor=PANEL_EDGE,
                relief='solid', borderwidth=1)
    s.configure('Title.TLabel', background=PANEL, font='RekHead', foreground=CREAM)
    s.configure('Dim.TLabel', foreground=SOFT)
    s.configure('Notice.TLabel', background=DESC, foreground=SOFT, padding=(14, 10))
    s.configure('Err.TLabel', foreground=RED)
    s.configure('Hint.TLabel', foreground=NOTE)                               # the form's "this folder is updated" line
    s.configure('StepDone.TLabel', foreground=DONE_TEXT)                      # the finish screen's list of steps
    s.configure('StepFailed.TLabel', foreground=RED)
    s.configure('StepWait.TLabel', foreground=DIM)
    # a row of the form, like a setting in the game: its name on a khaki strip, its value in a dark cell at the right.
    # The whole row is lighter while the pointer is anywhere on it (RekarinaApp.hover_rows): its widgets then carry
    # ttk's 'user1' state, which the styles below map to the lighter colours (ROW_HOT, INSET_HOT).
    s.configure('Row.TLabel', background=ROW, foreground=CREAM, font='RekBody')
    s.map('Row.TLabel', background=[('user1', ROW_HOT)])
    s.configure('TEntry', fieldbackground=INSET, foreground=CREAM, insertcolor=CREAM, bordercolor=INSET, lightcolor=INSET,
                darkcolor=INSET, selectbackground=AMBER_DEEP, selectforeground=CREAM, padding=(8, 5))
    # Tk's own file and folder dialogs on Linux draw their list of folders in the colours of a Treeview (tk iconlist.tcl):
    # its text took the window's cream and stayed on Treeview's white field, unreadable (a tester's rc.30, 2026-11-29).
    s.configure('Treeview', background=INSET, fieldbackground=INSET, foreground=CREAM)
    s.map('TEntry', fieldbackground=[('user1', INSET_HOT)], bordercolor=[('focus', CREAM), ('user1', INSET_HOT)],
          lightcolor=[('user1', INSET_HOT), ('focus', INSET)], darkcolor=[('user1', INSET_HOT), ('focus', INSET)])
    # a drop-down: the same dark cell, its arrow on the cell's own colour. Lighter under the pointer as one cell: ttk's
    # 'active' state is given to the one part of the drop-down under the pointer (its edge, its text, its arrow), so a
    # look keyed to it lit the edge and the arrow by turns while the pointer crossed the cell; 'hover' is the whole
    # widget's, 'user1' the whole row's.
    s.configure('TCombobox', fieldbackground=INSET, background=INSET, foreground=CREAM, arrowcolor=CREAM, arrowsize=13,
                bordercolor=INSET, lightcolor=INSET, darkcolor=INSET, selectbackground=INSET, selectforeground=CREAM,
                padding=(8, 5))
    s.map('TCombobox', fieldbackground=[('readonly', 'user1', INSET_HOT), ('readonly', 'hover', INSET_HOT), ('readonly', INSET)],
          background=[('user1', INSET_HOT), ('hover', INSET_HOT)], foreground=[('readonly', CREAM)],
          selectbackground=[('readonly', 'user1', INSET_HOT), ('readonly', 'hover', INSET_HOT), ('readonly', INSET)],
          selectforeground=[('readonly', CREAM)], bordercolor=[('focus', CREAM), ('user1', INSET_HOT)],
          lightcolor=[('user1', INSET_HOT), ('hover', INSET_HOT)], darkcolor=[('user1', INSET_HOT), ('hover', INSET_HOT)])
    s.configure('Band.TCombobox', bordercolor=ROW_EDGE)                       # on the band the cell has its own edge
    s.map('Band.TCombobox', bordercolor=[('focus', CREAM)])
    # the plates: the game's "Save / Load / Settings" buttons
    s.configure('TButton', background=ROW, foreground=CREAM, bordercolor=ROW_EDGE, lightcolor=ROW, darkcolor=ROW,
                font='RekStrong', padding=(14, 8))
    s.map('TButton', background=[('disabled', OFF_PLATE), ('pressed', '#5c4a2c'), ('active', ROW_HOT)],
          lightcolor=[('disabled', OFF_PLATE), ('pressed', '#5c4a2c'), ('active', ROW_HOT)],
          darkcolor=[('disabled', OFF_PLATE), ('pressed', '#5c4a2c'), ('active', ROW_HOT)],
          bordercolor=[('disabled', '#5a4a30'), ('focus', CREAM), ('active', CREAM)], foreground=[('disabled', OFF_TEXT)])
    # "Browse...": a dark cell in the row, like the value beside it
    s.configure('Cell.TButton', background=INSET, bordercolor=INSET, lightcolor=INSET, darkcolor=INSET, font='RekText',
                padding=(12, 2))   # the cell gives it its height: a tall script's line still fits
    s.map('Cell.TButton', background=[('pressed', '#14110b'), ('active', INSET_HOT), ('user1', INSET_HOT)],
          lightcolor=[('pressed', '#14110b'), ('active', INSET_HOT), ('user1', INSET_HOT)],
          darkcolor=[('pressed', '#14110b'), ('active', INSET_HOT), ('user1', INSET_HOT)],
          bordercolor=[('focus', CREAM), ('active', ROW_EDGE), ('user1', INSET_HOT)])
    # the one thing to press next
    s.configure('Go.TButton', background=AMBER, foreground=CREAM, bordercolor=AMBER_EDGE, lightcolor=AMBER, darkcolor=AMBER,
                font='RekPlate', padding=(26, 8))
    s.map('Go.TButton', background=[('disabled', OFF_PLATE), ('pressed', '#b87a18'), ('active', AMBER_HOT)],
          lightcolor=[('disabled', OFF_PLATE), ('pressed', '#b87a18'), ('active', AMBER_HOT)],
          darkcolor=[('disabled', OFF_PLATE), ('pressed', '#b87a18'), ('active', AMBER_HOT)],
          bordercolor=[('disabled', '#5a4a30'), ('focus', CREAM), ('active', CREAM)], foreground=[('disabled', OFF_TEXT)])
    s.configure('Vertical.TScrollbar', background=ROW, troughcolor=INSET, bordercolor=INSET, lightcolor=ROW, darkcolor=ROW,
                arrowcolor=CREAM, gripcount=0)
    s.map('Vertical.TScrollbar', background=[('active', ROW_HOT)], lightcolor=[('active', ROW_HOT)],
          darkcolor=[('active', ROW_HOT)])
    # the drop-down list of a combobox is a plain Tk listbox
    for option, value in (('background', INSET), ('foreground', CREAM), ('selectBackground', AMBER_DEEP),
                          ('selectForeground', CREAM), ('font', 'RekText'), ('borderWidth', 0), ('relief', 'flat'),
                          ('activeStyle', 'none'), ('highlightThickness', 1), ('highlightBackground', ROW_EDGE),
                          ('highlightColor', ROW_EDGE)):
        root.option_add('*TCombobox*Listbox.' + option, value)
    # Enter presses the button the keyboard is on, as it does in the game's menus (the toolkit's own key is the space)
    # (e.widget can be a widget's name instead of the widget when the key reaches a window the toolkit made itself: then
    # there is nothing to press)
    root.bind_class('TButton', '<Return>', lambda e: getattr(e.widget, 'invoke', lambda: None)())
    root.bind_class('TButton', '<KP_Enter>', lambda e: getattr(e.widget, 'invoke', lambda: None)())


# The prepared textures' size on disk, C's estimate (tools/oot_prepare_textures.py --estimate) until a full run measures it
TEXTURES_GIB = 12

STAGE_W, STAGE_H, BAND_H = 1120, 700, 62
BG_W, BG_H = 1920, 1200   # the painting behind the window (tools/make_launcher_art.py BIG_W, BIG_H)   # the window's picture (tools/make_launcher_art.py) and its band
ART = Path(__file__).resolve().parent / 'art'


def plate_image(src, width):
    """The strip src cut to width: its left part, then its last pixels (its rounded right end) as the right edge. Wider
    than the strip, a band of its middle is repeated between them (as tall_plate does downwards): the strip's own width
    had capped it, and a list measured for wider letters (the system's faces on Linux) ran past its 380-pixel
    background."""
    h, sw, cap = src.height(), src.width(), 20   # the cap keeps the rounded corners whole
    width = max(cap * 2, int(width))
    img = tk.PhotoImage(width=width, height=h)
    if width <= sw:
        img.tk.call(img, 'copy', src, '-from', 0, 0, width - cap, h, '-to', 0, 0)
    else:
        band = max(cap, sw // 3)
        img.tk.call(img, 'copy', src, '-from', 0, 0, sw - cap, h, '-to', 0, 0)
        img.tk.call(img, 'copy', src, '-from', (sw - band) // 2, 0, (sw + band) // 2, h, '-to', sw - cap, 0, width - cap, h)
    img.tk.call(img, 'copy', src, '-from', sw - cap, 0, sw, h, '-to', width - cap, 0)
    return img


def bar_image(src, width, cap=3):
    """A progress bar's fill `width` pixels long, its round right end kept (as plate_image, with a small cap)."""
    h, sw = src.height(), src.width()
    width = max(cap * 2, min(int(width), sw))
    img = tk.PhotoImage(width=width, height=h)
    img.tk.call(img, 'copy', src, '-from', 0, 0, width - cap, h, '-to', 0, 0)
    img.tk.call(img, 'copy', src, '-from', sw - cap, 0, sw, h, '-to', width - cap, 0)
    return img


CURSOR_MARGIN, CURSOR_CORNER = 14, 26   # of the cursor pictures: the glow outside the box; a corner piece's side


def cursor_image(src, width, height):
    """The game's cursor (a white frame with a pale glow) for a box of width x height, pieced from the picture of
    one made for another box: its four corners, and its straight sides repeated between them."""
    m, k = CURSOR_MARGIN, CURSOR_CORNER
    w, h, sw, sh = width + 2 * m, height + 2 * m, src.width(), src.height()
    img = tk.PhotoImage(width=w, height=h)

    def piece(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1):
        if dx1 > dx0 and dy1 > dy0:   # a source piece smaller than its place is repeated to fill it
            img.tk.call(img, 'copy', src, '-from', sx0, sy0, sx1, sy1, '-to', dx0, dy0, dx1, dy1, '-compositingrule', 'set')

    for sy, dy in (((0, k), (0, k)), ((sh - k, sh), (h - k, h))):
        piece(0, sy[0], k, sy[1], 0, dy[0], k, dy[1])
        piece(sw - k, sy[0], sw, sy[1], w - k, dy[0], w, dy[1])
        piece(k, sy[0], k + 8, sy[1], k, dy[0], w - k, dy[1])
    for sx, dx in (((0, k), (0, k)), ((sw - k, sw), (w - k, w))):
        piece(sx[0], k, sx[1], k + 8, dx[0], k, dx[1], h - k)
    return img


def tall_plate(src, height):
    """The plate src made `height` pixels tall: its upper half, its lower half, and a band of its middle repeated
    between them (a band, not a row: a row repeated would draw the grain out into stripes)."""
    w, h = src.width(), src.height()
    img = tk.PhotoImage(width=w, height=height)
    half, band = h // 2, h // 6
    img.tk.call(img, 'copy', src, '-from', 0, 0, w, half, '-to', 0, 0)
    img.tk.call(img, 'copy', src, '-from', 0, half - band, w, half + band, '-to', 0, half, w, height - (h - half))
    img.tk.call(img, 'copy', src, '-from', 0, half, w, h, '-to', 0, height - (h - half))
    return img


class StageText:
    """A line of text drawn on the stage, with the two calls the window's text binding makes on a label."""

    def __init__(self, canvas, item):
        self.canvas, self.item = canvas, item

    def configure(self, text=None, **_):
        if text is not None:
            self.canvas.itemconfigure(self.item, text=text)

    def cget(self, _option):
        return self.canvas.itemcget(self.item, 'text')


class Plate:
    """A button drawn on the stage: a plate cut from a strip (kind: 'plate46', 'plate40', 'play', 'go40', 'nav',
    'navon', 'item', 'wc', 'wcx') with its text over it and, where given, a small picture before the text (icon: the
    art's name of it); lighter under the pointer, one pixel lower while the mouse button is down on it; it acts when the
    button is let go over it, as a button does. align 'left' sets the text from the left edge, after the picture (the
    rows of a list that opens), else picture and text sit in the middle together. A plate whose action its picture
    says (give_icon with only: up, down, delete, rename, the folder, back) shows the picture alone, square, and its
    text becomes its tip, shown over it while the pointer or the window's cursor is on it (RekarinaApp.show_tip). A
    button's picture comes in the plate's colours: cream on glass, dark on amber, dim while it cannot be pressed (the
    art's 'b-' pictures and their '-dark' and '-off'). The keyboard reaches it through the window's cursor
    (RekarinaApp.move_cursor). It answers what the window asks of a ttk button: configure(text=), cget('text') and
    state(['disabled'] or ['!disabled'])."""

    AMBER_KINDS = ('play', 'go40')

    def __init__(self, app, kind, width, command, font, tags=(), icon=None, align='center'):
        self.app, self.canvas, self.kind, self.command, self.font = app, app.stage, kind, command, font
        self.enabled, self.x, self.y, self.width, self.shown = True, 0, 0, 0, True
        self.inside = self.down = False
        self.amber = kind in self.AMBER_KINDS
        self.align, self.tags = align, tags
        self.only_icon, self.tip, self.icon_name = False, '', None
        self.image = self.canvas.create_image(0, 0, anchor='nw', tags=tags)
        self.shade = self.canvas.create_text(0, 0, fill='' if self.amber else PLATE_SHADE, font=font, tags=tags)
        self.label = self.canvas.create_text(0, 0, fill=ON_AMBER if self.amber else CREAM, font=font, tags=tags)
        self.icon = None
        for item in (self.image, self.shade, self.label):
            self.bind_item(item)
        if icon:
            self.give_icon(icon)
        app.plates_made.append(self)
        self.resize(width)

    def bind_item(self, item):
        self.canvas.tag_bind(item, '<Enter>', lambda _e: self.hover(True))
        self.canvas.tag_bind(item, '<Leave>', lambda _e: self.hover(False))
        self.canvas.tag_bind(item, '<Button-1>', lambda e: self.press(True, e))
        self.canvas.tag_bind(item, '<ButtonRelease-1>', lambda e: self.press(False, e))

    def give_icon(self, name, only=False):
        """The picture `name` before the text; with only, in the text's place (the text then is the plate's tip)."""
        if self.icon is None:
            self.icon = self.canvas.create_image(0, 0, anchor='w', tags=self.tags,
                                                 state=self.canvas.itemcget(self.image, 'state') or 'normal')
            self.bind_item(self.icon)
        if only and not self.only_icon:
            self.only_icon, self.tip = True, self.canvas.itemcget(self.label, 'text')
            for item in (self.shade, self.label):
                self.canvas.itemconfigure(item, text='')
        self.set_icon(name)
        if not hasattr(self, 'pictures'):   # given while the plate is made: its first resize places it
            return self
        if self.only_icon:
            self.width = 0   # square: resize at the plate's height
            self.resize(self.height)
        else:
            self.place(self.x, self.y)
        return self

    @property
    def height(self):
        return self.pictures[0].height()

    def set_kind(self, kind, font=None):
        """Another strip (and font) for the same button: the finish screen's Play is amber only after a run that
        worked."""
        if kind != self.kind or (font and font != self.font):
            self.kind, self.amber, self.width = kind, kind in self.AMBER_KINDS, 0
            self.paint_icon()
            if font:
                self.font = font
                for item in (self.shade, self.label):
                    self.canvas.itemconfigure(item, font=font)
            self.state(['!disabled' if self.enabled else 'disabled'])

    def instate(self, flags):
        """As a ttk button's: True when every flag holds ('disabled', '!disabled')."""
        for flag in flags:
            if (flag == 'disabled' and self.enabled) or (flag == '!disabled' and not self.enabled):
                return False
        return True

    def focus_set(self):
        self.app.stage.focus_set()
        self.app.set_cursor(self)

    def set_icon(self, name):
        self.icon_name = name
        self.paint_icon()

    def paint_icon(self):
        """The picture in the plate's colours: dark on amber, dim while it cannot be pressed (where the art has them)."""
        if self.icon is None or self.icon_name is None:
            return
        name = self.icon_name
        for variant in (('-off',) if not self.enabled else ()) + (('-dark',) if self.amber else ()):
            if name + variant in self.app.art:
                name += variant
                break
        self.canvas.itemconfigure(self.icon, image=self.app.art[name])

    def resize(self, width):
        if width != self.width:
            self.width = width
            self.pictures = (self.app.plate(self.kind, width), self.app.plate(self.kind + '-hot', width))
            self.paint()
            self.place(self.x, self.y)

    def paint(self):
        """The plate's picture for what it is now: lighter under the pointer; Play as a dim glass plate while there
        is no game to start (an amber one would still ask to be pressed)."""
        if not self.enabled and self.kind == 'play':
            picture = self.app.plate('play-off', self.width)
        elif not self.enabled and self.amber:   # another amber plate that cannot be pressed: as any plate that cannot
            picture = self.app.plate('plate40', self.width)
        else:
            picture = self.pictures[1 if (self.inside or self.app.lit is self) and self.enabled else 0]
        self.canvas.itemconfigure(self.image, image=picture)

    def text_width(self):
        return self.app.fonts[self.font].measure(self.canvas.itemcget(self.label, 'text'))

    def fit(self, pad=22, least=40):
        """As wide as its text (and its picture) needs; a picture alone: square."""
        if self.only_icon:
            self.resize(self.height)
            return
        self.resize(max(least, self.text_width() + pad * 2 + (28 if self.icon is not None else 0)))

    def place(self, x, y):
        self.x, self.y = x, y
        cy = y + self.height // 2 + (1 if self.down else 0)
        self.canvas.coords(self.image, x, y)
        text = self.canvas.itemcget(self.label, 'text')
        if self.align == 'left':
            tx = x + (40 if self.icon is not None else 16)
            if self.icon is not None:
                self.canvas.coords(self.icon, x + 14, cy)
            anchor = 'w'
        elif self.icon is not None:   # the picture and the text in the middle, side by side
            group = 20 + (8 + self.text_width() if text else 0)
            start = x + (self.width - group) // 2
            self.canvas.coords(self.icon, start, cy)
            tx, anchor = start + 28, 'w'
        else:
            tx, anchor = x + self.width // 2, 'center'
        for item in (self.shade, self.label):
            self.canvas.itemconfigure(item, anchor=anchor)
        ty = cy - self.app.lift(self.font)   # the letters on the plate's middle, as the picture is (text_lift)
        self.canvas.coords(self.shade, tx + 1, ty + 1)
        self.canvas.coords(self.label, tx, ty)
        if self.app.cursor_on is self:
            self.app.place_cursor()

    def show(self, on):
        self.shown = on
        for item in (self.image, self.shade, self.label) + ((self.icon,) if self.icon is not None else ()):
            self.canvas.itemconfigure(item, state='normal' if on else 'hidden')
        if not on:
            self.app.hide_tip(self)

    def configure(self, text=None, **_):
        if text is not None:
            if self.only_icon:   # the picture says it; the words are the tip
                self.tip = text
                if self.app.tip_for is self:
                    self.app.show_tip(self)
                return
            for item in (self.shade, self.label):
                self.canvas.itemconfigure(item, text=text)
            self.place(self.x, self.y)

    def cget(self, _option):
        return self.tip if self.only_icon else self.canvas.itemcget(self.label, 'text')

    def state(self, flags):
        for flag in flags:
            if flag in ('disabled', '!disabled'):
                self.enabled = flag == '!disabled'
        self.canvas.itemconfigure(self.label, fill=(ON_AMBER if self.amber else CREAM) if self.enabled else OFF_TEXT)
        self.canvas.itemconfigure(self.shade, fill=PLATE_SHADE if self.enabled and not self.amber else '')   # '' draws nothing
        self.paint()
        self.paint_icon()
        self.app.cursor_changed(self)

    def hover(self, on):
        self.inside = on
        self.paint()
        self.canvas.configure(cursor='hand2' if on and self.enabled else '')
        if on and self.enabled:
            self.app.pointer_on(self)
        if self.only_icon:
            self.app.tip_soon(self) if on else self.app.hide_tip(self)

    def press(self, down, event):
        """The mouse button went down or came up on the plate (the canvas keeps sending the plate its events while
        the button is held, wherever the pointer goes: so where it came up is asked of the event)."""
        ex, ey = self.canvas.canvasx(event.x), self.canvas.canvasy(event.y)   # the window's view may be moved (on_resize)
        over = self.x <= ex < self.x + self.width and self.y <= ey < self.y + self.height
        acts = not down and self.down and over
        self.down = down and self.enabled
        self.place(self.x, self.y)
        if acts:
            self.invoke()

    def invoke(self):
        if self.enabled and self.shown and self.command:
            self.command()


def theme_text(widget):
    """A plain Tk text box (the log): ttk has none, so it takes its colours here."""
    widget.configure(background=INSET, foreground=SOFT, insertbackground=CREAM, relief='flat', selectbackground=AMBER_DEEP,
                     selectforeground=CREAM, inactiveselectbackground=ROW)


# One grid for every screen, the pages' own (Mods, Saves, Versions): EDGE from the window's sides, a title's top at
# TITLE_Y, rows from MODS_TOP every STEP_PITCH, the plates along the bottom at BOTTOM_Y; GAP between blocks.
EDGE, TITLE_Y, BOTTOM_Y, GAP = 34, 78, 642, 16
# the home screen (build_home): the left block's column, Play's top; the cards' column at the right; the status line
HOME_X, HOME_W, STATUS_H = EDGE, 620, 46
PLAY_Y = 700 - STATUS_H - 24 - 62
CARD_W, CARD_PAD, CARD_TOP, CARD_GAP = 322, 20, TITLE_Y, 12
CARD_X, CARD_TEXT = 1120 - EDGE - CARD_W, CARD_W - 2 * CARD_PAD

# the form and the finish screen (build_form, build_finish_stage)
FORM_X, FORM_ROW_W, FORM_CELL, FORM_PITCH, FORM_HELP_W = EDGE, 1052, 480, 52, 600
FIN_TEXT_W, FIN_CARD_W = 620, 380

STEPS_TOP, STEP_PITCH = 124, 54
RUN_BAR_X, RUN_BAR_W = 34 + 722 + 24, 327 - 48   # the running step's bar inside its value cell
RUN_PANEL_H, RUN_PAD = 64, 20                     # the run screen's progress panel under the steps   # the first step row's top on the stage; from one row's top to the next
FORM_VALUE_W = 430                # the value cell of a form row, Browse included


def step_share(row):
    """How much of the running step's cell its amber bar fills, 0..1, from the step's row of the tracker's view: the
    share its counter gives, or without a counter the time it has run against its estimate, never quite full."""
    if not row:
        return 0.0
    if row.get('fraction') is not None:
        return min(1.0, max(0.0, row['fraction']))
    estimate = row.get('seconds_estimated') or 0
    return min(0.95, (row.get('seconds_taken') or 0) / estimate) if estimate > 0 else 0.0


# ---- end of theme --------------------------------------------------------------------------------------------------

# auto: the set of the controller or the keyboard the player used last, switched while the game runs (runtime/input.c)
PROMPTS = ('auto', 'xbox', 'rekarina', 'playstation', 'nintendo')
PROGRESS_EVERY = 0.2   # seconds between two progress events a job's thread sends to the window
FACTS = ('ui.oot_fact_gpu', 'ui.oot_fact_preset', 'ui.oot_fact_components', 'ui.oot_fact_mods')   # the home sheet's table
MODS_TOP, MODS_ROWS = 126, 7      # the Mods page: the first row's top on the stage; the rows it shows at once
SAVES_ROWS = 6                    # the Saves page: the rows it shows at once
UNINSTALL_ROWS = 6                # the Uninstall page: the folders it lists at once (the last stands for the rest)
SAVES_MARK = {saves.PORT: '\u25c6', saves.EMULATOR: '\u25c7', saves.FOLDER: '\u25cb', saves.ARCHIVE: '\u25cb'}
MODS_MARK = {'on': '\u2714', 'off': '\u25cb', 'no': '\u2013'}   # as the step marks: done, waiting, left out


def notes_text(body):
    """A release's notes as plain lines for the home sheet. GitHub writes them in Markdown: heading marks, emphasis
    marks and code ticks go, a list mark becomes a bullet, a link keeps its words, several empty lines become one."""
    lines = []
    for line in body.splitlines():
        line = re.sub(r'^#{1,6}\s*', '', line.strip())
        line = re.sub(r'^[-*+]\s+', '• ', line)
        line = re.sub(r'\[([^\]]+)\]\([^)]*\)', r'\1', line)
        line = re.sub(r'(\*\*|__)(.+?)\1', r'\2', line).replace('`', '')
        if line or (lines and lines[-1]):
            lines.append(line)
    return '\n'.join(lines).strip()


GAME_WATCH_S = 8.0   # after Play: a game that ends within this many seconds with an error brings the window back


def end_now():
    """The launcher ends at once, without Tk's teardown (see start_game)."""
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.flush()
        except (OSError, ValueError, AttributeError):
            pass
    os._exit(0)


def stop_reason(dest, code, began):
    """Why the game started at `began` (time.monotonic) ended with exit code `code`: the last FATAL line of its log,
    when this run wrote the log, else the exit code (Windows' own codes in hex: 0xC0000135, a library not found)."""
    log = Path(dest) / 'logs' / 'rekarina.log'
    try:
        if time.time() - log.stat().st_mtime <= time.monotonic() - began + 2:
            with open(log, 'rb') as f:
                f.seek(max(0, f.seek(0, os.SEEK_END) - 64 * 1024))
                tail = f.read().decode('utf-8', errors='replace')
            fatal = [line[line.index('FATAL'):].strip() for line in tail.splitlines() if 'FATAL' in line]
            if fatal:
                return fatal[-1][:400]
    except OSError:
        pass
    if code < 0:   # Linux: the signal that ended it
        return f'signal {-code}'
    return f'exit code {code:#x}' if code > 255 else f'exit code {code}'


def settings_path():
    """launcher.json: the folders of the last run, so the window opens on Play. Under RecompLauncher in its data
    folder (update.state_dir)."""
    return update.state_dir() / 'launcher.json'


def load_settings():
    try:
        data = json.loads(settings_path().read_text(encoding='utf-8'))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def save_settings(**values):
    data = load_settings()
    data.update({k: v for k, v in values.items() if v})
    try:
        settings_path().parent.mkdir(parents=True, exist_ok=True)
        settings_path().write_text(json.dumps(data, indent=1), encoding='utf-8')
    except OSError:
        pass   # a read-only profile: the window still works, it only forgets


@dataclass
class OotForm:
    game: str = ''
    dest: str = ''
    lang: str = ''
    prompts: str = 'auto'
    dlls: str = ''
    toolchain: str = ''
    textures: bool = True   # the setup's texture step (installer/oot.py --no-textures when off)
    desktop: bool = True    # a launcher shortcut on the desktop (installer/oot.py --no-desktop-shortcut when off)
    all_shaders: bool = False   # the launcher's background job: every variant of every shader (installer/oot.py --all-shaders)

    def installed_state(self):
        if not self.dest.strip():
            return None
        try:
            state = statefile.load(Path(self.dest.strip()))
        except statefile.StateError:
            return None
        return state if state and state.get('oot') else None

    def problems(self):
        found = []
        update_mode = self.installed_state() is not None
        if not self.game.strip():
            if not update_mode:
                found.append('ui.oot_need_game')
        elif not Path(self.game.strip()).exists():
            found.append('ui.oot_missing_game')
        if not self.dest.strip():
            found.append('ui.need_dest')
        if not update_mode and self.lang not in ini.LANGUAGES_OOT:
            found.append('ui.need_lang')
        if self.dlls.strip() and not Path(self.dlls.strip()).is_dir():
            found.append('ui.oot_missing_dlls')
        return found

    def command(self, python, root=None, temp=None, verify_hashes=False):
        cmd = [str(python), '-m', 'installer.oot']
        for flag, value in (('--game', self.game), ('--dest', self.dest), ('--lang', self.lang), ('--prompts', self.prompts),
                            ('--dlls', self.dlls), ('--toolchain', self.toolchain)):
            if value and value.strip():
                cmd += [flag, value.strip()]
        if not self.textures:
            cmd.append('--no-textures')
        if not self.desktop:
            cmd.append('--no-desktop-shortcut')
        # every setup run prepares every shader variant in the foreground (oot.shader_mode); the flag is for the record
        cmd.append('--all-shaders')
        if root:
            cmd += ['--root', str(root)]
        if temp:
            cmd += ['--temp', str(temp)]
        return cmd


class JobFailed(Exception):
    """A job's failure with a message id of the text catalog and its parameters."""

    def __init__(self, id, **params):
        super().__init__(id)
        self.id, self.params = id, params


class Job:
    """Work of the launcher itself (the update, the component download) in a thread, reporting like the setup's
    command line does: events (events.py) into a queue the window drains. work(emit, cancelled) returns a value or
    raises JobFailed / update.UpdateError / net.Cancelled; outcome is then ('ok', value), ('failed', (id, params)) or
    ('cancelled', None)."""

    def __init__(self, kind, work):
        self.kind = kind
        self.events = queue.Queue()
        self.cancel = threading.Event()
        self.outcome = None
        self.last_progress = 0.0
        self.thread = threading.Thread(target=self.run, args=(work,), daemon=True)
        self.thread.start()

    def emit(self, event):
        if event.get('type') == 'progress' and event.get('done') != event.get('total'):
            now = time.monotonic()
            if now - self.last_progress < PROGRESS_EVERY:
                return
            self.last_progress = now
        self.events.put(event)

    def run(self, work):
        try:
            self.outcome = ('ok', work(self.emit, self.cancel.is_set))
        except net.Cancelled:
            self.outcome = ('cancelled', None)
        except (JobFailed, update.UpdateError) as e:
            self.outcome = ('failed', (e.id, e.params))
        except Exception as e:   # a thread's traceback would go nowhere: the finish screen says what broke
            self.outcome = ('failed', ('internal', {'exception': type(e).__name__, 'detail': str(e)}))


class RekarinaApp(App):
    languages = ini.LANGUAGES_OOT

    def default_language(self, ui_lang):
        """Polish Windows starts the form on Polish, a game language the window itself is not in."""
        return 'pl' if system_language() == 'pl' else super().default_language(ui_lang)

    def __init__(self, root, ui_lang, layout, args=None):
        self.args = args
        self.extra = {n: tk.StringVar() for n in ('game', 'dlls')}
        self.prompts_var = tk.StringVar()
        self.textures_var = tk.StringVar()
        self.desktop_var = tk.StringVar()
        self.tracker = eta.Tracker()     # the times of the step list
        self.step_times = {}
        self.job = None                  # the launcher's own running work, or None
        self.job_title = None            # (text id, params) shown above the step list instead of "Installing"
        self.finish_kind = None          # 'update' or 'components' when the finish screen reports a job
        self.tasks = queue.Queue()       # results of background threads, run on the window's thread by pump
        self.gpu, self.gpu_known = None, False
        self.forced_missing = None       # the self test's stand-in for the files of a game folder
        self.update_info, self.checking = None, False
        self.plates_made = []            # every plate of the stage, in the order the keyboard walks them
        self.cursor_on = None            # the plate the game's cursor is on
        self.cursor_keys = False         # the keyboard moved the cursor on this screen
        self.forced_mods = None          # the self test's stand-in for the mods folder
        self.mod_list, self.mod_sel, self.mod_first = [], None, 0   # the Mods page: the list, the chosen name, the top row
        self.mod_at = 0                  # the chosen mod's place in the list
        self.mod_note, self.mod_busy = None, False                  # (colour, text) under the list; a mod is being copied
        self.forced_saves = None         # the self test's stand-in for the saves found: (list, the game folder's own)
        self.save_list, self.save_at, self.save_first = [], 0, 0    # the Saves page: the list, the chosen row, the top row
        self.save_own, self.save_backups = None, []                 # the game folder's save; what imports replaced
        self.save_note, self.save_busy = None, False                # (colour, text) under the list; a copy is running
        self.save_asked = None           # the source whose import waits for Replace to be pressed
        self.save_view = 'play'          # the Saves page's view: 'play' (playthroughs), 'backups' (the game's), 'import'
        self.play_list, self.backup_list = [], []   # saves.playthroughs(); saves.game_backups()
        self.play_asked = None           # ('delete', id, name) or ('restore', path, when): waits for its second press
        self.save_naming = None          # ('new', '') or ('rename', id): the band asks for a name
        self.forced_plays = self.forced_backups = None   # the self test's stand-ins: playthroughs; (backups, own save)
        self.forced_versions = None      # the self test's stand-in for update.list_releases()
        self.versions, self.version_at, self.version_first = None, 0, 0   # the Versions page: the list, chosen row, top
        self.versions_busy = False       # the list is being asked for
        self.un_plan, self.un_error = None, None   # the Uninstall page: what uninstall.ps1 -List said; why it could not
        self.un_asked = False            # "Delete everything" was pressed: its second confirmation is shown
        self.forced_uninstall = None     # the self test's stand-in for the plan
        self.menu_font = load_menu_font(layout.runtime)
        self.base_font = 'Segoe UI' if os.name == 'nt' else 'DejaVu Sans'
        self.fonts = set_fonts(root, ui_lang if ui_lang in UI_LANGUAGES else 'en', self.menu_font, self.base_font)
        self.lifts = {}                  # text_lift of each font, kept until the fonts change (retext)
        super().__init__(root, ui_lang, layout)
        theme(root)
        lift_field_text(root)
        self.bind_text(self.title, 'text', 'ui.oot_title')
        root.title(self.cat('ui.oot_title'))
        ico, png = layout.runtime / 'rekarina.ico', layout.runtime / 'rekarina.png'
        if os.name == 'nt' and ico.is_file():
            root.iconbitmap(default=str(ico))
        elif png.is_file():   # Linux: Tk takes no .ico there, and the base window's totk.png is not in the release
            self.icon = tk.PhotoImage(file=str(png))
            root.iconphoto(True, self.icon)
        self.build_stage()
        theme_text(self.log)
        self.finish_text.configure(wraplength=FINISH_WRAP)
        self.finish_title.configure(wraplength=FINISH_WRAP)
        self.finish_notice.configure(wraplength=FINISH_WRAP - 28)
        self.frames['home'] = self.build_home()
        for key in ('<Return>', '<KP_Enter>'):   # Enter on the form starts the setup, on the finish screen it plays
            root.bind(key, self.panel_enter)
        root.bind('<Escape>', self.panel_escape)
        saved = load_settings() if args else {}   # the self test draws the same screens on every machine
        rebuild = getattr(args, 'rebuild', None)   # the game folder whose mods need a rebuild (the game starts this)
        game = str(args.game) if args and args.game else saved.get('game', '')
        dest = str(rebuild) if rebuild else str(args.dest) if args and args.dest else saved.get('dest', '')
        if game:
            self.extra['game'].set(game)
        if dest:
            self.vars['dest'].set(dest)
        self.recorded_gpu()
        if self.game_exe().is_file():
            self.refresh_home()
            self.show('home')
        else:
            self.show('form')
            self.panel_focus()
        if args:   # a real run: ask the network and the hardware off the window's thread
            root.after(POLL_MS, self.pump)
            root.after(2000, self.shader_tick)
            self.background(components.detect, self.got_gpu)
            self.check_updates()
            if self.game_exe().is_file():   # the shortcuts point at a launcher that is there (oot.ensure_shortcuts)
                layout, dest = self.layout, self.mods_dest()
                self.background(lambda: oot.ensure_shortcuts(layout, dest, log=lambda _t: None), lambda _v: None)
            if getattr(args, 'after_update', False):
                self.background(lambda: update.cleanup(self.layout.root), lambda _value: None)
                if self.form().installed_state() is not None:   # rebuild what the new release changed
                    self.pending_title = ('ui.oot_after_update', {'version': net.local_version(self.layout.root)})
                    root.after(POLL_MS, self.start)
            elif rebuild and self.form().installed_state() is not None and not self.form().problems():
                # the game found code patches of its mods that it was built without: built in now, shaders and saves stay
                self.pending_title = ('ui.oot_rebuild_mods', {})
                root.after(POLL_MS, self.start)

    pending_title = None
    forced_shaders = None     # the self test's stand-in for the shader row's view (shader_view)

    # ---- the stage -------------------------------------------------------------------------------------------------
    # The window is one picture (tools/make_launcher_art.py): the painting with the band. The home screen and the
    # run screen are drawn on it; the form and the finish screen are the toolkit's own frames, shown as the menu's
    # dark panel in the middle (gui.py's body). gui.py's run frame is never shown: the drawn run screen reads its
    # texts from that frame's widgets, and the log is a text box of the stage.

    def ensure_stage(self):
        """The stage's canvas and pictures: made by the first screen that is drawn on it (gui.py builds the form before
        build_stage runs), shown by build_stage."""
        if getattr(self, 'stage', None) is None:
            self.art = {p.stem: tk.PhotoImage(file=str(p)) for p in sorted(ART.glob('*.png'))}   # kept: Tk drops a picture nobody holds
            self.plates, self.cursors = {}, {}
            self.stage = tk.Canvas(self.root, width=STAGE_W, height=STAGE_H, highlightthickness=0, borderwidth=0,
                                   background=NIGHT, takefocus=1)
        return self.stage

    def build_stage(self):
        root, top = self.root, self.title.master
        top.pack_forget()
        self.body.pack_forget()
        self.ensure_stage()
        self.stage.pack(fill='both', expand=True)
        root.geometry(f'{STAGE_W}x{STAGE_H}')
        root.minsize(STAGE_W, STAGE_H)
        root.resizable(True, True)
        c = self.stage
        # The window can be resized (players on tiling desktops asked for a window that either keeps its size or fills
        # its place): the screens keep their layout of STAGE_W x STAGE_H in the middle of the window, the painting is
        # larger than that and fades to night at its edges, and what belongs to the window's edges (the top bar, the
        # home screen's dark left, its status line and its two blocks) follows them (on_resize, self.view).
        self.view, self.view_size = (0, 0), (STAGE_W, STAGE_H)
        self.art['bg-page-big'] = self.art['bg-page'].zoom(2)   # made at half size: it is soft anyway
        # the home screen's painting comes in three strips (bg-0 .. bg-2, each under the repository's size limit
        # for one file), side by side around the layout's middle; a page's is one picture
        self.bg_items = [c.create_image(STAGE_W // 2 - BG_W // 2 + i * (BG_W // 3), STAGE_H // 2 - BG_H // 2,
                                        image=self.art[f'bg-{i}'], anchor='nw', tags=('drag',)) for i in range(3)]
        self.bg_item = c.create_image(STAGE_W // 2, STAGE_H // 2, image=self.art['bg-page-big'], anchor='center',
                                      state='hidden', tags=('drag',))
        self.shade_left = c.create_image(0, 0, image=self.art['shade-left'], anchor='nw', tags=('drag', 'home:shade'))
        self.shade_right = c.create_image(STAGE_W, 0, image=self.art['shade-right'], anchor='ne', tags=('drag', 'home:shade'))
        self.status_back = c.create_image(0, STAGE_H, image=self.art['status-bar'], anchor='sw', tags=('home:shade',))
        self.top_back = c.create_image(0, 0, image=self.art['top-bar'], anchor='nw', tags=('drag',))
        self.logo_item = c.create_image(EDGE, 18, image=self.art['logo'], anchor='nw', tags=('drag',))
        c.configure(scrollregion=(0, 0, STAGE_W, STAGE_H))
        c.bind('<Configure>', self.on_resize)
        # gui.py's language box stays the window's model of the language (its value and its event); what the player
        # sees and presses is the top bar's own plate and the list it opens (build_languages)
        top.configure(style='Band.TFrame', padding=0)
        self.build_chrome()
        # a newer release, in a few words on every screen, left of the language
        self.band_note = c.create_text(0, BAND_H // 2, anchor='e', fill=NOTE, font='RekText')
        self.body.configure(style='Panel.TFrame', padding=PANEL_PAD)
        self.body.lift(c)
        self.body_item = c.create_window(STAGE_W // 2, BAND_H + (STAGE_H - BAND_H) // 2, window=self.body, anchor='center')
        self.cursor_item = c.create_image(0, 0, anchor='nw', state='hidden')
        self.build_run_stage()
        self.build_mods_stage()
        self.build_saves_stage()
        self.build_versions_stage()
        self.build_uninstall_stage()
        self.build_stage_log()
        self.build_finish_stage()
        self.build_popups()
        self.build_tip()
        for key, step in (('<Down>', 1), ('<Right>', 1), ('<Up>', -1), ('<Left>', -1)):
            c.bind(key, lambda _e, step=step, rows=key in ('<Down>', '<Up>'): self.arrow(step, rows))
        c.bind('<Tab>', lambda _e: self.move_cursor(1, leave=True))
        c.bind('<Shift-Tab>', lambda _e: self.move_cursor(-1, leave=True))
        for key in ('<Return>', '<KP_Enter>', '<space>'):
            c.bind(key, lambda _e: self.press_cursor())
        c.bind('<Button-1>', self.stage_click, add='+')
        self.stage_ready = True
        c.tag_raise('scr:form')

    # ---- the top bar: the pages, the language, "more", and the window's own minimise and close ---------------------
    # Players asked for a window of the port's own look: on Windows the launcher draws its title bar itself (the
    # system's is switched off, own_frame), so the top bar is where the window is dragged, and its right end has
    # minimise and close. Elsewhere the desktop's frame stays (a Linux compositor or the Steam Deck's game mode places
    # and decorates windows its own way): the bar is the same, without the two buttons.

    def build_chrome(self):
        c, tags = self.stage, ('chrome',)
        self.own_frame = os.name == 'nt'
        x = EDGE + self.art['logo'].width() + 28
        self.nav = []
        for screen, id, command in (('home', 'ui.oot_play', self.go_home), ('mods', 'ui.mods_title', self.open_mods),
                                    ('saves', 'ui.saves_title', self.open_saves),
                                    ('versions', 'ui.versions_title', self.open_versions)):
            p = Plate(self, 'nav', 80, command, 'RekNav', tags)
            p.screen_name = screen
            self.bind_text(p, 'text', id)
            self.nav.append(p)
        self.nav_x = x
        # the right end, from the right: close, minimise (own frame only), a line, "more", the language
        self.win_close = Plate(self, 'wcx', 40, self.on_close, 'RekText', tags, icon='ic-close')
        self.win_min = Plate(self, 'wc', 40, self.minimise, 'RekText', tags, icon='ic-min')
        self.more_plate = Plate(self, 'plate40', 40, self.toggle_more, 'RekText', tags, icon='ic-dots')
        self.lang_plate = Plate(self, 'plate40', 120, self.toggle_languages, 'RekText', tags, icon='ic-globe')
        self.lang_chev = c.create_image(0, 0, image=self.art['ic-chev'], anchor='w', tags=tags)
        self.chrome_line = c.create_line(0, 0, 0, 0, fill='#2c382d', tags=tags)
        for p in (self.win_close, self.win_min):
            p.show(self.own_frame)
        c.itemconfigure(self.chrome_line, state='normal' if self.own_frame else 'hidden')
        c.tag_bind('drag', '<Button-1>', self.drag_start)
        c.tag_bind('drag', '<B1-Motion>', self.drag_move)
        if self.own_frame and self.args and not getattr(self.args, 'selftest', False):
            self.root.after(0, self.use_own_frame)

    def edges(self):
        """The window's edges in the stage's coordinates: left, top, right, bottom."""
        (dx, dy), (w, h) = self.view, self.view_size
        return -dx, -dy, w - dx, h - dy

    def on_resize(self, event):
        """The window changed size: the stage's layout stays in its middle (the canvas's view is moved so), and what
        belongs to the window's edges is placed at them."""
        w, h = max(event.width, STAGE_W), max(event.height, STAGE_H)
        view = ((w - STAGE_W) // 2, (h - STAGE_H) // 2)
        if (view, (w, h)) == (self.view, self.view_size):
            return
        self.view, self.view_size = view, (w, h)
        c = self.stage
        c.configure(scrollregion=(-view[0], -view[1], w - view[0], h - view[1]))
        c.xview_moveto(0)
        c.yview_moveto(0)
        self.close_popups()
        self.place_edges()

    def place_edges(self):
        left, top, right, bottom = self.edges()
        c = self.stage
        c.coords(self.shade_left, left, top)
        c.coords(self.shade_right, right, top)
        c.coords(self.status_back, left, bottom)
        c.coords(self.top_back, left, top)
        c.coords(self.logo_item, left + EDGE, top + 18)
        self.place_chrome()
        if getattr(self, 'screen', None) == 'home':
            self.layout_home()
        self.place_cursor()

    def place_chrome(self):
        """The top bar's plates for the language and screen now: the pages from the logo on, the right end from the
        window's edge in."""
        c = self.stage
        left, top, right, _bottom = self.edges()
        x = left + self.nav_x
        for p in self.nav:
            p.fit(pad=14)
            p.place(x, top + 14)
            x += p.width + 4
        self.nav_end = x
        right -= 12
        if self.own_frame:
            self.win_close.place(right - 40, top + 16)
            self.win_min.place(right - 84, top + 16)
            c.coords(self.chrome_line, right - 96, top + 21, right - 96, top + 43)
            right -= 108
        else:
            right -= EDGE - 12   # no window buttons: the right end on the pages' edge
        self.more_plate.place(right - 40, top + 12)
        self.lang_plate.configure(text=self.lang_name())
        self.lang_plate.fit(pad=18)
        self.lang_plate.resize(self.lang_plate.width + 22)   # room for the arrow at its right
        self.lang_plate.place(right - 50 - self.lang_plate.width, top + 12)
        self.place_lang_plate()
        self.at_middle(self.band_note, self.lang_plate.x - 16, self.lang_plate.y + self.lang_plate.height // 2)
        self.fit_band_note()

    def fit_band_note(self):
        """The top bar's note ("Update available: ...") in the room between the pages and the language plate, clipped
        with three dots: set from the language plate leftwards, a long note in a wide face (Russian on Linux) ran over
        the last page's plate."""
        full = getattr(self, 'band_full', '')
        if not hasattr(self, 'lang_plate'):   # the bar is not built yet: place_chrome fits it
            return
        room = self.lang_plate.x - 16 - (getattr(self, 'nav_end', 0) + 16)
        self.stage.itemconfigure(self.band_note, text=self.clip(full, 'RekText', room) if full and room >= 60 else '')

    def place_lang_plate(self):
        """The language plate's picture and name together in its left part, the arrow at its right end."""
        p, c = self.lang_plate, self.stage
        c.coords(p.icon, p.x + 14, p.y + p.height // 2)
        for item in (p.shade, p.label):
            c.itemconfigure(item, anchor='w')
        c.coords(p.shade, p.x + 41, p.y + p.height // 2 + 1 - self.lift(p.font))
        c.coords(p.label, p.x + 40, p.y + p.height // 2 - self.lift(p.font))
        c.coords(self.lang_chev, p.x + p.width - 28, p.y + p.height // 2)

    def lang_name(self):
        from .guilogic import UI_LANGUAGE_LABELS
        return UI_LANGUAGE_LABELS.get(self.ui_var.get() if hasattr(self, 'ui_var') else self.cat.lang, '')

    def show_chrome(self, name):
        drawn = name in ('home', 'mods', 'saves', 'versions', 'uninstall')
        for p in self.nav:
            p.show(drawn)
            on = p.screen_name == name
            if p.kind != ('navon' if on else 'nav'):
                p.kind, p.width = 'navon' if on else 'nav', 0
                p.fit(pad=14)
        busy = name == 'run'
        self.lang_plate.state(['disabled' if busy else '!disabled'])
        self.more_plate.show(name in ('home', 'mods', 'saves', 'versions'))
        self.close_popups()
        self.place_chrome()

    # the window dragged by its top bar (own frame), as a title bar is
    def drag_start(self, event):
        self.drag_from = (event.x_root - self.root.winfo_x(), event.y_root - self.root.winfo_y()) if event.y < BAND_H else None

    def drag_move(self, event):
        if self.own_frame and getattr(self, 'drag_from', None):
            self.root.geometry(f'+{event.x_root - self.drag_from[0]}+{event.y_root - self.drag_from[1]}')

    def use_own_frame(self):
        """Windows: no system title bar. The window keeps its taskbar button (an app window, not a tool window) and,
        on Windows 11, the system's rounded corners."""
        try:
            import ctypes
            self.root.overrideredirect(True)
            self.root.update_idletasks()
            user32 = ctypes.windll.user32
            hwnd = user32.GetParent(self.root.winfo_id())
            GWL_EXSTYLE, WS_EX_APPWINDOW, WS_EX_TOOLWINDOW = -20, 0x40000, 0x80
            style = user32.GetWindowLongW(hwnd, GWL_EXSTYLE)
            user32.SetWindowLongW(hwnd, GWL_EXSTYLE, (style & ~WS_EX_TOOLWINDOW) | WS_EX_APPWINDOW)
            self.set_window_icon(hwnd)
            self.set_taskbar_identity(hwnd)
            corner = ctypes.c_int(2)   # DWMWCP_ROUND
            ctypes.windll.dwmapi.DwmSetWindowAttribute(hwnd, 33, ctypes.byref(corner), ctypes.sizeof(corner))
            self.root.withdraw()
            self.root.after(10, self.root.deiconify)
        except (OSError, AttributeError, tk.TclError):
            self.root.overrideredirect(False)
            self.own_frame = False
            for p in (self.win_close, self.win_min):
                p.show(False)
            self.stage.itemconfigure(self.chrome_line, state='hidden')
            self.place_chrome()

    def set_window_icon(self, hwnd):
        """Windows: rekarina.ico on the window itself, the taskbar's size and the title's. Tk gives a window without the
        system's frame no icon, so the taskbar showed pythonw.exe's, Python's (the owner, 2.0)."""
        import ctypes
        from ctypes import wintypes
        ico = self.layout.runtime / 'rekarina.ico'
        if not hwnd or not ico.is_file():
            return
        u = ctypes.WinDLL('user32')   # its own function objects: the prototypes below stay out of windll.user32
        u.LoadImageW.restype = wintypes.HANDLE
        u.LoadImageW.argtypes = [wintypes.HINSTANCE, wintypes.LPCWSTR, wintypes.UINT, ctypes.c_int, ctypes.c_int,
                                 wintypes.UINT]
        u.SendMessageW.restype = wintypes.LPARAM
        u.SendMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
        IMAGE_ICON, LR_LOADFROMFILE, WM_SETICON = 1, 0x10, 0x80
        icons = []
        for which, (cx, cy) in ((1, (11, 12)), (0, (49, 50))):   # ICON_BIG at SM_CXICON, ICON_SMALL at SM_CXSMICON
            h = u.LoadImageW(None, str(ico), IMAGE_ICON, u.GetSystemMetrics(cx), u.GetSystemMetrics(cy), LR_LOADFROMFILE)
            if h:
                u.SendMessageW(hwnd, WM_SETICON, which, h)
                icons.append(h)
        self.window_icons = icons   # the handles live as long as the window

    def set_taskbar_identity(self, hwnd):
        """Windows: what the taskbar pins and names for this window. The window belongs to pythonw.exe, so a pin
        started Python and the button's menu said "Python" (Raupi, 2.0.1). The shell reads the window's own relaunch
        properties instead (its property store, SHGetPropertyStoreForWindow): the command is the setup folder's
        Rekarina-Launcher.exe, the name "Rekarina", the icon that exe's (the shortcuts' icon), and the application ID
        the process has (app_id), set last because it is what makes the shell read the other three. A source checkout
        (no launcher exe) is left as it is. Returns True when all four were set."""
        exe = self.layout.root / oot.LAUNCHER_EXE
        if not hwnd or not exe.is_file():
            return False
        import ctypes
        from ctypes import wintypes

        class GUID(ctypes.Structure):
            _fields_ = [('d1', wintypes.DWORD), ('d2', wintypes.WORD), ('d3', wintypes.WORD), ('d4', ctypes.c_ubyte * 8)]

        class PROPERTYKEY(ctypes.Structure):
            _fields_ = [('fmtid', GUID), ('pid', wintypes.DWORD)]

        class PROPVARIANT(ctypes.Structure):   # vt, three reserved words, then the value union (16 bytes on x64)
            _fields_ = [('vt', wintypes.USHORT), ('r1', wintypes.USHORT), ('r2', wintypes.USHORT), ('r3', wintypes.USHORT),
                        ('psz', ctypes.c_wchar_p), ('pad', ctypes.c_void_p)]

        def guid(text):
            h = text.replace('-', '')
            return GUID(int(h[0:8], 16), int(h[8:12], 16), int(h[12:16], 16),
                        (ctypes.c_ubyte * 8)(*bytes.fromhex(h[16:32])))

        app_model = guid('9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3')   # PKEY_AppUserModel_*
        values = [(2, f'"{exe}"'),          # RelaunchCommand
                  (4, 'Rekarina'),          # RelaunchDisplayNameResource
                  (3, f'{exe},0'),          # RelaunchIconResource
                  (5, APP_ID)]              # ID, last
        try:
            shell32 = ctypes.WinDLL('shell32')
            shell32.SHGetPropertyStoreForWindow.restype = ctypes.HRESULT
            shell32.SHGetPropertyStoreForWindow.argtypes = [wintypes.HWND, ctypes.POINTER(GUID), ctypes.POINTER(ctypes.c_void_p)]
            store = ctypes.c_void_p()
            shell32.SHGetPropertyStoreForWindow(hwnd, ctypes.byref(guid('886D8EEB-8CF2-4446-8D02-CDBA1DBDCF99')),
                                                ctypes.byref(store))   # IID_IPropertyStore
            vtbl = ctypes.cast(store, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
            release = ctypes.WINFUNCTYPE(wintypes.ULONG, ctypes.c_void_p)(vtbl[2])
            set_value = ctypes.WINFUNCTYPE(ctypes.HRESULT, ctypes.c_void_p, ctypes.POINTER(PROPERTYKEY),
                                           ctypes.POINTER(PROPVARIANT))(vtbl[6])
            commit = ctypes.WINFUNCTYPE(ctypes.HRESULT, ctypes.c_void_p)(vtbl[7])
            try:
                for pid, text in values:
                    set_value(store, ctypes.byref(PROPERTYKEY(app_model, pid)), ctypes.byref(PROPVARIANT(vt=31, psz=text)))
                commit(store)
            finally:
                release(store)
            return True
        except (AttributeError, OSError, ValueError):
            return False

    def minimise(self):
        if os.name == 'nt' and self.root.overrideredirect():
            import ctypes
            ctypes.windll.user32.ShowWindow(ctypes.windll.user32.GetParent(self.root.winfo_id()), 6)   # SW_MINIMIZE
        else:
            self.root.iconify()

    # ---- the lists that open from the top bar: the language, and "more" --------------------------------------------

    # ---- the tip: the name of a plate that shows only its picture ---------------------------------------------------

    tip_for = tip_wait = None

    def build_tip(self):
        c = self.stage
        self.tip_back = c.create_image(0, 0, anchor='nw', state='hidden', tags=('tip',))
        self.tip_text = c.create_text(0, 0, anchor='w', fill=CREAM, font='RekSmall', state='hidden', tags=('tip',))

    def tip_soon(self, plate):
        """The pointer came onto a picture plate: its tip after a moment (as a system's tooltip, not at every pass)."""
        if self.tip_wait is not None:
            self.root.after_cancel(self.tip_wait)
        self.tip_wait = self.root.after(350, lambda: (setattr(self, 'tip_wait', None), plate.inside and self.show_tip(plate)))

    def show_tip(self, plate):
        """A small dark label with the plate's name over it (under it where the window's top is near)."""
        if not getattr(self, 'tip_back', None) or not plate.only_icon or not plate.tip or not plate.shown:
            return
        c = self.stage
        width, height = self.fonts['RekSmall'].measure(plate.tip) + 24, 28
        left, top, right, _bottom = self.edges()
        x = max(left + 8, min(plate.x + plate.width // 2 - width // 2, right - 8 - width))
        y = plate.y - height - 8 if plate.y - height - 8 >= top + BAND_H else plate.y + plate.height + 8
        c.itemconfigure(self.tip_back, image=self.plate('tip', width), state='disabled')
        c.coords(self.tip_back, x, y)
        c.itemconfigure(self.tip_text, text=plate.tip, state='disabled')
        self.at_middle(self.tip_text, x + 12, y + height // 2)
        c.tag_raise('tip')
        self.tip_for = plate

    def hide_tip(self, plate=None):
        if plate is None or plate is self.tip_for:
            if getattr(self, 'tip_back', None):
                self.stage.itemconfigure('tip', state='hidden')
            self.tip_for = None
            if self.tip_wait is not None:
                self.root.after_cancel(self.tip_wait)
                self.tip_wait = None

    def build_popups(self):
        from .guilogic import UI_LANGUAGE_LABELS
        c, tags = self.stage, ('pop',)
        self.pop_open = None
        self.pop_back = c.create_image(0, 0, anchor='nw', tags=tags)
        self.pop_hint = c.create_text(0, 0, anchor='nw', fill=DIM, font='RekSmall', tags=tags + ('pop:lang',))
        self.bind_text(StageText(c, self.pop_hint), 'text', 'ui.oot_lang_hint')
        self.lang_items = []
        for code in UI_LANGUAGES:
            p = Plate(self, 'item', 172, lambda code=code: self.pick_ui_language(code), 'RekText', tags + ('pop:lang',),
                      icon='pick-off', align='left')
            p.configure(text=UI_LANGUAGE_LABELS[code])
            p.code = code
            self.lang_items.append(p)
        self.more_items = []
        for id, icon, command in (('ui.oot_home_settings', 'ic-file', self.open_settings),
                                  ('ui.oot_home_update', 'ic-rebuild', lambda: self.show('form'))) + \
                ((('ui.oot_home_uninstall', 'ic-trash', self.open_uninstall),) if os.name == 'nt' else ()):
            p = Plate(self, 'item', 236, command, 'RekText', tags + ('pop:more',), icon=icon, align='left')
            self.bind_text(p, 'text', id)
            self.more_items.append(p)
        self.close_popups()

    def popup_plates(self):
        return self.lang_items if self.pop_open == 'lang' else self.more_items if self.pop_open == 'more' else []

    def close_popups(self):
        self.pop_open = None
        self.stage.itemconfigure('pop', state='hidden')
        for p in self.lang_items + self.more_items:
            p.shown = False
        if self.cursor_on in self.lang_items + self.more_items:
            self.set_cursor(None)

    def open_popup(self, which):
        c = self.stage
        self.close_popups()
        self.pop_open = which
        # Both lists are measured in the window's fonts of the moment: the system's faces that stand in for Alegreya on
        # Linux are wider, and with fixed columns "Português (Portugal)" ran into the second column, the hint's second
        # line lay over the first language and the lists' right ends were cut (a tester's rc.30, 2026-11-29).
        text = self.fonts['RekText']
        left = self.edges()[0] + 8
        if which == 'lang':
            cols, pad = 2, 10
            w = max(176, max(text.measure(p.cget('text')) for p in self.lang_items) + 40 + 24)
            for p in self.lang_items:
                p.resize(w - 4)
            rows = (len(self.lang_items) + cols - 1) // cols
            width = cols * w + 2 * pad
            x, y = max(left, self.lang_plate.x + self.lang_plate.width - width), self.lang_plate.y + 48
            c.itemconfigure(self.pop_hint, width=width - 32, state='normal')
            c.coords(self.pop_hint, x + 16, y + 12)
            box = c.bbox(self.pop_hint)
            first = y + 12 + (box[3] - box[1] if box else 16) + 8   # the first row, under the hint however many lines it took
            height = first - y + rows * 40 + pad
            for i, p in enumerate(self.lang_items):
                on = p.code == self.ui_var.get()
                p.set_icon('pick-on' if on else 'pick-off')
                p.place(x + pad + (i % cols) * w, first + (i // cols) * 40)
            plates = self.lang_items
        else:
            pad = 10
            inner = max(236, max(text.measure(p.cget('text')) for p in self.more_items) + 40 + 24)
            for p in self.more_items:
                p.resize(inner)
            width = inner + 2 * pad
            height = pad * 2 + len(self.more_items) * 40
            x, y = max(left, self.more_plate.x + self.more_plate.width - width), self.more_plate.y + 48
            for i, p in enumerate(self.more_items):
                p.place(x + pad, y + pad + i * 40)
            plates = self.more_items
        key = ('pop', width, height)
        if key not in self.cursors:
            self.cursors[key] = tall_plate(plate_image(self.art['pop'], width), height)
        c.itemconfigure(self.pop_back, image=self.cursors[key])
        c.coords(self.pop_back, x, y)
        c.itemconfigure('pop:' + which, state='normal')
        c.itemconfigure(self.pop_back, state='normal')
        for p in plates:
            p.show(True)
        c.tag_raise('pop')
        c.tag_raise(self.cursor_item)
        if self.cursor_keys:
            self.set_cursor(plates[0])

    def toggle_languages(self):
        self.close_popups() if self.pop_open == 'lang' else self.open_popup('lang')

    def toggle_more(self):
        self.close_popups() if self.pop_open == 'more' else self.open_popup('more')

    def pick_ui_language(self, code):
        self.close_popups()
        if code != self.ui_var.get():
            self.ui_box.current(UI_LANGUAGES.index(code))
            self.pick_language(None)
        self.place_chrome()

    def stage_click(self, event):
        """A click outside an open list closes it, as a click beside a menu does."""
        if not self.pop_open:
            return
        box = self.stage.bbox(self.pop_back)
        opener = self.lang_plate if self.pop_open == 'lang' else self.more_plate
        ex, ey = self.stage.canvasx(event.x), self.stage.canvasy(event.y)
        inside = box and box[0] <= ex < box[2] and box[1] <= ey < box[3]
        on_opener = opener.x <= ex < opener.x + opener.width and opener.y <= ey < opener.y + opener.height
        if not inside and not on_opener:
            self.close_popups()

    def plate(self, kind, width):
        key = (kind, int(width))
        if key not in self.plates:
            self.plates[key] = plate_image(self.art[kind], width)
        return self.plates[key]

    def show(self, name):
        if not getattr(self, 'stage_ready', False):   # gui.py's own first screen, before the stage is there
            return super().show(name)
        self.hide_tip()
        changed, self.screen = name != self.screen, name
        drawn = name in ('home', 'run', 'mods', 'saves', 'versions', 'uninstall', 'form', 'finish')
        for item in self.bg_items:
            self.stage.itemconfigure(item, state='normal' if name == 'home' else 'hidden')
        self.stage.itemconfigure(self.bg_item, state='hidden' if name == 'home' else 'normal')
        self.stage.itemconfigure('home:shade', state='normal' if name == 'home' else 'hidden')
        self.show_chrome(name)
        for tag in ('scr:home', 'scr:run', 'scr:mods', 'scr:saves', 'scr:versions', 'scr:uninstall', 'scr:form',
                    'scr:finish'):
            self.stage.itemconfigure(tag, state='normal' if tag == 'scr:' + name else 'hidden')
        if changed:
            self.cursor_keys = False
            self.set_cursor(None)
        if drawn:
            # Hidden and also under the stage: a hidden window item stays mapped on X11, and gui.py's frame (lifted over
            # the canvas to be shown in it) drew its step list and help over the build page on Linux (a tester's KDE,
            # 2.0.6). Under the canvas it is covered wherever Tk leaves it mapped.
            self.stage.itemconfigure(self.body_item, state='hidden')
            self.body.lower(self.stage)
            # and the whole stage painted again: where the frame had been drawn, the pixels it left stayed on a KDE
            # desktop (its steps and help showed through between the form's fields, which were drawn over them); a
            # configure of the canvas redraws all of it
            self.stage.configure(background=NIGHT)
            if name == 'home':
                self.layout_home()
            elif name == 'mods':
                self.refresh_mods()
            elif name == 'saves':
                self.refresh_saves()
            elif name == 'versions':
                self.refresh_versions()
            elif name == 'uninstall':
                self.refresh_uninstall()
            elif name == 'form':
                self.refresh_form()
                self.layout_form()
            elif name == 'finish':
                self.refresh_stage_finish()
            else:
                self.refresh_run()
            if changed:
                self.stage.focus_set()
                if name == 'home':   # the cursor starts on Play, as the game's menus start on their first entry
                    self.set_cursor(next((p for p in self.cursor_order() if p.enabled), None))
                elif name == 'uninstall':   # on "Keep my saves", the choice made when nothing else is pressed
                    self.set_cursor(self.un_keep)
                elif name in ('form', 'finish'):
                    self.panel_focus()
        else:
            for f in self.frames.values():
                f.pack_forget()
            self.frames[name].pack(fill='both', expand=True)
            self.stage.itemconfigure(self.body_item, state='normal')
            self.body.lift(self.stage)
            self.size_panel()
            if changed:
                self.panel_focus()
        self.stage.itemconfigure(self.log_item, state='normal' if name == 'run' and self.log_open else 'hidden')
        # the band's note steps back while the update it names is being installed
        self.stage.itemconfigure(self.band_note, state='hidden' if name == 'run' and self.finish_kind == 'update' else 'normal')
        self.root.update_idletasks()

    def size_panel(self):
        """The drawn form's lines follow what it now says; the panel (gui.py's body) is used by no screen of this
        window any more and stays as it was."""
        if self.screen == 'form':
            self.layout_form()

    def fit(self):
        if not getattr(self, 'stage_ready', False):
            return super().fit() if not getattr(self, 'stage', None) else None
        self.size_panel()   # the window keeps the picture's size; the panel follows what its screen now says
        self.root.update_idletasks()

    def panel_focus(self):
        """The keyboard starts on what the screen is there for: Start on the form, Play (or Back) when a run ended."""
        if self.screen == 'form':
            self.start_button.focus_set()
        elif self.screen == 'finish':
            plates = dict((b, p) for p, b in self.fin_plates)
            (plates[self.play_button] if self.play_button.instate(['!disabled']) else plates[self.back_button]).focus_set()

    def panel_enter(self, event):
        """Enter in a field of the form starts the setup; a button the keyboard is on takes the key itself."""
        if self.screen == 'form' and event.widget.winfo_class() == 'TEntry':
            self.start()

    def panel_escape(self, _event):
        """Esc is Back, as in the game's menus: from the form to the home screen, from the finish screen to where it
        came from. An open list of the top bar closes first."""
        if getattr(self, 'pop_open', None):
            self.close_popups()
        elif self.screen == 'form' and self.home_button.instate(['!disabled']):
            self.go_home()
        elif self.screen == 'finish':
            self.leave_finish()
        elif self.screen == 'saves':
            self.saves_back_pressed()
        elif self.screen in ('mods', 'versions', 'uninstall'):
            self.go_home()

    # ---- the cursor ------------------------------------------------------------------------------------------------
    # The game's cursor, a white frame with a pale glow, marks the plate that Enter or the space bar presses. On the
    # home screen it is there from the start, on Play, and goes where the pointer or the arrow keys and Tab take it.
    # On the run screen the running step's value cell carries the cursor (build_run_stage), so the plates show
    # theirs only once the keyboard has moved to them.

    def cursor_order(self):
        """The plates of the screen that is shown, in the order they were made: top to bottom, left to right; then
        the top bar's. While a list from the top bar is open, its choices alone."""
        if getattr(self, 'pop_open', None):
            return [p for p in self.popup_plates() if p.shown]
        tag = 'scr:' + str(self.screen)
        own = [p for p in self.plates_made if p.shown and tag in self.stage.gettags(p.image)]
        return own + [p for p in self.plates_made if p.shown and 'chrome' in self.stage.gettags(p.image)]

    def set_cursor(self, plate):
        self.cursor_on = plate
        self.place_cursor()

    lit = None   # the plate the keys or the pad are on: drawn lit, as under the pointer (Plate.paint)

    def place_cursor(self):
        """The cursor of the keys and the pad: the plate it is on is lit as under the pointer, no frame round it (the
        owner's call for 2.0: the white frame went). Only once a key or the pad moved it: with the mouse alone
        nothing is lit but what the pointer is over."""
        p = self.cursor_on
        if self.cursor_keys and p is not None and p.only_icon and p.shown:
            self.show_tip(p)              # the keys or the pad are on a picture plate: its name over it
        elif self.tip_for is not None and not self.tip_for.inside:
            self.hide_tip()
        self.stage.itemconfigure(self.cursor_item, state='hidden')
        want = p if p is not None and p.shown and p.enabled and self.cursor_keys else None
        if want is not self.lit:
            before, self.lit = self.lit, want
            for q in (before, want):
                if q is not None:
                    q.paint()

    def cursor_changed(self, plate):
        """A plate was switched on or off: the cursor does not stay on one that cannot be pressed."""
        if plate is self.cursor_on:
            if not plate.enabled and self.screen == 'home':
                self.cursor_on = next((p for p in self.cursor_order() if p.enabled), None)
            self.place_cursor()

    def pointer_on(self, plate):
        if self.screen in ('home', 'uninstall') and plate is not self.cursor_on:
            self.set_cursor(plate)

    def move_cursor(self, step, leave=False):
        """The cursor one plate on (step 1) or back (-1). The arrow keys go round; with leave (Tab) the step past
        the last plate is not taken here, and the toolkit moves the keyboard on to the language box."""
        order = [p for p in self.cursor_order() if p.enabled]
        if not order:
            return None
        at = order.index(self.cursor_on) if self.cursor_on in order else (-1 if step > 0 else 0)
        if leave and self.cursor_keys and not 0 <= at + step < len(order):
            return None
        self.cursor_keys = True
        self.set_cursor(order[(at + step) % len(order)])
        return 'break'

    def press_cursor(self):
        p = self.cursor_on
        if p is not None and p in self.cursor_order() and (self.screen in ('home', 'uninstall') or self.cursor_keys):
            p.invoke()
        elif self.screen == 'mods':   # the cursor is in the list: the chosen mod's switch
            self.toggle_mod()
        elif self.screen == 'saves':   # the view's first plate on the chosen row: Switch, Restore or Import
            self.press_saves_row()
        elif self.screen == 'versions':   # the chosen release is installed
            self.install_chosen_version()
        return 'break'

    def arrow(self, step, rows):
        """An arrow key. On the Mods page Up and Down (rows) walk the list and take the cursor off the plates."""
        if self.screen == 'mods' and rows:
            return self.step_mod(step)
        if self.screen == 'saves' and rows:
            return self.step_save(step)
        if self.screen == 'versions' and rows:
            return self.step_version(step)
        return self.move_cursor(step)

    # ---- the log ---------------------------------------------------------------------------------------------------

    def build_stage_log(self):
        """The log as a part of the drawn run screen: a dark box in the place of the step rows while it is open.
        gui.py writes its lines to self.log, which is this box from here on (its own box sits in the frame that is
        never shown)."""
        c = self.stage
        self.log_box = tk.Frame(c, background=INSET, highlightbackground=ROW_EDGE, highlightthickness=1)
        self.log = tk.Text(self.log_box, wrap='word', state='disabled', font=(self.mono_font, 9), borderwidth=0, padx=10,
                           pady=8, highlightthickness=0)
        scroll = ttk.Scrollbar(self.log_box, command=self.log.yview)
        self.log.configure(yscrollcommand=scroll.set)
        scroll.pack(side='right', fill='y')
        self.log.pack(side='left', fill='both', expand=True)
        self.log_item = c.create_window(34, 124, window=self.log_box, anchor='nw', width=STAGE_W - 68, height=7 * 54 - 8,
                                        state='hidden')

    def toggle_log(self):
        self.log_open = not self.log_open
        self.bound = [b for b in self.bound if b[0] is not self.log_toggle]
        self.bind_text(self.log_toggle, 'text', 'ui.hide_log' if self.log_open else 'ui.show_log')
        if self.log_open:
            self.log.see('end')
        self.refresh_run()

    # ---- background work -------------------------------------------------------------------------------------------

    def background(self, work, then):
        """Run work() in a thread and then(its value, or the exception it raised) on the window's thread."""
        def run():
            try:
                value = work()
            except Exception as e:
                value = e
            self.tasks.put(lambda: then(value))
        threading.Thread(target=run, daemon=True).start()

    def pump(self):
        try:
            while True:
                self.tasks.get_nowait()()
        except queue.Empty:
            pass
        self.root.after(POLL_MS * 2, self.pump)

    # ---- the graphics card -----------------------------------------------------------------------------------------

    def recorded_gpu(self):
        """The card the last setup run on the game folder recorded: shown at once, until the detection answers."""
        state = self.form().installed_state()
        record = (state or {}).get('steps', {}).get('oot_components') or {}
        if isinstance(record.get('gpu'), dict):
            gpu = components.Gpu.from_json(record['gpu'])
            if gpu:
                self.gpu, self.gpu_known = gpu, True

    def got_gpu(self, value):
        self.gpu, self.gpu_known = (None if isinstance(value, Exception) else value), True
        self.refresh_home()
        self.refresh_form()

    def hardware_text(self):
        """'Detected: <card>, <N> GB -> preset <name>', '' while the card is not known yet."""
        if not self.gpu_known:
            return ''
        dest = self.game_exe().parent
        have = components.usable(dest) if self.game_exe().is_file() else set(components.GROUPS)
        chosen = components.preset(self.gpu, have)
        name = self.cat('preset.' + chosen['id'])
        if chosen['tex'] != 'auto':
            name += ', ' + self.cat('preset.tex_' + chosen['tex'])
        if not self.gpu:
            return self.cat('ui.oot_hw_unknown', preset=name)
        return self.cat('ui.oot_hw_line', gpu=components.describe(self.gpu), preset=name)

    def hardware_facts(self, lacking):
        """The values of the home sheet's table (FACTS): the card, the first settings chosen for it, the libraries
        that are in the game folder. Dots for the first two while the card is not known yet."""
        dest, built = self.game_exe().parent, self.game_exe().is_file()
        have = components.usable(dest) if built else set()
        if self.forced_missing is not None:   # the self test's stand-in for the files of a game folder
            have = set(components.groups_for(self.gpu)) - set(lacking)
        libraries = ' \u00b7 '.join(self.cat('comp.' + g) for g in components.GROUPS if g in have) or '\u2013'
        if not self.gpu_known:
            return '\u2026', '\u2026', libraries
        chosen = components.preset(self.gpu, have if built or self.forced_missing is not None else set(components.GROUPS))
        name = self.cat('preset.' + chosen['id'])
        if chosen['tex'] != 'auto':
            name += ', ' + self.cat('preset.tex_' + chosen['tex'])
        return (components.describe(self.gpu) if self.gpu else self.cat('ui.oot_fact_unknown')), name, libraries

    def missing_groups(self):
        """The component groups this card can use that the game folder lacks a file of."""
        if self.forced_missing is not None:
            return self.forced_missing
        if not self.gpu_known or not self.game_exe().is_file():
            return []
        lacking = set(components.missing(self.game_exe().parent, self.gpu))
        return [g for g in components.groups_for(self.gpu)
                if any(f.name in lacking for f in components.FILES if f.group == g)]

    # ---- home -----------------------------------------------------------------------------------------------------

    def game_exe(self):
        return Path(self.vars['dest'].get().strip() or '.') / oot.GAME_EXE

    def build_home(self):
        """The home screen, drawn over the painting: at the left, low, whether the game can be played, which
        playthrough Play continues, Play itself (lit by the game's cursor) and the game folder and the problem report;
        at the right, cards for what is going on (the update, missing libraries, the RTX 20 / 30 frame generation mod,
        the shaders the driver builds in the background), clear of the ocarina; along the bottom, what the game runs
        on. Returns a stand-in frame: the window keeps a frame per screen."""
        c, tags = self.stage, ('scr:home',)
        text = lambda fill, font, extra=(), width=HOME_W: StageText(   # noqa: E731
            c, c.create_text(HOME_X, 0, anchor='nw', width=width, fill=fill, font=font, tags=tags + extra))
        self.home_dot = c.create_image(HOME_X, 0, anchor='w', image=self.art['dot-moss'], tags=tags)
        self.home_status = text(MOSS, 'RekText')
        self.home_title = text(CREAM, 'RekHero')
        self.home_text = text(SOFT, 'RekBody', width=HOME_W - 30)
        self.home_continues = text(SOFT, 'RekText', ('home:plays',), HOME_W - 180)
        # made first: the cursor starts on the screen's first plate (show), and on the home screen that is Play
        self.home_play = Plate(self, 'play', 236, self.start_game, 'RekPlay', tags)
        self.bind_text(self.home_play, 'text', 'ui.oot_play')
        self.home_folder = Plate(self, 'plate46', 150, self.open_game_folder, 'RekText', tags, icon='ic-folder')
        self.bind_text(self.home_folder, 'text', 'ui.open_folder')
        self.home_report = Plate(self, 'plate46', 180, self.make_report, 'RekText', tags, icon='ic-report')
        self.bind_text(self.home_report, 'text', 'ui.oot_home_report')
        self.home_switch = Plate(self, 'plate40', 120, self.open_saves, 'RekText', tags + ('home:plays',))
        self.bind_text(self.home_switch, 'text', 'ui.saves_play_switch')
        # the cards at the right; each picture is made as tall as its text (card_image)
        card = lambda name: c.create_image(CARD_X, 0, anchor='nw', tags=tags + (name,))   # noqa: E731
        line = lambda fill, font, name, width=CARD_TEXT: StageText(   # noqa: E731
            c, c.create_text(CARD_X + CARD_PAD, 0, anchor='nw', width=width, fill=fill, font=font, tags=tags + (name,)))
        self.update_card = card('home:update')
        self.update_label = line(SOFT, 'RekText', 'home:update')
        self.notes_body = line(SOFT, 'RekText', 'home:notes')
        make = lambda kind, id, command: (lambda p: (self.bind_text(p, 'text', id), p)[1])(   # noqa: E731
            Plate(self, kind, 150, command, 'RekStrong', tags + ('home:update',)))
        self.update_now = make('go40', 'ui.oot_update_now', self.start_update)
        self.update_restart = make('go40', 'ui.oot_update_restart', self.restart_for_update)
        self.update_page = make('plate40', 'ui.oot_update_page', self.open_release_page)
        self.update_check = make('plate40', 'ui.oot_update_check', lambda: self.check_updates(force=True))
        self.update_finish = make('go40', 'ui.oot_home_update', lambda: self.show('form'))   # an update left halfway
        for p, name in ((self.update_now, 'b-download'), (self.update_restart, 'b-rebuild'), (self.update_page, 'b-external'),
                        (self.update_check, 'b-rebuild'), (self.update_finish, 'b-rebuild')):
            p.give_icon(name)
        self.update_shown, self.comp_shown, self.notes_lines, self.update_news = [self.update_check], False, [], False
        self.fact_texts = ('', '', '', '')
        # the libraries that could not be downloaded
        self.comp_card = card('home:comp')
        self.comp_label = line(RED, 'RekText', 'home:comp')
        self.comp_retry = Plate(self, 'plate40', 150, self.retry_components, 'RekStrong', tags + ('home:comp',))
        self.bind_text(self.comp_retry, 'text', 'ui.oot_components_retry')
        # the RTX 20 / 30 frame generation mod (installer/fgmod.py): a third-party add-on, only on the player's choice
        self.fgmod_card = card('home:fgmod')
        self.fgmod_label = line(SOFT, 'RekText', 'home:fgmod')
        self.fgmod_go = Plate(self, 'plate40', 150, self.fgmod_pressed, 'RekStrong', tags + ('home:fgmod',))
        self.fgmod_state, self.fgmod_armed = None, False
        # the background job (shader_view): the driver's build of the shaders and the textures after the setup
        self.shaders_card = card('home:shaders')
        self.shaders_name = line(CREAM, 'RekStrong', 'home:shaders')
        self.shaders_status = line(SOFT, 'RekText', 'home:shaders')
        self.shaders_detail = line(SOFT, 'RekText', 'home:shaders')
        self.shaders_note = line(DIM, 'RekSmall', 'home:shaders')
        self.shaders_bar = c.create_image(0, 0, anchor='w', tags=tags + ('home:shaders',))
        self.shaders_fill = c.create_image(0, 0, anchor='w', tags=tags + ('home:shaders',))
        self.shaders_pause = Plate(self, 'plate40', 110, self.pause_shaders, 'RekStrong', tags + ('home:shaders',))
        self.bind_text(self.shaders_name, 'text', 'ui.oot_shaders_name')
        self.shaders_view = None
        # the status line: what the game runs on, as the home screen's facts (FACTS) with a picture each
        self.facts = []
        for icon in ('ic-card', 'ic-picture', 'ic-layers', 'ic-mods'):
            pic = c.create_image(0, STAGE_H - STATUS_H // 2, anchor='w', image=self.art[icon], tags=tags)
            self.facts.append((pic, StageText(c, c.create_text(0, STAGE_H - STATUS_H // 2, anchor='w', fill=SOFT,
                                                               font='RekText', tags=tags))))
        self.home_version = StageText(c, c.create_text(STAGE_W - 24, STAGE_H - STATUS_H // 2, anchor='e', fill=DIM,
                                                       font='RekText', tags=tags))
        self.bind_text(self.home_version, 'text', 'ui.version', version=self.layout.release)
        return ttk.Frame(self.body)

    def lift(self, font):
        """text_lift of one of the window's fonts."""
        if font not in self.lifts:
            self.lifts[font] = text_lift(self.root, font)
        return self.lifts[font]

    def at_middle(self, item, x, middle):
        """Places a one-line text of the stage (anchor 'w', 'e' or 'center') so that its letters look centred on the
        line `middle`: the middle of a plate, a row, a picture beside it."""
        self.stage.coords(item, x, middle - self.lift(self.stage.itemcget(item, 'font')))

    def place_row(self, y, name, shade, value, x=34 + 54):
        """A list row's texts on the middle of its strip (46 high from y): the name, its shade a pixel down and to the
        right, and the value in the middle of the dark cell."""
        self.at_middle(name, x, y + 23)
        self.at_middle(shade, x + 1, y + 24)
        self.at_middle(value, 34 + 722 + 164, y + 23)

    def fill_image(self, width):
        """A progress bar's amber share `width` pixels long ('' under its two round ends: nothing to show yet)."""
        width = int(width)
        if width < 6:
            return ''
        key = ('bar', width)
        if key not in self.cursors:
            self.cursors[key] = bar_image(self.art['bar-fill'], width)
        return self.cursors[key]

    def card_image(self, kind, height):
        key = (kind, 'card', int(height))
        if key not in self.cursors:
            self.cursors[key] = tall_plate(self.art[kind], int(height))
        return self.cursors[key]

    def layout_home(self):
        """The left block from Play up, each line above the one below it, as tall as its text came out; the cards at
        the right from the top down; the pieces that are not there now are hidden. Only while the home screen is
        shown: showing a screen shows all its items."""
        if getattr(self, 'screen', None) != 'home':
            return
        c = self.stage

        def tall(item):
            box = c.bbox(item)
            return box[3] - box[1] if box else 0

        left, top, right, bottom = self.edges()
        hx, cx = left + HOME_X, right - 28 - CARD_W
        # ---- the left block, bottom up
        y = bottom - (STAGE_H - PLAY_Y)
        self.home_play.place(hx, y)
        x = hx + self.home_play.width + 20
        for p in (self.home_folder, self.home_report):
            p.fit(pad=16)
            p.place(x, y + (self.home_play.height - p.height) // 2)
            x += p.width + 10
        plays = bool(c.itemcget(self.home_continues.item, 'text'))
        c.itemconfigure('home:plays', state='normal' if plays else 'hidden')
        self.home_switch.show(plays)
        if plays:
            y -= 16 + 40
            self.home_switch.fit(pad=16)
            c.coords(self.home_continues.item, hx, y + (40 - tall(self.home_continues.item)) // 2 - self.lift('RekText'))
            box = c.bbox(self.home_continues.item)
            self.home_switch.place((box[2] if box else hx) + 14, y)
        y -= 16 + tall(self.home_text.item)
        c.coords(self.home_text.item, hx, y)
        y -= 10 + tall(self.home_title.item)
        c.coords(self.home_title.item, hx, y)
        y -= 8 + tall(self.home_status.item)
        c.coords(self.home_status.item, hx + 22, y)
        c.coords(self.home_dot, hx, y + tall(self.home_status.item) // 2 + self.lift('RekText'))   # on its letters' middle

        # ---- the cards at the right, top down: once without the release notes, then again with as much of them as
        # the room left above the status line takes
        status_top, bottom = bottom, bottom - STATUS_H - 14
        view = self.shader_view()
        self.shaders_view = view
        end = self.place_cards(cx, top + CARD_TOP, view, 0)
        if self.notes_lines and bottom - end > 70:
            self.place_cards(cx, top + CARD_TOP, view, bottom - end)

        # ---- the status line: what the game runs on, each fact clipped to its share of the line
        x, sy = left + EDGE, status_top - STATUS_H // 2
        self.at_middle(self.home_version.item, right - EDGE, sy)
        box = c.bbox(self.home_version.item)
        stop = (box[0] if box else right - EDGE - 100) - 32   # the facts end this far before the version
        width = stop - x - len(self.facts) * (26 + 32)
        # each fact as wide as it needs while they all fit; else the room is shared out so the short ones stay whole
        # and only the longest are cut, to equal widths
        need = [self.fonts['RekText'].measure(t) for t in self.fact_texts]
        rooms, left_over, open_ = list(need), width, sorted(range(len(need)), key=lambda i: need[i])
        while open_:
            fair = left_over // len(open_)
            i = open_[0]
            if need[i] <= fair:
                left_over -= need[i]
                open_.pop(0)
            else:
                for j in open_:
                    rooms[j] = max(40, fair)
                break
        for (pic, value), room, text in zip(self.facts, rooms, self.fact_texts):
            value.configure(text=self.clip(text, 'RekText', room))
            c.coords(pic, x, sy)
            self.at_middle(value.item, x + 26, sy)
            box = c.bbox(value.item)
            x = (box[2] if box and text else x + 26) + 32
        self.place_cursor()

    def place_cards(self, cx, y, view, notes_room):
        """The home screen's cards at the right from y down (update, missing libraries, the frame generation mod, the
        shaders); the update card carries up to notes_room pixels of the release's notes. Returns the last card's
        bottom."""
        c = self.stage

        def tall(item):
            box = c.bbox(item)
            return box[3] - box[1] if box else 0

        def buttons(plates, y):
            """A row of plates under a card's text, wrapped where the card ends; returns the row's bottom."""
            px = cx + CARD_PAD
            for p in plates:
                p.fit(pad=16)
                if px + p.width > cx + CARD_W - CARD_PAD and px > cx + CARD_PAD:
                    px, y = cx + CARD_PAD, y + 48
                p.place(px, y)
                px += p.width + 8
            return y + 40

        def card(item, kind, top, end):
            c.itemconfigure(item, image=self.card_image(kind, end - top))
            c.coords(item, cx, top)

        top, y = y, y + CARD_PAD
        c.coords(self.update_label.item, cx + CARD_PAD, y)
        y += tall(self.update_label.item) + 10
        updates = (self.update_now, self.update_restart, self.update_finish, self.update_page, self.update_check)
        for p in updates:
            p.show(p in self.update_shown)
        shown = bool(self.notes_lines) and notes_room > 0
        c.itemconfigure('home:notes', state='normal' if shown else 'hidden')
        if shown:
            lines, item = list(self.notes_lines), self.notes_body.item
            c.itemconfigure(item, text='\n'.join(lines))
            c.coords(item, cx + CARD_PAD, y)
            while len(lines) > 1 and tall(item) > notes_room - 12:
                lines.pop()
                c.itemconfigure(item, text='\n'.join(lines).rstrip() + '\n\u2026')
            y += tall(item) + 12
        plates = [p for p in updates if p in self.update_shown]
        if plates:
            y = buttons(plates, y)
        else:
            y -= 10
        card(self.update_card, 'card-amber' if self.update_news else 'card', top, y + CARD_PAD)
        y += CARD_PAD + CARD_GAP

        c.itemconfigure('home:comp', state='normal' if self.comp_shown else 'hidden')
        if self.comp_shown:
            top, y = y, y + CARD_PAD
            c.coords(self.comp_label.item, cx + CARD_PAD, y)
            y = buttons([self.comp_retry], y + tall(self.comp_label.item) + 10)
            card(self.comp_card, 'card', top, y + CARD_PAD)
            y += CARD_PAD + CARD_GAP

        c.itemconfigure('home:fgmod', state='normal' if self.fgmod_state else 'hidden')
        if self.fgmod_state:
            top, y = y, y + CARD_PAD
            c.coords(self.fgmod_label.item, cx + CARD_PAD, y)
            y += tall(self.fgmod_label.item) + 10
            has_button = self.fgmod_state != 'foreign'
            self.fgmod_go.show(has_button)
            if has_button:
                y = buttons([self.fgmod_go], y)
            else:
                y -= 10
            card(self.fgmod_card, 'card', top, y + CARD_PAD)
            y += CARD_PAD + CARD_GAP

        c.itemconfigure('home:shaders', state='normal' if view else 'hidden')
        if view:
            top, y = y, y + CARD_PAD
            c.coords(self.shaders_name.item, cx + CARD_PAD, y)
            y += tall(self.shaders_name.item) + 6
            c.coords(self.shaders_status.item, cx + CARD_PAD, y)
            c.itemconfigure(self.shaders_status.item, text=view['status'])
            y += tall(self.shaders_status.item) + 6
            if view['detail']:
                c.coords(self.shaders_detail.item, cx + CARD_PAD, y)
                c.itemconfigure(self.shaders_detail.item, text=view['detail'], state='normal')
                y += tall(self.shaders_detail.item) + 8
            else:
                c.itemconfigure(self.shaders_detail.item, state='hidden')
            bar = view['fraction'] is not None
            for item in (self.shaders_bar, self.shaders_fill):
                c.itemconfigure(item, state='normal' if bar else 'hidden')
            self.shaders_pause.show(view['button'] is not None)
            if view['button'] is not None:
                self.shaders_pause.configure(text=self.cat(view['button']))
                self.shaders_pause.fit(pad=16)
                self.shaders_pause.place(cx + CARD_W - CARD_PAD - self.shaders_pause.width, y)
            if bar:
                width = CARD_TEXT - (self.shaders_pause.width + 12 if view['button'] is not None else 0)
                for item in (self.shaders_bar, self.shaders_fill):
                    c.coords(item, cx + CARD_PAD, y + 20)
                c.itemconfigure(self.shaders_bar, image=self.track_image(width))
                c.itemconfigure(self.shaders_fill, image=self.fill_image(round(width * min(1.0, max(0.0, view['fraction'])))))
            if bar or view['button'] is not None:
                y += 48
            if view['note']:
                c.itemconfigure(self.shaders_note.item, text=view['note'], state='normal')
                c.coords(self.shaders_note.item, cx + CARD_PAD, y)
                y += tall(self.shaders_note.item) + 6
            else:
                c.itemconfigure(self.shaders_note.item, state='hidden')
            card(self.shaders_card, 'card', top, y + CARD_PAD - 6)
            y += CARD_PAD
        return y

    forced_ready = None       # the self test's stand-in for a game folder that holds the game

    def refresh_home(self):
        ready = self.game_exe().is_file() if self.forced_ready is None else self.forced_ready
        dest = self.vars['dest'].get().strip()
        text = self.cat('ui.oot_home_text' if ready else 'ui.oot_home_missing', dest=dest)
        title, status, colour, dot = 'ui.oot_home_ready', self.cat('ui.oot_home_status', version=self.layout.release), MOSS, 'dot-moss'
        if not ready:
            title, colour, dot = 'ui.oot_home_nogame', DIM, 'dot-off'
        state = self.form().installed_state() if ready else None
        attention = False
        rebuild_needed = False
        if state and state.get('release') and state['release'] != self.layout.release:
            text, attention, rebuild_needed = self.cat('ui.oot_built_by_older', dest=dest, built=state['release'],
                                                       version=self.layout.release), True, True
        problem = self.game_problem(Path(dest or '.')) if ready or self.forced_problem is not None else None
        if problem:   # what Play does about it is in start_game
            text, attention, rebuild_needed = self.cat(problem[0], **problem[1]), True, False
        elif self.start_failure:
            text, attention, rebuild_needed = self.cat('ui.oot_start_failed', reason=self.start_failure,
                                                       log=str(Path(dest or '.') / 'logs' / 'rekarina.log')), True, False
        elif ready and self.last_run_failed():   # the game stopped with an error last time: say what to send
            text += '\n\n' + self.cat('ui.oot_report_after_crash')
        if attention:
            title, colour, dot = ('ui.oot_home_rebuild_needed' if rebuild_needed else 'ui.oot_home_attention',
                                  AMBER, 'dot-amber')
        self.home_text.configure(text=text)
        self.home_title.configure(text=self.cat(title))
        self.home_status.configure(text=status)
        self.stage.itemconfigure(self.home_status.item, fill=colour)
        self.stage.itemconfigure(self.home_dot, image=self.art[dot])
        self.home_play.state(['!disabled' if ready else 'disabled'])
        self.home_continues.configure(text=self.continues_text() if ready else '')
        lacking = self.missing_groups()
        self.fact_texts = self.hardware_facts(lacking) + (self.mods_fact(),)   # clipped to the line in layout_home
        self.comp_shown = bool(lacking)
        self.fgmod_refresh()
        if lacking:
            self.comp_label.configure(text=self.cat('ui.oot_components_missing',
                                                    names=', '.join(self.cat('comp.' + g) for g in lacking)))
        self.refresh_update()

    def continues_text(self):
        """Which playthrough Play continues (saves.playthroughs: the active one comes first), with when it was saved;
        '' where it cannot be read."""
        if self.forced_plays is not None:
            plays = list(self.forced_plays)
        else:
            try:
                plays = saves.playthroughs(self.mods_dest()) if self.vars['dest'].get().strip() else []
            except (OSError, saves.SaveError):
                plays = []
        if not plays:
            return ''
        t = plays[0]
        when = self.when_text(t.played) if t.played else self.cat('ui.saves_play_unsaved')
        return self.cat('ui.oot_home_continues', name=self.play_name(t)) + '  ·  ' + when

    # ---- what keeps Play from starting the game ---------------------------------------------------------------------
    # Players of 1.2.5 pressed Play and got nothing: the dump had been moved or renamed after the setup (the game ended at
    # its start), or Rekarina.exe in the game folder was the downloaded one-file launcher saved over the game (Play then
    # opened the launcher again). The home screen says which, and Play puts it right: it asks where the dump is now, or
    # puts the game back, through a setup run that rebuilds nothing (oot.Check writes the dump's path, the package step
    # copies the game again). A game that still ends within GAME_WATCH_S of Play brings the window back with the reason.

    start_failure = ''        # why the game ended right after Play (the log's FATAL line, or its exit code)
    forced_problem = None     # the self test's stand-in for game_problem: a (text id, params) or ()

    def game_problem(self, dest):
        """(text id, params) of what keeps the game in dest from starting, None when nothing does: the game exe is the
        downloaded launcher (oot.is_single_launcher), the dump is not where the settings file says, or OneDrive keeps
        it online only (oot.dump_problem)."""
        if self.forced_problem is not None:
            return self.forced_problem or None
        if oot.is_single_launcher(dest / oot.GAME_EXE):
            return ('ui.oot_exe_is_launcher', {'dest': str(dest)})
        found = oot.dump_problem(dest)
        if found:
            return ('ui.oot_dump_' + found[0], {'path': str(found[1])})
        return None

    def ask_dump(self, dest, old):
        """The dump is not where the game reads it from: the player picks the .nup where it is now, and a setup run
        checks it and writes its path into the settings file (oot.Check, set_ini_dump). Every step but the check is
        skipped: their keys do not hold the dump's path."""
        start = Path(old).parent
        while not start.is_dir() and start.parent != start:
            start = start.parent
        picked = filedialog.askopenfilename(parent=self.root, title=self.cat('ui.oot_pick_dump'),
                                            initialdir=str(start) if start.is_dir() else None,
                                            filetypes=[(self.cat('ui.oot_dump_files'), '*.nup'), ('*', '*')])
        if not picked:
            return
        self.extra['game'].set(os.path.normpath(picked))
        self.vars['dest'].set(str(dest))
        self.pending_title = ('ui.oot_dump_title', {})
        self.start()

    def repair_game(self, dest):
        """The game exe is the downloaded launcher: a setup run copies the game from its build again (the package
        step's record no longer matches the file), and package_oot.py moves the download aside first."""
        self.vars['dest'].set(str(dest))
        self.pending_title = ('ui.oot_repair_title', {})
        self.start()

    def watch_game(self, proc, dest, began):
        """After Play, with the window hidden: a game that ends within GAME_WATCH_S with an error brings the window
        back, and the home screen says why (the log's last FATAL line, else the exit code); else the launcher ends."""
        code = proc.poll()
        if code is None and time.monotonic() - began < GAME_WATCH_S:
            self.root.after(200, lambda: self.watch_game(proc, dest, began))
            return
        if code:
            self.start_failure = stop_reason(dest, code, began)
            self.root.deiconify()
            self.refresh_home()
            self.show('home')
            return
        end_now()

    # ---- the background work after the setup (installer/oot.py background_main, shaderjob.py) ---------------------
    # Since 1.2.8 the setup's package step leaves the driver's build of every prepared shader variant and the texture
    # cache to the launcher (it held players up for 20 minutes to 1.5 hours): a child at low priority while the window
    # is open and no game runs, from the end of the setup on. Play stops it within a moment (oot.stop_background: the
    # stop file, then the tree), starts the game, hides the window and takes the job up again when the game has ended.
    # 1.2.1 to 1.2.3 prepared the rarer shader variants this way.

    shader_job = None
    launching = False   # Play: the background work is finishing what the driver has in hand, the game starts next
    shader_hidden = False       # the window is hidden while the game runs, for the job's sake
    shader_finished = None      # 'done' or 'failed' once the job ended in this window's life: the row says so
    shader_error = ''

    def shader_dest(self):
        dest = (self.model.dest if getattr(self, 'model', None) and self.model.dest else '') or self.vars['dest'].get().strip()
        return Path(dest) if dest else None

    def shader_wanted(self):
        """Whether the game folder has background work left (oot.background_pending: one small file read)."""
        dest = self.shader_dest()
        return bool(dest and oot.background_pending(dest))

    def shader_command(self):
        python = Path(sys.executable) if self.layout.dev else self.layout.python
        cmd = [str(python), '-m', 'installer.oot', '--dest', str(self.shader_dest()), '--background']
        return cmd + (['--root', str(self.layout.root)] if self.layout.dev else [])

    def shader_tick(self):
        """Once a second: take in the job's events, stop the job when a game runs, start it when none does, and show the
        window again when the game is over and there is nothing left to wait for."""
        try:
            self.shader_step()
        except Exception:   # a tick that fails must not end the ticks
            pass
        finally:
            self.root.after(1000, self.shader_tick)

    def shader_step(self):
        job, changed = self.shader_job, False
        if job is not None and job.stopping and job.stop_poll(oot.BACKGROUND_STOP_WAIT):   # (Pause)
            changed = True
        if job is not None:
            changed = job.poll() or changed
            if job.state in ('done', 'failed') and self.shader_finished is None:
                self.shader_finished, self.shader_error = job.state, job.error or ''
                changed = True
        if self.shader_finished is None and (job is not None and job.active or self.shader_hidden or
                                             (self.screen in ('home', 'mods', 'saves', 'finish') and not self.process and
                                              not self.job)):
            game = shaderjob.games_running(oot.GAME_EXE, job.pid if job is not None and job.active else None)
            if game:
                if job is not None and job.active:
                    job.stop()
                    changed = True
            elif self.shader_wanted() and not self.launching:   # (not between Play's stop and the game's start)
                if job is None:
                    dest = self.shader_dest()
                    job = self.shader_job = shaderjob.ShaderJob(self.shader_command(), self.layout.root,
                                                                stopper=lambda proc: oot.stop_background(dest, proc),
                                                                asker=lambda: oot.stop_background(dest))
                if job.start():
                    changed = True
        if self.shader_hidden and not (self.shader_job is not None and self.shader_job.active) and \
                not shaderjob.games_running(oot.GAME_EXE):
            self.shader_show_window()   # the job ended (or cannot go on) and no game runs: nothing left to wait for
            changed = True
        if changed and self.screen == 'home':
            self.layout_home()

    def shader_show_window(self):
        self.shader_hidden = False
        self.root.deiconify()
        self.root.lift()

    def shader_stop(self):
        if self.shader_job is not None:
            self.shader_job.stop()

    def pause_shaders(self):
        job = self.shader_job
        if job is None:
            return
        if job.paused:
            job.resume()
        else:
            job.pause()
        self.layout_home()

    def shader_view(self):
        """What the home sheet's shader row says: {'status', 'detail', 'fraction' (None: no bar), 'button' (text id or
        None), 'note'}, or None for no row (nothing to prepare, nothing to say)."""
        if self.forced_shaders is not None:
            return self.forced_shaders or None
        job = self.shader_job
        if self.shader_finished == 'done':
            return {'status': self.cat('ui.oot_bg_done'), 'detail': '', 'fraction': None, 'button': None, 'note': ''}
        if self.shader_finished == 'failed':
            return {'status': self.cat('ui.oot_bg_ready'), 'fraction': None, 'button': None, 'note': '',
                    'detail': self.cat('ui.oot_bg_failed', error=self.shader_error or '?')}
        if job is None or not self.shader_wanted():
            return None
        status, note, button, fraction = self.cat('ui.oot_bg_ready'), '', None, None
        if job.paused:
            detail, button = self.cat('ui.oot_shaders_paused'), 'ui.oot_shaders_resume'
        elif job.active:
            left = job.remaining()
            minutes = max(1, round(left / 60)) if left is not None else '?'
            if job.done and job.total and job.phase in ('libraries', 'textures'):
                detail = self.cat('ui.oot_bg_' + job.phase, done=f'{job.done:,}'.replace(',', ' '),
                                  total=f'{job.total:,}'.replace(',', ' '), minutes=minutes)
            else:
                detail = self.cat('ui.oot_bg_starting')
            fraction, button, note = job.fraction, 'ui.oot_shaders_pause', self.cat('ui.oot_shaders_note')
        else:
            detail, note = self.cat('ui.oot_bg_waiting'), self.cat('ui.oot_shaders_note')
        return {'status': status, 'detail': detail, 'fraction': fraction, 'button': button, 'note': note}

    def open_game_folder(self):
        dest = self.vars['dest'].get().strip()
        if dest and Path(dest).is_dir():
            open_folder_window(dest)

    def last_run_failed(self):
        """True when the game's last run ended with an error: its log (logs/rekarina.log beside the game, the newest run)
        ends with a crash report, a fatal error or a lost graphics device (runtime/report.c reads the same marks)."""
        log = self.game_exe().parent / 'logs' / 'rekarina.log'
        try:
            with open(log, 'rb') as f:
                f.seek(0, os.SEEK_END)
                f.seek(max(0, f.tell() - 256 * 1024))
                tail = f.read()
        except OSError:
            return False
        return b'FATAL' in tail or b'vk: device lost' in tail

    def make_report(self):
        """The problem report (installer/setup_report.py: one zip in reports/ of the game folder, nothing sent): the
        setup's logs, the window's log, the computer, and the game's own report (rekarina --make-report) when the game
        exists. It works before the game exists too: a player stuck in the setup has the setup's logs to send. The
        launcher then shows the folder."""
        dest = self.shader_dest()
        dest = dest.resolve() if dest else None
        try:
            work = oot.work_folder(self.layout.temp, self.run_args.get('temp'), dest)[0] if dest else None
        except OSError:
            work = None
        lines = setup_report.json_lines(getattr(self, 'log_entries', []) or [], self.cat)

        def work_fn():
            return setup_report.make(self.layout, dest, work, lines)

        def then(value):
            if isinstance(value, Exception):
                messagebox.showerror(self.cat('ui.oot_title'), self.cat('ui.oot_report_failed', detail=str(value)[:300]))
                return
            open_folder_window(value.parent)
        self.background(work_fn, then)

    def open_settings(self):
        """rekarina.ini in the player's text editor: every setting has its explanation there. (totk.ini in a folder
        the game has not started in since it was renamed.)"""
        ini_file = self.game_exe().parent / oot.INI
        if not ini_file.is_file():
            ini_file = self.game_exe().parent / oot.OLD_INI
        if ini_file.is_file() and os.name == 'nt':
            os.startfile(str(ini_file))

    # ---- the launcher's update -------------------------------------------------------------------------------------

    # ---- mods -----------------------------------------------------------------------------------------------------
    # The Mods page, drawn on the stage: a row per mod of the game folder's mods folder (mods.py reads it as the game
    # does), the mark and the name on the strip, in the dark cell whether it is on and what it holds. The game's cursor
    # lies on the chosen row's cell: Up and Down move it, Enter, the space bar or a click on the cell switches the mod.
    # The plates under the list add a mod (a .zip or a folder), open the mods folder, move the chosen mod (the higher
    # mod wins a file two mods change), take it out (its folder goes to mods-removed) and, when a mod's code patch is
    # not in the build yet, rebuild the game.

    def build_mods_stage(self):
        c, tags = self.stage, ('scr:mods',)
        title = StageText(c, c.create_text(34, 78, anchor='nw', fill=CREAM, font='RekTitle', tags=tags))
        self.bind_text(title, 'text', 'ui.mods_title')
        self.mods_path = c.create_text(STAGE_W - 34, 100, anchor='e', fill=DIM, font='RekSmall', tags=tags)
        self.mods_empty = StageText(c, c.create_text(34, MODS_TOP + 6, anchor='nw', fill=SOFT, font='RekBody',
                                                     width=STAGE_W - 68, tags=tags))
        self.bind_text(self.mods_empty, 'text', 'ui.mods_empty')
        self.mod_rows = []
        for i in range(MODS_ROWS):
            y, row_tags = MODS_TOP + i * STEP_PITCH, tags + (f'mods:row{i}',)
            row = c.create_image(34, y, image=self.art['row'], anchor='nw', tags=row_tags)
            mark = c.create_text(34 + 28, y + 23, fill=CREAM, font='RekMark', tags=row_tags)
            shade = c.create_text(34 + 55, y + 24, anchor='w', fill=PLATE_SHADE, font='RekBody', tags=row_tags)
            name = c.create_text(34 + 54, y + 23, anchor='w', fill=CREAM, font='RekBody', tags=row_tags)
            note = c.create_text(0, y + 24, anchor='w', fill=NOTE, font='RekSmall', tags=row_tags)
            value = c.create_text(34 + 722 + 164, y + 23, fill=DIM, font='RekText', tags=row_tags)
            self.mod_rows.append((row, mark, shade, name, note, value))
            c.tag_bind(f'mods:row{i}', '<Button-1>', lambda e, i=i: self.click_mod(i, c.canvasx(e.x) >= 34 + 722))
            c.tag_bind(f'mods:row{i}', '<Double-Button-1>', lambda _e, i=i: self.click_mod(i, True))
            c.tag_bind(f'mods:row{i}', '<Enter>', lambda _e: c.configure(cursor='hand2'))
            c.tag_bind(f'mods:row{i}', '<Leave>', lambda _e: c.configure(cursor=''))
        # 'disabled': drawn, but the clicks go to the row under it (place_cursor)
        self.mods_cursor = c.create_image(0, 0, image=self.art['cursor-cell'], anchor='nw', state='disabled', tags=tags)
        self.mods_total = c.create_image(34, 0, image=self.art['total'], anchor='nw', tags=tags)
        self.mods_count = c.create_text(0, 0, anchor='w', fill=CREAM, font='RekBody', tags=tags)
        self.mods_hint = c.create_text(0, 0, anchor='e', fill=DIM, font='RekText', tags=tags)
        self.mods_line = c.create_text(34, 0, anchor='nw', fill=DIM, font='RekSmall', width=STAGE_W - 68, tags=tags)
        make = lambda kind, id, command: (lambda p: (self.bind_text(p, 'text', id), p)[1])(   # noqa: E731
            Plate(self, kind, 120, command, 'RekStrong', tags))
        self.mods_add_zip = make('plate40', 'ui.mods_add_zip', lambda: self.add_mod(False))
        self.mods_add_dir = make('plate40', 'ui.mods_add_folder', lambda: self.add_mod(True))
        self.mods_open = make('plate40', 'ui.open_folder', self.open_mods_folder)
        self.mods_up = make('plate40', 'ui.mods_up', lambda: self.move_mod(-1))
        self.mods_down = make('plate40', 'ui.mods_down', lambda: self.move_mod(1))
        self.mods_remove = make('plate40', 'ui.mods_remove', self.remove_mod)
        self.mods_rebuild = make('go40', 'ui.mods_rebuild', self.rebuild_mods)
        self.mods_back = make('plate40', 'ui.back', self.go_home)
        for p, name, only in ((self.mods_add_zip, 'b-zip', False), (self.mods_add_dir, 'b-folder-plus', False),
                              (self.mods_open, 'b-folder', True), (self.mods_up, 'b-up', True), (self.mods_down, 'b-down', True),
                              (self.mods_remove, 'b-trash', True), (self.mods_rebuild, 'b-rebuild', False),
                              (self.mods_back, 'b-back', True)):
            p.give_icon(name, only)
        for key, step in (('<Control-Up>', -1), ('<Control-Down>', 1)):
            c.bind(key, lambda _e, step=step: self.screen == 'mods' and self.move_mod(step))
        c.bind('<MouseWheel>', lambda e: self.screen == 'mods' and self.step_mod(-1 if e.delta > 0 else 1))
        self.root.bind('<FocusIn>', self.mods_focus, add='+')
        c.itemconfigure('scr:mods', state='hidden')

    def mods_dest(self):
        return self.game_exe().parent

    def scan_mods(self):
        if self.forced_mods is not None:
            return list(self.forced_mods)
        if not self.vars['dest'].get().strip():
            return []
        try:
            return mods.scan(self.mods_dest())
        except OSError:
            return []

    def mods_fact(self):
        """The home sheet's line about the mods: how many are on, and how many wait for a rebuild. It begins with the
        word "Mods": in the status line its picture alone left a bare "none" a tester could not place (rc.30)."""
        total, on, waiting = mods.summary(self.scan_mods())
        head = self.cat('ui.oot_fact_mods') + ': '
        if not total:
            return head + self.cat('ui.mods_fact_none')
        text = head + self.cat('ui.mods_fact', on=on, count=total)
        return text + ' \u00b7 ' + self.cat('ui.mods_fact_waits', count=waiting) if waiting else text

    def clip(self, text, font, room):
        """text, or as much of it as `room` pixels hold in that font, with three dots."""
        f = self.fonts[font]
        if f.measure(text) <= room:
            return text
        while text and f.measure(text + '\u2026') > room:
            text = text[:-1]
        return text.rstrip() + '\u2026'

    def chosen_mod(self):
        return next((m for m in self.mod_list if m.name == self.mod_sel), None)

    def mod_value(self, m):
        """A row's cell: on, off or waiting, then what the mod holds."""
        state = 'ui.mods_off' if m.problem or not m.enabled else 'ui.mods_waits' if m.waits else 'ui.mods_on'
        if m.problem in (mods.EMPTY, mods.PLUGIN):
            holds = [self.cat('ui.mods_kind_' + m.problem)]
        else:
            count = {mods.FILES: m.files, mods.PATCH: m.patches, mods.CHEATS: m.cheats}
            holds = [self.cat('ui.mods_kind_' + k, count=count[k]) for k in m.kinds]
        room, parts = self.art['cursor-cell'].width() - 2 * CURSOR_MARGIN - 24, [self.cat(state)] + holds
        while len(parts) > 2 and self.fonts['RekText'].measure(' \u00b7 '.join(parts)) > room:
            parts.pop()   # what does not fit is left out, the last kind first
        return self.clip(' \u00b7 '.join(parts), 'RekText', room)

    def refresh_mods(self, rescan=True):
        """The page from the mods folder as it is now. Only while it is shown: showing a screen shows all its items."""
        if getattr(self, 'screen', None) != 'mods':
            return
        c = self.stage
        if rescan:
            self.mod_list = self.scan_mods()
        found = self.mod_list
        names = [m.name for m in found]
        if self.mod_sel not in names:   # the chosen mod is gone: the one that took its place, or the first
            self.mod_sel = names[min(self.mod_at, len(names) - 1)] if names else None
        at = self.mod_at = names.index(self.mod_sel) if names else 0
        self.mod_first = max(0, min(self.mod_first, len(found) - MODS_ROWS, at), at - MODS_ROWS + 1)
        c.itemconfigure(self.mods_path, text=self.clip(str(mods.mods_dir(self.mods_dest())), 'RekSmall', 760))
        c.itemconfigure(self.mods_empty.item, state='hidden' if found else 'normal')
        for i, (row, mark, shade, name, note, value) in enumerate(self.mod_rows):
            m = found[self.mod_first + i] if self.mod_first + i < len(found) else None
            c.itemconfigure(f'mods:row{i}', state='normal' if m else 'hidden')
            if not m:
                continue
            self.place_row(MODS_TOP + i * STEP_PITCH, name, shade, value)
            live = m.enabled and not m.problem
            waits = live and m.waits
            hint = (self.cat('ui.mods_note_waits') if waits else self.cat('ui.mods_problem_' + m.problem) if m.problem else '')
            room = 722 - 54 - 16 - (self.fonts['RekSmall'].measure(hint) + 16 if hint else 0)
            text = self.clip(m.name, 'RekBody', room)
            c.itemconfigure(row, image=self.art['row-hot' if self.mod_first + i == at else 'row' if live else 'row-dim'])
            c.itemconfigure(mark, text=MODS_MARK['no' if m.problem else 'on' if m.enabled else 'off'],
                            fill=DONE_TEXT if live else DIM)
            c.itemconfigure(name, text=text, fill=CREAM if live else DIM)
            c.itemconfigure(shade, text=text if live else '')
            c.itemconfigure(note, text=hint, fill=NOTE if waits else DIM)
            self.at_middle(note, 34 + 54 + self.fonts['RekBody'].measure(text) + 16, MODS_TOP + i * STEP_PITCH + 23)
            c.itemconfigure(value, text=self.mod_value(m), fill=NOTE if waits else CREAM if live else DIM)
        c.itemconfigure(self.mods_cursor, state='hidden')   # the chosen row is lit instead
        c.coords(self.mods_cursor, 34 + 722 - CURSOR_MARGIN, MODS_TOP + (at - self.mod_first) * STEP_PITCH - CURSOR_MARGIN)
        # the total line, the line under it, the plates
        total, on, waiting = mods.summary(found)
        y = MODS_TOP + max(1, min(len(found), MODS_ROWS)) * STEP_PITCH + 6
        count = self.cat('ui.mods_total', count=total, on=on)
        if waiting:
            count += '  \u00b7  ' + self.cat('ui.mods_fact_waits', count=waiting)
        hint = self.cat('ui.mods_order_hint') if len(found) > 1 else ''
        if len(found) > MODS_ROWS:
            hint = self.cat('ui.mods_window', first=self.mod_first + 1, last=self.mod_first + MODS_ROWS, count=len(found))
        c.coords(self.mods_total, 34, y)
        for item in (self.mods_total, self.mods_count, self.mods_hint):   # nothing to count on an empty page
            c.itemconfigure(item, state='normal' if found else 'hidden')
        c.itemconfigure(self.mods_count, text=count)
        self.at_middle(self.mods_count, 34 + 18, y + 22)
        c.itemconfigure(self.mods_hint, text=hint)
        self.at_middle(self.mods_hint, STAGE_W - 34 - 18, y + 22)
        if hint and c.bbox(self.mods_hint)[0] < c.bbox(self.mods_count)[2] + 24:   # no room for both: the count stays
            c.itemconfigure(self.mods_hint, text='')
        chosen, idle = self.chosen_mod(), not self.mod_busy
        # a folder the setup did not build has no rebuild: nothing here offers one
        can_build = self.forced_mods is not None or self.form().installed_state() is not None
        fill, line = self.mod_note or (DIM, self.cat('ui.mods_hint_rebuild') if waiting and can_build else '')
        c.itemconfigure(self.mods_line, text=line, fill=fill)
        c.coords(self.mods_line, 34, y + 44 + 12)
        self.mods_rebuild.show(bool(waiting) and can_build)
        for p, on in ((self.mods_add_zip, idle), (self.mods_add_dir, idle), (self.mods_up, idle and chosen and at > 0),
                      (self.mods_down, idle and chosen and at < len(found) - 1), (self.mods_remove, idle and chosen),
                      (self.mods_rebuild, idle)):
            p.state(['!disabled' if on else 'disabled'])
        self.place_mod_plates()
        self.place_cursor()

    def place_mod_plates(self):
        """The plates in one row above the window's lower edge: what changes the list from the left, Back at the
        right end with Rebuild beside it. With less padding where a language's words are long."""
        left = [self.mods_add_zip, self.mods_add_dir, self.mods_open, self.mods_up, self.mods_down, self.mods_remove]
        right = [p for p in (self.mods_rebuild, self.mods_back) if p.shown]
        for pad, gap in ((22, 10), (14, 8), (9, 6)):
            for p in left + right:
                p.fit(pad=pad, least=64)
            if sum(p.width + gap for p in left + right) - gap + 16 <= STAGE_W - 68:
                break
        x, y = 34, STAGE_H - 58
        for p in left:
            p.place(x, y)
            x += p.width + gap
        x = STAGE_W - 34
        for p in reversed(right):
            x -= p.width
            p.place(x, y)
            x -= gap

    def open_mods(self):
        self.mod_note, self.mod_sel, self.mod_first, self.mod_at = None, None, 0, 0
        self.show('mods')

    def mods_focus(self, event):
        """The window came to the front again: the mods folder may have changed meanwhile (Open folder)."""
        if event.widget is self.root and self.screen == 'mods' and not self.mod_busy:
            self.refresh_mods()

    def step_mod(self, step):
        """The list's cursor one row on or back; the plates' cursor steps aside."""
        self.cursor_keys = False
        self.set_cursor(None)
        if self.mod_list:
            self.mod_sel = self.mod_list[max(0, min(len(self.mod_list) - 1, self.mod_at + step))].name
            self.refresh_mods(rescan=False)
        return 'break'

    def click_mod(self, row, switch):
        """A click on a row of the list chooses its mod; on the row's cell it also switches it."""
        if self.mod_first + row < len(self.mod_list):
            self.stage.focus_set()
            self.cursor_keys = False
            self.set_cursor(None)
            self.mod_sel = self.mod_list[self.mod_first + row].name
            if switch:
                self.toggle_mod()
            else:
                self.refresh_mods(rescan=False)

    def mod_action(self, work, rescan=True):
        """One change of the mods folder; under the list the line it returns (colour, text), or what went wrong.
        rescan False: work brought self.mod_list up to date itself (a switch or a move); the folder is scanned again
        only when it failed."""
        self.mod_note = None
        try:
            note = work()
            self.mod_note = note if isinstance(note, tuple) else None
        except mods.ModError as e:
            self.mod_note, rescan = (RED, self.cat(e.id, **e.params)), True
        except OSError as e:
            self.mod_note, rescan = (RED, self.cat('mods.failed', detail=str(e))), True
        self.refresh_mods(rescan=rescan)

    def toggle_mod(self):
        m = self.chosen_mod()
        if not m or self.mod_busy or self.forced_mods is not None:
            return
        if m.problem:   # it cannot be switched on: the line under the list says why
            self.mod_note = (NOTE, self.cat('ui.mods_cannot_' + m.problem, name=m.name))
            return self.refresh_mods(rescan=False)
        def work():
            mods.set_enabled(self.mods_dest(), m.name, not m.enabled)
            m.enabled = not m.enabled   # the list as a scan would give it, without describing every mod again
        self.mod_action(work, rescan=False)

    def move_mod(self, step):
        m = self.chosen_mod()
        if m and not self.mod_busy and self.forced_mods is None:
            def work():
                mods.move(self.mods_dest(), m.name, step)
                found = self.mod_list
                i = next((k for k, x in enumerate(found) if x.name == m.name), None)
                if i is not None and 0 <= i + step < len(found):
                    found[i], found[i + step] = found[i + step], found[i]
            self.mod_action(work, rescan=False)
        return 'break'

    def remove_mod(self):
        m = self.chosen_mod()
        if not m or self.mod_busy or self.forced_mods is not None:
            return 'break'

        self.mod_action(lambda: (SOFT, self.cat('ui.mods_removed', name=m.name,
                                                path=str(mods.remove(self.mods_dest(), m.name)))))
        return 'break'

    def add_mod(self, folder):
        """A mod from a .zip, .7z or .rar, or from a folder, copied into the mods folder off the window's thread: a
        large mod takes a while."""
        if self.mod_busy:
            return
        if folder:
            path = filedialog.askdirectory(parent=self.root, title=self.cat('ui.mods_pick_folder'), mustexist=True)
        else:
            path = filedialog.askopenfilename(parent=self.root, title=self.cat('ui.mods_pick_zip'),
                                              filetypes=[(self.cat('ui.mods_archive_files'), '*.zip *.7z *.rar')])
        if not path:
            return
        dest, source = self.mods_dest(), Path(os.path.normpath(path))
        self.mod_busy, self.mod_note = True, (SOFT, self.cat('ui.mods_adding', name=source.name))
        self.refresh_mods(rescan=False)
        self.background(lambda: mods.add(dest, source), self.added_mod)

    def added_mod(self, value):
        self.mod_busy = False
        if isinstance(value, mods.ModError):
            self.mod_note = (RED, self.cat(value.id, **value.params))
        elif isinstance(value, Exception):
            self.mod_note = (RED, self.cat('mods.failed', detail=str(value)))
        else:
            self.mod_sel, self.mod_note = value.name, (SOFT, self.cat('ui.mods_added', name=value.name))
        self.refresh_mods()

    def open_mods_folder(self):
        folder = mods.mods_dir(self.mods_dest())
        try:
            folder.mkdir(parents=True, exist_ok=True)
        except OSError:
            return
        open_folder_window(folder)

    def rebuild_mods(self):
        """The setup on this game folder, for the mods' code patches the build lacks: the translate, compile and
        package steps run, the prepared shaders, the saves and the settings stay (installer/oot.py)."""
        form = self.form()
        if self.forced_mods is not None or form.installed_state() is None:
            return
        if form.problems():   # the form says what it needs
            self.show('form')
        else:
            self.pending_title = ('ui.oot_rebuild_mods', {})
        self.start()

    # ---- saves ----------------------------------------------------------------------------------------------------
    # The Saves page shows one list in three views. Playthroughs, where it opens: a row per playthrough
    # (saves.playthroughs), the one in the game folder first and marked, its slots and when it was last saved in the
    # dark cell. Switch puts the chosen one in the game folder and stores the one that was there; New playthrough
    # stores it and leaves the game an empty save (its title screen, as on a fresh install); New and Rename ask for the
    # name in a field over the band under the list; Delete moves a stored one to profile/playthroughs-deleted after a
    # second press. Game backups: the game's own last saves of the playthrough in the game folder (save-backup, as many
    # as rekarina.ini save_backups keeps); Restore copies the chosen one in. Import a save: a row per save found on this
    # machine (saves.py: the other ports' folders, the emulators'), where it is from on the strip, its slots and the
    # time it was last written in the dark cell; a save from anywhere else comes in through Choose folder or Choose
    # .zip. A save that Restore or Import replaces is kept (profile/save-before-import), and Restore previous brings the
    # newest of those back; replacing asks once (Import and Restore turn into Replace, the line under the list says
    # what happens). Up and Down move the game's cursor over the list; Enter, a double click or the view's first plate
    # acts on the chosen row. Back and Esc go from the other two views to Playthroughs and from there home. Nothing
    # moves while the game runs (saves.game_running).

    def build_saves_stage(self):
        c, tags = self.stage, ('scr:saves',)
        self.saves_title = StageText(c, c.create_text(34, 78, anchor='nw', fill=CREAM, font='RekTitle', tags=tags))
        self.saves_path = c.create_text(STAGE_W - 34, 100, anchor='e', fill=DIM, font='RekSmall', tags=tags)
        self.saves_empty = StageText(c, c.create_text(34, MODS_TOP + 6, anchor='nw', fill=SOFT, font='RekBody',
                                                      width=STAGE_W - 68, tags=tags))
        self.save_rows = []
        for i in range(SAVES_ROWS):
            y, row_tags = MODS_TOP + i * STEP_PITCH, tags + (f'saves:row{i}',)
            row = c.create_image(34, y, image=self.art['row'], anchor='nw', tags=row_tags)
            mark = c.create_text(34 + 28, y + 23, fill=DONE_TEXT, font='RekMark', tags=row_tags)
            shade = c.create_text(34 + 55, y + 24, anchor='w', fill=PLATE_SHADE, font='RekBody', tags=row_tags)
            name = c.create_text(34 + 54, y + 23, anchor='w', fill=CREAM, font='RekBody', tags=row_tags)
            note = c.create_text(0, y + 24, anchor='w', fill=DIM, font='RekSmall', tags=row_tags)
            value = c.create_text(34 + 722 + 164, y + 23, fill=CREAM, font='RekText', tags=row_tags)
            self.save_rows.append((row, mark, shade, name, note, value))
            c.tag_bind(f'saves:row{i}', '<Button-1>', lambda _e, i=i: self.click_save(i, False))
            c.tag_bind(f'saves:row{i}', '<Double-Button-1>', lambda _e, i=i: self.click_save(i, True))
            c.tag_bind(f'saves:row{i}', '<Enter>', lambda _e: c.configure(cursor='hand2'))
            c.tag_bind(f'saves:row{i}', '<Leave>', lambda _e: c.configure(cursor=''))
        self.saves_cursor = c.create_image(0, 0, image=self.art['cursor-cell'], anchor='nw', state='disabled', tags=tags)
        self.saves_total = c.create_image(34, 0, image=self.art['total'], anchor='nw', tags=tags)
        self.saves_now = c.create_text(0, 0, anchor='w', fill=CREAM, font='RekBody', tags=tags)
        # the name of a new or renamed playthrough: a dark field in the band, after its question; Enter takes it, Esc
        # drops it (the window's own Esc would leave the page)
        self.save_name_var = tk.StringVar()
        self.save_name_entry = ttk.Entry(c, textvariable=self.save_name_var, font='RekText')
        for key in ('<Return>', '<KP_Enter>'):
            self.save_name_entry.bind(key, lambda _e: (self.confirm_name(), 'break')[1])
        self.save_name_entry.bind('<Escape>', lambda _e: (self.cancel_name(), 'break')[1])
        self.save_name_item = c.create_window(0, 0, window=self.save_name_entry, anchor='w', tags=tags)
        self.saves_line = c.create_text(34, 0, anchor='nw', fill=DIM, font='RekSmall', width=STAGE_W - 68, tags=tags)
        make = lambda kind, id, command: (lambda p: (self.bind_text(p, 'text', id), p)[1])(   # noqa: E731
            Plate(self, kind, 120, command, 'RekStrong', tags))
        # made in the order the keyboard walks them, which on each view is their order from the left
        self.saves_import = make('go40', 'ui.saves_import', self.import_chosen_save)
        self.saves_replace = make('go40', 'ui.saves_replace', self.confirm_save)
        self.saves_pick_dir = make('plate40', 'ui.saves_choose_folder', lambda: self.pick_save(True))
        self.saves_pick_zip = make('plate40', 'ui.saves_choose_zip', lambda: self.pick_save(False))
        self.saves_restore = make('plate40', 'ui.saves_restore', self.restore_save)
        self.saves_open = make('plate40', 'ui.open_folder', self.open_saves_folder)
        self.saves_switch = make('go40', 'ui.saves_play_switch', self.switch_chosen)
        self.saves_new = make('plate40', 'ui.saves_play_new', self.ask_new_play)
        self.saves_rename = make('plate40', 'ui.saves_play_rename', self.ask_rename_play)
        self.saves_delete = make('plate40', 'ui.saves_play_delete', self.ask_delete_play)
        self.saves_delete_yes = make('go40', 'ui.saves_play_delete_yes', self.confirm_delete_play)
        self.saves_to_backups = make('plate40', 'ui.saves_backups', lambda: self.saves_to('backups'))
        self.saves_to_import = make('plate40', 'ui.saves_import_page', lambda: self.saves_to('import'))
        self.saves_name_ok = make('go40', 'ui.saves_name_ok', self.confirm_name)
        self.saves_name_cancel = make('plate40', 'ui.saves_name_cancel', self.cancel_name)
        self.saves_backup_restore = make('go40', 'ui.saves_backup_restore', self.restore_chosen_backup)
        self.saves_backup_yes = make('go40', 'ui.saves_replace', self.confirm_backup)
        self.saves_backup_open = make('plate40', 'ui.open_folder', self.open_backups_folder)
        self.saves_back = make('plate40', 'ui.back', self.saves_back_pressed)
        for p, name, only in ((self.saves_import, 'b-import', False), (self.saves_replace, 'b-check', False),
                              (self.saves_pick_dir, 'b-folder', False), (self.saves_pick_zip, 'b-zip', False),
                              (self.saves_restore, 'b-history', False), (self.saves_open, 'b-folder', True),
                              (self.saves_switch, 'b-swap', False), (self.saves_new, 'b-plus', False),
                              (self.saves_rename, 'b-pencil', True), (self.saves_delete, 'b-trash', True),
                              (self.saves_delete_yes, 'b-trash', False), (self.saves_to_backups, 'b-history', False),
                              (self.saves_to_import, 'b-import', False), (self.saves_name_ok, 'b-check', False),
                              (self.saves_backup_restore, 'b-history', False), (self.saves_backup_yes, 'b-check', False),
                              (self.saves_backup_open, 'b-folder', True), (self.saves_back, 'b-back', True)):
            p.give_icon(name, only)
        self.saves_plates_all = [p for p in self.plates_made if 'scr:saves' in c.gettags(p.image)]
        c.bind('<MouseWheel>', lambda e: self.screen == 'saves' and self.step_save(-1 if e.delta > 0 else 1), add='+')
        c.itemconfigure('scr:saves', state='hidden')

    def scan_saves(self):
        """(the saves found on this machine, the game folder's own, the saves imports replaced)."""
        if self.forced_saves is not None:
            return list(self.forced_saves[0]), self.forced_saves[1], []
        if not self.vars['dest'].get().strip():
            return [], None, []
        dest = self.mods_dest()
        try:
            own_dir = saves.save_dir(dest)
            mine = os.path.normcase(os.path.realpath(own_dir)) if own_dir else None
            found = [s for s in saves.candidates() if os.path.normcase(os.path.realpath(s.path)) != mine]
            return found, saves.current(dest), saves.backups(dest)
        except (OSError, saves.SaveError):
            return [], None, []

    def scan_plays(self):
        """The playthroughs, once a switch a launcher left halfway is finished (saves.recover)."""
        if self.forced_plays is not None:
            return list(self.forced_plays)
        if not self.vars['dest'].get().strip():
            return []
        dest = self.mods_dest()
        try:
            if saves.recover(dest):
                self.save_note = (SOFT, self.cat('ui.saves_play_recovered'))
        except (OSError, saves.SaveError) as e:
            self.save_note = self.save_error(e)
        try:
            return saves.playthroughs(dest)
        except (OSError, saves.SaveError) as e:
            self.save_note = self.save_error(e)
            return []

    def scan_backups(self):
        """(the game's backups of the playthrough in the game folder, newest first; the game folder's save now)."""
        if self.forced_backups is not None:
            return list(self.forced_backups[0]), self.forced_backups[1]
        if not self.vars['dest'].get().strip():
            return [], None
        try:
            return saves.game_backups(self.mods_dest()), saves.current(self.mods_dest())
        except (OSError, saves.SaveError):
            return [], None

    def scan_view(self):
        if self.save_view == 'play':
            self.play_list = self.scan_plays()
        elif self.save_view == 'backups':
            self.backup_list, self.save_own = self.scan_backups()
        else:
            self.save_list, self.save_own, self.save_backups = self.scan_saves()

    def view_list(self):
        return {'play': self.play_list, 'backups': self.backup_list}.get(self.save_view, self.save_list)

    def when_text(self, t):
        return time.strftime('%Y-%m-%d %H:%M', time.localtime(t)) if t else ''

    def save_when(self, s):
        return self.when_text(s.modified)

    def save_value(self, s):
        return self.cat('ui.saves_cell', slots=s.slots, when=self.save_when(s))

    def save_error(self, e):
        if isinstance(e, saves.SaveError):
            return RED, self.cat('saves.' + e.code, **e.detail)
        return RED, self.cat('saves.failed', detail=str(e))

    def play_name(self, t):
        """A playthrough's name; the one a game folder had before playthroughs has none and is called the first."""
        return t.name or self.cat('ui.saves_play_unnamed')

    def profile_path(self, name):
        """A folder of the game folder's profile, as the line under the list names it."""
        return saves.profile_dir(self.mods_dest()) / name

    def view_rows(self):
        """The view's rows: (mark, name, the small print after it, the dark cell's text)."""
        if self.save_view == 'play':
            return [('\u25c6' if t.active else '\u25c7', self.play_name(t),
                     self.cat('ui.saves_play_here') if t.active else '',
                     self.cat('ui.saves_cell', slots=t.slots, when=self.when_text(t.played)) if t.slots
                     else self.cat('ui.saves_play_unsaved')) for t in self.play_list]
        if self.save_view == 'backups':
            return [('\u25cb', self.save_when(s) or s.path.name, s.path.name, self.cat('ui.saves_slots', slots=s.slots))
                    for s in self.backup_list]
        return [(SAVES_MARK.get(s.source, '\u25cb'), s.name or s.path.name, str(s.path), self.save_value(s))
                for s in self.save_list]

    def band_text(self):
        """The band under the list: the question of a name while one is asked; else what Play continues."""
        if self.save_naming is not None:
            return self.cat('ui.saves_name_new' if self.save_naming[0] == 'new' else 'ui.saves_name_rename')
        if self.save_view == 'play':
            here = self.play_list[0] if self.play_list else None
            return (self.cat('ui.saves_play_now', name=self.play_name(here), count=here.backups) if here
                    else self.cat('ui.saves_now_none'))
        own = self.save_own
        return self.cat('ui.saves_now', slots=own.slots, when=self.save_when(own)) if own else self.cat('ui.saves_now_none')

    def view_hint(self):
        if self.save_view == 'play':
            return self.cat('ui.saves_play_hint')
        if self.save_view == 'backups':
            dest = self.vars['dest'].get().strip() and self.forced_backups is None
            count = saves.backup_count(self.mods_dest()) if dest else saves.GAME_BACKUPS_DEFAULT
            return self.cat('ui.saves_backups_hint', count=count)
        return self.cat('ui.saves_hint')

    def refresh_saves(self, rescan=True):
        """The page from what is on the machine now. Only while it is shown: showing a screen shows all its items."""
        if getattr(self, 'screen', None) != 'saves':
            return
        c, view = self.stage, self.save_view
        if rescan:
            self.scan_view()
        rows = self.view_rows()
        at = self.save_at = max(0, min(self.save_at, len(rows) - 1))
        self.save_first = max(0, min(self.save_first, len(rows) - SAVES_ROWS, at), at - SAVES_ROWS + 1)
        self.saves_title.configure(text=self.cat({'play': 'ui.saves_title', 'backups': 'ui.saves_backups_title'}
                                                 .get(view, 'ui.saves_import_title')))
        folder = None
        if self.forced_saves is None and self.vars['dest'].get().strip():
            folder = self.profile_path({'play': saves.PLAYS, 'backups': saves.GAME_BACKUP}.get(view, saves.SAVE))
        c.itemconfigure(self.saves_path, text=self.clip(str(folder), 'RekSmall', 760) if folder else '')
        empty = {'play': 'ui.saves_now_none', 'backups': 'ui.saves_backups_empty'}.get(view, 'ui.saves_empty')
        c.itemconfigure(self.saves_empty.item, text=self.cat(empty), state='hidden' if rows else 'normal')
        for i, (row, mark, shade, name, note, value) in enumerate(self.save_rows):
            self.place_row(MODS_TOP + i * STEP_PITCH, name, shade, value)
            c.itemconfigure(row, image=self.art['row-hot' if self.save_first + i == at else 'row'])
            item = rows[self.save_first + i] if self.save_first + i < len(rows) else None
            c.itemconfigure(f'saves:row{i}', state='normal' if item else 'hidden')
            if not item:
                continue
            sign, label, small, cell = item
            small = self.clip(small, 'RekSmall', 722 - 54 - 32 - self.fonts['RekBody'].measure(label))
            c.itemconfigure(mark, text=sign)
            c.itemconfigure(name, text=label)
            c.itemconfigure(shade, text=label)
            c.itemconfigure(note, text=small)
            self.at_middle(note, 34 + 54 + self.fonts['RekBody'].measure(label) + 16, MODS_TOP + i * STEP_PITCH + 23)
            c.itemconfigure(value, text=self.clip(cell, 'RekText',
                                                  self.art['cursor-cell'].width() - 2 * CURSOR_MARGIN - 24))
        c.itemconfigure(self.saves_cursor, state='hidden')   # the chosen row is lit instead
        c.coords(self.saves_cursor, 34 + 722 - CURSOR_MARGIN, MODS_TOP + (at - self.save_first) * STEP_PITCH - CURSOR_MARGIN)
        # the band under the list (or the name asked for in it), the line under it, the plates
        y = MODS_TOP + max(2, min(len(rows), SAVES_ROWS)) * STEP_PITCH + 6
        band = self.band_text()
        c.coords(self.saves_total, 34, y)
        c.itemconfigure(self.saves_now, text=band)
        self.at_middle(self.saves_now, 34 + 18, y + 22)
        if self.save_naming is not None:
            x = 34 + 18 + self.fonts['RekBody'].measure(band) + 14
            c.coords(self.save_name_item, x, y + 22)
            c.itemconfigure(self.save_name_item, width=max(200, min(480, 34 + self.art['total'].width() - 18 - x)))
        c.itemconfigure(self.save_name_item, state='normal' if self.save_naming is not None else 'hidden')
        fill, line = self.save_note or (DIM, self.view_hint())
        c.itemconfigure(self.saves_line, text=line, fill=fill)
        c.coords(self.saves_line, 34, y + 44 + 12)
        self.show_save_plates()
        self.place_save_plates()
        self.place_cursor()

    def show_save_plates(self):
        """The view's plates and which of them can be pressed now; the others are hidden."""
        idle, view, chosen = not self.save_busy, self.save_view, self.chosen_play()
        stored = chosen is not None and not chosen.active
        if view == 'play' and self.save_naming is not None:
            on = {self.saves_name_ok: idle, self.saves_name_cancel: idle}
        elif view == 'play':
            asked = self.play_asked is not None
            on = {self.saves_switch: idle and stored, self.saves_new: idle,
                  self.saves_rename: idle and chosen is not None,
                  (self.saves_delete_yes if asked else self.saves_delete): idle and (asked or stored),
                  self.saves_to_backups: idle, self.saves_to_import: idle}
        elif view == 'backups':
            asked = self.play_asked is not None
            on = {(self.saves_backup_yes if asked else self.saves_backup_restore): idle and (asked or bool(self.backup_list)),
                  self.saves_backup_open: True}
        else:
            asked = self.save_asked is not None
            on = {(self.saves_replace if asked else self.saves_import): idle and (asked or bool(self.save_list)),
                  self.saves_pick_dir: idle, self.saves_pick_zip: idle,
                  self.saves_restore: idle and bool(self.save_backups), self.saves_open: True}
        on[self.saves_back] = True
        for p in self.saves_plates_all:
            p.show(p in on)
            if p in on:
                p.state(['!disabled' if on[p] else 'disabled'])

    def place_save_plates(self):
        """The plates in one row above the window's lower edge, as on the Mods page: the view's own from the left, Back
        at the right end."""
        left = [p for p in self.saves_plates_all if p.shown and p is not self.saves_back]
        right = [self.saves_back]
        for pad, gap in ((22, 10), (14, 8), (9, 6)):
            for p in left + right:
                p.fit(pad=pad, least=64)
            if sum(p.width + gap for p in left + right) - gap + 16 <= STAGE_W - 68:
                break
        x, y = 34, STAGE_H - 58
        for p in left:
            p.place(x, y)
            x += p.width + gap
        self.saves_back.place(STAGE_W - 34 - self.saves_back.width, y)

    def reset_saves_view(self):
        self.save_note, self.save_asked, self.play_asked, self.save_naming = None, None, None, None
        self.save_at, self.save_first = 0, 0

    def open_saves(self):
        self.save_view = 'play'
        self.reset_saves_view()
        self.show('saves')

    def saves_to(self, view):
        """Another view of the page, its cursor on the first row."""
        if self.save_busy:
            return 'break'
        self.save_view = view
        self.reset_saves_view()
        self.cursor_keys = False
        self.set_cursor(None)
        self.stage.focus_set()
        self.refresh_saves()
        return 'break'

    def saves_back_pressed(self):
        """Back and Esc: a name asked for is dropped; the other views go back to Playthroughs, that one home."""
        if self.save_naming is not None:
            return self.cancel_name()
        if self.save_view != 'play':
            return self.saves_to('play')
        self.go_home()
        return 'break'

    def step_save(self, step):
        """The list's cursor one row on or back; the plates' cursor steps aside, and a waiting question is dropped."""
        self.cursor_keys = False
        self.set_cursor(None)
        rows = self.view_list()
        if rows and not self.save_busy and self.save_naming is None:
            self.save_at = max(0, min(len(rows) - 1, self.save_at + step))
            self.save_asked = self.play_asked = self.save_note = None
            self.refresh_saves(rescan=False)
        return 'break'

    def click_save(self, row, bring):
        """A click on a row chooses it; a double click also acts on it (Switch, Restore, Import)."""
        if self.save_first + row < len(self.view_list()) and not self.save_busy:
            if self.save_naming is not None:
                self.save_naming = None
            self.stage.focus_set()
            self.cursor_keys = False
            self.set_cursor(None)
            self.save_at = self.save_first + row
            self.save_asked = self.play_asked = self.save_note = None
            if bring:
                self.press_saves_row()
            else:
                self.refresh_saves(rescan=False)

    def press_saves_row(self):
        """Enter on the list: the view's first plate."""
        if self.save_view == 'play':
            return self.switch_chosen()
        if self.save_view == 'backups':
            return self.confirm_backup() if self.play_asked else self.restore_chosen_backup()
        return self.import_chosen_save()

    # the import view

    def import_chosen_save(self):
        if self.save_asked is not None:
            return self.confirm_save()
        if self.save_list and not self.save_busy:
            s = self.save_list[self.save_at]
            self.ask_save(s.path, False, s.name or s.path.name)
        return 'break'

    def pick_save(self, folder):
        """A save from a folder or a .zip the player names; a folder may hold the save some levels down."""
        if self.save_busy or self.forced_saves is not None:
            return
        if folder:
            path = filedialog.askdirectory(parent=self.root, title=self.cat('ui.saves_pick_folder'), mustexist=True)
        else:
            path = filedialog.askopenfilename(parent=self.root, title=self.cat('ui.saves_pick_zip'),
                                              filetypes=[(self.cat('ui.mods_zip_files'), '*.zip')])
        if not path:
            return
        source = Path(os.path.normpath(path))
        if folder:
            root = saves.find_root(source)
            if root is None:
                self.save_asked, self.save_note = None, self.save_error(saves.SaveError('not_a_save', path=str(source)))
                return self.refresh_saves(rescan=False)
            source = root
        self.ask_save(source, not folder, source.name)

    def ask_save(self, source, archive, name):
        """Bring a save in: at once into a game folder without one, after Replace where it takes a save's place."""
        if self.forced_saves is not None:
            return
        self.save_asked = (source, archive, name)
        if self.save_own is None:
            return self.confirm_save()
        keep = saves.profile_dir(self.mods_dest()) / saves.BEFORE
        self.save_note = (NOTE, self.cat('ui.saves_confirm', name=name, path=str(keep)))
        self.refresh_saves(rescan=False)
        self.cursor_keys = True
        self.set_cursor(self.saves_replace)

    def confirm_save(self):
        if self.save_asked is None or self.save_busy:
            return 'break'
        (source, archive, name), dest = self.save_asked, self.mods_dest()
        self.save_asked, self.save_busy = None, True
        self.save_note = (SOFT, self.cat('ui.saves_importing', name=name))
        self.refresh_saves(rescan=False)
        work = (lambda: saves.import_zip(dest, source)) if archive else (lambda: saves.import_save(dest, source))
        self.background(work, lambda value: self.imported_save(value, name))
        return 'break'

    def imported_save(self, value, name):
        self.save_busy = False
        if isinstance(value, Exception):
            self.save_note = self.save_error(value)
        elif value is None:
            self.save_note = (SOFT, self.cat('ui.saves_imported', name=name))
        else:
            self.save_note = (SOFT, self.cat('ui.saves_imported', name=name) + ' '
                              + self.cat('ui.saves_kept', path=str(value)))
        self.refresh_saves()

    def restore_save(self):
        """The newest save an import replaced comes back; the imported one takes its place among the backups."""
        if self.save_busy or not self.save_backups or self.forced_saves is not None:
            return 'break'
        self.save_asked = None
        try:
            saves.restore(self.mods_dest(), self.save_backups[0])
            self.save_note = (SOFT, self.cat('ui.saves_restored'))
        except (saves.SaveError, OSError) as e:
            self.save_note = self.save_error(e)
        self.refresh_saves()
        return 'break'

    # the playthroughs view

    def chosen_play(self):
        at = self.save_at
        return self.play_list[at] if self.save_view == 'play' and 0 <= at < len(self.play_list) else None

    def play_act(self, work, done, at=None):
        """A playthrough's or a game backup's action: renames on one disk (a backup is a copy of a few hundred
        kilobytes), quick enough for the window's thread. The line under the list says what happened, or why not.
        True when it was done."""
        if self.save_busy or self.forced_plays is not None or self.forced_backups is not None:
            return False
        try:
            value = work(self.mods_dest())
        except (saves.SaveError, OSError) as e:
            self.save_note, self.play_asked = self.save_error(e), None
            self.refresh_saves()
            return False
        self.save_note, self.play_asked = (SOFT, done(value)), None
        if at is not None:
            self.save_at = at
        self.refresh_saves()
        return True

    def switch_chosen(self):
        t = self.chosen_play()
        if t is not None and not t.active:
            name = self.play_name(t)
            self.play_act(lambda dest: saves.switch_playthrough(dest, t.id, self.cat('ui.saves_play_unnamed')),
                          lambda _v: self.cat('ui.saves_play_switched', name=name), at=0)
        return 'break'

    def ask_new_play(self):
        """New playthrough: the field offers "Playthrough <n>", a number no playthrough's name has."""
        names, n = {self.play_name(t).casefold() for t in self.play_list}, len(self.play_list) + 1
        while self.cat('ui.saves_play_default', n=n).casefold() in names:
            n += 1
        return self.start_naming(('new', ''), self.cat('ui.saves_play_default', n=n))

    def ask_rename_play(self):
        t = self.chosen_play()
        if t is not None:
            self.start_naming(('rename', t.id), self.play_name(t))
        return 'break'

    def start_naming(self, what, text):
        """The band asks for a name: the field holds text, chosen whole, and takes the keyboard."""
        if self.save_busy:
            return 'break'
        self.save_naming, self.play_asked, self.save_note = what, None, None
        self.save_name_var.set(text)
        self.cursor_keys = False
        self.set_cursor(None)
        self.refresh_saves(rescan=False)
        self.save_name_entry.focus_set()
        self.save_name_entry.select_range(0, 'end')
        self.save_name_entry.icursor('end')
        return 'break'

    def confirm_name(self):
        if self.save_naming is None or self.save_busy:
            return 'break'
        (kind, pid), unnamed = self.save_naming, self.cat('ui.saves_play_unnamed')
        try:
            name = saves.clean_name(self.save_name_var.get())
        except saves.SaveError as e:
            self.save_note = self.save_error(e)
            self.refresh_saves(rescan=False)
            return 'break'
        if kind == 'new':
            work = lambda dest: saves.new_playthrough(dest, name, unnamed)   # noqa: E731
            done = lambda _v: self.cat('ui.saves_play_created', name=name)   # noqa: E731
        else:
            work = lambda dest: saves.rename_playthrough(dest, pid, name, unnamed)   # noqa: E731
            done = lambda _v: self.cat('ui.saves_play_renamed', name=name)   # noqa: E731
        asked, self.save_naming = self.save_naming, None
        if self.play_act(work, done, at=0 if kind == 'new' else None):
            self.stage.focus_set()
        else:   # the field stays for another name; the line says what was wrong with this one
            self.save_naming = asked
            self.refresh_saves(rescan=False)
            self.save_name_entry.focus_set()
        return 'break'

    def cancel_name(self):
        if self.save_naming is not None:
            self.save_naming = None
            self.stage.focus_set()
            self.refresh_saves(rescan=False)
        return 'break'

    def ask_delete_play(self):
        """Delete asks once: it turns into "Yes, delete" and the line says where the playthrough goes."""
        t = self.chosen_play()
        if t is None or t.active or self.save_busy:
            return 'break'
        self.play_asked = ('delete', t.id, self.play_name(t))
        self.save_note = (NOTE, self.cat('ui.saves_play_delete_ask', name=self.play_name(t),
                                         path=str(self.profile_path(saves.DELETED))))
        self.refresh_saves(rescan=False)
        self.cursor_keys = True
        self.set_cursor(self.saves_delete_yes)
        return 'break'

    def confirm_delete_play(self):
        if self.play_asked and self.play_asked[0] == 'delete':
            _kind, pid, name = self.play_asked
            self.play_act(lambda dest: saves.delete_playthrough(dest, pid),
                          lambda path: self.cat('ui.saves_play_deleted', name=name, path=str(path)), at=0)
        return 'break'

    # the game backups view

    def restore_chosen_backup(self):
        """Restore asks once where it replaces a save, as Import does."""
        if self.save_busy or not self.backup_list or self.save_view != 'backups':
            return 'break'
        s = self.backup_list[self.save_at]
        self.play_asked = ('restore', s.path, self.save_when(s) or s.path.name)
        if self.save_own is None:
            return self.confirm_backup()
        self.save_note = (NOTE, self.cat('ui.saves_backup_ask', when=self.play_asked[2],
                                         path=str(self.profile_path(saves.BEFORE))))
        self.refresh_saves(rescan=False)
        self.cursor_keys = True
        self.set_cursor(self.saves_backup_yes)
        return 'break'

    def confirm_backup(self):
        if self.play_asked and self.play_asked[0] == 'restore':
            _kind, path, when = self.play_asked

            def done(kept):
                text = self.cat('ui.saves_backup_restored', when=when)
                return text + ' ' + self.cat('ui.saves_kept', path=str(kept)) if kept else text

            self.play_act(lambda dest: saves.restore_game_backup(dest, path), done)
        return 'break'

    def open_backups_folder(self):
        folder = saves.profile_dir(self.mods_dest()) / saves.GAME_BACKUP
        open_folder_window(folder if folder.is_dir() else folder.parent)

    # ---- versions -------------------------------------------------------------------------------------------------
    # The Versions page (Earlier versions... on the home screen, beside Check for updates): a row per release of the
    # project (update.list_releases: the site's releases.json, else GitHub's list), the one this folder runs marked; its
    # date and size in the dark cell. Up and Down move the cursor over the list; Enter, a double click or Install
    # installs the chosen release as an update is installed (update.install_version: the same download, signature check
    # and staging), and an earlier one is kept: no update is offered while the folder runs it, until Check for updates.
    # The note under a row says whether the shaders are prepared again (another translator than this folder's).

    def build_versions_stage(self):
        c, tags = self.stage, ('scr:versions',)
        title = StageText(c, c.create_text(34, 78, anchor='nw', fill=CREAM, font='RekTitle', tags=tags))
        self.bind_text(title, 'text', 'ui.versions_title')
        self.versions_empty = c.create_text(34, MODS_TOP + 6, anchor='nw', fill=SOFT, font='RekBody', width=STAGE_W - 68,
                                            tags=tags)
        self.version_rows = []
        for i in range(SAVES_ROWS):
            y, row_tags = MODS_TOP + i * STEP_PITCH, tags + (f'versions:row{i}',)
            row = c.create_image(34, y, image=self.art['row'], anchor='nw', tags=row_tags)
            mark = c.create_text(34 + 28, y + 23, fill=DONE_TEXT, font='RekMark', tags=row_tags)
            shade = c.create_text(34 + 55, y + 24, anchor='w', fill=PLATE_SHADE, font='RekBody', tags=row_tags)
            name = c.create_text(34 + 54, y + 23, anchor='w', fill=CREAM, font='RekBody', tags=row_tags)
            note = c.create_text(0, y + 24, anchor='w', fill=DIM, font='RekSmall', tags=row_tags)
            value = c.create_text(34 + 722 + 164, y + 23, fill=CREAM, font='RekText', tags=row_tags)
            self.version_rows.append((row, mark, shade, name, note, value))
            c.tag_bind(f'versions:row{i}', '<Button-1>', lambda _e, i=i: self.click_version(i, False))
            c.tag_bind(f'versions:row{i}', '<Double-Button-1>', lambda _e, i=i: self.click_version(i, True))
            c.tag_bind(f'versions:row{i}', '<Enter>', lambda _e: c.configure(cursor='hand2'))
            c.tag_bind(f'versions:row{i}', '<Leave>', lambda _e: c.configure(cursor=''))
        self.versions_cursor = c.create_image(0, 0, image=self.art['cursor-cell'], anchor='nw', state='disabled',
                                              tags=tags)
        self.versions_total = c.create_image(34, 0, image=self.art['total'], anchor='nw', tags=tags)
        self.versions_now = c.create_text(0, 0, anchor='w', fill=CREAM, font='RekBody', tags=tags)
        self.versions_line = c.create_text(34, 0, anchor='nw', fill=SOFT, font='RekSmall', width=STAGE_W - 68, tags=tags)
        self.versions_install = Plate(self, 'go40', 120, self.install_chosen_version, 'RekStrong', tags)
        self.versions_notes = Plate(self, 'plate40', 120, self.open_version_page, 'RekStrong', tags)
        self.bind_text(self.versions_notes, 'text', 'ui.versions_notes')
        # the test channel's switch (update.set_channel): its label says whether test builds are on
        self.versions_channel = Plate(self, 'plate40', 120, self.toggle_test_builds, 'RekStrong', tags)
        self.versions_back = Plate(self, 'plate40', 120, self.go_home, 'RekStrong', tags)
        self.bind_text(self.versions_back, 'text', 'ui.back')
        for p, name, only in ((self.versions_install, 'b-download', False), (self.versions_notes, 'b-external', False),
                              (self.versions_back, 'b-back', True)):
            p.give_icon(name, only)
        c.bind('<MouseWheel>', lambda e: self.screen == 'versions' and self.step_version(-1 if e.delta > 0 else 1),
               add='+')
        c.itemconfigure('scr:versions', state='hidden')

    def open_versions(self):
        """The page at once, the list as soon as the releases are known (asked in the background, as the update is)."""
        self.version_at, self.version_first = 0, 0
        if self.forced_versions is not None:
            self.versions = self.forced_versions
            found = self.versions.get('releases') or []
            self.version_at = next((i for i, r in enumerate(found) if not r['installed']), 0)
        else:
            self.versions, self.versions_busy = None, True
            root = self.layout.root
            self.background(lambda: update.list_releases(root), self.got_versions)
        self.show('versions')

    def got_versions(self, value):
        self.versions_busy = False
        self.versions = value if isinstance(value, dict) else {'status': 'unknown', 'reason': str(value), 'releases': []}
        found = self.versions.get('releases') or []
        self.version_at = next((i for i, r in enumerate(found) if not r['installed']), 0)   # the newest other one
        self.refresh_versions()

    def version_size(self, r):
        """The download's size: the Windows setup's, so none on Linux, where the page listed it for an AppImage
        player (a tester's rc.30) and installing another version from it is a Windows feature (update.can_apply)."""
        size = (r.get('asset') or {}).get('size') or 0 if os.name == 'nt' else 0
        return f'{size / 1e6:.0f} MB' if size else ''

    def refresh_versions(self):
        """The page from the list. Only while it is shown: showing a screen shows all its items."""
        if getattr(self, 'screen', None) != 'versions':
            return
        c, info = self.stage, self.versions
        found = (info or {}).get('releases') or []
        at = self.version_at = max(0, min(self.version_at, len(found) - 1))
        self.version_first = max(0, min(self.version_first, len(found) - SAVES_ROWS, at), at - SAVES_ROWS + 1)
        if info is None:
            empty = self.cat('ui.versions_loading')
        elif not found:
            empty = self.cat('ui.versions_unknown', reason=info.get('reason') or '')
        else:
            empty = ''
        c.itemconfigure(self.versions_empty, text=empty, state='normal' if empty else 'hidden')
        newest = found[0]['version'] if found else ''
        for i, (row, mark, shade, name, note, value) in enumerate(self.version_rows):
            self.place_row(MODS_TOP + i * STEP_PITCH, name, shade, value)
            c.itemconfigure(row, image=self.art['row-hot' if self.version_first + i == at else 'row'])
            r = found[self.version_first + i] if self.version_first + i < len(found) else None
            c.itemconfigure(f'versions:row{i}', state='normal' if r else 'hidden')
            if not r:
                continue
            label = self.cat('ui.versions_row', version=r['version'])
            if r['installed']:
                said = self.cat('ui.versions_installed')
            elif r['shaders'] == 'linux':   # a version comes as its AppImage there: no shaders to speak of
                said = self.cat('ui.versions_appimage_row')
            elif r['shaders'] == 'other':
                said = self.cat('ui.versions_shaders_other')
            elif r['shaders'] == 'same':
                said = self.cat('ui.versions_shaders_same')
            else:
                said = self.cat('ui.versions_shaders_unknown')
            if r['version'] == newest and not r['installed']:
                said = self.cat('ui.versions_newest') + '  ·  ' + said
            if r.get('test'):
                said = self.cat('ui.versions_test_row') + '  ·  ' + said
            c.itemconfigure(mark, text='◆' if r['installed'] else '◇', fill=DONE_TEXT if r['installed'] else DIM)
            c.itemconfigure(name, text=label)
            c.itemconfigure(shade, text=label)
            c.itemconfigure(note, text=self.clip(said, 'RekSmall', 722 - 54 - 32 - self.fonts['RekBody'].measure(label)))
            self.at_middle(note, 34 + 54 + self.fonts['RekBody'].measure(label) + 16, MODS_TOP + i * STEP_PITCH + 23)
            cell = '  ·  '.join(x for x in (r.get('date') or '', self.version_size(r)) if x)
            c.itemconfigure(value, text=cell)
        c.itemconfigure(self.versions_cursor, state='hidden')   # the chosen row is lit instead
        c.coords(self.versions_cursor, 34 + 722 - CURSOR_MARGIN,
                 MODS_TOP + (at - self.version_first) * STEP_PITCH - CURSOR_MARGIN)
        y = MODS_TOP + max(2, min(len(found), SAVES_ROWS)) * STEP_PITCH + 6
        current = (info or {}).get('current') or net.local_version(self.layout.root)
        c.coords(self.versions_total, 34, y)
        built = self.built_older()   # the launcher is current's, the game in the folder is not: its rebuild did not run
        band = (self.cat('ui.versions_band_unfinished', version=current, built=built) if built
                else self.cat('ui.versions_band', version=current))
        c.itemconfigure(self.versions_now, text=self.clip(band, 'RekBody', STAGE_W - 68 - 36))   # one line, in the band
        self.at_middle(self.versions_now, 34 + 18, y + 22)
        testing = update.channel(self.layout.root) == 'test'
        line = self.cat('ui.versions_test_note') if testing else self.cat('ui.versions_note')
        if os.name != 'nt' and not (found and found[0].get('can_apply')):
            # Linux, not run from an AppImage that can update itself (update.appimage): a version is installed by running
            # its AppImage on this folder
            line = self.cat('ui.versions_linux_note')
        if info and info.get('kept'):
            line = self.cat('ui.versions_kept', version=current) + '\n' + line
        c.itemconfigure(self.versions_line, text=line)
        c.coords(self.versions_line, 34, y + 44 + 12)
        chosen = found[at] if found else None
        # the version this folder runs: the button says so rather than only going grey (a tester read a grey
        # "Install 2.0.0-rc.1" as the build being unavailable)
        done = bool(chosen and chosen['installed'])
        label = 'ui.versions_install_finish' if done and built else 'ui.versions_install_done' if done else 'ui.versions_install'
        # Linux: the AppImage installs a signed version itself (update.install_appimage); a version from before signed
        # Linux builds, or a launcher not run from an AppImage, links the version's AppImage instead
        linux = os.name != 'nt' and not done and not (chosen and chosen.get('asset') and chosen.get('can_apply'))
        if linux:
            label = 'ui.versions_get_appimage'
        self.versions_install.configure(text=self.cat(label, version=chosen['version'] if chosen else ''))
        can = bool(chosen and (built if done else chosen.get('asset') and chosen.get('can_apply'))
                   and not self.job and not self.process)
        if linux:
            can = bool(chosen and chosen.get('linux_url') and not self.job and not self.process)
        self.versions_install.state(['!disabled' if can else 'disabled'])
        self.versions_notes.state(['!disabled' if chosen and (chosen.get('page') or '').startswith('https://')
                                   else 'disabled'])
        self.versions_channel.configure(text=self.cat('ui.versions_test_on' if testing else 'ui.versions_test_off'))
        self.versions_channel.state(['!disabled' if not self.job and not self.process else 'disabled'])
        x, yb = 34, STAGE_H - 58
        for p in (self.versions_install, self.versions_notes, self.versions_channel):
            p.fit(pad=22, least=64)
            p.place(x, yb)
            x += p.width + 10
        self.versions_back.fit(pad=22, least=64)
        self.versions_back.place(STAGE_W - 34 - self.versions_back.width, yb)
        self.place_cursor()

    def step_version(self, step):
        self.cursor_keys = False
        self.set_cursor(None)
        found = (self.versions or {}).get('releases') or []
        if found:
            self.version_at = max(0, min(len(found) - 1, self.version_at + step))
            self.refresh_versions()
        return 'break'

    def click_version(self, row, install):
        found = (self.versions or {}).get('releases') or []
        if self.version_first + row < len(found):
            self.stage.focus_set()
            self.cursor_keys = False
            self.set_cursor(None)
            self.version_at = self.version_first + row
            if install:
                self.install_chosen_version()
            else:
                self.refresh_versions()

    def toggle_test_builds(self):
        """Test builds on or off (update.set_channel): the list is asked for again with or without them, and the update
        check asks the chosen channel at once."""
        if self.job or self.process:
            return
        update.set_channel('stable' if update.channel(self.layout.root) == 'test' else 'test')
        if self.forced_versions is None:
            self.open_versions()
        else:
            self.refresh_versions()
        self.check_updates(force=True)

    def open_version_page(self):
        found = (self.versions or {}).get('releases') or []
        page = found[self.version_at].get('page') or '' if found else ''
        if page.startswith('https://'):
            webbrowser.open(page)

    def install_chosen_version(self):
        """The chosen release as an update: downloaded, checked, staged; then the launcher's restart swaps it in."""
        found = (self.versions or {}).get('releases') or []
        if not found or self.job or self.process or self.forced_versions is not None:
            return 'break'
        chosen = found[self.version_at]
        if os.name != 'nt' and not chosen['installed'] and not (chosen.get('asset') and chosen.get('can_apply')):
            # Linux without the AppImage's own update (refresh_versions): the version's AppImage, run by the player
            if (chosen.get('linux_url') or '').startswith('https://'):
                webbrowser.open(chosen['linux_url'])
            return 'break'
        if chosen['installed'] and self.built_older():   # its rebuild did not run: "Finish" rebuilds the game
            return self.finish_update()
        if chosen['installed'] or not chosen.get('asset') or not chosen.get('can_apply'):
            return 'break'
        entry, root = {**chosen, 'newest': chosen['version'] == found[0]['version']}, self.layout.root

        def work(emit, cancelled):
            def report(step, state, done, total):
                if state == 'progress':
                    emit({'type': 'progress', 'step': step, 'phase': 'download' if step == 'update_download' else 'unpack',
                          'done': done, 'total': total, 'unit': 'bytes'})
                else:
                    emit({'type': 'step', 'step': step, 'state': state})
            return update.install_version(entry, root, report, cancelled)

        self.begin_job('update', update.STEPS, ('ui.oot_installing_version', {'version': chosen['version']}), work)
        return 'break'

    # ---- the Uninstall page -----------------------------------------------------------------------------------------
    # What uninstall.ps1 would remove (installer/uninstall.py plan), with the space each takes, and a clear choice: Keep
    # my saves (the cursor's, the default: everything of ours but the game folder's profile\, which a new install into
    # the same folder finds), or Delete everything, which asks again, naming the saves' folder, with the cursor moved to
    # Back. Either starts the script in a PowerShell of its own, waiting for this window to close, and the window closes.

    def build_uninstall_stage(self):
        c, tags = self.stage, ('scr:uninstall',)
        title = StageText(c, c.create_text(34, 78, anchor='nw', fill=CREAM, font='RekTitle', tags=tags))
        self.bind_text(title, 'text', 'ui.uninstall_title')
        self.un_rows = []
        for i in range(UNINSTALL_ROWS):
            y, row_tags = MODS_TOP + i * STEP_PITCH, tags + (f'un:row{i}',)
            row = c.create_image(34, y, image=self.art['row'], anchor='nw', tags=row_tags)
            shade = c.create_text(34 + 25, y + 24, anchor='w', fill=PLATE_SHADE, font='RekBody', tags=row_tags)
            name = c.create_text(34 + 24, y + 23, anchor='w', fill=CREAM, font='RekBody', tags=row_tags)
            note = c.create_text(0, y + 24, anchor='w', fill=DIM, font='RekSmall', tags=row_tags)
            value = c.create_text(34 + 722 + 164, y + 23, fill=CREAM, font='RekText', tags=row_tags)
            self.un_rows.append((row, shade, name, note, value))
        self.un_total = c.create_image(34, 0, image=self.art['total'], anchor='nw', tags=tags)
        self.un_free = c.create_text(0, 0, anchor='w', fill=CREAM, font='RekBody', tags=tags)
        self.un_line = c.create_text(34, 0, anchor='nw', fill=SOFT, font='RekText', width=STAGE_W - 68, tags=tags)
        make = lambda kind, id, command: (lambda p: (self.bind_text(p, 'text', id), p)[1])(   # noqa: E731
            Plate(self, kind, 120, command, 'RekStrong', tags))
        self.un_keep = make('go40', 'ui.uninstall_keep', lambda: self.do_uninstall(True))
        self.un_all = make('plate40', 'ui.uninstall_all', self.ask_uninstall_all)
        self.un_all_yes = make('plate40', 'ui.uninstall_all_yes', lambda: self.do_uninstall(False))
        self.un_back = make('plate40', 'ui.back', self.go_home)
        for p, name, only in ((self.un_all, 'b-trash', False), (self.un_all_yes, 'b-trash', False), (self.un_back, 'b-back', True)):
            p.give_icon(name, only)
        c.itemconfigure('scr:uninstall', state='hidden')

    def open_uninstall(self):
        self.un_plan, self.un_error, self.un_asked = None, None, False
        self.show('uninstall')
        if self.forced_uninstall is not None:
            return self.got_uninstall_plan(self.forced_uninstall)
        dest = self.mods_dest()
        self.background(lambda: uninstall.plan(dest), self.got_uninstall_plan)

    def got_uninstall_plan(self, value):
        if isinstance(value, Exception):
            self.un_plan, self.un_error = None, str(value)
        else:
            self.un_plan, self.un_error = value, None
        self.refresh_uninstall()

    @staticmethod
    def size_text(n):
        return f'{n / (1 << 30):.1f} GB' if n >= 1 << 30 else f'{max(1, round(n / (1 << 20)))} MB'

    def refresh_uninstall(self):
        """The page from the plan. Only while it is shown: showing a screen shows all its items."""
        if getattr(self, 'screen', None) != 'uninstall':
            return
        c, plan = self.stage, self.un_plan
        items = plan['items'] if plan else []
        shown = items[:UNINSTALL_ROWS]
        if len(items) > UNINSTALL_ROWS:   # the last row stands for the rest
            rest = items[UNINSTALL_ROWS - 1:]
            shown[-1] = {'kind': 'more', 'path': self.cat('ui.uninstall_more', n=len(rest)),
                         'bytes': sum(i['bytes'] for i in rest)}
        for i, (row, shade, name, note, value) in enumerate(self.un_rows):
            self.place_row(MODS_TOP + i * STEP_PITCH, name, shade, value, x=34 + 24)
            it = shown[i] if i < len(shown) else None
            c.itemconfigure(f'un:row{i}', state='normal' if it else 'hidden')
            if not it:
                continue
            label = self.cat('ui.uninstall_kind_' + it['kind']) if it['kind'] != 'more' else ''
            room = 722 - 24 - 32 - (self.fonts['RekBody'].measure(label) + 16 if label else 0)
            c.itemconfigure(name, text=label)
            c.itemconfigure(shade, text=label)
            c.itemconfigure(note, text=self.clip(str(it['path']), 'RekSmall', room))
            self.at_middle(note, 34 + 24 + (self.fonts['RekBody'].measure(label) + 16 if label else 0),
                           MODS_TOP + i * STEP_PITCH + 23)
            c.itemconfigure(value, text=self.size_text(it['bytes']))
        y = MODS_TOP + max(1, len(shown)) * STEP_PITCH + 6
        c.coords(self.un_total, 34, y)
        free = self.cat('ui.uninstall_free', size=self.size_text(plan['total_bytes'])) if items else ''
        c.itemconfigure(self.un_free, text=free)
        self.at_middle(self.un_free, 34 + 18, y + 22)
        if self.un_error is not None:
            fill, line = RED, self.cat('ui.uninstall_failed', detail=self.un_error)
        elif plan is None:
            fill, line = SOFT, self.cat('ui.uninstall_reading')
        elif not items:
            fill, line = SOFT, self.cat('ui.uninstall_none')
        elif self.un_asked:
            fill, line = NOTE, self.cat('ui.uninstall_all_confirm', path=plan['saves'])
        else:
            parts = [self.cat('ui.uninstall_saves_stay', path=plan['saves'], size=self.size_text(plan['saves_bytes']))
                     if plan.get('saves_bytes') else self.cat('ui.uninstall_no_saves')]
            if plan.get('shortcuts') or plan.get('registry'):
                parts.append(self.cat('ui.uninstall_also'))
            parts.append(self.cat('ui.uninstall_dump'))
            fill, line = SOFT, ' '.join(parts)
        c.itemconfigure(self.un_line, text=line, fill=fill)
        c.coords(self.un_line, 34, y + 44 + 12)
        idle = bool(items) and not self.job and not self.process
        self.un_all.show(not self.un_asked)
        self.un_all_yes.show(self.un_asked)
        for p, on in ((self.un_keep, idle), (self.un_all, idle and bool(plan and plan.get('saves_bytes'))),
                      (self.un_all_yes, idle)):
            p.state(['!disabled' if on else 'disabled'])
        left = [self.un_keep] + [p for p in (self.un_all, self.un_all_yes) if p.shown]
        for p in left + [self.un_back]:
            p.fit(pad=22, least=96)
        x, y = 34, STAGE_H - 58
        for p in left:
            p.place(x, y)
            x += p.width + 10
        self.un_back.place(STAGE_W - 34 - self.un_back.width, y)
        self.place_cursor()

    def ask_uninstall_all(self):
        """Delete everything: the second confirmation, naming the saves' folder; the cursor goes to Back, so Enter
        pressed once more takes nothing."""
        if not self.un_plan or not self.un_plan.get('saves_bytes'):
            return 'break'
        self.un_asked = True
        self.refresh_uninstall()
        self.set_cursor(self.un_back)
        return 'break'

    def do_uninstall(self, keep_saves):
        if not self.un_plan or not self.un_plan['items'] or self.job or self.process or self.forced_uninstall is not None:
            return 'break'
        try:
            uninstall.start(self.mods_dest(), keep_saves)
        except (OSError, subprocess.SubprocessError) as e:
            self.un_error = str(e)
            return self.refresh_uninstall()
        self.root.after(100, self.root.destroy)   # the script waits for this process before it removes anything
        return 'break'

    def open_saves_folder(self):
        folder = saves.profile_dir(self.mods_dest())
        try:
            folder.mkdir(parents=True, exist_ok=True)
        except OSError:
            return
        open_folder_window(folder)

    def check_updates(self, force=False):
        if self.checking or self.job:
            return
        self.checking = True
        self.refresh_update()
        root = self.layout.root
        self.background(lambda: update.check(root, force), self.got_update)

    def got_update(self, info):
        self.checking = False
        self.update_info = None if isinstance(info, Exception) else info
        self.refresh_update()
        self.fit()

    def refresh_update(self):
        """The update line of the home screen: its sentence, the buttons that go with it, and what is new in a
        release that is out; the band says the same in a few words on every screen, as the in-game menu's does."""
        info, root = self.update_info, self.layout.root
        version = net.local_version(root)
        staged = update.staged_version(root) if self.args and update.can_apply(root) else ''
        built = '' if staged else self.built_older()
        shown, news, notes = [], False, ''
        if staged:      # downloaded, but the swap has not happened: the launcher exe does it at its next start
            text, news, shown = self.cat('ui.oot_update_staged', version=staged), True, [self.update_restart]
        elif self.checking:
            text = self.cat('ui.oot_update_checking')
        elif built and not (info and info['available']):   # the update's rebuild did not run: not up to date
            text, news = self.cat('ui.oot_update_unfinished', version=version, built=built), True
        elif info and info['available']:
            news = True
            page = [self.update_page] if info['page'].startswith('https://') else []
            if info['can_apply'] and info['asset']:
                text, shown = self.cat('ui.oot_update_available', version=info['version']), [self.update_now] + page
            else:       # a checkout, or a release without the archive: the page has it
                # The git remark only for a source checkout: a Linux release not run from a writable AppImage (an
                # AppImage on a read-only disk, an extracted one) said "a source checkout is updated with git" too
                dev = not info['can_apply'] and getattr(self.layout, 'dev', False)
                text = self.cat('ui.oot_update_available_dev' if dev else 'ui.oot_update_available',
                                version=info['version'])
                shown = page
            notes = notes_text(info.get('notes') or '') or self.cat('ui.oot_update_no_notes')
        elif info and info['status'] == 'kept':   # an earlier version from the Versions page
            text = self.cat('ui.oot_update_kept', version=version)
        elif info and info['status'] == 'current':
            text = self.cat('ui.oot_update_current', version=version)
        else:
            text = self.cat('ui.oot_update_unknown', version=version)
        if not staged and not self.checking and update.channel(root) == 'test':   # the Versions page's switch is on
            text += '  ·  ' + self.cat('ui.oot_test_on')
        self.update_label.configure(text=text)
        # "update available": amber and strong, on a card with an amber edge
        self.update_news = news
        self.stage.itemconfigure(self.update_label.item, fill=AMBER if news else SOFT,
                                 font='RekStrong' if news else 'RekText')
        available = bool(info and info['available']) and not staged
        self.band_full = self.cat('ui.oot_update_available', version=info['version']) if available else ''
        self.fit_band_note()
        if built and not staged and not (info and info['available']):
            shown = [self.update_finish]
        self.update_shown = shown if shown else [self.update_check]
        self.update_check.state(['disabled' if self.checking else '!disabled'])
        self.notes_lines = notes.split('\n') if notes else []
        self.layout_home()

    def open_release_page(self):
        page = (self.update_info or {}).get('page') or ''
        if page.startswith('https://'):
            webbrowser.open(page)

    def start_update(self):
        info, root = self.update_info, self.layout.root
        if not info or not info.get('asset') or self.job or self.process:
            return

        def work(emit, cancelled):
            def report(step, state, done, total):
                if state == 'progress':
                    emit({'type': 'progress', 'step': step, 'phase': 'download' if step == 'update_download' else 'unpack',
                          'done': done, 'total': total, 'unit': 'bytes'})
                else:
                    emit({'type': 'step', 'step': step, 'state': state})
            return update.install(info, root, report, cancelled)

        self.begin_job('update', update.STEPS, ('ui.oot_updating', {'version': info['version']}), work)

    def restart_for_update(self):
        """Hand over to the launcher exe, which swaps the staged release in while no Python of this folder runs."""
        if update.restart(self.layout.root):
            self.root.destroy()
            return True
        return False

    # ---- the optional components -----------------------------------------------------------------------------------

    def retry_components(self):
        """Download the libraries the game folder lacks, as the setup's components step does."""
        dest, layout = self.game_exe().parent, self.layout
        if self.job or self.process or not dest.is_dir():
            return
        known, gpu = self.gpu_known, self.gpu

        def work(emit, cancelled):
            step = 'oot_components'
            emit({'type': 'step', 'step': step, 'state': 'started'})
            emit({'type': 'progress', 'step': step, 'phase': 'detect'})
            card = gpu if known else components.detect()
            temp = dest / '.components-temp'
            try:
                if layout.shim.is_file() and 'dlssg' in components.groups_for(card):
                    shutil.copy2(layout.shim, dest / oot.SHIM)
                if layout.renhdrum.is_file():
                    shutil.copy2(layout.renhdrum, dest / oot.RENHDRUM)
                if os.name != 'nt' and layout.ffx_fg.is_file():   # AMD frame generation for Linux, bundled
                    shutil.copy2(layout.ffx_fg, dest / oot.FFX_FG)
                result = components.install(dest, card, temp, cancel=cancelled, progress=lambda group, done, total: emit(
                    {'type': 'progress', 'step': step, 'phase': group, 'done': done, 'total': total, 'unit': 'bytes'}))
            except OSError as e:
                raise JobFailed('oot.components_failed', files='-', detail=str(e)) from None
            finally:
                shutil.rmtree(temp, ignore_errors=True)
            if result['failed']:
                id, params = oot.components_failure(result['failed'], result.get('untrusted', []))
                raise JobFailed(id, **params)
            emit({'type': 'step', 'step': step, 'state': 'done'})
            return card

        self.begin_job('components', ('oot_components',), ('ui.oot_components_title', {}), work)

    # ---- the RTX 30 frame generation mod (installer/fgmod.py) -------------------------------------------------------
    # A third-party add-on in its own repository, never part of a release: the home screen offers it on Windows for an
    # RTX 20 or 30 card once its package's address is pinned. The first press arms the offer and says what it is (a
    # community mod that loads into the game); the second installs it as a job. Installed, the button removes it.

    forced_fgmod = None   # the self test's stand-in for the mod's state ('none', 'installed', ...)

    def fgmod_refresh(self):
        gpu = self.gpu if self.gpu_known else None
        folder = self.game_exe().parent
        if self.forced_fgmod is None and not (fgmod.available() and fgmod.offered(gpu) and self.game_exe().is_file()):
            self.fgmod_state = None
            return
        self.fgmod_state = st = self.forced_fgmod or fgmod.status(folder)
        if st == 'installed':
            text, button = 'ui.oot_fgmod_installed', 'ui.oot_fgmod_remove'
        elif st == 'foreign':
            text, button = 'ui.oot_fgmod_foreign', None
        elif st == 'changed':
            text, button = 'ui.oot_fgmod_changed', 'ui.oot_fgmod_reinstall'
        elif self.fgmod_armed:
            text, button = 'ui.oot_fgmod_confirm', 'ui.oot_fgmod_yes'
        else:
            text, button = 'ui.oot_fgmod_offer', 'ui.oot_fgmod_install'
        self.fgmod_label.configure(text=self.cat(text))
        if button:
            self.fgmod_go.configure(text=self.cat(button))

    def fgmod_pressed(self):
        st = self.fgmod_state
        if self.job or self.process or not st or st == 'foreign':
            return
        folder = self.game_exe().parent
        if st == 'installed':
            fgmod.remove(folder)
            self.fgmod_armed = False
        elif st == 'none' and not self.fgmod_armed:
            self.fgmod_armed = True
        else:
            self.fgmod_armed = False
            return self.install_fgmod(folder)
        self.refresh_home()
        self.layout_home()

    def install_fgmod(self, folder):
        def work(emit, cancelled):
            step = 'oot_fgmod'
            emit({'type': 'step', 'step': step, 'state': 'started'})
            temp = folder / '.fgmod-temp'
            try:
                fgmod.install(folder, temp, cancel=cancelled, progress=lambda done, total: emit(
                    {'type': 'progress', 'step': step, 'phase': 'download', 'done': done, 'total': total, 'unit': 'bytes'}))
            except fgmod.ModError as e:
                raise JobFailed('fgmod.' + e.id, **e.params) from None
            finally:
                shutil.rmtree(temp, ignore_errors=True)
            emit({'type': 'step', 'step': step, 'state': 'done'})
            return None

        self.begin_job('fgmod', ('oot_fgmod',), ('ui.oot_fgmod_title', {}), work)

    # ---- jobs: the launcher's own work on the run screen ----------------------------------------------------------

    def begin_job(self, kind, steps, title, work):
        self.job_title, self.finish_kind = title, kind
        self.model = Model()
        self.clear_log()
        self.cancel_button.configure(state='normal')
        self.bound = [b for b in self.bound if b[0] is not self.cancel_button]
        self.bind_text(self.cancel_button, 'text', 'ui.cancel')
        self.run_t0 = time.monotonic()   # the log's times (gui.py log_entry)
        self.job_event({'type': 'start', 'steps': list(steps), 'mode': 'update', 'dest': self.vars['dest'].get().strip()})
        self.job_event({'type': 'eta', **eta.estimates({s: 'first' for s in steps})})
        self.build_step_rows(self.model.steps)
        self.show('run')
        self.refresh_run()
        self.job = Job(kind, work)
        self.root.after(POLL_MS, self.poll_job)

    def job_event(self, event):
        self.tracker.feed(event)
        self.model.apply(event)
        self.log_entry(event)

    def poll_job(self):
        job = self.job
        if job is None:
            return
        try:
            while True:
                self.job_event(job.events.get_nowait())
        except queue.Empty:
            pass
        self.refresh_run()
        if job.thread.is_alive() or not job.events.empty():
            self.root.after(POLL_MS, self.poll_job)
            return
        self.job = None
        if self.closing:
            self.root.destroy()
            return
        result, value = job.outcome or ('failed', ('internal', {'exception': 'Job', 'detail': 'no outcome'}))
        if result == 'ok' and job.kind == 'update':
            self.job_event({'type': 'step', 'step': 'update_restart', 'state': 'started'})
            self.refresh_run()
            if self.restart_for_update():
                return
            result, value = 'failed', ('update.restart_failed', {})
        if result == 'ok':          # the components are in: back to Play
            if job.kind == 'components':
                self.gpu, self.gpu_known = value, True
            self.go_home()
        elif result == 'cancelled':
            self.go_home()
        else:
            self.job_event({'type': 'error', 'id': value[0], 'params': value[1], 'step': self.model.current})
            self.job_event({'type': 'end', 'result': 'failed'})
            self.model.finish(1)
            self.refresh_run()
            self.refresh_finish()
            self.show('finish')

    def cancel(self):
        if self.job:
            self.cancel_button.configure(state='disabled')
            self.bound = [b for b in self.bound if b[0] is not self.cancel_button]
            self.bind_text(self.cancel_button, 'text', 'ui.cancelling')
            self.job.cancel.set()
            return
        super().cancel()

    def on_close(self):
        job = self.shader_job
        if job is not None and job.active and not self.job and not self.process:
            # The background preparation is asked to end as Play asks it (the libraries in the driver's hands finished
            # first, oot.BACKGROUND_STOP_WAIT at most), with the window already gone: stopping it on the window's
            # thread held a closed launcher on screen as "not responding" for seconds.
            self.root.withdraw()
            job.stop_begin()
            self.close_when_stopped()
            return
        self.shader_stop()   # no question: the preparation goes on at the next start
        if self.job:
            if not messagebox.askyesno(self.cat('ui.oot_title'), self.cat('ui.confirm_cancel')):
                return
            self.closing = True
            self.cancel()
            return
        self.close_now()

    def close_when_stopped(self):
        job = self.shader_job
        if job is not None and not job.stop_poll(oot.BACKGROUND_STOP_WAIT):
            self.root.after(100, self.close_when_stopped)
            return
        self.close_now()

    def close_now(self):
        """The window closes for good. With no setup run to cancel first, the process ends at once, without Tk's
        teardown (end_now): a tester's rc.31 launcher ended in Tcl's alloc: invalid block box at both of its closes
        after an update (not caught here; its daemon threads and Tk objects outlived the window being taken apart and
        Python's shutdown); after Play it already ended that way."""
        if self.process:
            return super().on_close()
        end_now()

    # ---- the setup run --------------------------------------------------------------------------------------------

    def built_older(self):
        """The release the game in this folder was built by when it is not the launcher's, else '': an update whose
        rebuild did not run (the launcher swapped itself in, closed before its restart rebuilt the game), so the
        game is the old one while the launcher is the new release. A tester's launcher then said up to date, its
        Versions page showed the new release installed, and Play started the old game."""
        if self.forced_built is not None:
            return self.forced_built
        if not self.game_exe().is_file():
            return ''
        built = (self.form().installed_state() or {}).get('release') or ''
        return built if built != self.layout.release else ''

    forced_built = None   # the self test's stand-in for built_older

    def finish_update(self):
        """Rebuilds the game in this folder for the launcher's release, as the restart after an update does."""
        if self.job or self.process:
            return 'break'
        self.pending_title = ('ui.oot_after_update', {'version': net.local_version(self.layout.root)})
        self.start()
        return 'break'

    def start(self):
        self.shader_stop()
        self.shader_job = None   # a run of the setup may have changed what there is to prepare: judged again after it
        save_settings(game=self.extra['game'].get().strip(), dest=self.vars['dest'].get().strip())
        self.job_title, self.pending_title, self.finish_kind = self.pending_title, None, None
        self.tracker.reset()
        super().start()

    def feed(self, line):
        event = parse_line(line)
        if event is not None:
            self.tracker.feed(event)
        super().feed(line)

    def build_run_stage(self):
        """The run screen's fixed pieces on the stage; the step rows come with the steps (build_step_rows). The texts
        are those of gui.py's own run frame, read from its widgets each time they are refreshed, and the times are
        the tracker's (eta.py)."""
        c, tags = self.stage, ('scr:run',)
        self.stage_rows, self.steps_top, self.run_view = {}, STEPS_TOP, None
        self.run_title = c.create_text(34, 78, anchor='nw', fill=CREAM, font='RekTitle', width=STAGE_W - 68, tags=tags)
        self.run_cursor = c.create_image(0, 0, image=self.art['cursor-cell'], anchor='nw', tags=tags)
        # the total line: the step's number at the left, the time left in the menu's note colour and the time gone
        # by at the right
        self.run_total = c.create_image(34, 0, image=self.art['total'], anchor='nw', tags=tags)
        # the whole run's progress, along the total line's bottom: its track and its amber share
        self.run_track = c.create_image(34 + 18, 0, anchor='nw', tags=tags)
        self.run_fill = c.create_image(34 + 18, 0, anchor='nw', tags=tags)
        # the panel's texts over its glass (made after it, so drawn above it)
        self.run_phase = c.create_text(34, 0, anchor='w', fill=SOFT, font='RekText', tags=tags)
        self.run_step = c.create_text(0, 0, anchor='w', fill=CREAM, font='RekStrong', tags=tags)
        self.run_left = c.create_text(0, 0, anchor='e', fill=NOTE, font='RekStrong', tags=tags)
        self.run_elapsed = c.create_text(0, 0, anchor='e', fill=SOFT, font='RekText', tags=tags)
        self.run_warn = c.create_text(34, 0, anchor='nw', fill=NOTE, font='RekSmall', width=STAGE_W - 68, tags=tags)
        self.run_space = c.create_text(34, 0, anchor='nw', fill=DIM, font='RekSmall', width=STAGE_W - 68, tags=tags)
        self.run_log_plate = Plate(self, 'plate40', 200, self.toggle_log, 'RekStrong', tags)
        self.run_cancel_plate = Plate(self, 'plate40', 170, self.cancel, 'RekStrong', tags)
        # the problem report while the setup runs: a player whose setup seems stuck sends its logs (make_report)
        self.run_report_plate = Plate(self, 'plate40', 200, self.make_report, 'RekStrong', tags)
        self.bind_text(self.run_report_plate, 'text', 'ui.oot_home_report')
        for p, name in ((self.run_log_plate, 'b-log'), (self.run_report_plate, 'b-report'), (self.run_cancel_plate, 'b-close')):
            p.give_icon(name)
        c.itemconfigure('scr:run', state='hidden')

    def build_stage_rows(self, steps):
        """A row per step on the stage: the strip with its mark and name, the value in the dark cell at its right;
        the step that runs is lit, its name amber, and its cell carries the counter over a thin amber bar."""
        c, tags = self.stage, ('scr:run', 'steps')
        c.delete('steps')
        self.stage_rows = {}
        for i, s in enumerate(steps):
            y = self.steps_top + i * STEP_PITCH
            row = c.create_image(34, y, image=self.art['row'], anchor='nw', tags=tags)
            # the running step's bar: its track (the image) and its fill (fill), in the cell under the counter
            fill = (c.create_image(RUN_BAR_X, y + 31, image=self.art['bar-track'], anchor='nw', tags=tags),
                    c.create_image(RUN_BAR_X, y + 31, anchor='nw', tags=tags))
            mark = c.create_image(34 + 28, y + 23, anchor='center', tags=tags)
            shade = c.create_text(34 + 55, y + 24, anchor='w', fill=PLATE_SHADE, font='RekBody', tags=tags)
            name = c.create_text(34 + 54, y + 23, anchor='w', fill=CREAM, font='RekBody', tags=tags)
            value = c.create_text(34 + 722 + 164, y + 23, fill=DIM, font='RekText', tags=tags)
            self.stage_rows[s] = (row, fill, mark, name, value, shade)
        c.tag_raise(self.run_cursor)
        if self.screen != 'run' or self.log_open:
            c.itemconfigure('steps', state='hidden')

    def refresh_stage_run(self):
        """The drawn run screen: the header, the steps with their times, the phase, the total line and the lines
        under it, each block under the one before; the log's box in the place of the steps while it is open."""
        m, c, view = self.model, self.stage, self.run_view or self.tracker.view()
        times = {r['id']: r for r in view['steps']}
        # the title in one line, at the smaller size when the larger does not fit; a longer one wraps and the
        # steps start under it
        title, room = self.run_header.cget('text'), STAGE_W - 68
        c.itemconfigure(self.run_title, text=title,
                        font='RekTitle' if self.fonts['RekTitle'].measure(title) <= room else 'RekTitleSmall')
        box = c.bbox(self.run_title)
        top = max(STEPS_TOP, (box[3] if box else 0) + 10)
        if top != self.steps_top:
            c.move('steps', 0, top - self.steps_top)
            self.steps_top = top
        running = None
        if not self.log_open:
            c.itemconfigure('steps', state='normal')
        for i, (s, (row, fill, mark, name, value, shade)) in enumerate(self.stage_rows.items()):
            y = top + i * STEP_PITCH
            state = m.states.get(s, 'pending')
            waiting = state in ('pending', 'skipped')
            text = self.step_rows[s][1].cget('text') if s in self.step_rows else ''
            run = state == 'running'
            c.itemconfigure(row, image=self.art['row-hot' if run else 'row-dim' if waiting else 'row'])
            c.itemconfigure(mark, image=self.art['step-' + (state if state in ('done', 'running', 'failed') else 'waiting')])
            c.itemconfigure(name, text=text, fill=AMBER if run else DIM if waiting else CREAM, font='RekPlate' if run else 'RekBody')
            c.itemconfigure(shade, text='' if waiting else text, font='RekPlate' if run else 'RekBody')
            c.itemconfigure(value, text=self.step_times[s].cget('text') if s in self.step_times else '',
                            fill={'done': DONE_TEXT, 'running': CREAM, 'failed': RED}.get(state, DIM))
            self.place_row(y, name, shade, value)
            # the counter in the cell's upper part over the bar while the step runs; else in the cell's middle
            self.at_middle(value, 34 + 722 + 164, y + (16 if run else 23))
            if run:
                running = y
                c.coords(fill[0], RUN_BAR_X, y + 31)
                c.coords(fill[1], RUN_BAR_X, y + 31)
                c.itemconfigure(fill[0], image=self.track_image(RUN_BAR_W))
                c.itemconfigure(fill[1], image=self.fill_image(round(RUN_BAR_W * step_share(times.get(s)))))
            for item in fill:
                c.itemconfigure(item, state='normal' if run and not self.log_open else 'hidden')
        c.itemconfigure(self.run_cursor, state='hidden')   # the lit row says which step runs
        count = len(self.stage_rows)
        if self.log_open:
            count = max(count, 7)
            c.itemconfigure('steps', state='hidden')
            c.coords(self.log_item, 34, top)
            c.itemconfigure(self.log_item, height=count * STEP_PITCH - 8)
        c.itemconfigure(self.log_item, state='normal' if self.log_open else 'hidden')
        y = top + count * STEP_PITCH - 8 + GAP
        phase, counter = self.phase_label.cget('text'), ''
        if m.current and m.phase and m.total:   # the counter stays in one piece where the line wraps
            phase = self.cat(f'phase.{m.current}.{m.phase}')
            counter = amount(self.cat, m.done, m.total, m.unit).replace(' ', '\u00a0')
        timed = bool(view['steps'])
        going = timed and bool(view['running'])
        step = self.cat('eta.step_of', index=view['index'], count=view['count']) if going and view['index'] else ''
        shown = timed or bool(phase)
        for item in (self.run_total, self.run_step, self.run_phase, self.run_left, self.run_elapsed, self.run_track,
                     self.run_fill):
            c.itemconfigure(item, state='normal' if shown else 'hidden')
        if shown:
            mid, right = y + 21, STAGE_W - 34 - RUN_PAD
            c.itemconfigure(self.run_total, image=self.card_image('total', RUN_PANEL_H))
            c.coords(self.run_total, 34, y)
            # the times at the right: the time gone by at the edge, the time left before it
            c.itemconfigure(self.run_elapsed, text=self.cat('eta.elapsed', time=eta.clock_text(view['elapsed'])) if timed else '')
            c.itemconfigure(self.run_left, text=eta.about_text(self.cat, view['remaining'], total=True) if going else '')
            self.at_middle(self.run_elapsed, right, mid)
            box = c.bbox(self.run_elapsed)
            self.at_middle(self.run_left, (box[0] - 20) if box else right, mid)
            box = c.bbox(self.run_left) if going else box
            room_end = (box[0] if box else right) - 28
            # the step and what it does now at the left, cut where they would reach the times
            x = 34 + RUN_PAD
            c.itemconfigure(self.run_step, text=step)
            self.at_middle(self.run_step, x, mid)
            if step:
                x = c.bbox(self.run_step)[2] + 14
            # where the line is short of room the step's name gives way, not its counter: cut from the end, the
            # "x / y" went first and a tester saw the count vanish whenever the time left got longer ("about a minute
            # left", rc.30 on Linux, whose faces are wider)
            room = max(0, room_end - x)
            tail = '  ' + counter if counter else ''
            need = self.fonts['RekText'].measure(tail)
            if counter and need < room:
                line = self.clip(phase, 'RekText', room - need) + tail
            else:
                line = self.clip(phase + tail if counter else phase, 'RekText', room)
            c.itemconfigure(self.run_phase, text=line if phase or counter else '')
            self.at_middle(self.run_phase, x, mid)
            # the whole run's share: the time gone by against the time gone by and the time left
            total = (view['elapsed'] or 0) + (view['remaining'] or 0)
            share = (view['elapsed'] or 0) / total if going and total > 0 else (1.0 if timed and not going else 0.0)
            width = STAGE_W - 68 - 2 * RUN_PAD
            c.coords(self.run_track, 34 + RUN_PAD, y + RUN_PANEL_H - 22)
            c.coords(self.run_fill, 34 + RUN_PAD, y + RUN_PANEL_H - 22)
            c.itemconfigure(self.run_track, image=self.track_image(width))
            c.itemconfigure(self.run_fill, image=self.fill_image(round(width * min(1.0, max(0.0, share)))))
            y += RUN_PANEL_H + 12
        self.run_log_plate.configure(text=self.log_toggle.cget('text'))
        self.run_log_plate.fit(least=170)
        self.run_log_plate.place(34, BOTTOM_Y)
        self.run_cancel_plate.configure(text=self.cancel_button.cget('text'))
        self.run_cancel_plate.fit(least=150)
        self.run_cancel_plate.place(STAGE_W - 34 - self.run_cancel_plate.width, BOTTOM_Y)
        self.run_report_plate.fit(least=170)
        self.run_report_plate.place(34 + self.run_log_plate.width + 10, BOTTOM_Y)
        self.run_cancel_plate.state(['disabled' if self.cancel_button.instate(['disabled']) else '!disabled'])
        # the warnings, then the free space, in the room that is left above the buttons: the oldest warnings give
        # way first (the log has them all), then the space line
        limit = BOTTOM_Y - 8
        warnings = [line for line in self.warn_label.cget('text').split('\n') if line]
        c.coords(self.run_warn, 34, y)
        c.itemconfigure(self.run_warn, text='\n'.join(warnings))
        while len(warnings) > 1 and c.bbox(self.run_warn)[3] > limit:
            warnings.pop(0)
            c.itemconfigure(self.run_warn, text='\n'.join(warnings))
        if warnings:
            y = c.bbox(self.run_warn)[3] + 4
        c.coords(self.run_space, 34, y)
        c.itemconfigure(self.run_space, text=self.space_label.cget('text'))
        box = c.bbox(self.run_space)
        if box and box[3] > limit:
            c.itemconfigure(self.run_space, text='')
        self.place_cursor()

    def track_image(self, width):
        key = ('track', int(width))
        if key not in self.cursors:
            self.cursors[key] = bar_image(self.art['bar-track'], width)
        return self.cursors[key]

    def build_step_rows(self, steps):
        """A row per step, like a setting in the game: its mark and name on a strip, and at the right, in the dark
        value cell, the step's time (eta.py): how long it took, how far it is, or about how long it will take.
        gui.py writes each step's mark and name into labels of its own frame, which is not shown; they are made
        here, with one more for the time, and the rows on the stage read them."""
        for w in self.steps_box.winfo_children():
            w.destroy()
        self.step_rows, self.step_times = {}, {}
        for s in steps:
            self.step_rows[s] = (ttk.Label(self.steps_box), ttk.Label(self.steps_box))
            self.step_times[s] = ttk.Label(self.steps_box)
        if hasattr(self, 'stage'):
            self.build_stage_rows(steps)

    def refresh_run(self):
        view = self.run_view = self.tracker.view()
        rows = {r['id']: r for r in view['steps']}
        for s, label in self.step_times.items():
            label.configure(text=eta.step_text(self.cat, rows[s]) if s in rows else '')
        super().refresh_run()
        if self.job_title:
            self.run_header.configure(text=self.cat(self.job_title[0], **self.job_title[1]))
        if hasattr(self, 'stage') and self.screen == 'run':
            self.refresh_stage_run()

    def retext(self):
        self.fonts = set_fonts(self.root, self.cat.lang, self.menu_font, self.base_font)   # the new language's letters
        self.lifts = {}
        lift_field_text(self.root)
        super().retext()
        self.root.title(self.cat('ui.oot_title'))
        self.fill_prompts()
        self.fill_textures()
        self.fill_desktop()
        self.refresh_home()
        self.refresh_mods(rescan=False)
        self.refresh_saves(rescan=False)
        if hasattr(self, 'nav'):   # the top bar's plates are as wide as their words in the new language
            self.show_chrome(self.screen)

    def notice(self, parent):
        w = ttk.Label(parent, style='Notice.TLabel', wraplength=WRAP - 28, justify='left')
        self.bind_text(w, 'text', 'ui.oot_notice')
        return w

    # ---- form -----------------------------------------------------------------------------------------------------

    def build_form(self):
        """The form, drawn on the stage as the other screens are: a title and a line about what the setup does, a
        row per choice (its name on a strip of dark glass, its value in the strip's darker cell, a folder's cell with
        Browse beside it), the lines under the rows that say something only now and then, and Back and Start at the
        bottom. The fields themselves are the toolkit's, put in the cells (gui.py made the form before the stage, so
        the stage is made here: ensure_stage). Returns a stand-in frame: the window keeps a frame per screen."""
        c, tags = self.ensure_stage(), ('scr:form',)
        text = lambda fill, font, width=FORM_ROW_W: StageText(   # noqa: E731
            c, c.create_text(FORM_X, 0, anchor='nw', width=width, fill=fill, font=font, tags=tags))
        self.form_title = text(CREAM, 'RekTitle')
        self.bind_text(self.form_title, 'text', 'ui.oot_form_title')
        self.form_intro = text(SOFT, 'RekBody')
        self.bind_text(self.form_intro, 'text', 'ui.oot_intro')
        self.form_rows = []

        def row(label_id, pick=None, **params):
            """One row: its strip, its name, and the toolkit's widgets of its cell (made by entry or choice)."""
            r = {'img': c.create_image(FORM_X, 0, anchor='nw', image=self.art['form-row'], tags=tags),
                 'name': StageText(c, c.create_text(FORM_X + 18, 0, anchor='w', fill=CREAM, font='RekBody',
                                                    width=FORM_ROW_W - FORM_CELL - 40, tags=tags)),
                 'value': None, 'browse': None}
            self.bind_text(r['name'], 'text', label_id, **params)
            if pick:
                r['browse'] = self.button(c, 'ui.browse', pick, style='Cell.TButton')
            self.form_rows.append(r)
            return r

        def entry(r, var):
            r['value'] = ttk.Entry(c, textvariable=var, font='RekText')

        def choice(r, var):
            r['value'] = box = ttk.Combobox(c, textvariable=var, state='readonly', font='RekText', height=16)
            return box

        entry(row('ui.oot_game', self.pick_game), self.extra['game'])
        entry(row('ui.dest', self.pick_dest), self.vars['dest'])
        self.lang_box = choice(row('ui.game_language'), self.vars['lang'])
        self.lang_touched = False
        self.lang_box.bind('<<ComboboxSelected>>', lambda _e: setattr(self, 'lang_touched', True))
        self.fill_languages()
        self.prompts_box = choice(row('ui.oot_prompts'), self.prompts_var)
        self.prompts_code = PROMPTS[0]
        self.prompts_box.bind('<<ComboboxSelected>>', self.pick_prompts)
        self.fill_prompts()
        # the setup's texture step: a choice of two, on by default (2026-11-16, an RTX 5070 tour of eight places from a
        # fresh start: with the prepared cache the village's first visit ran at 96 fps with 4 frames over 25 ms a
        # minute, where converting its textures in play gave 53 fps and 354); its size and the drive's room below it
        self.textures_box = choice(row('ui.oot_textures', gib=TEXTURES_GIB), self.textures_var)
        self.textures_on = True
        self.textures_box.bind('<<ComboboxSelected>>', self.pick_textures)
        self.fill_textures()
        # a "Rekarina Launcher" shortcut on the desktop, as asked (the game folder's and the Start menu's are always made:
        # installer/oot.py launcher_shortcuts)
        self.desktop_box = choice(row('ui.oot_desktop'), self.desktop_var)
        self.desktop_on = True
        self.desktop_box.bind('<<ComboboxSelected>>', self.pick_desktop)
        self.fill_desktop()
        entry(row('ui.oot_dlls', self.pick_dlls), self.extra['dlls'])
        for i, r in enumerate(self.form_rows):
            for part in ('value', 'browse'):
                if r[part] is not None:
                    r['win_' + part] = c.create_window(0, 0, window=r[part], anchor='nw', tags=tags)
            # the row lit as a whole while the pointer is anywhere on it: its strip, its name, its field, Browse
            for item in (r['img'], r['name'].item):
                c.tag_bind(item, '<Enter>', lambda _e, i=i: self.row_pointer(i, True))
                c.tag_bind(item, '<Leave>', lambda _e, i=i: self.row_pointer(i, False))
            for w in (r['value'], r['browse']):
                if w is not None:
                    w.bind('<Enter>', lambda _e, i=i: self.row_pointer(i, True), add='+')
                    w.bind('<Leave>', lambda _e, i=i: self.row_pointer(i, False), add='+')
        self.dlls_help = text(DIM, 'RekSmall')
        self.bind_text(self.dlls_help, 'text', 'ui.oot_dlls_help')
        # The paragraph under the rows explains the libraries' row; while the texture row has the focus (opened, chosen
        # from, or reached with Tab) it explains that row instead, the one other row whose choice needs a sentence.
        self.textures_box.bind('<FocusIn>', lambda _e: self.form_help('ui.oot_textures_help'), add='+')
        self.textures_box.bind('<FocusOut>', lambda _e: self.form_help('ui.oot_dlls_help'), add='+')
        # lines that are empty most of the time: layout_form gives each its room only while it says something
        self.form_hw = text(SOFT, 'RekSmall')        # the card and its preset
        self.form_space = text(AMBER, 'RekSmall')    # room for the textures
        self.update_hint = text(AMBER, 'RekSmall')
        self.form_error = text(RED, 'RekText')
        self.form_notice = text(DIM, 'RekSmall', FORM_ROW_W - 420)
        self.bind_text(self.form_notice, 'text', 'ui.oot_notice')
        self.home_button = Plate(self, 'plate40', 120, self.go_home, 'RekStrong', tags)   # to the home screen, once there is a game
        self.bind_text(self.home_button, 'text', 'ui.back')
        self.start_button = Plate(self, 'go40', 180, self.start, 'RekStrong', tags)
        self.bind_text(self.start_button, 'text', 'ui.start')
        self.home_button.give_icon('b-back', only=True)
        self.start_button.give_icon('b-play')
        return ttk.Frame(self.body)

    row_hot = row_leaving = None   # the form's row under the pointer; the row the pointer may have just left

    def row_pointer(self, i, inside):
        """A row of the form is lighter as a whole while the pointer is anywhere on it, as a setting of the game's
        menu is under the pointer. The row is made of several pieces (the strip, the name, the field, Browse), and the
        pointer going from one to another gives a Leave of the one and an Enter of the other: so a Leave only puts
        the row out once the events at hand are through (after_idle), and the Enter that comes with it keeps it lit."""
        if inside:
            self.row_leaving = None
            self.light_row(i)
        else:
            self.row_leaving = i
            self.root.after_idle(self.row_left)

    def row_left(self):
        if self.row_leaving is not None and self.row_leaving == self.row_hot:
            self.light_row(None)
        self.row_leaving = None

    def light_row(self, i):
        if i == self.row_hot:
            return
        for row, hot in ((self.row_hot, False), (i, True)):
            if row is not None:
                self.stage.itemconfigure(self.form_rows[row]['img'], image=self.art['form-row-hot' if hot else 'form-row'])
                for w in (self.form_rows[row]['value'], self.form_rows[row]['browse']):
                    if w is not None:
                        w.state(['user1' if hot else '!user1'])
        self.row_hot = i

    def layout_form(self):
        """The form from the top down, each line under the one before, as tall as its text came out; the lines that
        say nothing now take no room, and the libraries' help steps back when the lines under the rows would reach
        the buttons."""
        if getattr(self, 'screen', None) != 'form':
            return
        c = self.stage

        def tall(item):
            box = c.bbox(item)
            return box[3] - box[1] if box else 0

        c.coords(self.form_title.item, FORM_X, TITLE_Y)
        box = c.bbox(self.form_title.item)
        ix = (box[2] if box else FORM_X + 200) + 28
        c.itemconfigure(self.form_intro.item, width=FORM_X + FORM_ROW_W - ix)
        c.coords(self.form_intro.item, ix, TITLE_Y + 2)
        y = max(MODS_TOP, TITLE_Y + max(tall(self.form_title.item), tall(self.form_intro.item)) + GAP)
        cell = FORM_X + FORM_ROW_W - FORM_CELL - 4
        for r in self.form_rows:
            c.coords(r['img'], FORM_X, y)
            self.at_middle(r['name'].item, FORM_X + 18, y + 23)
            browse = 104 if r['browse'] is not None else 0
            c.coords(r['win_value'], cell + 3, y + 6)
            c.itemconfigure(r['win_value'], width=FORM_CELL - 6 - (browse + 4 if browse else 0), height=34)
            if browse:
                c.coords(r['win_browse'], cell + FORM_CELL - 3 - browse, y + 6)
                c.itemconfigure(r['win_browse'], width=browse, height=34)
            y += FORM_PITCH
        y += GAP - (FORM_PITCH - 46)
        buttons_y = BOTTOM_Y
        # under the rows, two columns: the help of a row at the left; at the right what is said only now and then
        # (the card and its preset, the drive's room, "this folder is updated", what keeps the setup from starting).
        # A canvas measures only what it shows, so every line is shown first and hidden after when it says nothing.
        lines = [self.form_hw, self.form_space, self.update_hint, self.form_error]
        right_x = FORM_X + FORM_HELP_W + 24
        for w in lines + [self.dlls_help]:
            c.itemconfigure(w.item, state='normal')
        c.itemconfigure(self.dlls_help.item, width=FORM_HELP_W)
        c.coords(self.dlls_help.item, FORM_X, y)
        help_shown = not self.form_space.cget('text') and y + tall(self.dlls_help.item) <= buttons_y - GAP
        if not help_shown:   # no help: its column takes the card's line, the others stay at the right
            c.itemconfigure(self.dlls_help.item, state='hidden')
        columns = {'left': y, 'right': y}
        for w in lines:
            if not w.cget('text'):
                c.itemconfigure(w.item, state='hidden')
                continue
            side = 'left' if not help_shown and w is self.form_hw else 'right'
            c.itemconfigure(w.item, width=FORM_HELP_W if side == 'left' else FORM_ROW_W - FORM_HELP_W - 24)
            c.coords(w.item, FORM_X if side == 'left' else right_x, columns[side])
            columns[side] += tall(w.item) + 8
        self.home_button.fit(pad=20)
        self.home_button.place(FORM_X, buttons_y)
        self.start_button.fit(pad=32, least=180)
        self.start_button.place(FORM_X + FORM_ROW_W - self.start_button.width, buttons_y)
        # the notice between Back and Start, in the middle of their height
        nx = self.home_button.x + self.home_button.width + 24
        c.itemconfigure(self.form_notice.item, width=self.start_button.x - 24 - nx)
        c.coords(self.form_notice.item, nx, buttons_y + (self.start_button.height - tall(self.form_notice.item)) // 2)
        self.place_cursor()

    def form_help(self, id):
        """The form's help paragraph says the text of `id`, and keeps saying it after a language change."""
        self.bound = [(w, o, id if w is self.dlls_help else i, p) for w, o, i, p in self.bound]
        self.dlls_help.configure(text=self.cat(id))
        self.layout_form()

    def fill_prompts(self):
        labels = [self.cat('ui.oot_prompts_' + p) for p in PROMPTS]
        self.prompts_box.configure(values=labels)
        self.prompts_var.set(labels[PROMPTS.index(self.prompts_code)])

    def fill_textures(self):
        self.textures_box.configure(values=[self.cat('ui.oot_textures_yes'), self.cat('ui.oot_textures_no')])
        self.textures_box.current(0 if self.textures_on else 1)

    def fill_desktop(self):
        self.desktop_box.configure(values=[self.cat('ui.oot_desktop_yes'), self.cat('ui.oot_desktop_no')])
        self.desktop_box.current(0 if self.desktop_on else 1)

    def pick_desktop(self, _event=None):
        i = self.desktop_box.current()
        if i >= 0:
            self.desktop_on = i == 0

    def pick_textures(self, _event=None):
        i = self.textures_box.current()
        if i >= 0:
            self.textures_on = i == 0
            self.refresh_form()

    def textures_space_text(self):
        """The drive's room for the game and the prepared textures, said only when it is short: the setup then
        prepares what fits (tools/oot_prepare_textures.py stops with 2 GiB left) and the game makes the rest in play,
        so a short drive is a sentence here, not a failed install. Empty while it fits or the folder is unknown."""
        dest = self.vars['dest'].get().strip()
        if not self.textures_on or not dest or getattr(self, 'forced_free', None) is None and not os.path.isabs(dest):
            return ''
        try:
            free = self.forced_free if getattr(self, 'forced_free', None) is not None else oot.free_bytes(dest)
        except OSError:
            return ''
        need = oot.NEED_DEST + (TEXTURES_GIB << 30)
        if free >= need:
            return ''
        return self.cat('ui.oot_textures_space', free=round(free / 2**30), need=round(need / 2**30))

    def pick_prompts(self, _event=None):
        i = self.prompts_box.current()
        if i >= 0:
            self.prompts_code = PROMPTS[i]

    def pick_game(self):
        path = filedialog.askdirectory(title=self.cat('ui.oot_pick_game'), mustexist=True)
        if path:
            self.extra['game'].set(os.path.normpath(path))

    def pick_dlls(self):
        path = filedialog.askdirectory(title=self.cat('ui.oot_pick_dlls'), mustexist=True)
        if path:
            self.extra['dlls'].set(os.path.normpath(path))

    def form(self):
        return OotForm(game=self.extra['game'].get(), dest=self.vars['dest'].get(), lang=self.selected_lang(),
                       prompts=self.prompts_code, dlls=self.extra['dlls'].get(), textures=self.textures_on,
                       desktop=self.desktop_on,
                       toolchain=str(self.args.toolchain) if self.args and self.args.toolchain else '')

    def refresh_form(self):
        self.update_hint.configure(text=self.cat('ui.oot_update_mode') if self.form().installed_state() else '')
        self.home_button.state(['!disabled' if self.game_exe().is_file() else 'disabled'])
        self.form_hw.configure(text=self.hardware_text())
        self.form_space.configure(text=self.textures_space_text())
        self.layout_form()

    def go_home(self):
        """Back to Play when there is a game, else to the form."""
        if self.game_exe().is_file():
            self.refresh_home()
            self.show('home')
        else:
            self.show('form')

    # ---- finish ---------------------------------------------------------------------------------------------------

    def build_finish(self):
        f = super().build_finish()
        bar = self.open_button.master
        self.play_button = self.button(bar, 'ui.oot_play', self.start_game, style='Go.TButton')
        self.play_button.pack(side='right', padx=(0, 8), before=self.open_button)
        self.report_button = self.button(bar, 'ui.oot_home_report', self.make_report)   # a setup that failed: its logs
        self.report_button.pack(side='left', padx=(8, 0))
        self.back_button.configure(command=self.leave_finish)
        return f

    def leave_finish(self):
        """Back from the finish screen: to the form after a setup run, to the home screen after one of the
        launcher's own jobs."""
        if self.finish_kind:
            self.go_home()
        else:
            self.show('form')

    def refresh_finish(self):
        super().refresh_finish()
        m = self.model
        result = m.result or 'ok'
        if result == 'ok':
            text = self.cat('ui.oot_done_text', dest=m.dest)
            first = oot.first_start_estimate(m.dest) if m.dest else 0
            if first >= 60:   # what the first start builds that the launcher's background work may do first
                text += '\n\n' + self.cat('ui.oot_done_first_start', minutes=max(1, round(first / 60)))
            self.finish_text.configure(text=text)
        elif result == 'failed' and self.finish_kind:
            self.finish_title.configure(text=self.cat('ui.oot_update_failed' if self.finish_kind == 'update'
                                                      else 'ui.oot_components_failed'))
        view = self.tracker.view()
        if view['steps'] and view['elapsed'] >= 1:
            self.finish_text.configure(text=self.finish_text.cget('text') + '\n\n' +
                                       self.cat('eta.finished', time=eta.clock_text(view['elapsed'])))
        for label, step in zip(self.finish_steps.winfo_children(), m.steps):   # gui.py's colours are for a light window
            label.configure(foreground={'done': DONE_TEXT, 'failed': RED}.get(m.states.get(step, 'pending'), DIM))
        # the notice is about the folder a setup built: it has its place after a setup that worked
        self.finish_notice.pack_forget()
        if result == 'ok' and not self.finish_kind:
            self.finish_notice.pack(fill='x', pady=(8, 0))
        exe = Path(m.dest or '.') / oot.GAME_EXE
        self.play_button.state(['!disabled' if exe.is_file() else 'disabled'])
        # amber is the one thing to press next: Play after a run that worked, else nothing here is
        self.play_button.configure(style='Go.TButton' if result == 'ok' else 'TButton')
        self.refresh_stage_finish()
        if self.screen == 'finish':
            self.panel_focus()

    # ---- the finish screen, drawn ----------------------------------------------------------------------------------
    # gui.py's finish frame stays what the run's end writes to (its title, its text, the notice, a line per step and the
    # buttons' states, refresh_finish); the stage draws it: the title and the text at the left, the steps on a card at
    # the right, the buttons along the bottom (refresh_stage_finish reads the frame's widgets, as the run screen does).

    def build_finish_stage(self):
        c, tags = self.stage, ('scr:finish',)
        self.fin_title = c.create_text(FORM_X, 0, anchor='nw', fill=CREAM, font='RekHero', width=FIN_TEXT_W, tags=tags)
        self.fin_text = c.create_text(FORM_X, 0, anchor='nw', fill=SOFT, font='RekBody', width=FIN_TEXT_W, tags=tags)
        self.fin_notice = c.create_text(FORM_X, 0, anchor='nw', fill=DIM, font='RekSmall', width=FIN_TEXT_W, tags=tags)
        self.fin_card = c.create_image(STAGE_W - FORM_X - FIN_CARD_W, 0, anchor='nw', tags=tags)
        self.fin_steps = []
        plate = lambda kind, command: Plate(self, kind, 120, command, 'RekStrong', tags)   # noqa: E731
        self.fin_plates = [(plate('plate40', lambda: self.back_button.invoke()), self.back_button),
                           (plate('plate40', lambda: self.report_button.invoke()), self.report_button),
                           (plate('go40', lambda: self.play_button.invoke()), self.play_button),
                           (plate('plate40', lambda: self.open_button.invoke()), self.open_button)]
        # Close after one of the launcher's own jobs (an update, a rebuild) goes back to the home screen, where the
        # window came from; it closed the launcher there (a tester's rc.30). After a setup run it still closes it.
        self.fin_close = plate('plate40', lambda: self.go_home() if self.finish_kind else self.on_close())
        self.bind_text(self.fin_close, 'text', 'ui.close')
        for (p, _b), name, only in zip(self.fin_plates, ('b-back', 'b-report', 'b-play', 'b-folder'), (True, False, False, False)):
            p.give_icon(name, only)

    def refresh_stage_finish(self):
        if not getattr(self, 'stage_ready', False):
            return
        c = self.stage

        def tall(item):
            box = c.bbox(item)
            return box[3] - box[1] if box else 0

        top = TITLE_Y
        c.itemconfigure(self.fin_title, text=self.finish_title.cget('text'))
        c.itemconfigure(self.fin_text, text=self.finish_text.cget('text'))
        noticed = bool(self.finish_notice.winfo_manager())   # refresh_finish packs it after a setup that worked
        c.itemconfigure(self.fin_notice, text=self.finish_notice.cget('text') if noticed else '')
        y = top
        for item, gap in ((self.fin_title, GAP), (self.fin_text, GAP), (self.fin_notice, 0)):
            c.coords(item, FORM_X, y)
            y += tall(item) + gap
        # the steps on the card at the right, in their colours (done, failed, waiting)
        for item in self.fin_steps:
            c.delete(item)
        self.fin_steps = []
        x, y = STAGE_W - FORM_X - FIN_CARD_W + CARD_PAD, top + CARD_PAD
        line = self.fonts['RekText'].metrics('linespace')
        for w in self.finish_steps.winfo_children():
            colour = str(w.cget('foreground')) or SOFT
            mark, _, name = w.cget('text').partition('  ')   # gui.py's label: the mark, two spaces, the step
            # the mark on the middle of the name's first line; a name that wraps goes on under itself, not the mark
            self.fin_steps.append(c.create_text(x + 7, y + line // 2 + self.lift('RekText'), text=mark, fill=colour,
                                                font='RekMark', tags=('scr:finish',)))
            item = c.create_text(x + 22, y, anchor='nw', text=name, fill=colour, font='RekText',
                                 width=FIN_CARD_W - 2 * CARD_PAD - 22, tags=('scr:finish',))
            self.fin_steps.append(item)
            y += tall(item) + 6
        shown = bool(self.fin_steps)
        c.itemconfigure(self.fin_card, state='normal' if shown and self.screen == 'finish' else 'hidden')
        if shown:
            key = ('fin-card', y + CARD_PAD - 6 - top)
            if key not in self.cursors:
                self.cursors[key] = tall_plate(self.art['card-steps'], y + CARD_PAD - 6 - top)
            c.itemconfigure(self.fin_card, image=self.cursors[key])
            c.coords(self.fin_card, STAGE_W - FORM_X - FIN_CARD_W, top)
            c.tag_raise('scr:finish')
            for item in self.fin_steps:
                c.tag_raise(item, self.fin_card)
        # the buttons: Back and the report at the left; Close, then Play (amber after a run that worked) and the folder
        play_amber = str(self.play_button.cget('style')) == 'Go.TButton'
        for p, b in self.fin_plates:
            p.configure(text=b.cget('text'))
            if b is self.play_button:
                p.set_kind('go40' if play_amber else 'plate40')
            p.state(['disabled' if b.instate(['disabled']) else '!disabled'])
            p.fit(pad=20)
        self.fin_close.fit(pad=20)
        x = FORM_X
        for p, b in self.fin_plates[:2]:
            p.place(x, BOTTOM_Y)
            x += p.width + 10
        x = STAGE_W - FORM_X
        for p in (self.fin_close, self.fin_plates[3][0], self.fin_plates[2][0]):
            x -= p.width
            p.place(x, BOTTOM_Y)
            x -= 10
        self.place_cursor()

    def start_game(self):
        if self.shader_job is not None and self.shader_job.stopping:
            return   # (a second press while the background work is finishing what the driver has in hand)
        dest = Path(self.model.dest or self.vars['dest'].get().strip())
        exe = dest / oot.GAME_EXE
        if exe.is_file():
            problem = self.game_problem(dest)
            if problem and problem[0] == 'ui.oot_exe_is_launcher':
                if messagebox.askokcancel(self.cat('ui.oot_title'), self.cat('ui.oot_repair_ask', dest=str(dest)),
                                          parent=self.root):
                    self.repair_game(dest)
                return
            if problem and problem[0] == 'ui.oot_dump_missing':
                self.ask_dump(dest, problem[1]['path'])
                return
            if problem and problem[0] == 'ui.oot_dump_online' and not messagebox.askokcancel(
                    self.cat('ui.oot_title'), self.cat('ui.oot_dump_online_ask', path=problem[1]['path']), parent=self.root):
                return
            built = self.built_older()
            if built:   # an update whose rebuild did not run: offer it, or play the old game as it is
                answer = messagebox.askyesnocancel(self.cat('ui.oot_title'), self.cat(
                    'ui.oot_play_rebuild_ask', built=built, version=self.layout.release), parent=self.root)
                if answer is None:
                    return
                if answer:
                    self.finish_update()
                    return
            try:   # a switch of playthroughs a launcher left halfway ends before the game reads the save
                saves.recover(dest)
            except (OSError, saves.SaveError):
                pass
            save_settings(game=self.extra['game'].get().strip(), dest=str(dest))
            pending = self.shader_wanted() and not (self.shader_job is not None and self.shader_job.paused)
            # Nothing of the preparation runs while the game does, and the game starts only once the background work
            # has ended: its build still holding the driver's cache file would leave the game an empty one of its own
            # (runtime/vk_pipeline.c vk_pipeline_prewarm), and one killed while it writes may leave the file damaged.
            # So the libraries in the driver's hands are finished first (oot.BACKGROUND_STOP_WAIT at most), the
            # window responsive meanwhile.
            job = self.shader_job
            if job is not None and job.active:
                self.launching = True
                job.stop_begin()
                self.launch_when_stopped(dest, exe, pending)
                return
            self.shader_stop()
            self.launch_game(dest, exe, pending)

    def launch_when_stopped(self, dest, exe, pending):
        job = self.shader_job
        if job is not None and not job.stop_poll(oot.BACKGROUND_STOP_WAIT):
            self.root.after(100, lambda: self.launch_when_stopped(dest, exe, pending))
            return
        self.launch_game(dest, exe, pending)

    def launch_game(self, dest, exe, pending):
        flags = subprocess.DETACHED_PROCESS if os.name == 'nt' else 0
        began = time.monotonic()
        try:
            proc = subprocess.Popen([str(exe)], cwd=str(dest), creationflags=flags, close_fds=True)
        finally:
            self.launching = False   # (from here on shader_step sees the game)
        self.start_failure = ''
        # The window goes out of sight, not destroyed: the press came from a binding of the stage's canvas (the Play
        # plate), and taking the window down from inside its own event makes Tcl free what it is still running and
        # panic with a "Fatal Error" box.
        self.root.withdraw()
        if pending:
            # The preparation is not done: the window takes the job up again when the game has ended (shader_step).
            self.shader_hidden = True
            return
        # The settings are saved and the game runs on its own: once it has run for GAME_WATCH_S the launcher just
        # ends, without Tk's teardown (watch_game, end_now).
        self.root.after(200, lambda: self.watch_game(proc, dest, began))


# ---- self test ---------------------------------------------------------------------------------------------------

STEPS = [s.id for s in oot.all_steps()]
SAMPLE_START = {'type': 'start', 'release': 'selftest', 'mode': 'install', 'dest': 'C:/Games/Rekarina',
                'log': 'D:\\log.txt', 'steps': STEPS, 't': 0}
SAMPLE_ETA = {'type': 'eta', 't': 0, **eta.estimates({s: 'first' for s in STEPS}, n_cores=16, timings={})}
SAMPLE_RUN = [
    SAMPLE_START, SAMPLE_ETA,
    {'type': 'plan', 'run': STEPS, 'skip': {}, 't': 0},
    {'type': 'step', 'step': 'oot_check', 'state': 'started', 't': 0},
    {'type': 'space', 'dest': 'C:/Games/Rekarina', 'need': 24_000_000_000, 'free': 210_000_000_000, 'temp': 'D:\\t',
     'temp_need': 0, 'temp_free': 0, 'same_disk': True, 't': 8},
    {'type': 'step', 'step': 'oot_check', 'state': 'done', 'seconds': 9.0, 't': 9},
    {'type': 'step', 'step': 'oot_extract', 'state': 'started', 't': 9},
    {'type': 'step', 'step': 'oot_extract', 'state': 'done', 'seconds': 21.2, 't': 30},
    {'type': 'step', 'step': 'oot_lift', 'state': 'started', 't': 30},
    {'type': 'step', 'step': 'oot_lift', 'state': 'done', 'seconds': 98.0, 't': 128},
    {'type': 'step', 'step': 'oot_compile', 'state': 'started', 't': 128},
    {'type': 'progress', 'step': 'oot_compile', 'phase': 'compile', 'done': 412, 'total': 681, 'unit': 'objects', 't': 432},
]
# the same run a little later: the libraries for the graphics card are coming in
SAMPLE_COMPONENTS = SAMPLE_RUN + [
    {'type': 'step', 'step': 'oot_compile', 'state': 'done', 'seconds': 640.0, 't': 768},
    {'type': 'step', 'step': 'oot_components', 'state': 'started', 't': 768},
    {'type': 'progress', 'step': 'oot_components', 'phase': 'dlss', 'done': 31_000_000, 'total': 79_000_000,
     'unit': 'bytes', 't': 790},
]
SAMPLE_OK = [SAMPLE_START, SAMPLE_ETA, {'type': 'plan', 'run': STEPS, 'skip': {}, 't': 0}] + \
            [{'type': 'step', 'step': s, 'state': st, 't': 300 * (i + (st == 'done')), **({'seconds': 300.0} if st == 'done' else {})}
             for i, s in enumerate(STEPS) for st in ('started', 'done')] + \
            [{'type': 'end', 'result': 'ok', 'seconds': 2100, 't': 2100}]
SAMPLE_FAIL = [SAMPLE_START, SAMPLE_ETA, {'type': 'plan', 'run': STEPS, 'skip': {}, 't': 0},
               {'type': 'step', 'step': 'oot_check', 'state': 'started', 't': 0},
               {'type': 'error', 'id': 'oot.other_version', 'step': 'oot_check', 't': 2,
                'params': {'path': 'D:\\dump\\game.nup', 'version': '1.1.1', 'files': 'main, sdk'}},
               {'type': 'end', 'result': 'failed', 'seconds': 2, 't': 2}]
UPDATE_STEPS = list(update.STEPS)
SAMPLE_UPDATE = [
    {'type': 'start', 'steps': UPDATE_STEPS, 'mode': 'update', 'dest': 'C:/Games/Rekarina', 't': 0},
    {'type': 'eta', 't': 0, **eta.estimates({s: 'first' for s in UPDATE_STEPS}, n_cores=16, timings={})},
    {'type': 'step', 'step': 'update_download', 'state': 'started', 't': 0},
    {'type': 'progress', 'step': 'update_download', 'phase': 'download', 'done': 212_000_000, 'total': 561_000_000,
     'unit': 'bytes', 't': 31},
]
SAMPLE_GPU = components.Gpu('NVIDIA GeForce RTX 5070', 'nvidia', 12 << 30)
SAMPLE_NOTES = ('Rekarina 1.0.1\n\n- Shorter loading between areas.\n- The water ripple keeps its speed above 60 fps.\n'
                '- New button prompt set for PlayStation pads.\n- The setup downloads DLSS and FSR 3.1 by itself.\n\n'
                'The update keeps your saves, settings and shader caches. After it the setup rebuilds the game from the '
                'dump you already have; that takes a few minutes.')
SCREENS = ('form', 'form-textures-help', 'form-space', 'home', 'home-languages', 'home-more', 'home-update', 'home-update-test', 'home-update-unfinished', 'home-shaders-running', 'home-shaders-waiting',
           'home-shaders-done', 'home-dump-missing', 'home-dump-online', 'home-exe-launcher', 'home-start-failed', 'home-fgmod-offer',
           'home-fgmod-confirm', 'home-fgmod-installed', 'mods', 'mods-tip', 'mods-empty', 'saves',
           'saves-delete', 'saves-name', 'saves-backups', 'saves-import', 'saves-ask', 'saves-empty', 'versions', 'versions-installed', 'versions-unfinished', 'versions-test', 'uninstall', 'uninstall-ask', 'update', 'run', 'components', 'ok', 'failed')


def sample_uninstall():
    """What uninstall.ps1 -List says for a usual install, for the pictures."""
    home = 'C:\\Games\\Rekarina'
    items = [{'path': home + '\\game', 'kind': 'game', 'bytes': 15_900_000_000},
             {'path': home + '\\setup\\1.2.5', 'kind': 'setup', 'bytes': 10_400_000_000},
             {'path': home + '\\setup\\1.2.4', 'kind': 'setup', 'bytes': 1_100_000_000},
             {'path': 'C:\\Users\\Player\\AppData\\Local\\Rekarina', 'kind': 'appdata', 'bytes': 2_400_000},
             {'path': 'C:\\Users\\Player\\AppData\\Roaming\\Rekarina', 'kind': 'appdata', 'bytes': 12_000}]
    return {'game': home + '\\game', 'items': items, 'total_bytes': sum(i['bytes'] for i in items),
            'shortcuts': ['C:\\Users\\Player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Rekarina.lnk'],
            'registry': 'HKCU:\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Rekarina',
            'saves': home + '\\game\\profile', 'saves_bytes': 1_400_000, 'dumps_kept': [], 'refused': []}


def sample_mods():
    """A mods folder for the pictures: files, a code patch that is built in and one that waits, a mod switched off,
    cheats, and a mod the game cannot use."""
    make = lambda name, **kw: mods.Mod(name=name, path=Path('C:/Games/Rekarina/mods') / name, **kw)   # noqa: E731
    return [make('Sharper interface pack', kinds=(mods.FILES,), files=214),
            make('Auto jump', kinds=(mods.PATCH,), patches=1),
            make('Harder enemies', kinds=(mods.FILES, mods.PATCH), files=12, patches=2, waits=True),
            make('Longer draw distance', kinds=(mods.FILES,), files=38, enabled=False),
            make('My cheats', kinds=(mods.CHEATS,), cheats=6),
            make('Camera plugin', kinds=(mods.FILES,), files=3, problem=mods.PLUGIN)]


def sample_saves():
    """Saves for the pictures: another port's, an emulator's, and the game folder's own."""
    make = lambda source, name, path, slots, when: saves.Save(   # noqa: E731
        Path(path), source, name, slots, 2 + 2 * slots, 160_000 * slots, when)
    found = [make(saves.PORT, 'Another port', 'C:/Users/Player/Games/Another port/user/save/5a3c9e1f0b7d2468', 3, 1794400000),
             make(saves.EMULATOR, 'Ryujinx', 'C:/Users/Player/AppData/Roaming/Ryujinx/bis/user/save/0000000000000007/0',
                  2, 1793800000)]
    return found, make(saves.OWN, '', 'C:/Games/Rekarina/profile/save/7ac0f61a', 1, 1794700000)


def sample_plays():
    """Playthroughs for the pictures: the one in the game folder (from before playthroughs, so without a name of its
    own: the page calls it the first), two stored, one of them never saved."""
    home = Path('C:/Games/Rekarina/profile')
    return [saves.Playthrough('', home / 'save' / '7ac0f61a', '', True, 1, 1794700000, 0, 3),
            saves.Playthrough('Hard way', home / 'playthroughs' / 'Hard way' / 'save', 'Hard way', False, 1, 1794300000,
                              1794000000, 2),
            saves.Playthrough('For my sister', home / 'playthroughs' / 'For my sister' / 'save', 'For my sister', False,
                              0, 0, 1794500000, 0)]


def sample_backups():
    """The game's backups for the pictures, newest first, and the game folder's save they would replace."""
    home = Path('C:/Games/Rekarina/profile/save-backup')
    found = [saves.Save(home / name, saves.OWN, '', slots, 2 + 2 * slots, 160_000 * slots, when)
             for name, slots, when in (('20261115-004011-208', 3, 1794699600), ('20261114-221530-017', 3, 1794690900),
                                       ('20261114-203302-554', 2, 1794684800))]
    return found, sample_saves()[1]


def sample_versions(test=False):
    """update.list_releases() for the pictures: the folder runs 1.2.10, two earlier releases with another translator;
    test: on the test channel, with two test builds above them."""
    def release(version, date, installed, shaders, is_test=False):
        return {'version': version, 'date': date, 'notes': '', 'page': f'https://rekarina.dev/releases/{version}/',
                'asset': {'name': update.asset_name(version), 'url': '', 'size': 561_000_000, 'digest': ''},
                'sums_url': '', 'sig_url': '', 'installed': installed, 'shaders': shaders, 'can_apply': True,
                'test': is_test}
    tests = [release('2.0.0-rc.2', '2026-11-25', False, 'other', True),
             release('2.0.0-rc.1', '2026-11-24', False, 'other', True)] if test else []
    return {'status': 'listed', 'reason': '', 'current': '1.2.10', 'kept': False, 'channel': 'test' if test else 'stable',
            'releases': tests + [release('1.2.10', '2026-11-22', True, 'same'), release('1.2.9', '2026-11-21', False, 'other'),
                                 release('1.2.8', '2026-11-21', False, 'other'), release('1.2.7', '2026-11-20', False, '')]}


def sample_update(version, available):
    return {'status': 'available' if available else 'current', 'available': available, 'current': '1.0.0',
            'version': version, 'notes': SAMPLE_NOTES if available else '', 'page': 'https://github.com/' + update.REPO,
            'asset': {'name': update.asset_name(version), 'url': '', 'size': 561_000_000, 'digest': ''} if available else None,
            'sums_url': '', 'checked': 0, 'can_apply': True, 'reason': ''}


def selftest(layout, shots=None):
    """Every screen in English and Russian with sample events; a PNG of each with --shots. 0 when all were drawn.
    On Windows the window is never seen and never takes the keyboard (shots.py): the test can run while something
    else is in front."""
    fix_tcl_paths()
    unseen = screenshots.AVAILABLE
    root = screenshots.unseen_root() if unseen else tk.Tk()
    drawn = []
    nlangs = [2]

    def shot(name):
        if shots and not unseen:   # the picture is taken off the screen: the window has to be on top of what is open
            root.attributes('-topmost', True)
            root.lift()
        root.update()
        drawn.append(name)
        if shots:
            shots.mkdir(parents=True, exist_ok=True)
            if unseen:
                screenshots.save(root, shots / f'{name}.png')
            else:
                grab(root, shots / f'{name}.png')

    def play(app, events):
        """Sample events into the model and the step times, the clock standing at the last event's time."""
        app.model.__init__()
        app.clear_log()
        for e in events:
            app.tracker.feed(e, now=e.get('t', 0))
            app.model.apply(e)
        app.tracker.clock = lambda: events[-1].get('t', 0)
        app.model.dest = events[0]['dest']

    def run_all():
        # REKARINA_SELFTEST_LANGS=<code,...> (or all): those launcher languages instead of English and Russian
        want = os.environ.get('REKARINA_SELFTEST_LANGS', '')
        langs = UI_LANGUAGES if want == 'all' else [c for c in want.split(',') if c in UI_LANGUAGES] or ['en', 'ru']
        nlangs[0] = len(langs)
        for lang in langs:
            app = RekarinaApp(root, lang, layout)
            app.extra['game'].set('C:\\Dumps\\OoT')
            app.vars['dest'].set('C:\\Games\\Rekarina')
            app.gpu, app.gpu_known, app.forced_missing, app.forced_mods = SAMPLE_GPU, True, [], sample_mods()
            app.refresh_form()
            app.show('form')
            shot(f'oot-form-{lang}')
            app.form_help('ui.oot_textures_help')   # the texture row in focus: its paragraph instead of the libraries'
            shot(f'oot-form-textures-help-{lang}')
            app.form_help('ui.oot_dlls_help')
            app.textures_on = True       # chosen, on a drive with 20 GiB free: the textures' line says what happens
            app.fill_textures()
            app.forced_free = 20 << 30
            app.refresh_form()
            shot(f'oot-form-space-{lang}')
            app.forced_free = None
            app.textures_on = False
            app.fill_textures()
            app.update_info = sample_update('1.0.0', False)
            app.forced_ready, app.forced_plays = True, sample_plays()   # a built game folder, with its playthroughs
            app.refresh_home()
            app.home_play.state(['!disabled'])
            app.home_text.configure(text=app.cat('ui.oot_home_text', dest=app.vars['dest'].get()))
            app.show('home')
            shot(f'oot-home-{lang}')
            app.toggle_languages()   # the lists that open from the top bar: the languages, then the ⋯ menu
            shot(f'oot-home-languages-{lang}')
            app.toggle_more()
            shot(f'oot-home-more-{lang}')
            app.close_popups()
            app.update_info, app.forced_missing = sample_update('1.0.1', True), ['dlssg']
            app.forced_versions = sample_versions()   # the Versions plate, which a release folder shows (a checkout does not)
            app.refresh_home()
            app.home_play.state(['!disabled'])
            app.home_text.configure(text=app.cat('ui.oot_home_text', dest=app.vars['dest'].get()))
            shot(f'oot-home-update-{lang}')
            saved_channel = os.environ.get('REKARINA_UPDATE_CHANNEL')
            os.environ['REKARINA_UPDATE_CHANNEL'] = 'test'   # a tester: the next test build offered, the switch named
            app.update_info = sample_update('2.0.0-rc.2', True)
            app.refresh_home()
            shot(f'oot-home-update-test-{lang}')
            if saved_channel is None:
                os.environ.pop('REKARINA_UPDATE_CHANNEL', None)
            else:
                os.environ['REKARINA_UPDATE_CHANNEL'] = saved_channel
            app.update_info = sample_update('1.0.1', False)   # current, but the update's rebuild did not run
            app.forced_built = '1.2.9'
            app.refresh_home()
            shot(f'oot-home-update-unfinished-{lang}')
            app.forced_built = None
            app.update_info = sample_update('1.0.1', True)
            app.refresh_home()
            app.forced_versions = None
            for name, view in (('running', {'status': app.cat('ui.oot_bg_ready'), 'fraction': 0.38, 'button': 'ui.oot_shaders_pause',
                                            'note': app.cat('ui.oot_shaders_note'),
                                            'detail': app.cat('ui.oot_bg_libraries', done='18 240', total='56 402', minutes=22)}),
                               ('waiting', {'status': app.cat('ui.oot_bg_ready'), 'fraction': None, 'button': None,
                                            'note': app.cat('ui.oot_shaders_note'), 'detail': app.cat('ui.oot_bg_waiting')}),
                               ('done', {'status': app.cat('ui.oot_bg_done'), 'fraction': None, 'button': None, 'note': '', 'detail': ''})):
                app.forced_shaders = view
                app.update_info, app.forced_missing = sample_update('1.0.0', False), []
                app.refresh_home()
                app.home_play.state(['!disabled'])
                app.home_text.configure(text=app.cat('ui.oot_home_text', dest=app.vars['dest'].get()))
                shot(f'oot-home-shaders-{name}-{lang}')
            app.forced_shaders = None
            for name, problem in (('dump-missing', ('ui.oot_dump_missing', {'path': 'C:\\Users\\me\\OneDrive\\Documents\\game.nup'})),
                                  ('dump-online', ('ui.oot_dump_online', {'path': 'C:\\Users\\me\\OneDrive\\Documents\\game.nup'})),
                                  ('exe-launcher', ('ui.oot_exe_is_launcher', {'dest': app.vars['dest'].get()}))):
                app.forced_problem = problem
                app.refresh_home()
                app.home_play.state(['!disabled'])
                shot(f'oot-home-{name}-{lang}')
            app.forced_problem, app.start_failure = None, ('FATAL: RomFS: the game container C:/Dumps/game.nup is missing or '
                                                           'cannot be opened (OS error 2)')
            app.refresh_home()
            app.home_play.state(['!disabled'])
            shot(f'oot-home-start-failed-{lang}')
            app.start_failure = ''
            for name, st, armed in (('offer', 'none', False), ('confirm', 'none', True), ('installed', 'installed', False)):
                app.forced_fgmod, app.fgmod_armed = st, armed   # the RTX 30 frame generation mod's row
                app.refresh_home()
                app.layout_home()
                shot(f'oot-home-fgmod-{name}-{lang}')
            app.forced_fgmod, app.fgmod_armed = None, False
            app.refresh_home()
            app.open_mods()
            shot(f'oot-mods-{lang}')
            app.cursor_keys = True        # the keys or the pad on a plate that shows only its picture: its name over it
            app.set_cursor(app.mods_remove)
            shot(f'oot-mods-tip-{lang}')
            app.cursor_keys = False
            app.set_cursor(None)
            app.forced_mods = []
            app.refresh_mods()
            shot(f'oot-mods-empty-{lang}')
            app.forced_saves, app.forced_plays, app.forced_backups = sample_saves(), sample_plays(), sample_backups()
            app.open_saves()
            shot(f'oot-saves-{lang}')
            app.step_save(1)   # a stored playthrough chosen, Delete pressed once
            app.ask_delete_play()
            shot(f'oot-saves-delete-{lang}')
            app.step_save(-1)
            app.ask_new_play()   # the band asks for the new one's name
            shot(f'oot-saves-name-{lang}')
            app.cancel_name()
            app.saves_to('backups')
            app.step_save(1)
            shot(f'oot-saves-backups-{lang}')
            app.saves_to('import')
            shot(f'oot-saves-import-{lang}')
            app.save_asked = (app.save_list[0].path, False, app.save_list[0].name)
            app.save_note = (NOTE, app.cat('ui.saves_confirm', name=app.save_list[0].name,
                                           path='C:\\Games\\Rekarina\\profile\\save-before-import'))
            app.refresh_saves(rescan=False)
            shot(f'oot-saves-ask-{lang}')
            app.forced_saves = ([], None)
            app.save_asked, app.save_note = None, None
            app.refresh_saves()
            shot(f'oot-saves-empty-{lang}')
            app.forced_plays = app.forced_backups = None
            app.forced_versions = sample_versions()
            app.open_versions()
            app.step_version(1)   # the cursor on 1.2.8, as the page's picture for the owner had it
            shot(f'oot-versions-{lang}')
            app.step_version(-2)   # on 1.2.10, the version the folder runs: the button says it is installed
            shot(f'oot-versions-installed-{lang}')
            app.forced_built = '1.2.9'   # the launcher is 1.2.10, the game still 1.2.9: the band and Finish say so
            app.refresh_versions()
            shot(f'oot-versions-unfinished-{lang}')
            app.forced_built = None
            saved_channel = os.environ.get('REKARINA_UPDATE_CHANNEL')
            os.environ['REKARINA_UPDATE_CHANNEL'] = 'test'   # the switch on, the test builds listed
            app.forced_versions = sample_versions(test=True)
            app.open_versions()
            shot(f'oot-versions-test-{lang}')
            if saved_channel is None:
                os.environ.pop('REKARINA_UPDATE_CHANNEL', None)
            else:
                os.environ['REKARINA_UPDATE_CHANNEL'] = saved_channel
            app.forced_versions = None
            app.forced_uninstall = sample_uninstall()
            app.open_uninstall()
            shot(f'oot-uninstall-{lang}')
            app.ask_uninstall_all()
            shot(f'oot-uninstall-ask-{lang}')
            app.forced_uninstall = None
            for name, events in (('update', SAMPLE_UPDATE), ('run', SAMPLE_RUN), ('components', SAMPLE_COMPONENTS),
                                 ('ok', SAMPLE_OK), ('failed', SAMPLE_FAIL)):
                play(app, events)
                app.job_title = ('ui.oot_updating', {'version': '1.0.1'}) if name == 'update' else None
                if name in ('update', 'run', 'components'):
                    app.build_step_rows(app.model.steps)
                    app.show('run')
                    app.refresh_run()
                else:
                    app.model.finish(0 if name == 'ok' else 1)
                    app.refresh_finish()
                    app.show('finish')
                shot(f'oot-{name}-{lang}')
            for w in root.winfo_children():
                w.destroy()
        root.destroy()

    root.after(50, run_all)
    root.mainloop()
    print(f'gui_oot selftest: {len(drawn)} screens drawn: {", ".join(drawn)}')
    return 0 if len(drawn) == nlangs[0] * len(SCREENS) else 1


def fit_small_screen():
    """Windows: the window is a fixed picture of STAGE_W x STAGE_H, which Windows enlarges by the display scale for a
    program that does not say it handles it (pythonw does not). On a handheld's 1920x1080 screen at its usual 150 %
    that is 1680x1050 plus the title bar: taller than the space above the taskbar, so the bottom was cut off. When the
    enlarged window would not fit, the process says it handles the scale itself and the window keeps its own pixels
    (smaller on screen, whole). Before the first window; nothing changes where it fits."""
    if os.name != 'nt':
        return
    try:
        import ctypes
        from ctypes import wintypes
        rect = wintypes.RECT()
        if not ctypes.windll.user32.SystemParametersInfoW(0x0030, 0, ctypes.byref(rect), 0):   # SPI_GETWORKAREA
            return
        if rect.bottom - rect.top >= STAGE_H + 40 and rect.right - rect.left >= STAGE_W:   # 40: the title bar, roughly
            return
        ctypes.windll.shcore.SetProcessDpiAwareness(1)   # PROCESS_SYSTEM_DPI_AWARE
    except (AttributeError, OSError):
        pass


def fixed_point_size(root):
    """Off Windows: a point is 96/72 pixels, as on Windows. The stage is laid out in pixels (STAGE_W x STAGE_H) and the
    fonts are sized in points (FONTS), which Tk turns into pixels by the display's DPI. Windows enlarges the whole
    window by the display scale (fit_small_screen), but on Linux Tk takes the X server's DPI: on a desktop at 200 %
    (192 DPI) every text came out twice its size in the same places and the rows of the setup page ran into each
    other, its button out of sight (a tester's 2.0.6 AppImage under KDE at 3840x2160, 2026-12-01). The window keeps
    its pixel size there, smaller on such a screen and whole."""
    if os.name != 'nt':
        try:
            root.tk.call('tk', 'scaling', 96 / 72)
        except tk.TclError:
            pass


APP_ID = 'Rekarina.Launcher'   # the launcher's application user model ID (app_id, App.set_taskbar_identity)


def app_id():
    """Windows: the launcher's own application ID, before its first window. The window belongs to pythonw.exe, and
    without an ID of its own the taskbar showed Python's icon for it (the owner, 2.0); with one, Windows takes the
    window's icon (rekarina.ico) and groups the window as Rekarina's."""
    if os.name != 'nt':
        return
    try:
        import ctypes
        ctypes.windll.shell32.SetCurrentProcessExplicitAppUserModelID(APP_ID)
    except (AttributeError, OSError):
        pass


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--selftest', action='store_true')
    ap.add_argument('--shots', type=Path)
    ap.add_argument('--lang', choices=UI_LANGUAGES)
    ap.add_argument('--root', type=Path)
    ap.add_argument('--game', type=Path)
    ap.add_argument('--dest', type=Path)
    ap.add_argument('--toolchain', type=Path)
    ap.add_argument('--after-update', action='store_true')
    ap.add_argument('--rebuild', type=Path)
    args = ap.parse_args(argv)
    layout = oot.find_layout(args.root, args.toolchain)
    if args.selftest:
        return selftest(layout, args.shots)
    fix_tcl_paths()
    fit_small_screen()
    app_id()
    # the window's class is Rekarina (WM_CLASS on Linux), so a tiling window manager's rule can float it at its size:
    # on Hyprland it was tiled to about 480 pixels across and the pages were cut (a tester's rc.30)
    root = tk.Tk(className='Rekarina')
    fixed_point_size(root)
    RekarinaApp(root, args.lang or windows_ui_language(), layout, args)
    root.mainloop()
    # The window is gone (closed, an update's restart, an uninstall): the process ends at once, as after Play
    # (end_now). Python's own shutdown ran with the launcher's daemon threads still alive and its Tk objects collected
    # after the window, and a tester's launcher ended in Tcl's "alloc: invalid block" box at a close (rc.31).
    end_now()
    return 0


if __name__ == '__main__':
    sys.exit(main())
