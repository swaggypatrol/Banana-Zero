"""Offline layout hypothesis for a single HT allocation signature.

No code here runs in game. The nine regions are not named model layers.
The signed E4M3 interpretation and pooling layouts must pass a synthetic
input translation check before any experiment. No model weights are read.
"""
import argparse
import json
from pathlib import Path
import numpy as np
from PIL import Image

H, W = 576, 1024
ROWS, COLS = H//8, W//8
PREFIX, UNIT, BYTES = 155648, H*W, 41771008
REGIONS = (0, 32, 40, 44, 48, 56, 57, 58, 59)


def lut():
    a = np.arange(256)
    exp = (a >> 3) & 15
    v = np.where(exp, (1+(a % 8)/8)*2.**(exp-7), (a % 8)/512)
    v[(a & 127) == 127] = np.nan
    return (np.where(a < 128, 1, -1)*v).astype('f')


FP8 = lut()


def pool(im, n):
    h, w, c = im.shape
    return im.reshape(h//n, n, w//n, n, c).mean((1, 3))


def signals(path):
    if path.stat().st_size != BYTES:
        raise ValueError('Unknown allocation')
    work = np.memmap(path, dtype='u1', mode='r', offset=PREFIX)
    for region in REGIONS:
        size = 4 if region == 0 else 8 if region in (32, 48) else 2 if region in (40, 44) else 4
        n, channels = (8, 64) if region in (0, 32, 48) else (1, 16)
        h, w = H//size, W//size
        start = region*UNIT
        codes = work[start:start+h*w*n*channels].reshape(h, w, n, channels)
        values = FP8[codes].mean(2)
        if not np.isfinite(values).all():
            raise ValueError(f'Invalid E4M3 values at region {region}')
        yield pool(values, 8//size)


def calibrated_inputs(path):
    path.mkdir()
    gen = np.random.default_rng(5597)

    def field(h, w):
        image = Image.fromarray(gen.integers(12, 238, (h, w, 3), dtype='uint8'))
        return np.asarray(image.resize((W, H), Image.Resampling.BILINEAR))/255

    a = .75*field(18, 32)+.25*field(72, 128)
    for i, x in enumerate((a, np.roll(a, 32, 1), np.roll(a, 32, 0),
                           np.roll(a, 16, 1), np.roll(a, 16, 0), 1-a)):
        np.dstack([x, np.ones((H, W))]).astype('<f2').tofile(path/f'{i}.rgba16')


def check_repeat(path):
    for suffix in ['work', 'rgb16']:
        normal = path/('0.work' if suffix == 'work' else '0.nr.rgb16')
        repeat = path/f'0.repeat.{suffix}'
        if not np.array_equal(np.memmap(normal, dtype='u1', mode='r'), np.memmap(repeat, dtype='u1', mode='r')):
            raise ValueError(f'Non-deterministic reset in {suffix}')


def verify(path):
    check_repeat(path)
    source = np.fromfile(path/'0.rgba16', '<f2').astype('f').reshape(H, W, 4)
    data = [list(signals(path/f'{i}.work')) for i in range(5)]
    ratios = {}
    for i, name in enumerate(REGIONS):
        ref = data[0][i]
        ratios[name] = []
        for j, dy, dx in [(1, 0, 4), (2, 4, 0), (3, 0, 2), (4, 2, 0)]:
            shifted = np.fromfile(path/f'{j}.rgba16', '<f2').reshape(H, W, 4)
            if not np.array_equal(np.roll(source, (8*dy, 8*dx), (0, 1)), shifted):
                raise ValueError('Incorrect calibration input')
            def error(x):
                return np.abs((x-data[j][i])[6:-6, 6:-6]).mean()
            ratio = float(error(np.roll(ref, (dy, dx), (0, 1)))/max(1.e-9, error(ref)))
            if not 0 < ratio < .65:
                raise ValueError(f'Unverified region {name} for shift {dy, dx}: {ratio}')
            ratios[name].append(ratio)
        print('region', name, 'aligned / unaligned error', np.round(ratios[name], 3))
    return ratios


def rgb(path):
    return np.fromfile(path, '<f2').reshape(H, W, 3).astype('f')


def collect(cal, path):
    ratios = verify(cal)
    check_repeat(path)
    meta = json.loads((path/'scenes.json').read_text())
    for i in range(len(meta['groups'])):
        image = np.fromfile(path/f'{i}.rgba16', '<f2').reshape(H, W, 4)[:, :, :3].astype('f')
        output = rgb(path/f'{i}.nr.rgb16')
        signals_i = np.concatenate(list(signals(path/f'{i}.work')), 2)
        if signals_i.shape != (ROWS, COLS, 288):
            raise ValueError('channel count mismatch')
        def stats(x):
            avg = pool(x, 8)
            return np.dstack([avg, np.sqrt(np.maximum(pool(x*x, 8)-avg*avg, 0))])
        names = ['skin0', 'structure0', 'tone0', 'manual']
        responses = np.concatenate([stats(rgb(path/f'{i}.{key}.rgb16')-output) for key in names], 2)
        target = pool(np.load(path/f'{i}.labels.npy', allow_pickle=False).astype('f').transpose(1, 2, 0), 2)
        np.savez(path/f'{i}.features.npz', color=stats(image), output=stats(output),
                 signals=signals_i, responses=responses, target=target)
    (path/'alignment.json').write_text(json.dumps(ratios, indent=2), 'utf8')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('calibration', type=Path)
    p.add_argument('scenes', nargs='?', type=Path)
    args = p.parse_args()
    if args.scenes:
        collect(args.calibration, args.scenes)
    else:
        calibrated_inputs(args.calibration)
