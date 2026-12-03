"""tools/cheats.py convert without a game: a stand-in for main with a small code area.

  python -m unittest tests.cheats_convert_test
"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tools'))
from cheats import convert  # noqa: E402


class FakeMain:
    """main whose code is [0, 0x1000) and whose every word there is a nop (no code caves)."""
    def in_text(self, off):
        return 0 <= off < 0x1000 and off % 4 == 0

    def word(self, off):
        return 0xD503201F


def bl(at, target):
    return 0x94000000 | (((target - at) >> 2) & 0x3FFFFFF)


class BranchOutOfCodeTest(unittest.TestCase):
    def test_a_call_past_main_is_refused(self):
        # a player's ExeFS mod: calls from main into main+0x5200040 onward, its own code module's place
        with self.assertRaises(ValueError) as e:
            convert(FakeMain(), {0x100: bl(0x100, 0x5200040)})
        self.assertIn('outside the game\'s code', str(e.exception))
        self.assertIn('main+5200040', str(e.exception))

    def test_a_call_backwards_out_of_main_is_refused(self):
        with self.assertRaises(ValueError):
            convert(FakeMain(), {0x100: bl(0x100, -0x1000)})


if __name__ == '__main__':
    unittest.main()
