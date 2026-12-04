"""Reads a PGR4_TELEMETRY recording (src/hooks/telemetry.cpp): the player's car as raw memory, every physics step.

  py -3 tools/telemetry.py info   <file>               steps, time, the car and the structs it points to
  py -3 tools/telemetry.py vary   <file> [region]      floats that change, with their range
  py -3 tools/telemetry.py pose   <file>               position and orientation candidates, with speed and yaw rate
  py -3 tools/telemetry.py corr   <file> POS [ROT]     every changing float ranked against speed, acceleration,
                                                       yaw rate and lateral acceleration (derived from POS and ROT)
  py -3 tools/telemetry.py series <file> R:OFF[,R:OFF...] [out.csv]

Regions: ctl (the control block), gb (the gearbox), car, and t<hex> for the struct the car points to at that offset
(t1a4: the pointer at car+0x1A4). An address is region:offset in hex, e.g. car:3c0 or t1a4:40.
Pure Python, no packages. Steps are the game's fixed 60 Hz physics steps.
"""
import math
import struct
import sys

STEP = 1.0 / 60.0


def read(path):
    data = open(path, 'rb').read()
    if data[:8] != b'PGR4TEL1':
        sys.exit('%s: not a PGR4 telemetry file' % path)
    version, car_b, gb_b, ctl_b, scan_b, max_t, t_b = struct.unpack_from('<7I', data, 8)
    pos, recs = 36, []
    while pos + 32 <= len(data):
        if data[pos:pos + 4] != b'REC1':
            sys.exit('bad record at byte %d' % pos)
        step, t, car, gb, ctl, n = struct.unpack_from('<IdIIII', data, pos + 4)
        p = pos + 32
        end = p + ctl_b + gb_b + car_b + n * (8 + t_b)
        if end > len(data):
            break  # the last record, cut off when the game closed
        r = {'step': step, 't': t, 'car': car, 'gb': gb, 'ctladdr': ctl, 'regions': {}}
        r['regions']['ctl'] = data[p:p + ctl_b]; p += ctl_b
        r['regions']['gb'] = data[p:p + gb_b]; p += gb_b
        r['regions']['car'] = data[p:p + car_b]; p += car_b
        r['targets'] = {}
        for _ in range(n):
            off, addr = struct.unpack_from('<II', data, p)
            r['regions']['t%x' % off] = data[p + 8:p + 8 + t_b]
            r['targets']['t%x' % off] = addr
            p += 8 + t_b
        recs.append(r)
        pos = end
    return recs


def region_names(recs):
    names = ['ctl', 'gb', 'car']
    seen = {}
    for r in recs:
        for k in r['regions']:
            if k.startswith('t'):
                seen[k] = seen.get(k, 0) + 1
    # Targets present in most of the recording.
    names += sorted((k for k, c in seen.items() if c >= 0.9 * len(recs)), key=lambda k: int(k[1:], 16))
    return names


def columns(recs, region):
    """{offset: [float per record]} for a region; NaN where the region is missing."""
    size = max(len(r['regions'].get(region, b'')) for r in recs)
    n = size // 4
    cols = [[] for _ in range(n)]
    nan = float('nan')
    for r in recs:
        b = r['regions'].get(region)
        vals = struct.unpack('>%df' % n, b[:n * 4]) if b and len(b) >= n * 4 else (nan,) * n
        for i, v in enumerate(vals):
            cols[i].append(v)
    return {i * 4: c for i, c in enumerate(cols)}


def finite(c):
    return [v for v in c if v == v and abs(v) < 1e7]


def stats(c):
    f = finite(c)
    if len(f) < 0.9 * len(c) or len(f) < 3:
        return None
    mean = sum(f) / len(f)
    var = sum((v - mean) ** 2 for v in f) / len(f)
    if var <= 1e-12:
        return None
    diffs = [abs(b - a) for a, b in zip(f, f[1:])]
    return {'min': min(f), 'max': max(f), 'mean': mean, 'std': math.sqrt(var), 'step': sum(diffs) / len(diffs)}


