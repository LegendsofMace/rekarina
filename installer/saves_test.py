"""Tests of installer/saves.py on made-up game folders and emulator folders. Standard library only.

    python -m unittest installer.saves_test
"""
import json
import os
import shutil
import tempfile
import unittest
import unittest.mock
import zipfile
from pathlib import Path

from . import saves

UID = bytes(range(1, 17))
UID_NAME = '100f0e0d0c0b0a090807060504030201'


def put(path, data=b'x'):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


def make_save(root, slots=(0,), mark=b'a'):
    put(root / 'account.sav', mark * 4)
    put(root / 'option.sav', mark * 8)
    for n in slots:
        put(root / f'slot_{n:02d}' / 'progress.sav', mark * 16)
        put(root / f'slot_{n:02d}' / 'caption.sav', mark * 2)
    return root


class Sandbox(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.top = Path(self.tmp.name)
        self.dest = self.top / 'game'
        self.profile = self.dest / 'profile'
        put(self.profile / 'account.uid', UID)
        self.own = self.profile / 'save' / UID_NAME

    def tearDown(self):
        self.tmp.cleanup()

    def mark(self, root=None):
        return ((root or self.own) / 'slot_00' / 'progress.sav').read_bytes()[:1]


class What(Sandbox):
    def test_a_save_is_a_folder_with_a_slot(self):
        s = make_save(self.top / 's', slots=(0, 3))
        put(self.top / 'other' / 'slot_00' / 'caption.sav')
        put(self.top / 'named' / 'slot_x' / 'progress.sav')
        self.assertTrue(saves.is_save(s))
        self.assertFalse(saves.is_save(self.top / 'other'))
        self.assertFalse(saves.is_save(self.top / 'named'))
        self.assertFalse(saves.is_save(self.top / 'missing'))
        d = saves.describe(s, saves.EMULATOR, 'yuzu')
        self.assertEqual((d.slots, d.files, d.size, d.name), (2, 6, 4 + 8 + 2 * 18, 'yuzu'))

    def test_find_root_looks_below_the_chosen_folder(self):
        s = make_save(self.top / 'export' / 'Some Title' / 'user' / '0')
        self.assertEqual(saves.find_root(self.top / 'export'), s)
        self.assertEqual(saves.find_root(s), s)
        self.assertIsNone(saves.find_root(self.top / 'export', depth=1))
        self.assertIsNone(saves.find_root(self.dest))

    def test_account_names_the_folder_as_the_game_does(self):
        self.assertEqual(saves.account(self.dest), UID_NAME)
        other = self.top / 'fresh'
        self.assertIsNone(saves.account(other))
        name = saves.account(other, create=True)
        raw = (other / 'profile' / 'account.uid').read_bytes()
        self.assertEqual((len(raw), name), (16, raw[8:][::-1].hex() + raw[:8][::-1].hex()))
        self.assertEqual(saves.account(other), name)
        put(other / 'profile' / 'account.uid', b'short')
        with self.assertRaises(saves.SaveError) as e:
            saves.account(other)
        self.assertEqual(e.exception.code, 'bad_account')


class Places(Sandbox):
    def env(self):
        return {'APPDATA': str(self.top / 'Roaming'), 'LOCALAPPDATA': str(self.top / 'Local'),
                'XDG_CONFIG_HOME': str(self.top / 'config'), 'XDG_DATA_HOME': str(self.top / 'share')}

    def test_emulators_and_ports(self):
        home = self.top / 'home'
        ryu = make_save(self.top / 'Roaming' / 'Ryujinx' / 'bis' / 'user' / 'save' / '0000000000000007' / '0')
        make_save(self.top / 'Roaming' / 'Ryujinx' / 'bis' / 'user' / 'save' / '0000000000000008' / '0', slots=())
        yuzu = make_save(self.top / 'share' / 'suyu' / 'nand' / 'user' / 'save' / '0000000000000000' / 'ABCD' / saves.TITLE)
        make_save(self.top / 'share' / 'suyu' / 'nand' / 'user' / 'save' / '0000000000000000' / 'ABCD' / '0100000000000000')
        port = make_save(home / 'Games' / 'Hookshot' / 'user' / 'save' / ('5a' * 16))
        built = make_save(self.top / 'elsewhere' / 'user' / 'save' / ('11' * 16))
        put(self.top / 'Local' / 'LongshotLauncher' / 'settings.json',
            json.dumps({'install': {'dir': str(self.top / 'elsewhere')}, 'n': 3, 'gone': str(self.top / 'nowhere')}).encode())
        os.utime(yuzu / 'slot_00' / 'progress.sav', (2_000_000_000, 2_000_000_000))
        got = saves.candidates(self.env(), home)
        self.assertEqual({(s.source, s.name, s.path) for s in got},
                         {(saves.EMULATOR, 'Ryujinx', ryu), (saves.EMULATOR, 'suyu', yuzu),
                          (saves.PORT, 'Hookshot', port), (saves.PORT, 'Longshot', built)})
        self.assertEqual(got[0].path, yuzu)   # newest first

    def test_nothing_found_is_an_empty_list(self):
        self.assertEqual(saves.candidates(self.env(), self.top / 'home'), [])


class Import(Sandbox):
    def test_first_import_needs_no_backup(self):
        src = make_save(self.top / 'src', mark=b'n')
        self.assertIsNone(saves.current(self.dest))
        self.assertIsNone(saves.import_save(self.dest, src))
        self.assertEqual((self.mark(), saves.current(self.dest).slots), (b'n', 1))
        self.assertEqual(self.mark(src), b'n')   # the source stays
        self.assertEqual(saves.backups(self.dest), [])

    def test_import_into_a_new_game_folder_makes_the_account(self):
        fresh = self.top / 'fresh'
        saves.import_save(fresh, make_save(self.top / 'src', mark=b'n'))
        self.assertEqual(saves.current(fresh).slots, 1)
        self.assertEqual(len((fresh / 'profile' / 'account.uid').read_bytes()), 16)

    def test_the_replaced_save_and_its_pending_commit_are_kept(self):
        make_save(self.own, mark=b'o')
        put(self.profile / 'save-tx' / 'ready-4' / 'slot_00' / 'progress.sav', b'newer')
        backup = saves.import_save(self.dest, make_save(self.top / 'src', slots=(0, 1), mark=b'n'))
        self.assertEqual(self.mark(), b'n')
        self.assertEqual(self.mark(backup / 'save'), b'o')
        self.assertEqual((backup / 'save-tx' / 'ready-4' / 'slot_00' / 'progress.sav').read_bytes(), b'newer')
        self.assertFalse((self.profile / 'save-tx').exists())   # the game would load a commit left there
        self.assertEqual(saves.backups(self.dest), [backup])

    def test_restore_swaps_the_two(self):
        make_save(self.own, mark=b'o')
        backup = saves.import_save(self.dest, make_save(self.top / 'src', mark=b'n'))
        saves.restore(self.dest, backup)
        self.assertEqual(self.mark(), b'o')
        (again,) = saves.backups(self.dest)
        self.assertEqual(self.mark(again / 'save'), b'n')
        saves.restore(self.dest, again)
        self.assertEqual(self.mark(), b'n')

    def test_refusals_change_nothing(self):
        make_save(self.own, mark=b'o')
        for source, code in ((self.top / 'empty', 'not_a_save'), (self.own, 'same')):
            source.mkdir(exist_ok=True)
            with self.assertRaises(saves.SaveError) as e:
                saves.import_save(self.dest, source)
            self.assertEqual(e.exception.code, code)
        big = make_save(self.top / 'big')
        put(big / 'blob.bin', b'\0' * (saves.MAX_BYTES + 1))
        with self.assertRaises(saves.SaveError) as e:
            saves.import_save(self.dest, big)
        self.assertEqual(e.exception.code, 'too_large')
        with self.assertRaises(saves.SaveError) as e:
            saves.restore(self.dest, self.top / 'empty')
        self.assertEqual(e.exception.code, 'no_backup')
        self.assertEqual((self.mark(), saves.backups(self.dest)), (b'o', []))

    def test_zip_of_an_export(self):
        src = make_save(self.top / 'export' / 'Game' / 'save', mark=b'z')
        z = self.top / 'save.zip'
        with zipfile.ZipFile(z, 'w') as f:
            for p in src.rglob('*'):
                if p.is_file():
                    f.write(p, p.relative_to(self.top / 'export'))
        saves.import_zip(self.dest, z)
        self.assertEqual(self.mark(), b'z')

    def test_zip_refusals(self):
        bad = self.top / 'bad.zip'
        with zipfile.ZipFile(bad, 'w') as f:
            f.writestr('../outside/slot_00/progress.sav', b'x')
        plain = self.top / 'plain.zip'
        with zipfile.ZipFile(plain, 'w') as f:
            f.writestr('readme.txt', b'x')
        put(self.top / 'not.zip', b'not an archive')
        for z, code in ((bad, 'bad_archive'), (plain, 'not_a_save'), (self.top / 'not.zip', 'bad_archive')):
            with self.assertRaises(saves.SaveError) as e:
                saves.import_zip(self.dest, z)
            self.assertEqual(e.exception.code, code)
        self.assertFalse((self.top / 'outside').exists())


class Crash(BaseException):
    """The launcher's process ending at a point: nothing after it runs, no except clause catches it."""


class PlayBase(Sandbox):
    def setUp(self):
        super().setUp()
        self.tx = self.profile / 'save-tx'
        self.backup = self.profile / 'save-backup'
        self.plays = self.profile / 'playthroughs'

    def play_first(self):
        """The game folder as a player has it before playthroughs: a save, a commit waiting in save-tx, two game backups."""
        make_save(self.own, slots=(0, 1), mark=b'o')
        make_save(self.tx / 'ready-0000000007', slots=(0, 1), mark=b'O')
        make_save(self.backup / '20261101-100000-000', mark=b'p')
        make_save(self.backup / '20261102-100000-000', mark=b'q')

    def names(self):
        return [(t.name, t.active) for t in saves.playthroughs(self.dest)]

    def files(self):
        """Every file under the profile with its bytes, the journal left out."""
        return {str(p.relative_to(self.profile)).replace('\\', '/'): p.read_bytes() for p in self.profile.rglob('*')
                if p.is_file() and p.name != saves.JOURNAL}


class Playthroughs(PlayBase):
    def test_a_game_folder_from_before_has_one_unnamed_playthrough(self):
        self.play_first()
        (only,) = saves.playthroughs(self.dest)
        self.assertEqual((only.id, only.name, only.active, only.slots, only.backups), ('', '', True, 2, 2))
        self.assertEqual(only.path, self.own)
        fresh = saves.playthroughs(self.top / 'fresh')
        self.assertEqual([(t.active, t.slots) for t in fresh], [(True, 0)])

    def test_new_stores_the_active_one_with_its_journal_and_backups(self):
        self.play_first()
        before = {k.replace(f'save/{UID_NAME}/', 'save/'): v for k, v in self.files().items()
                  if k.startswith((f'save/{UID_NAME}/', 'save-tx/', 'save-backup/'))}
        stored = saves.new_playthrough(self.dest, '  Second   run ', unnamed='First')
        self.assertEqual(self.names(), [('Second run', True), ('First', False)])
        self.assertFalse(self.own.exists() or self.tx.exists() or self.backup.exists())   # the game starts at its title
        folder = self.plays / stored
        self.assertEqual(stored, 'First')
        moved = {k.replace(f'playthroughs/{stored}/', ''): v for k, v in self.files().items()
                 if k.startswith('playthroughs/') and not k.endswith('playthrough.json')}
        self.assertEqual(moved, before)
        self.assertEqual(json.loads((folder / 'playthrough.json').read_text(encoding='utf-8'))['name'], 'First')
        self.assertEqual(json.loads((self.profile / 'playthrough.json').read_text(encoding='utf-8'))['name'], 'Second run')
        first = saves.playthroughs(self.dest)[1]
        self.assertEqual((first.slots, first.backups, first.path), (2, 2, folder / 'save'))
        self.assertFalse((self.profile / saves.JOURNAL).exists())

    def test_switch_back_and_forth(self):
        self.play_first()
        saves.new_playthrough(self.dest, 'Second', unnamed='First')
        make_save(self.own, mark=b'n')   # the game saved the new playthrough
        saves.switch_playthrough(self.dest, 'First')
        self.assertEqual(self.names(), [('First', True), ('Second', False)])
        self.assertEqual(self.mark(), b'o')
        self.assertEqual(self.mark(self.tx / 'ready-0000000007'), b'O')
        self.assertEqual(len(saves.game_backups(self.dest)), 2)
        self.assertFalse((self.plays / 'First').exists())   # its folder went with it
        saves.switch_playthrough(self.dest, 'Second')
        self.assertEqual((self.names(), self.mark()), ([('Second', True), ('First', False)], b'n'))
        self.assertEqual(saves.game_backups(self.dest), [])   # each playthrough keeps its own backups

    def test_an_empty_game_folder_just_gets_a_name(self):
        self.assertIsNone(saves.new_playthrough(self.dest, 'Hard mode'))
        self.assertEqual(self.names(), [('Hard mode', True)])
        self.assertFalse(self.plays.exists())
        saves.new_playthrough(self.dest, 'Another')   # a named one is kept even with nothing saved in it yet
        self.assertEqual(self.names(), [('Another', True), ('Hard mode', False)])

    def test_names(self):
        self.play_first()
        saves.new_playthrough(self.dest, 'Second', unnamed='First')
        for name, code in (('', 'bad_name'), ('  \t\n ', 'bad_name'), ('x' * 61, 'bad_name'), ('second', 'name_taken'),
                           ('FIRST', 'name_taken')):
            with self.assertRaises(saves.SaveError) as e:
                saves.new_playthrough(self.dest, name)
            self.assertEqual(e.exception.code, code, name)
        self.assertEqual(saves.clean_name('a\tb\x00c  d'), 'a b c d')
        self.assertEqual(saves.rename_playthrough(self.dest, '', 'Second'), '')   # its own name again: fine
        new_id = saves.rename_playthrough(self.dest, 'First', 'Kid: the "long" way?')
        self.assertEqual(new_id, 'Kid_ the _long_ way_')   # the folder follows, without what Windows refuses
        self.assertEqual(self.names(), [('Second', True), ('Kid: the "long" way?', False)])
        self.assertEqual(saves.rename_playthrough(self.dest, '', 'Main'), '')
        with self.assertRaises(saves.SaveError) as e:
            saves.rename_playthrough(self.dest, new_id, 'main')
        self.assertEqual(e.exception.code, 'name_taken')
        with self.assertRaises(saves.SaveError) as e:
            saves.rename_playthrough(self.dest, 'nope', 'x')
        self.assertEqual(e.exception.code, 'no_playthrough')
        self.assertEqual(saves._folder_for(self.plays, 'con'), '_con')
        self.assertEqual(saves._folder_for(self.plays, ' ...  '), 'playthrough')

    def test_an_unnamed_active_one_counts_with_the_name_the_page_shows(self):
        self.play_first()
        with self.assertRaises(saves.SaveError) as e:
            saves.new_playthrough(self.dest, 'first', unnamed='First')
        self.assertEqual(e.exception.code, 'name_taken')

    def test_delete_moves_it_aside(self):
        self.play_first()
        saves.new_playthrough(self.dest, 'Second', unnamed='First')
        before = {k: v for k, v in self.files().items() if k.startswith('playthroughs/First/')}
        gone = saves.delete_playthrough(self.dest, 'First')
        self.assertEqual(gone, self.profile / 'playthroughs-deleted' / 'First')
        self.assertEqual(self.names(), [('Second', True)])
        self.assertEqual({k.replace('playthroughs-deleted/', 'playthroughs/'): v for k, v in self.files().items()
                          if k.startswith('playthroughs-deleted/')}, before)
        saves.new_playthrough(self.dest, 'Third')
        saves.rename_playthrough(self.dest, 'Second', 'First')
        self.assertEqual(saves.delete_playthrough(self.dest, 'First'), self.profile / 'playthroughs-deleted' / 'First (2)')
        for pid, code in (('', 'delete_active'), ('nope', 'no_playthrough'), ('../save', 'no_playthrough')):
            with self.assertRaises(saves.SaveError) as e:
                saves.delete_playthrough(self.dest, pid)
            self.assertEqual(e.exception.code, code)

    def test_nothing_while_the_game_runs(self):
        self.play_first()
        saves.new_playthrough(self.dest, 'Second', unnamed='First')
        before = self.files()
        running, saves.game_running = saves.game_running, lambda dest: True
        try:
            for work in (lambda: saves.new_playthrough(self.dest, 'Third'),
                         lambda: saves.switch_playthrough(self.dest, 'First'),
                         lambda: saves.rename_playthrough(self.dest, 'First', 'One'),
                         lambda: saves.delete_playthrough(self.dest, 'First')):
                with self.assertRaises(saves.SaveError) as e:
                    work()
                self.assertEqual(e.exception.code, 'playing')
        finally:
            saves.game_running = running
        self.assertEqual(self.files(), before)

    def test_game_backups_and_bringing_one_back(self):
        self.play_first()
        found = saves.game_backups(self.dest)
        self.assertEqual([s.path.name for s in found], ['20261102-100000-000', '20261101-100000-000'])
        kept = saves.restore_game_backup(self.dest, found[1].path)
        self.assertEqual(self.mark(), b'p')
        self.assertEqual(self.mark(found[1].path), b'p')                # the backup stays a backup
        self.assertEqual(len(saves.game_backups(self.dest)), 2)
        self.assertEqual(self.mark(kept / 'save'), b'o')               # the save it replaced, with its waiting commit
        self.assertTrue((kept / 'save-tx' / 'ready-0000000007').is_dir())
        saves.restore(self.dest, kept)
        self.assertEqual(self.mark(), b'o')

    def test_backup_count_reads_rekarina_ini_as_the_game_does(self):
        ini = self.dest / 'rekarina.ini'
        self.assertEqual(saves.backup_count(self.dest), 3)
        for text, want in (('[files]\n# save_backups = 9\n', 3), ('save_backups = 7\n', 7),
                           ('SAVE_BACKUPS=7\nREKARINA_save_backups = "12"\n', 12), ('save_backups = 0\n', 1),
                           ('save_backups = 500\n', 50), ('save_backups = 5 # five\n', 3), ('save_backups =\n', 3)):
            ini.write_text(text, encoding='utf-8')
            self.assertEqual(saves.backup_count(self.dest), want, text)

    def test_profile_dir_follows_the_game(self):
        # runtime/main.c portable_path: the environment, else rekarina.ini; absolute as it is, relative under the folder
        ini = self.dest / 'rekarina.ini'
        moved = self.top / 'fast' / 'profile'
        with unittest.mock.patch.dict(os.environ, {}, clear=False):
            for k in ('REKARINA_PROFILE_DIR', 'TOTK_PROFILE_DIR'):
                os.environ.pop(k, None)
            self.assertEqual(saves.profile_dir(self.dest), self.profile)
            for text, want in (('# profile_dir = X:/nowhere\n', self.profile), (f'profile_dir = {moved}\n', moved),
                               (f'[files]\nREKARINA_profile_dir = "{moved}"\n', moved), ('profile_dir = saves\n', self.dest / 'saves'),
                               ('profile_dir =\n', self.profile)):
                ini.write_text(text, encoding='utf-8')
                self.assertEqual(saves.profile_dir(self.dest), want, text)
            os.environ['REKARINA_PROFILE_DIR'] = str(self.top / 'env')
            self.assertEqual(saves.profile_dir(self.dest), self.top / 'env')
        # the Saves page reads the moved folder: its account and save
        ini.write_text(f'profile_dir = {moved}\n', encoding='utf-8')
        make_save(self.own)
        shutil.move(str(self.profile), str(moved))
        with unittest.mock.patch.dict(os.environ, {}, clear=False):
            for k in ('REKARINA_PROFILE_DIR', 'TOTK_PROFILE_DIR'):
                os.environ.pop(k, None)
            self.assertIsNotNone(saves.account(self.dest))
            self.assertEqual(saves.current(self.dest).path, moved / 'save' / UID_NAME)


class SwitchCrash(PlayBase):
    """A switch cut off anywhere ends the same way once recover() runs, and a move that fails changes nothing."""

    def start(self):
        """Two playthroughs: First stored, Second active and saved; returns the files a finished switch leaves."""
        self.play_first()
        saves.new_playthrough(self.dest, 'Second', unnamed='First')
        make_save(self.own, mark=b'n')
        put(self.tx / 'ready-0000000002' / 'slot_00' / 'progress.sav', b'N-newer')
        make_save(self.backup / '20261103-100000-000', mark=b'r')
        self.before = self.files()
        mirror = self.top / 'mirror'
        shutil.copytree(self.dest, mirror)
        saves.switch_playthrough(mirror, 'First')
        after = {str(p.relative_to(mirror / 'profile')).replace('\\', '/'): p.read_bytes()
                 for p in (mirror / 'profile').rglob('*') if p.is_file()}
        return {k: v for k, v in after.items() if not k.endswith('playthrough.json')}

    def without_names(self, files):
        return {k: v for k, v in files.items() if not k.endswith('playthrough.json')}

    def test_a_crash_at_every_move(self):
        moves = 8
        for k in range(moves + 1):
            for after_the_move in (False, True):
                with self.subTest(k=k, after=after_the_move):
                    self.tearDown()
                    self.setUp()
                    want = self.start()
                    real, calls = saves._move, [0]

                    def move(profile, src, dst):
                        calls[0] += 1
                        if calls[0] == k + 1 and not after_the_move:
                            raise Crash()
                        real(profile, src, dst)
                        if calls[0] == k + 1:
                            raise Crash()

                    saves._move = move
                    try:
                        if k < moves:
                            with self.assertRaises(Crash):
                                saves.switch_playthrough(self.dest, 'First')
                        else:
                            finish, saves._finish = saves._finish, lambda p, j: (_ for _ in ()).throw(Crash())
                            try:
                                with self.assertRaises(Crash):
                                    saves.switch_playthrough(self.dest, 'First')
                            finally:
                                saves._finish = finish
                    finally:
                        saves._move = real
                    self.assertTrue((self.profile / saves.JOURNAL).exists())
                    self.assertEqual(saves.recover(self.dest), 'finished')
                    self.assertFalse((self.profile / saves.JOURNAL).exists())
                    self.assertEqual(self.without_names(self.files()), want)
                    self.assertEqual(self.names(), [('First', True), ('Second', False)])

    def test_a_failed_move_takes_the_done_ones_back(self):
        for k in range(8):
            with self.subTest(k=k):
                self.tearDown()
                self.setUp()
                self.start()
                real, calls = os.rename, [0]

                def rename(a, b):
                    calls[0] += 1
                    if calls[0] == k + 1:
                        raise PermissionError(13, 'in use', str(a))
                    real(a, b)

                saves.os.rename = rename
                try:
                    with self.assertRaises(saves.SaveError) as e:
                        saves.switch_playthrough(self.dest, 'First')
                finally:
                    saves.os.rename = real
                self.assertEqual(e.exception.code, 'busy')
                self.assertFalse((self.profile / saves.JOURNAL).exists())
                self.assertEqual(self.files(), self.before)
                self.assertEqual(self.names(), [('Second', True), ('First', False)])

    def test_a_crash_while_taking_back(self):
        """The third move fails, and the launcher ends right after taking the second one back, before the journal
        says so: recover() takes the rest back."""
        self.start()
        real_rename, real_move, renames, moves = os.rename, saves._move, [0], [0]

        def rename(a, b):
            renames[0] += 1
            if renames[0] == 3:
                raise PermissionError(13, 'in use', str(a))
            real_rename(a, b)

        def move(profile, src, dst):
            moves[0] += 1
            real_move(profile, src, dst)
            if moves[0] == 4:   # moves 1, 2 done, 3 failed, 4 is the first taken back
                raise Crash()

        saves.os.rename, saves._move = rename, move
        try:
            with self.assertRaises(Crash):
                saves.switch_playthrough(self.dest, 'First')
        finally:
            saves.os.rename, saves._move = real_rename, real_move
        j = json.loads((self.profile / saves.JOURNAL).read_text(encoding='utf-8'))
        self.assertEqual((j['undo'], j['done']), (True, 2))
        self.assertEqual(saves.recover(self.dest), 'undone')
        self.assertFalse((self.profile / saves.JOURNAL).exists())
        self.assertEqual(self.files(), self.before)
        self.assertEqual(self.names(), [('Second', True), ('First', False)])

    def test_what_the_game_wrote_meanwhile_is_kept(self):
        """The launcher ended after storing the active playthrough; the game was started from its exe and saved into
        the empty game folder. The switch then ends with the stored one in place and the game's save beside it."""
        want = self.start()
        real, calls = saves._move, [0]

        def move(profile, src, dst):
            calls[0] += 1
            if calls[0] == 5:
                raise Crash()
            real(profile, src, dst)

        saves._move = move
        try:
            with self.assertRaises(Crash):
                saves.switch_playthrough(self.dest, 'First')
        finally:
            saves._move = real
        make_save(self.own, mark=b'g')   # the game's new save
        (self.profile / 'save-backup').mkdir()   # and its empty folders
        self.assertEqual(saves.recover(self.dest), 'finished')
        self.assertEqual(self.without_names(self.files()),
                         {**want, **{k: v for k, v in self.files().items() if k.startswith('save-before-import/')}})
        (kept,) = saves.backups(self.dest)
        self.assertEqual(self.mark(kept / 'save'), b'g')
        self.assertEqual(self.mark(), b'o')

    def test_a_broken_journal_is_put_aside(self):
        self.start()
        (self.profile / saves.JOURNAL).write_text('{"moves": [["../../x", "save"]], "done": 0}')
        self.assertIsNone(saves.recover(self.dest))
        self.assertTrue((self.profile / (saves.JOURNAL + '.bad')).exists())
        self.assertEqual(self.files(), {**self.before, saves.JOURNAL + '.bad': (self.profile / (saves.JOURNAL + '.bad')).read_bytes()})


if __name__ == '__main__':
    unittest.main()
