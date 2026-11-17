#!/usr/bin/env python3
"""
Regression tests for timecode editing (-t, -T, -x, -r).

usage: timecode_test.py [-v] [-k PATTERN] MP4FPSMOD SAMPLE.mp4

SAMPLE.mp4 is any MP4 file with a video track (at least 100 frames).
Its frame rate doesn't matter, since every test replaces the timecodes.
Synthetic timecode_v2 files are generated from exact frame rates, rounded
(or truncated) to milliseconds, applied with mp4fpsmod, and the result is
read back with "mp4fpsmod -p" and checked against the exact timestamps.

Only the Python standard library is used. Exit status is non-zero if any
test fails.
"""

import argparse
import math
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
from fractions import Fraction as F

NTSC30 = F(1000) * 1001 / 30000   # frame durations in milliseconds
NTSC24 = F(1000) * 1001 / 24000
NTSC60 = F(1000) * 1001 / 60000
PAL25 = F(1000) / 25


class Failure(Exception):
    pass


class Runner:
    def __init__(self, exe, sample, workdir, verbose):
        self.exe = exe
        self.sample = sample
        self.workdir = workdir
        self.verbose = verbose
        self.nframes = len(self.print_timecodes(sample))
        if self.nframes < 100:
            raise SystemExit('sample must have at least 100 frames')

    def path(self, name):
        return os.path.join(self.workdir, name)

    def run(self, args):
        p = subprocess.run([self.exe] + args, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE)
        out = p.stderr.decode('utf-8', 'replace').replace('\r', '\n')
        if self.verbose:
            for line in out.splitlines():
                if line and not line.startswith('Writing chunk'):
                    print('    | ' + line)
        return p.returncode, out

    def print_timecodes(self, mp4):
        tc = self.path('printed.txt')
        rc, out = self.run(['-p', tc, mp4])
        if rc != 0:
            raise Failure('-p failed: ' + out)
        return read_timecodes(tc)

    def apply(self, name, timecodes, args):
        """write timecodes (ms), apply them with args, return the result"""
        tc = self.path(name + '.tc.txt')
        with open(tc, 'w') as f:
            f.write('# timecode format v2\n')
            for t in timecodes:
                f.write(t + '\n' if isinstance(t, str) else '%d\n' % t)
        out = self.path(name + '.mp4')
        rc, log = self.run(['-t', tc] + args + ['-o', out, self.sample])
        if rc != 0:
            raise Failure('mp4fpsmod failed (%d): %s' % (rc, log.strip()))
        return self.print_timecodes(out), log


def video_timescale(mp4):
    """timescale in mdhd of the first video track"""
    with open(mp4, 'rb') as f:
        data = f.read()

    def boxes(start, end):
        pos = start
        while pos + 8 <= end:
            size = struct.unpack('>I', data[pos:pos + 4])[0]
            kind = data[pos + 4:pos + 8]
            head = 8
            if size == 1:
                size = struct.unpack('>Q', data[pos + 8:pos + 16])[0]
                head = 16
            elif size == 0:
                size = end - pos
            yield kind, pos + head, pos + size
            pos += size

    def child(kind, start, end):
        for k, s, e in boxes(start, end):
            if k == kind:
                return s, e
        return None

    moov = child(b'moov', 0, len(data))
    for kind, s, e in boxes(*moov):
        if kind != b'trak':
            continue
        mdia = child(b'mdia', s, e)
        hdlr = child(b'hdlr', *mdia)
        if data[hdlr[0] + 8:hdlr[0] + 12] != b'vide':
            continue
        mdhd = child(b'mdhd', *mdia)
        version = data[mdhd[0]]
        off = mdhd[0] + (20 if version == 1 else 12)
        return struct.unpack('>I', data[off:off + 4])[0]
    raise Failure('no video track in ' + mp4)


def expect_timescale(r, name, timescale):
    got = video_timescale(r.path(name + '.mp4'))
    if got != timescale:
        raise Failure('timescale is %d, expected %d' % (got, timescale))


def read_timecodes(path):
    with open(path) as f:
        return [float(l) for l in f if l.strip() and not l.startswith('#')]


def exact_times(durations, offset=F(0)):
    """exact timestamps (ms) of frames with given durations"""
    t = offset
    times = []
    for d in durations:
        times.append(t)
        t += d
    return times


def rounded(times):
    return [math.floor(t + F(1, 2)) for t in times]


def truncated(times):
    return [math.floor(t) for t in times]


def deltas(result, timescale):
    """frame durations of the result in timescale units (must be integer)"""
    ticks = []
    for i, t in enumerate(result):
        v = t * timescale / 1000
        if abs(v - round(v)) > 1e-6:
            raise Failure('frame %d: %r ms is not an integer in timescale %d'
                          % (i, t, timescale))
        ticks.append(round(v))
    return [b - a for a, b in zip(ticks, ticks[1:])]


