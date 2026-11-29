"""OoT's maps and their arrival points, from the player's own dump, for the test warp (runtime/oot_warp.c).

    oot_places.py --nup <dump.nup> --out <game folder>     writes <game folder>/warp-places.txt
    oot_places.py --nup <dump.nup> --list [map]            prints the maps and their points (the points of one map)

A map change of the game names the next map (a "banc"), the start position in it and the event that plays on arrival.
Every start position of every map is in one file of the RomFS, Banc/BancBasedResource/StartPos.byml.zs: {map: {point:
{Trans: [x, y, z], Rot: [x, y, z] (radians)}}}. The arrival event a point needs is the one the game's own entrances to
it ask for: every map's actors (Banc/*/*.bcett.byml.zs) include the entrances, whose Dynamic part names the next map
for each age (NextBancParamNameChild / NextBancParamNameAdult, or NextBancParamName), the start position
(NextStartPosName), the event that leaves (FirstEventName) and the one that arrives (NextEventName). A warp that asked
another point's event, or the plain one where a map has its own, left the screen black or the hero elsewhere. A point
no entrance leads to (a scene's, a boss room's after its fight, a minigame's) gets no event: arriving there may depend
on the story, and the warp says so.

Nothing made from the game is in the repository: the list is written beside the game, as the button prompts are.
Format (UTF-8 text, tab-separated, '#' starts a comment line):

    map  point  x  y  z  yaw  arrival-event  entrances  leave-event

yaw is the facing in degrees, the hero's convention (runtime/oot_warp.c): his front is (sin yaw, cos yaw) in x and z.
arrival-event and leave-event are '-' when no entrance leads to the point; entrances counts the entrances that do. A
point '-' is a map's unnamed start (the map change then asks for an empty start position).
"""
import argparse
import collections
import math
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from oot_romfs import RomFS, NUP  # noqa: E402
from oot_progress import byml_load  # noqa: E402

START_POS = 'Banc/BancBasedResource/StartPos.byml.zs'
OUT_NAME = 'warp-places.txt'


def facing(rot):
    """The yaw in degrees of a rotation given as x, y, z angles in radians (applied x first, then y, then z): the angle
    of the rotated front (0, 0, 1) in the x-z plane, measured from +z towards +x."""
    a, b, c = rot
    fx = math.cos(c) * math.sin(b) * math.cos(a) + math.sin(c) * math.sin(a)
    fz = math.cos(b) * math.cos(a)
    return math.degrees(math.atan2(fx, fz))


def entrances(fs):
    """{(map, point): Counter of (arrival event, leave event)} over every entrance of every map."""
    found = collections.defaultdict(collections.Counter)
    for path in sorted(p for p in fs.index if p.startswith('Banc/') and p.endswith('.bcett.byml.zs')):
        try:
            doc = byml_load(fs.read(path))
        except (ValueError, IndexError, KeyError):
            continue
        for actor in doc.get('Actors', []) if isinstance(doc, dict) else []:
            dyn = actor.get('Dynamic') if isinstance(actor, dict) else None
            if not isinstance(dyn, dict) or not dyn.get('NextStartPosName'):
                continue
            maps = {dyn.get(k) for k in ('NextBancParamNameChild', 'NextBancParamNameAdult', 'NextBancParamName')}
            for m in maps - {None, ''}:
                found[(m, dyn['NextStartPosName'])][(dyn.get('NextEventName') or '', dyn.get('FirstEventName') or '')] += 1
    return found


def places(fs):
    """[(map, point, x, y, z, yaw, arrival event, entrances, leave event)] in the dump's order."""
    starts = byml_load(fs.read(START_POS))
    ways = entrances(fs)
    out = []
    for m, points in starts.items():
        for point, at in points.items():
            x, y, z = (at.get('Trans') or [0, 0, 0])[:3]
            yaw = facing((at.get('Rot') or [0, 0, 0])[:3])
            events = ways.get((m, point), collections.Counter())
            n = sum(events.values())
            # the arrival the most entrances ask for; on a tie the longer name (a map's own over the plain event)
            named = [e for e in events if e[0]]
            arrive, leave = max(named, key=lambda e: (events[e], len(e[0]))) if named else ('-', '-')
            out.append((m, point or '-', x, y, z, yaw, arrive, n, leave or '-'))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--nup', default=NUP, help='the dump, a .nup file (default: REKARINA_NUP)')
    ap.add_argument('--out', help='the game folder: %s is written there' % OUT_NAME)
    ap.add_argument('--list', nargs='?', const='', metavar='MAP', help='print the maps and their points instead')
    a = ap.parse_args()
    if a.out is None and a.list is None:
        ap.error('--out or --list')
    rows = places(RomFS(a.nup))
    maps = collections.OrderedDict()
    for r in rows:
        maps.setdefault(r[0], []).append(r)
    if a.list is not None:
        for m, pts in maps.items():
            if a.list and m != a.list:
                continue
            if a.list:
                for r in pts:
                    print('%-48s %9.2f %9.2f %9.2f %7.1f  %s (%d entrances)' % (r[1], r[2], r[3], r[4], r[5], r[6], r[7]))
            else:
                print('%-32s %3d points, %3d reached by entrances' % (m, len(pts), sum(1 for r in pts if r[7])))
        return 0
    dst = Path(a.out) / OUT_NAME
    tmp = dst.with_suffix('.tmp')
    with open(tmp, 'w', encoding='utf-8', newline='\n') as f:
        f.write('# warp places from the player\'s dump (tools/oot_places.py): %d maps, %d points\n' % (len(maps), len(rows)))
        f.write('# map\tpoint\tx\ty\tz\tyaw\tarrival-event\tentrances\tleave-event\n')
        for r in rows:
            f.write('%s\t%s\t%.3f\t%.3f\t%.3f\t%.1f\t%s\t%d\t%s\n' % r)
    os.replace(tmp, dst)
    print('warp places: %d maps, %d points (%d reached by entrances) -> %s' %
          (len(maps), len(rows), sum(1 for r in rows if r[7]), dst), flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
