"""Measure sky pumping with real SR/NR, a fixed sky and a flashing foreground.
Run like replay_adaptive.py inside a fresh validation-live fixture.
"""
import os
from pathlib import Path
import re
import subprocess

import numpy as np

root = Path.cwd().resolve()
expected = {'dxgi.dll', 'nrhost.exe', 'sl.interposer.dll',
            'sl.common.dll', 'sl.dlss.dll', 'nvngx_dlss.dll', 'nvngx_dlssnr.dll'}
if os.environ.get('BZ_LEGACY_BRIDGE') == '1':
    expected.add('banana.nvngx.dll')
if root.name != 'validation-live' or {p.name for p in root.iterdir()} != expected:
    raise SystemExit('Use a fresh validation-live with only: ' + ', '.join(sorted(expected)))
(root / 'local').mkdir()
env = dict(os.environ, BZ_REAL_SL='1', LOCALAPPDATA=str(root / 'local'), OPENBLAS_NUM_THREADS='1')
w, h = 1280, 720
y, x = np.indices((h, w), dtype='f4')
cloud = .19 + .07*np.sin(x/32) + .06*np.cos(y/15) + .03*np.cos(x/5+y/17)
land = .017 + .004*np.cos(x/2) + .008*np.cos(y/9)
image = land[:, :, None] * np.array([1, .8, .6], dtype='f4')
image[:h//3] = cloud[:h//3, :, None] * np.array([.4, .76, 1], dtype='f4')
for name, lamp in [('dim', .08), ('lit', 3.0)]:
    image[(x-630)**2 + (y-480)**2 < 193**2] = np.array([1, .55, .18])*lamp
    with open(name+'.pfm', 'xb') as f:
        f.write(b'PF\n1280 720\n-1.0\n')
        image[::-1].astype('<f4').tofile(f)
frames = range(72, 96)
args = [str(root/'nrhost.exe'), '--snippets', str(root), '--out', str(root/'capture'),
        '--sky', '--fps', '45', '--exposure', '1', '--pre-exposure', '1',
        '--capture', ','.join(map(str, frames))]
policy='auto' if os.environ.get('BZ_VERIFY_AUTO')=='1' else 'probe'
for setting in ('Preset=1', 'StatsLog=1', 'LateNR='+policy, 'SecondPass=0', 'NRSky=1',
                'MatchRange=1', 'ExposureStability=scene', 'SkyTone=1', 'SkyStructure=1'):
    args.extend(['--set', setting])
subprocess.run(args + ['dim.pfm*60'] + ['lit.pfm*3', 'dim.pfm*3']*6, env=env, check=True)
log = Path('dlssnr.log').read_text('utf8', errors='replace')
assert '0 failed; off:' in log and 'preset request 1, resolved 1' in log
assert any(float(x) > 30 for x in re.findall(r'sky NR ([.0-9]+)%',log))

def read_sky(index, suffix):
    with open(f'capture/{index:04d}.{suffix}.pfm', 'rb') as f:
        assert f.readline() == b'PF\n' and f.readline() == b'1280 720\n'
        assert float(f.readline()) < 0
        rgb = np.fromfile(f, '<f4').reshape(h,w,3)[::-1][12:220, 20:-20]
    assert np.isfinite(rgb).all()
    return np.log2(np.maximum(1.e-5, rgb @ np.array([.2126,.7152,.0722], dtype='f4')))

light = []
for i in frames:
    source, model = read_sky(i, 'dlss'), read_sky(i, 'nr')
    light.append((source.mean(), model.mean(), (model-source).mean(), np.abs(model-source).mean()))
a = np.array(light)
assert a[:,3].mean() > .001, 'NR sky bypassed'
print('sky EV peak-to-peak: game %.5f, output %.5f, NR gain %.5f. Mean abs NR change %.5f EV'
      % (*np.ptp(a[:,:3], axis=0), a[:,3].mean()))

gain = a[:, 2]
step = np.abs(np.diff(gain)).max()
lit, dim = gain.reshape(-1, 2, 3).mean(axis=(0, 2))
print('largest adjacent gain step %.5f EV, lit vs dim %.5f EV' % (step, abs(lit-dim)))
# Allow slow adaptation. Reject a large instant jump or a repeated
# lamp-correlated swing. Older builds remain usable as a baseline.
if policy=='auto':
    assert 'active=SR/RR' in log and 'active=pre-UI' not in log and 'active=native UI' not in log
    assert '[auto HDR input]' in log
if '[auto HDR input]' in log:
    assert step < .08 and abs(lit-dim) < .08, 'foreground lamp relit the sky'
