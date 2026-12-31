"""Parameter-matched nonlinear RGB+NR control with the same scene splits.
Run on CPU so this comparison can coexist with other GPU work.
"""
import argparse
import json
from pathlib import Path
import numpy as np
import torch
from torch import nn
from distill import context, report, select, probe


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('scenes', type=Path)
    p.add_argument('heads', type=Path)
    p.add_argument('--domains', type=Path, help='JSON map of each composition to a game for a CPU transfer test')
    args = p.parse_args()
    torch.set_num_threads(1)
    meta = json.loads((args.heads/'metrics.json').read_text())
    ids = np.array(meta['groups'])
    rows, signals = [], []
    if args.domains:
        mapping = json.loads(args.domains.read_text('utf-8-sig'))
        ids = np.array([mapping[group] for group in ids])
        if not all(ids) or len(set(ids)) < 2:
            raise ValueError('Expected at least two games')
    targets = []
    for i in range(len(ids)):
        with np.load(args.scenes/f'{i}.features.npz', allow_pickle=False) as inputs:
            rows.append(np.dstack([inputs['color'], inputs['output']]))
            targets.append(inputs['target'])
            if args.domains:
                signals.append(inputs['signals'])
    x = context(torch.from_numpy(np.stack(rows)))
    target = torch.from_numpy(np.stack(targets))
    pred = torch.zeros_like(target)
    for group in dict.fromkeys(ids):
        tr = np.where(ids != group)[0].tolist()
        te = np.where(ids == group)[0].tolist()
        z, y = select(x, tr), select(target, tr)
        std, mean = torch.std_mean(z, 0)
        std.clamp_(min=.002)
        z = ((z-mean)/std).clamp(-5, 5)
        torch.manual_seed(1029)
        net = nn.Sequential(nn.Linear(36, 103), nn.SiLU(), nn.Linear(103, 5))
        opt = torch.optim.AdamW(net.parameters(), lr=.006, weight_decay=.05)
        generator = torch.Generator().manual_seed(1029)
        for i in range(meta['steps']):
            batch = torch.randint(len(z), (3072,), generator=generator)
            loss = -(y[batch]*net(z[batch]).log_softmax(-1)).sum(-1).mean()
            if i == meta['steps']*3//4:
                opt.param_groups[0]['lr'] *= .2
            opt.zero_grad(set_to_none=True)
            loss.backward()
            opt.step()
        with torch.no_grad():
            pred[te] = net(((x[te]-mean)/std).clamp(-5, 5)).softmax(-1)
    m = report(pred.numpy(), target.numpy())
    m['params'] = sum(p.numel() for p in net.parameters())
    m['by_group'] = {g: report(pred.numpy()[ids == g], target.numpy()[ids == g]) for g in dict.fromkeys(ids)}
    if args.domains:
        x = context(torch.from_numpy(np.stack(signals)))
        output, _, _ = probe(x, target, ids, 'cpu', meta['steps'])
        workspace = report(output, target.numpy())
        workspace['by_group'] = {g: report(output[ids == g], target.numpy()[ids == g]) for g in dict.fromkeys(ids)}
        transfer = dict(mlp=m, workspace=workspace, domains=ids.tolist())
        (args.heads/'transfer.json').write_text(json.dumps(transfer, indent=2, allow_nan=False), 'utf8')
        for g in dict.fromkeys(ids):
            print('Excluded', g, 'mIoU MLP / HT', m['by_group'][g]['miou'], workspace['by_group'][g]['miou'])
        return
    np.save(args.heads/'mlp.oof.npy', pred.numpy(), allow_pickle=False)
    (args.heads/'mlp.json').write_text(json.dumps(m, indent=2, allow_nan=False), 'utf8')
    print('MLP', m['params'], 'miou', m['miou'], 'agreement', m['agreement'], 'IoU', m['iou'])


if __name__ == '__main__':
    main()
