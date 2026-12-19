"""Makes the oracle's inputs from a game install's own PI.xml and PhysicsSettings.ini.

    python make_inputs.py <game folder> [<out folder>]

<game folder> is the one holding forza_durango_release_final.exe and media. Each file is taken from the first of
mediaoverride, mediapc and media that has it, the order the game reads them in. Writes track.txt and settings.txt
to <out folder> (default: the current folder).

track.txt: PI.xml's numbers, read as the game's SerializeInputs (0x141066660) reads them. settings.txt: every
setting the ini sets, as the game's CGamePhysicsSettings::Init (0x14104E390) reads it; the oracle starts from the
game's own defaults and applies these on top. Key names, offsets and types are in settings_keys.json.
"""
import json
import os
import re
import struct
import sys
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
LAYERS = ('mediaoverride', 'mediapc', 'media')
TRUE, FALSE = {'true', 't', 'yes', 'y', 'on'}, {'false', 'f', 'no', 'n', 'off'}
FLOAT = re.compile(r'\s*[-+]?(\d+\.?\d*|\.\d+)([eE][-+]?\d+)?')
INT = re.compile(r'\s*[-+]?\d+')
# FrictionTorqueMod blocks: Init zeroes WetTurnScale0 (+0x28) before reading, then sets the byte +0x38 when it is
# above 0 (0x141054A35, 0x141054D62)
FTM = [0x5D4 + 0x3C * i for i in range(6)]
DRIVES = ('FWD', 'RWD', 'AWD')


def find(game, name):
    for layer in LAYERS:
        p = os.path.join(game, layer, 'physics', name)
        if os.path.isfile(p):
            return p
    sys.exit('%s not found under %s (looked in %s)' % (name, game, ', '.join(LAYERS)))


def track(path):
    """track.txt lines from PI.xml. Every attribute must be there except TrackFrictionScale (default 1)."""
    root = ET.parse(path).getroot()

    def need(node, key):
        if node is None or key not in node.attrib:
            sys.exit('%s: no %s' % (path, key))
        return node.get(key)

    m = root.find('Misc')
    out = ['%s' % need(m, 'TrackWidthMeters'),
           'min %s' % need(m, 'MinPITimeSeconds'),
           'max %s' % need(m, 'MaxPITimeSeconds'),
           'friction %s' % (m.get('TrackFrictionScale', '1') if m is not None else '1')]
    for key, attr in (('corner', 'AccelFrictionScaleWhileCornering'), ('straight', 'AccelFrictionScaleWhileStraight'),
                      ('laptime', 'LapTimeScale')):
        out.append(key + ' ' + ' '.join(need(m, d + attr) for d in DRIVES))
    g = root.find('Gears')
    n = min(int(need(g, 'NumForwardGears')), 8)
    speeds = [need(x, 'RedlineSpeedMPH') for x in g.findall('Gear')][:n]
    if len(speeds) < n:
        sys.exit('%s: NumForwardGears is %d but there are %d gears' % (path, n, len(speeds)))
    out.append('gears ' + ' '.join(speeds))
    segs = root.find('Track').findall('Segment') if root.find('Track') is not None else []
    if not 0 < len(segs) <= 64:
        sys.exit('%s: %d track segments (the oracle takes 1 to 64)' % (path, len(segs)))
    out += ['%s %s %s' % tuple(need(s, k) for k in ('StraightLengthMeters', 'CornerRadiusMeters', 'CornerAngleDegrees'))
            for s in segs]
    return out


def value(text, kind):
    """What the game stores for this text, or None when its sscanf reads nothing (the field keeps its value)."""
    if kind == 'b':
        t = text.lower()
        if t in TRUE: return 1
        if t in FALSE: return 0
        m = INT.match(text)
        return None if not m else int(int(m.group()) != 0)
    m = (FLOAT if kind == 'f' else INT).match(text)
    if not m: return None
    if kind == 'f': return struct.unpack('<f', struct.pack('<f', float(m.group())))[0]
    return (int(m.group()) + 2**31) % 2**32 - 2**31    # %I64d, low 32 bits kept


def settings(path):
    """settings.txt lines: "offset type value ; key" for each registered key the ini sets."""
    ini = dict(l.split()[:2] for l in open(path, encoding='latin-1') if len(l.split()) >= 2)
    vals = {}
    for base in FTM:
        vals[base + 0x28] = ('f', 0.0, 'Init zeroes WetTurnScale0')
    for s in json.load(open(os.path.join(HERE, 'settings_keys.json'))):
        o, k = s['offset'], s['type']
        if o is None or o >= 0x878 or s['key'] not in ini:   # past 0x878: game-side, never reaches the physics
            continue
        v = value(ini[s['key']], k)
        if v is not None:
            vals[o] = (k, v, s['key'])
    for base in FTM:
        vals[base + 0x38] = ('b', int(vals[base + 0x28][1] > 0), 'on when WetTurnScale0 > 0')
    return ['%x %s %r ; %s' % (o, k, v, key) for o, (k, v, key) in sorted(vals.items())]


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    game, out = sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else '.'
    pi, ini = find(game, 'PI.xml'), find(game, 'PhysicsSettings.ini')
    t, s = track(pi), settings(ini)
    os.makedirs(out, exist_ok=True)
    open(os.path.join(out, 'track.txt'), 'w').write('\n'.join(t) + '\n')
    open(os.path.join(out, 'settings.txt'), 'w').write('\n'.join(s) + '\n')
    print('track.txt from %s (%d segments)\nsettings.txt from %s (%d settings)' % (pi, len(t) - 8, ini, len(s)))