def pearson(a, b):
    pairs = [(x, y) for x, y in zip(a, b) if x == x and y == y and abs(x) < 1e7 and abs(y) < 1e7]
    if len(pairs) < 10:
        return 0.0
    n = len(pairs)
    mx = sum(p[0] for p in pairs) / n
    my = sum(p[1] for p in pairs) / n
    sxy = sum((x - mx) * (y - my) for x, y in pairs)
    sxx = sum((x - mx) ** 2 for x, _ in pairs)
    syy = sum((y - my) ** 2 for _, y in pairs)
    return sxy / math.sqrt(sxx * syy) if sxx > 0 and syy > 0 else 0.0


def parse_addr(s):
    region, off = s.split(':')
    return region, int(off, 16)


def column(recs, addr):
    region, off = parse_addr(addr)
    return columns(recs, region)[off]


# Derived signals

def diff(c, scale=1.0 / STEP):
    out = [float('nan')]
    for a, b in zip(c, c[1:]):
        out.append((b - a) * scale)
    return out


def smooth(c, k=3):
    out = []
    for i in range(len(c)):
        w = [v for v in c[max(0, i - k):i + k + 1] if v == v]
        out.append(sum(w) / len(w) if w else float('nan'))
    return out


def speed_from(recs, pos_addr):
    region, off = parse_addr(pos_addr)
    cols = columns(recs, region)
    x, y, z = cols[off], cols[off + 4], cols[off + 8]
    vx, vy, vz = diff(x), diff(y), diff(z)
    speed = [math.sqrt(a * a + b * b + c * c) if a == a else float('nan') for a, b, c in zip(vx, vy, vz)]
    # A teleport (restart, reset to track) is not a speed.
    return [v if v < 150 else float('nan') for v in speed], (vx, vy, vz)


def yaw_from(recs, rot_addr):
    """Heading of the rotation's forward row (the row with the smallest vertical part), unwrapped."""
    region, off = parse_addr(rot_addr)
    cols = columns(recs, region)
    rows = [[cols[off + 4 * (3 * r + c)] for c in range(3)] for r in range(3)]
    # The up row is the one closest to (0, 1, 0) on average; forward is another; try both and keep the smoother.
    best = None
    for r in range(3):
        fx, fz = rows[r][0], rows[r][2]
        yaw = [math.atan2(a, b) if a == a and b == b else float('nan') for a, b in zip(fx, fz)]
        flat = sum(abs(v) for v in finite(rows[r][1])) / max(1, len(finite(rows[r][1])))
        if best is None or flat < best[0]:
            best = (flat, yaw)
    yaw = best[1]
    out, prev, acc = [], None, 0.0
    for v in yaw:
        if v != v:
            out.append(float('nan'))
            continue
        if prev is not None:
            d = v - prev
            acc += d - 2 * math.pi * round(d / (2 * math.pi))
        prev = v
        out.append(acc)
    return out


# Commands

def cmd_info(path):
    recs = read(path)
    if not recs:
        sys.exit('no records')
    print('%d steps, %.1f s of game time (%.1f s real)' % (len(recs), len(recs) * STEP, recs[-1]['t'] - recs[0]['t']))
    cars = sorted({r['car'] for r in recs})
    print('car struct at %s' % ', '.join('%08X' % c for c in cars))
    print('control block at %s' % ', '.join('%08X' % c for c in sorted({r['ctladdr'] for r in recs})))
    names = region_names(recs)
    print('regions in at least 90%% of steps: %s' % ' '.join(names))
    last = recs[-1]
    for k in names:
        if k in last['targets']:
            print('  %-6s car+0x%-4s -> %08X' % (k, k[1:].upper(), last['targets'][k]))


def cmd_vary(path, region=None):
    recs = read(path)
    for name in ([region] if region else region_names(recs)):
        rows = []
        for off, c in columns(recs, name).items():
            s = stats(c)
            if s:
                rows.append((off, s))
        if not rows:
            continue
        print('== %s: %d changing floats' % (name, len(rows)))
        for off, s in rows:
            print('  %s:%-5x min %12.4f  max %12.4f  mean %12.4f  std %10.4f  mean step %9.4f' % (
                name, off, s['min'], s['max'], s['mean'], s['std'], s['step']))


