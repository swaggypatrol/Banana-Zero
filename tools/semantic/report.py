"""Build a private offline viewer from measured held-out data. No network I/O."""
import argparse
import base64
import json
import re
from pathlib import Path
import numpy as np
from PIL import Image
from control import MODES, weights
from layout import rgb


def read(path):
    return json.loads(path.read_text('utf-8-sig'))


def pack(p):
    return base64.b64encode(p.argmax(-1).astype('u1').tobytes()).decode('ascii')


def write_png(path, image):
    # Serialize measured float16 RGB for display. No local tone or detail processing.
    Image.fromarray(np.rint(np.clip(image, 0, 1)*255).astype('u1')).save(path, compress_level=2)


def build(root):
    heads, scenes, feedback = (root/name for name in ('heads', 'scenes', 'feedback'))
    metrics = read(heads/'metrics.json')
    results = metrics['runs']
    results['mlp'] = read(heads/'mlp.json')
    groups = metrics['groups']
    transfer = read(heads/'transfer.json')
    parity = read(root/'gpu2/parity.json')
    scores = read(feedback/'scores.json')
    order = read(feedback/'order.json')
    times = re.findall(r'Lab GPU (\d+) readout_ms=([0-9.]+)', (root/'gpu2-probe.txt').read_text('utf8', errors='replace'))
    if [int(i) for i, _ in times] != list(range(len(groups))) or len(parity) != len(groups):
        raise ValueError('incomplete GPU verification')
    maps = {k: np.load(heads/f'{k}.oof.npy', allow_pickle=False) for k in ('workspace', 'mlp', 'rank2', 'display')}
    files = root/'report-media'
    files.mkdir(exist_ok=True)
    frames, mlp_mask = [], []
    for i, group in enumerate(groups):
        with np.load(scenes/f'{i}.features.npz', allow_pickle=False) as a:
            y = a['target']
        data = {k: pack(p[i]) for k, p in maps.items()}
        data['teacher'] = pack(y)
        # The matched MLP was measured only on masks, outside the 6-mode NR run.
        blue = weights(maps['mlp'][i]).astype('<f2').astype('f')
        ref = weights(y).astype('<f2').astype('f')
        mlp_mask.append(float(abs(blue-ref).mean()))
        for k in ('neutral', 'workspace'):
            j = order.index([i, group, k])
            source = rgb(feedback/f'{j}.masked.rgb16')
            write_png(files/f'{i}-{k}.png', source)
        frames.append(dict(group=group, game=transfer['domains'][i], maps=data))
    summary = dict(frames=frames, runs=results, transfer=transfer, scores=scores['summary'],
                   mlp_mask=np.mean(mlp_mask), timings=[float(t) for _, t in times],
                   exact=np.mean([s['exact'] for s in parity]), peak_mib=metrics.get('peak_mib'))
    doc = Path(__file__).with_suffix('.html').read_text('utf8')
    payload = json.dumps(summary, separators=(',', ':'), allow_nan=False).replace('<', r'\u003c')
    out = root/'report.html'
    out.write_text(doc.replace('/*RESULTS*/null', payload), 'utf8')
    print(out, 'frames', len(frames), 'MLP mask error', summary['mlp_mask'],
          'readout median ms', np.median(summary['timings']), 'exact', summary['exact'])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path)
    build(parser.parse_args().root)
