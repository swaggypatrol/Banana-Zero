"""Export the lab readout as an explicitly dimensioned local D3D12 buffer.
All-scenes weights test shader parity only. Use the separate held-out
metrics from distill.py and control.py for generalization.
"""
import argparse
import json
from pathlib import Path
import shutil
import numpy as np
from safetensors.numpy import load_file
from layout import FP8, H, W
from control import weights


def avg(x, radius):
    # Replay average pooling with border counts, without torch or CUDA.
    out = x
    for axis in (1, 0):
        length = x.shape[axis]
        pos = np.arange(length)
        lo, hi = np.maximum(pos-radius, 0), np.minimum(pos+radius+1, length)
        pad = np.take(out, [0], axis=axis)*0
        integral = np.concatenate([pad, np.cumsum(out, axis=axis, dtype='f8')], axis=axis)
        shape = [1, 1, 1]
        shape[axis] = length
        out = (np.take(integral, hi, axis=axis)-np.take(integral, lo, axis=axis))/(hi-lo).reshape(shape)
    return out.astype('f')


def prepare(scenes, heads, dest, rank2):
    dest.mkdir()
    model = load_file(heads/'readout.safetensors')
    W0 = model['weight']
    if rank2:
        W0 = W0+model['adapter_a']@model['adapter_b']
    data = np.zeros(8+864*8+256, '<f4')
    data[:5] = model['bias']
    w = data[8:-256].reshape(864, 8)
    w[:, 0] = model['mean']
    w[:, 1] = 1/model['std']
    w[:, 2:7] = W0
    data[-256:] = np.nan_to_num(FP8)
    if not np.isfinite(data).all():
        raise ValueError('Non-finite readout')
    data.tofile(dest/'readout.f32')
    for i in range(len(json.loads((scenes/'scenes.json').read_text())['groups'])):
        shutil.copyfile(scenes/f'{i}.rgba16', dest/f'{i}.rgba16')
        q = np.load(scenes/f'{i}.features.npz', allow_pickle=False)['signals']
        features = np.concatenate([q, avg(q, 1), avg(q, 4)], axis=-1)
        score = np.clip((features-w[:, 0])*w[:, 1], -5, 5) @ W0 + data[:5]
        pred = np.exp(score-score.max(-1, keepdims=True))
        target = weights(pred/pred.sum(-1, keepdims=True))
        target.astype('<f2').tofile(dest/f'{i}.expected')


def verify(scenes, dest):
    stats = []
    for i in range(len(json.loads((scenes/'scenes.json').read_text())['groups'])):
        expected = np.fromfile(dest/f'{i}.expected', '<f2').astype('f')
        observed = np.fromfile(dest/f'{i}.mask.rgb16', '<f2').astype('f').reshape(-1, 3)
        if len(expected) != W*H or not (observed[:, :2] == 1).all():
            raise ValueError('Unexpected mask format')
        err = abs(observed[:, 2]-expected)
        if not (err.max() <= 1/1024 and err.mean() < 1e-5):
            raise ValueError(f'GPU parity failed {i}: {err.max()}, {err.mean()}')
        baseline = np.fromfile(dest/f'{i}.nr.rgb16', '<f2').astype('f')
        changed = np.fromfile(dest/f'{i}.masked.rgb16', '<f2').astype('f')
        if not np.isfinite(changed).all() or not np.array_equal(
                baseline, np.fromfile(scenes/f'{i}.nr.rgb16', '<f2')):
            raise ValueError(f'Unexpected control drift {i}')
        stats.append(dict(max_error=float(err.max()), mean_error=float(err.mean()),
                          exact=float((err==0).mean()), rgb_delta=float(abs(changed-baseline).mean()*255)))
    if max(s['rgb_delta'] for s in stats) < .01:
        raise ValueError('No effect on actual NR')
    print(len(stats), 'all frames passed, mean exact B', np.mean([s['exact'] for s in stats]),
          'max B error', max(s['max_error'] for s in stats))
    (dest/'parity.json').write_text(json.dumps(stats, indent=2), 'utf8')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('scenes', type=Path)
    parser.add_argument('heads', type=Path)
    parser.add_argument('out', type=Path)
    parser.add_argument('--verify', action='store_true')
    parser.add_argument('--rank2', action='store_true')
    args = parser.parse_args()
    if args.verify:
        verify(args.scenes, args.out)
    else:
        prepare(args.scenes, args.heads, args.out, args.rank2)