def runs(seq):
    out = []
    for v in seq:
        if out and out[-1][0] == v:
            out[-1][1] += 1
        else:
            out.append([v, 1])
    return ', '.join('%sx%d' % (v, n) for v, n in out[:8]) + \
        (' ...' if len(out) > 8 else '')


def expect_deltas(result, timescale, durations, ranges=None):
    """frame durations equal to the exact ones, within given index ranges"""
    got = deltas(result, timescale)
    want = [d * timescale / 1000 for d in durations[:len(got)]]
    for lo, hi in ranges or [(0, len(got))]:
        if got[lo:hi] != want[lo:hi]:
            raise Failure('frame durations differ in [%d, %d)\n'
                          '      got:  %s\n      want: %s'
                          % (lo, hi, runs(got[lo:hi]), runs(want[lo:hi])))


def expect_within(result, source, tolerance):
    """every timestamp stays within tolerance (ms) of the source"""
    base = source[0]
    for i, (a, b) in enumerate(zip(result, source)):
        if abs(a - (b - base)) > tolerance + 1e-6:
            raise Failure('frame %d: %g ms is %g ms away from source %g'
                          % (i, a, abs(a - (b - base)), b - base))


def expect_in_log(log, pattern):
    if not re.search(pattern, log):
        raise Failure('log does not contain %r:\n%s' % (pattern, log))


# ---------------------------------------------------------------------------

def split(n, *parts):
    """split n frames into ranges by fractions; the last takes the rest"""
    sizes = [int(n * p) for p in parts]
    return sizes + [n - sum(sizes)]


def vfr_plan(n):
    a, b, c = split(n, 0.4, 0.3)
    return [NTSC30] * a + [NTSC24] * b + [NTSC30] * c


def flip_plan(n):
    d = []
    while len(d) < n:
        d += [NTSC30] * 5 + [NTSC24] * 7
    return d[:n]


def mixed_plan(n):
    a, b, c = split(n, 0.4, 0.15)
    rnd = random.Random(1)
    noise = [F(rnd.randint(20, 50)) + F(rnd.randint(0, 999), 1000)
             for _ in range(b)]
    return [NTSC30] * a + noise + [NTSC24] * c, (a, a + b)


def random_plan(n):
    rnd = random.Random(2)
    return [F(rnd.randint(20, 50)) for _ in range(n)]


def test_cfr_T(r):
    """CFR 30000/1001 in integer ms, -T 30000: exact 1001"""
    d = [NTSC30] * r.nframes
    src = rounded(exact_times(d))
    res, log = r.apply('cfr_T', src, ['-T', '30000'])
    expect_timescale(r, 'cfr_T', 30000)
    expect_deltas(res, 30000, d)
    expect_within(res, src, 0.5)
    expect_in_log(log, r'Interpolated timecodes: 1 segment\b')


def test_cfr_x(r):
    """CFR 30000/1001 in integer ms, -x: detected, timescale 30000"""
    d = [NTSC30] * r.nframes
    src = rounded(exact_times(d))
    res, log = r.apply('cfr_x', src, ['-x'])
    expect_timescale(r, 'cfr_x', 30000)
    expect_deltas(res, 30000, d)
    expect_in_log(log, r'%d frames: fps 30000/1001' % r.nframes)


def test_vfr_T(r):
    """VFR 30p/24p/30p, -T 120000: exact 4004/5005"""
    d = vfr_plan(r.nframes)
    src = rounded(exact_times(d))
    res, log = r.apply('vfr_T', src, ['-T', '120000'])
    expect_timescale(r, 'vfr_T', 120000)
    expect_deltas(res, 120000, d)
    expect_within(res, src, 0.5)


def test_vfr_x(r):
    """VFR 30p/24p/30p, -x: ranges detected exactly"""
    d = vfr_plan(r.nframes)
    src = rounded(exact_times(d))
    res, log = r.apply('vfr_x', src, ['-x'])
    expect_timescale(r, 'vfr_x', 120000)
    expect_deltas(res, 120000, d)
    a, b, c = split(r.nframes, 0.4, 0.3)
    expect_in_log(log, r'%d frames: fps 30000/1001\n%d frames: fps 24000/1001'
                       % (a, b))


def test_flip_x(r):
    """30p/24p switching every 5/7 frames, -x: every boundary exact"""
    d = flip_plan(r.nframes)
    src = rounded(exact_times(d))
    res, log = r.apply('flip_x', src, ['-x'])
    expect_timescale(r, 'flip_x', 120000)
    expect_deltas(res, 120000, d)


def test_pal_x(r):
    """25 then 60000/1001, -x: timescale 60000 (LCM)"""
    a, b = split(r.nframes, 0.5)
    d = [PAL25] * a + [NTSC60] * b
    src = rounded(exact_times(d))
    res, log = r.apply('pal_x', src, ['-x'])
    expect_timescale(r, 'pal_x', 60000)
    expect_deltas(res, 60000, d)


