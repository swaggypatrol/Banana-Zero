"""Use out-of-fold maps to steer the real model. Never use the all-scenes
training export to score generalization. All outputs are for local replay.
"""
import argparse
import json
from pathlib import Path
import shutil
import numpy as np
from PIL import Image
from layout import H, W, rgb

MODES = ('neutral', 'teacher', 'input', 'display', 'workspace', 'rank2')


def weights(probs):
    # One test policy. Only blue changes. Mode 1 averages with AutoMask.
    # Avoid uncertain boundaries, with no direct change to intensity or tone.
    plant, ground = probs[..., 2], probs[..., 3]
    certain = np.clip((plant+ground-.45)/.40, 0, 1)
    strength = 1 + certain*(.24*plant + .18*ground)
    return np.asarray(Image.fromarray(strength.astype('f')).resize((W, H), Image.Resampling.BILINEAR))


def prepare(scenes, heads, dest):
    dest.mkdir()
    rows = []
    maps = {key: np.load(heads/f'{key}.oof.npy', allow_pickle=False) for key in MODES[2:]}
    for i, group in enumerate(json.loads((scenes/'scenes.json').read_text())['groups']):
        truth = np.load(scenes/f'{i}.features.npz', allow_pickle=False)['target']
        for mode in MODES:
            target = len(rows)
            shutil.copyfile(scenes/f'{i}.rgba16', dest/f'{target}.rgba16')
            rgba = np.ones((H, W, 4), dtype='<f2')
            if mode != 'neutral':
                rgba[..., 2] = weights(truth if mode=='teacher' else maps[mode][i])
            if not np.isfinite(rgba).all() or rgba.min()<1 or rgba.max()>1.241:
                raise ValueError('unsafe test mask')
            rgba.tofile(dest/f'{target}.mask16')
            rows.append([i, group, mode])
    (dest/'order.json').write_text(json.dumps(rows), 'utf8')


def evaluate(scenes, dest):
    results, neutral_error = [], []
    rows = json.loads((dest/'order.json').read_text())
    for j, (i, group, method) in enumerate(rows):
        if method != 'neutral':
            continue
        controls = {}
        images = {}
        for k, mode in enumerate(MODES):
            if rows[j+k] != [i, group, mode]:
                raise ValueError('bad order')
            controls[mode] = np.fromfile(dest/f'{j+k}.mask16', '<f2').reshape(H, W, 4)[..., 2].astype('f')
            images[mode] = rgb(dest/f'{j+k}.masked.rgb16')
            if not np.array_equal(rgb(dest/f'{j+k}.nr.rgb16'), rgb(dest/f'{j}.nr.rgb16')):
                raise ValueError(f'inconsistent control run {i} {mode}')
        # Masked vs unmasked is a different runtime path. Bound this difference
        # independently to 1/100 of one 8-bit step. Compare like-for-like below.
        drift = float(np.max(np.abs(images['neutral']-rgb(dest/f'{j}.nr.rgb16')))*255)
        neutral_error.append(drift)
        if not drift < .01:
            raise ValueError(f'neutral mask drift {i}: {drift}')
        truth = np.load(scenes/f'{i}.features.npz', allow_pickle=False)['target']
        protect = (truth[..., 1]+truth[..., 4] > .8).repeat(8, 0).repeat(8, 1)
        for mode in MODES:
            diff = np.abs(images[mode]-images['teacher'])
            deviation = np.abs(images[mode]-images['neutral']).mean(-1)
            results.append(dict(i=i, group=group, mode=mode,
                                mask=float(np.mean(abs(controls[mode]-controls['teacher']))),
                                mae255=float(diff.mean()*255), delta255=float(deviation.mean()*255),
                                protected=int(protect.sum()), leak_sum=float(deviation[protect].sum()*255)))
    summary = {}
    for mode in MODES:
        m = [r for r in results if r['mode']==mode]
        agg = {k: float(np.mean([r[k] for r in m])) for k in ('mask', 'mae255', 'delta255')}
        agg['protected_delta255'] = sum(x['leak_sum'] for x in m)/max(1, sum(x['protected'] for x in m))
        summary[mode] = agg
        print(mode, {k: round(v, 5) for k, v in agg.items()})
    print('neutral max drift in 8-bit units', max(neutral_error))
    (dest/'scores.json').write_text(json.dumps(dict(summary=summary, items=results, neutral_max255=neutral_error), indent=2, allow_nan=False), 'utf8')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('scenes', type=Path)
    p.add_argument('heads', type=Path)
    p.add_argument('dest', type=Path)
    p.add_argument('--score', action='store_true')
    a = p.parse_args()
    if a.score:
        evaluate(a.scenes, a.dest)
    else:
        prepare(a.scenes, a.heads, a.dest)
