"""Every typed settings read (cfg_bool, cfg_int, cfg_double, cfg_value, ...) of a literal name needs a row in the settings
table (runtime/cfg.c metas[]) for its default, unless the same line first asks whether a value is set (cfg_get,
cfg_from_env, cfg_is_set of the same name). Without one the read used to stop the game: REKARINA_NOTE_WAIT_LOG read
through cfg_bool stopped 2.0.10-rc.16 and rc.17 at the instrument's first note wait. Now such a read gives "0" and logs
it, and this test finds them before a build.

usage: python tests/cfg_rows_test.py   (exit 1 and the calls when one has no row)
"""
import pathlib
import re
import sys

RT = pathlib.Path(__file__).resolve().parent.parent / 'runtime'
TYPED = re.compile(r'\b(cfg_bool|cfg_int|cfg_double|cfg_value|cfg_int_range|cfg_uint|cfg_num)\s*\(\s*"([A-Za-z0-9_]+)"')


def table_rows():
    cfg = (RT / 'cfg.c').read_text(encoding='utf-8', errors='replace')
    i = cfg.index('static const CfgMeta metas[] = {')
    j = cfg.index('\n};', i)
    return set(re.findall(r'\{\s*"([A-Z0-9_]+)"\s*,', cfg[i:j]))


def bare(name):
    for pre in ('REKARINA_', 'TOTK_'):
        if name.startswith(pre):
            return name[len(pre):]
    return name


def main():
    rows = table_rows()
    bad = []
    files = sorted(list(RT.glob('*.c')) + list(RT.glob('*.cpp')) + list(RT.glob('*.h')))
    for p in files:
        for n, line in enumerate(p.read_text(encoding='utf-8', errors='replace').splitlines(), 1):
            for fn, name in TYPED.findall(line):
                if bare(name) in rows:
                    continue
                guard = re.compile(r'\b(cfg_get|cfg_from_env|cfg_is_set)\s*\(\s*"%s"' % re.escape(name))
                if guard.search(line):
                    continue
                bad.append('%s:%d %s("%s") has no row in the settings table' % (p.name, n, fn, name))
    for b in bad:
        print(b)
    print('typed settings reads without a row: %d (%d rows in the table)' % (len(bad), len(rows)))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
