"""tools/cheats.py convert without a game: a stand-in for main with a small code area.

  python -m unittest tests.cheats_convert_test
"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tools'))
import cheats  # noqa: E402
from cheats import convert  # noqa: E402


class FakeMain:
    """main whose code is [0, 0x1000) and whose every word there is a nop (no code caves); mod_code: the mods' own code
    modules in the ExeFS folder, as cheats.Main finds them."""
    lift, effect = cheats.Main.lift, cheats.Main.effect

    def __init__(self, mod_code=()):
        self.lifter = cheats.Lifter(cheats.BASE, 'c')
        self.mod_code = list(mod_code)

    def in_text(self, off):
        return 0 <= off < 0x1000 and off % 4 == 0

    mod_module = cheats.Main.mod_module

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

    def test_a_call_into_the_mods_module_in_the_exefs_folder_is_taken(self):
        # the same mod with its installer's exefs/subsdk9 beside main: the call keeps its target
        main = FakeMain([('subsdk9', 0x5200000, 0x5210000)])
        self.assertEqual(convert(main, {0x100: bl(0x100, 0x5200040)}), {0x100: [bl(0x100, 0x5200040)]})

    def test_a_call_past_the_mods_module_is_refused(self):
        with self.assertRaises(ValueError):
            convert(FakeMain([('subsdk9', 0x5200000, 0x5210000)]), {0x100: bl(0x100, 0x5210000)})


def b(at, target):
    return 0x14000000 | (((target - at) >> 2) & 0x3FFFFFF)


NOP = 0xD503201F
CBZ_W14_8 = 0x3400004E      # cbz w14, +8
MOV_W12_W10 = 0x2A0A03EC    # mov w12, w10


class CaveMain(FakeMain):
    """main whose code is [0, 0x800) of nops, followed by zeros up to 0x1000 (where code caves go)."""

    def in_text(self, off):
        return 0 <= off < 0x800 and off % 4 == 0

    def in_code(self, off):
        return 0 <= off < 0x1000 and off % 4 == 0

    def word(self, off):
        return NOP if off < 0x800 else 0


def op0(off, value):
    """04000000 <off> <value>: a 4-byte write into main."""
    return [0x04000000, off, value]


class CaveTest(unittest.TestCase):
    def test_a_cave_without_branches_is_inlined(self):
        writes = {0x100: b(0x100, 0x900), 0x900: MOV_W12_W10, 0x904: b(0x904, 0x104)}
        self.assertEqual(convert(CaveMain(), writes), {0x100: [MOV_W12_W10]})

    def test_a_cave_with_a_branch_is_a_cave_site(self):
        # a players' cheat (2026-12-03): the hooked word again, a check of a flag, the change, a b back
        cave = [NOP, CBZ_W14_8, MOV_W12_W10, b(0x90C, 0x104)]
        writes = {0x100: b(0x100, 0x900), **{0x900 + 4 * i: w for i, w in enumerate(cave)}}
        sites = convert(CaveMain(), writes)
        self.assertEqual(list(sites), [0x100])
        self.assertIsInstance(sites[0x100], cheats.CaveSite)
        self.assertEqual((sites[0x100].base, list(sites[0x100])), (0x900, cave))

    def test_a_cave_ends_after_its_last_jump_target(self):
        # a b back inside the block that a branch jumps past is not its end
        cave = [0x3400008E, b(0x904, 0x104), NOP, MOV_W12_W10, b(0x910, 0x104)]   # cbz w14, +16 over the first b back
        writes = {0x100: b(0x100, 0x900), **{0x900 + 4 * i: w for i, w in enumerate(cave)}}
        self.assertEqual(list(convert(CaveMain(), writes)[0x100]), cave)

    def test_a_mixed_cheat_is_a_patch_set_and_vm_opcodes(self):
        # the flag in main's data written 0 then 1, the cave, the hook
        c = cheats.Cheat('No damage', False, 1)
        cave = [NOP, CBZ_W14_8, MOV_W12_W10, b(0x90C, 0x104)]
        c.words = op0(0x2000, 0) + op0(0x2000, 1) + [w for i, x in enumerate(cave) for w in op0(0x900 + 4 * i, x)] \
            + op0(0x100, b(0x100, 0x900))
        cheats.classify(CaveMain(), c)
        self.assertEqual((c.kind, c.note), ('mixed', ''))
        self.assertEqual(list(c.sites[0x100]), cave)

    def test_code_writes_under_a_condition_beside_data_opcodes_are_refused(self):
        c = cheats.Cheat('x', False, 1)
        c.words = op0(0x2000, 1) + [0x80000100] + op0(0x100, MOV_W12_W10) + [0x20000000]
        cheats.classify(CaveMain(), c)
        self.assertEqual(c.kind, 'unsupported')


if __name__ == '__main__':
    unittest.main()