def cmd_pose(path):
    recs = read(path)
    print('Position candidates (3 floats moving smoothly; speed from their change):')
    for name in region_names(recs):
        cols = columns(recs, name)
        for off in sorted(cols):
            if off + 8 not in cols:
                continue
            # Height may not change (a flat track): two of the three moving is enough.
            trio = [stats(cols[off + 4 * i]) for i in range(3)]
            if sum(1 for s in trio if s) < 2 or not trio[0] and not trio[2]:
                continue
            trio = [s or {'step': 0.0, 'min': 0.0, 'max': 0.0} for s in trio]
            # Moves, but smoothly: a car covers at most ~1.5 m a step; positions span more than a few metres.
            if max(s['step'] for s in trio) > 2.5 or max(s['max'] - s['min'] for s in trio) < 5:
                continue
            speed, _ = speed_from(recs, '%s:%x' % (name, off))
            f = finite(speed)
            if f:
                print('  %s:%-5x speed up to %6.1f km/h, mean %6.1f km/h' % (name, off, max(f) * 3.6, sum(f) / len(f) * 3.6))
    print('Orientation candidates (9 floats, rows of length 1):')
    for name in region_names(recs):
        cols = columns(recs, name)
        for off in sorted(cols):
            if off + 32 not in cols:
                continue
            ok = True
            for r in range(3):
                for i in range(0, len(recs), max(1, len(recs) // 20)):
                    v = [cols[off + 4 * (3 * r + c)][i] for c in range(3)]
                    if any(x != x for x in v) or abs(math.sqrt(sum(x * x for x in v)) - 1) > 0.01:
                        ok = False
                        break
                if not ok:
                    break
            if ok and any(stats(cols[off + 4 * k]) for k in range(9)):
                yaw = finite(diff(yaw_from(recs, '%s:%x' % (name, off))))
                print('  %s:%-5x yaw rate up to %6.1f deg/s' % (name, off, max(abs(v) for v in yaw) * 180 / math.pi if yaw else 0))


def cmd_corr(path, pos, rot=None):
    recs = read(path)
    speed, _ = speed_from(recs, pos)
    signals = {'speed': smooth(speed), 'accel': smooth(diff(smooth(speed)))}
    if rot:
        yawrate = smooth(diff(yaw_from(recs, rot)))
        signals['yawrate'] = yawrate
        signals['|yawrate|'] = [abs(v) for v in yawrate]
        signals['lat accel'] = [a * b for a, b in zip(signals['speed'], yawrate)]
    cands = []
    for name in region_names(recs):
        for off, c in columns(recs, name).items():
            if stats(c):
                cands.append(('%s:%x' % (name, off), c))
    for sig, ref in signals.items():
        ranked = sorted(((abs(pearson(c, ref)), pearson(c, ref), a) for a, c in cands), reverse=True)[:15]
        print('== %s' % sig)
        for _, r, a in ranked:
            print('  %+.3f  %s' % (r, a))


def cmd_series(path, addrs, out=None):
    recs = read(path)
    names = addrs.split(',')
    cols = [column(recs, a) for a in names]
    lines = ['step,' + ','.join(names)]
    for i, r in enumerate(recs):
        lines.append('%d,' % r['step'] + ','.join('%.6g' % c[i] for c in cols))
    text = '\n'.join(lines) + '\n'
    if out:
        open(out, 'w').write(text)
        print('wrote %d rows to %s' % (len(recs), out))
    else:
        sys.stdout.write(text)


def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    cmd, args = argv[1], argv[2:]
    {'info': cmd_info, 'vary': cmd_vary, 'pose': cmd_pose, 'corr': cmd_corr, 'series': cmd_series}.get(
        cmd, lambda *a: sys.exit(__doc__))(*args)


if __name__ == '__main__':
    main(sys.argv)