def test_float_x(r):
    """%.15g formatted timecodes (as printed by -p), -x: exact"""
    d = vfr_plan(r.nframes)
    src = ['%.15g' % float(t) for t in exact_times(d)]
    res, log = r.apply('float_x', src, ['-x'])
    expect_timescale(r, 'float_x', 120000)
    expect_deltas(res, 120000, d)


def test_mixed_x(r):
    """known rates around frames of no known rate, -x: known parts exact"""
    d, (u0, u1) = mixed_plan(r.nframes)
    src = rounded(exact_times(d))
    res, log = r.apply('mixed_x', src, ['-x'])
    expect_timescale(r, 'mixed_x', 120000)
    expect_deltas(res, 120000, d, [(0, u0), (u1, len(res) - 1)])
    expect_within(res, src, 0.5)
    expect_in_log(log, r'frames: unknown')


def test_random_x(r):
    """no known rate at all, -x: same as the source"""
    d = random_plan(r.nframes)
    src = rounded(exact_times(d))
    res, log = r.apply('random_x', src, ['-x'])
    expect_timescale(r, 'random_x', 1000)
    expect_within(res, src, 0)
    expect_in_log(log, r'No well-known frame rate found')


def test_truncated_T(r):
    """truncated (not rounded) CFR, -T 30000: exact 1001"""
    d = [NTSC30] * r.nframes
    src = truncated(exact_times(d))
    res, log = r.apply('trunc_T', src, ['-T', '30000'])
    expect_timescale(r, 'trunc_T', 30000)
    expect_deltas(res, 30000, d)
    expect_within(res, src, 1.0)


def test_truncated_vfr_T(r):
    """truncated VFR, -T 120000: exact 4004/5005"""
    d = vfr_plan(r.nframes)
    src = truncated(exact_times(d))
    res, log = r.apply('trunc_vfr_T', src, ['-T', '120000'])
    expect_timescale(r, 'trunc_vfr_T', 120000)
    expect_deltas(res, 120000, d)
    expect_within(res, src, 1.0)


def test_truncated_x(r):
    """truncated VFR, -x: ranges detected exactly"""
    d = vfr_plan(r.nframes)
    src = truncated(exact_times(d))
    res, log = r.apply('trunc_x', src, ['-x'])
    expect_timescale(r, 'trunc_x', 120000)
    expect_deltas(res, 120000, d)


def test_offset_T(r):
    """rounded with 12.4ms offset then renormalized, -T 30000: exact 1001"""
    d = [NTSC30] * r.nframes
    src = [t - 12 for t in rounded(exact_times(d, F(124, 10)))]
    res, log = r.apply('offset_T', src, ['-T', '30000'])
    expect_timescale(r, 'offset_T', 30000)
    expect_deltas(res, 30000, d)
    expect_within(res, src, 1.0)


def test_literal(r):
    """without -x and -T: literal values with timescale 1000"""
    d = vfr_plan(r.nframes)
    src = rounded(exact_times(d))
    res, log = r.apply('literal', src, [])
    expect_timescale(r, 'literal', 1000)
    expect_within(res, src, 0)
    deltas(res, 1000)


def test_fps_timescale(r):
    """-r 0:25: timescale 25000"""
    out = r.path('fps25.mp4')
    rc, log = r.run(['-r', '0:25', '-o', out, r.sample])
    if rc != 0:
        raise Failure(log)
    res = r.print_timecodes(out)
    expect_timescale(r, 'fps25', 25000)
    expect_deltas(res, 25000, [PAL25] * r.nframes)


def test_option_conflict(r):
    """-A with -t or -r is rejected"""
    for args in (['-t', r.path('x.tc.txt')], ['-r', '0:25']):
        rc, log = r.run(['-A', '1024'] + args + ['-o', r.path('x.mp4'),
                                                 r.sample])
        if rc != 1 or "-A can't be used" not in log:
            raise Failure('%s: rc=%d, %s' % (' '.join(args), rc, log.strip()))


TESTS = [v for k, v in sorted(globals().items()) if k.startswith('test_')]


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument('mp4fpsmod')
    ap.add_argument('sample')
    ap.add_argument('-v', '--verbose', action='store_true',
                    help='show output of mp4fpsmod')
    ap.add_argument('-k', metavar='PATTERN',
                    help='run only tests whose name contains PATTERN')
    args = ap.parse_args()

    failed = 0
    with tempfile.TemporaryDirectory(prefix='mp4fpsmod-test-') as work:
        r = Runner(os.path.abspath(args.mp4fpsmod), args.sample, work,
                   args.verbose)
        print('sample: %s (%d frames)' % (args.sample, r.nframes))
        for t in TESTS:
            name = t.__name__[5:]
            if args.k and args.k not in name:
                continue
            try:
                t(r)
                print('PASS %-18s %s' % (name, t.__doc__))
            except Failure as e:
                failed += 1
                print('FAIL %-18s %s\n      %s' % (name, t.__doc__, e))
    print('%d failed' % failed if failed else 'all passed')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
