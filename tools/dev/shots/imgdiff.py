#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""imgdiff.py NEW.png REF.png [REF2.png ...] [--tile 12]: how different a screenshot is from reference(s), with ffmpeg only (no PIL/numpy).

Prints one line of key=value pairs:
  ssim      structural similarity to the closest reference (1.0 = identical), ffmpeg's ssim filter on luma
  mean      mean of the per-tile minimum differences (0..255; about 2 for identical images: ffmpeg's range conversion)
  tile_max  the largest per-tile minimum difference
  tiles     number of tiles of a 64x36 grid whose minimum difference over all references is above TILE (default 12)
  detail    edge energy of NEW (mean Sobel response of the luma) and detail_ratio = NEW / mean of the references: a lower model detail level
            (model_lod=2: ivy, props, far models gone or simpler) lowers it in every shot, while grain, TAA and moving enemies do not
With several references (runs of the same settings) a tile counts only when NEW differs from every one of them: grain, a lamp's flicker or an
enemy that stood elsewhere in one run does not, a model that is missing in all of them does.
Exit status 0 (the caller applies thresholds); 2 on an ffmpeg error.
"""
import re
import subprocess
import sys

FFMPEG = 'ffmpeg'
GX, GY = 64, 36
SCALE = '[0:v]scale=1920:1080,format=gray[x];[1:v]scale=1920:1080,format=gray[y];'


def run(args):
    return subprocess.run([FFMPEG, '-hide_banner', '-loglevel', 'info', '-nostdin'] + args, capture_output=True)


def ssim(a, b):
    p = run(['-i', a, '-i', b, '-lavfi', SCALE + '[x][y]ssim', '-f', 'null', '-'])
    m = re.search(rb'All:([0-9.]+)', p.stderr)
    if not m:
        raise RuntimeError(p.stderr.decode('utf-8', 'replace')[-500:])
    return float(m.group(1))


def tiles(a, b):
    p = run(['-i', a, '-i', b, '-lavfi', SCALE + '[x][y]blend=all_mode=difference,scale=%d:%d:flags=area' % (GX, GY),
             '-frames:v', '1', '-f', 'rawvideo', '-pix_fmt', 'gray', '-'])
    if len(p.stdout) != GX * GY:
        raise RuntimeError('ffmpeg gave %d bytes, wanted %d: %s' % (len(p.stdout), GX * GY, p.stderr.decode('utf-8', 'replace')[-500:]))
    return list(p.stdout)


def detail(a):
    p = run(['-i', a, '-vf', 'scale=1920:1080,format=gray,sobel,signalstats,metadata=print:key=lavfi.signalstats.YAVG:file=-', '-frames:v', '1', '-f', 'null', '-'])
    m = re.search(rb'YAVG=([0-9.]+)', p.stdout + p.stderr)
    if not m:
        raise RuntimeError('no signalstats: ' + p.stderr.decode('utf-8', 'replace')[-500:])
    return float(m.group(1))


def main():
    argv = sys.argv[1:]
    limit = 12.0
    if '--tile' in argv:
        i = argv.index('--tile')
        limit = float(argv[i + 1])
        del argv[i:i + 2]
    if len(argv) < 2:
        print(__doc__)
        return 2
    new, refs = argv[0], argv[1:]
    try:
        best_ssim = max(ssim(new, r) for r in refs)
        per = [tiles(new, r) for r in refs]
        d_new = detail(new)
        d_ref = sum(detail(r) for r in refs) / len(refs)
    except RuntimeError as e:
        sys.stderr.write(str(e) + '\n')
        return 2
    low = [min(t[i] for t in per) for i in range(GX * GY)]
    print('ssim=%.4f mean=%.2f tile_max=%d tiles=%d detail=%.2f detail_ratio=%.3f' % (
        best_ssim, sum(low) / len(low), max(low), sum(1 for v in low if v > limit), d_new, d_new / d_ref if d_ref else 0))
    return 0


sys.exit(main())
