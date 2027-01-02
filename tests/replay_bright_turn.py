"""Synthetic dark-to-sky turn on the actual DLAA/NR host. No game assets.
Run in an isolated nrhost folder with dxgi.dll and a local NR DLL.
Measure NR relative to *that frame's* DLAA, so game exposure is not flicker.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

import numpy as np

args = argparse.ArgumentParser()
args.add_argument('--snippets', type=Path, required=True)
args.add_argument('--preset', type=int, choices=[1, 2], default=1)
args.add_argument('--sky', action='store_true')
args.add_argument('--baseline', action='store_true', help='report an old build without gating')
args.add_argument('--dual', action='store_true')
args.add_argument('--scaled', action='store_true', help='exercise a reduced, fixed budget grid')
args.add_argument('--sweep', action='store_true', help='3072x1728, continue through the shoulder to midtones')
opt = args.parse_args()
host = Path('nrhost.exe').resolve(strict=True)
w, h = (3072, 1728) if opt.sweep else (1280, 720)
y, x = np.indices((h, w), dtype='f4')
x /= w / 1280
y /= h / 720
land = (.023 if opt.sweep else .013) * np.exp2(.52*np.sin(x/31) + .34*np.cos(y/11) + .12*np.sin(y/2+x/3))
rgb = land[..., None] * np.array([1, .81, .59], dtype='f4')
# A smooth bright reveal with a fine cloud structure and a coloured emitter.
# The foreground stays dim so a median-only scene cut cannot solve this case.
cloud = np.exp2(.22*np.sin(x/90) + .12*np.sin(y/30+x/56) + .02*np.sin(x*.87+y*.34))
cloud += 3.5*np.exp(-((x-926)**2+(y-109)**2)/1024)
colour = cloud[..., None] * np.array([.72, .84, 1.], dtype='f4')
crop = np.s_[28:188, 64:768]
levels = [4.2, 4., 3.75, 3.1, 2.6, 2., 1.65, 1.28, 1.02, .8, .69, .57, .53, .51, .5, .5]
if opt.sweep:
    # A larger reveal reproduces a scene with a long upper tail and no
    # sky label. The extra twelve frames intentionally cross diffuse white.
    crop = np.s_[64:448, 160:1856]
    levels[:5] = [3.35, 3.2, 3., 2.8, 2.45]
    levels += [.41, .32, .24, .20, .17, .14, .12, .10, .09, .08, .07, .06]
indices = range(60, 60+len(levels))
shape = f'{w} {h}\n'.encode('ascii')
header = b'PF\n' + shape + b'-1.0\n'

def read(p):
    with p.open('rb') as f:
        assert f.readline() == b'PF\n' and f.readline() == shape and float(f.readline()) < 0
        value = np.fromfile(f, '<f4').reshape(h, w, 3)[::-1][crop]
    assert np.isfinite(value).all()
    return value @ np.array([.2126,.7152,.0722], dtype='f4')

with tempfile.TemporaryDirectory(dir=host.parent) as tmp:
    root = Path(tmp)
    pictures = []
    for i, gain in enumerate([0]+levels):
        path = root / f'{i}.pfm'
        if i:
            rgb[:h//3] = gain*colour[:h//3]
        with path.open('wb') as f:
            f.write(header)
            rgb[::-1].astype('<f4').tofile(f)
        pictures.append(str(path) + ('*1' if i else '*60'))
    call = [host, '--snippets', opt.snippets.resolve(), '--out', root/'capture', '--pre-exposure', '2.032' if opt.sweep else '5.7',
            '--fps','72','--capture',','.join(map(str,indices))]
    if opt.sweep:
        call += ['--set', 'AutoMask=0']
    if opt.sky:
        call += ['--sky']
    for setting in (f'Preset={opt.preset}', 'MatchRange=1', 'ExposureStability=scene', 'NRSky=1',
                    'GradeEnabled=0', 'Intensity=1', 'NRBudgetAuto=0', 'LateNR=auto', 'StatsLog=0.5',
                    f'SecondPass={int(opt.dual)}', 'PassLight=0', 'NRBudgetMs=0.2' if opt.scaled else 'NRBudgetMs=0'):
        call += ['--set', setting]
    subprocess.run(call+pictures,check=True)
    log=Path('dlssnr.log').read_text('utf8', errors='replace')
    assert '0 failed; off:' in log and f'resolved {opt.preset}' in log
    if opt.dual:
        assert re.search(r'Pass2 totals: [1-9]\d* successful evaluations, errors=0',log)
    if opt.scaled:
        sizes = re.findall(rf'NR budget [\d.]+ ms: {w}x{h} -> (\d+)x(\d+)',log)
        assert sizes and int(sizes[-1][0]) < w and int(sizes[-1][1]) < h, sizes
        assert 'subrect evaluation failed' not in log
    values = []
    for i in indices:
        original, nr = [read(root/'capture'/f'{i:04d}.{tag}.pfm') for tag in ('dlss','nr')]
        assert np.min(original) > 0
        values.append(np.log2(np.maximum(nr, 1e-7)/original))
a = np.array(values)
# A single isolated hot texel must not disappear into a block average.
all_tiles = a.reshape(len(a), a.shape[1]//8, 8, a.shape[2]//8, 8).mean(axis=(2,4))
if opt.sweep:
    # Separate the frame-to-frame response to a changing exposure from
    # a blotch that stands out against its immediate surroundings.
    t = all_tiles
    outlier = np.max(np.abs(t[:,1:-1,1:-1] - .25*(t[:,:-2,1:-1] + t[:,2:,1:-1] +
                                              t[:,1:-1,:-2] + t[:,1:-1,2:])))
    change = np.max(np.abs(np.diff(t,axis=0)))
    print(f'SWEEP {w}x{h} full step={change:.6f} EV neighbour residual={outlier:.6f} EV')
    if not opt.baseline:
        assert outlier < .025 and change < .13, 'blotch or jump during exposure recovery'
a, tiles = a[:16], all_tiles[:16]
patch = np.max(np.abs(tiles - np.median(tiles,axis=(1,2),keepdims=True)))
step = np.max(np.abs(np.diff(tiles,axis=0)))
print(f'TURN preset={opt.preset} sky={opt.sky} dual={opt.dual} scaled={opt.scaled} EV min={a.min():.5f} max={a.max():.5f} '
      f'patch={patch:.5f} step={step:.5f} meanAbs={np.abs(a).mean():.6f}')
if not opt.baseline:
    # Catch the previous HT excursion (~0.097 EV at one pixel and 0.025
    # EV on an 8x8 patch), with headroom for different driver revisions.
    assert np.max(np.abs(a)) < .065 and patch < .01 and step < .01, 'blotchy highlight or unstable adaptation'
