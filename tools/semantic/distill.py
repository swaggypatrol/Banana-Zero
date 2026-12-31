"""Distill a small semantic readout on frozen NR observations.
One entire composition is held out at a time. Images of the same view must
share a group. Scores measure teacher agreement, never ground-truth quality.
"""
import argparse
import json
import time
from pathlib import Path
import numpy as np
import torch
import torch.nn.functional as F
from safetensors.torch import save_file


def context(t):
    return torch.cat([t]+[F.avg_pool2d(t.permute(0, 3, 1, 2).contiguous(), k, stride=1,
                      padding=k//2, count_include_pad=False).permute(0, 2, 3, 1)
                         for k in (3, 9)], -1)


def data(path, groups, device):
    keys = ('color', 'output', 'responses', 'signals', 'target')
    items = {k: [] for k in keys}
    for i in range(len(groups)):
        with np.load(path/f'{i}.features.npz', allow_pickle=False) as pack:
            for k in keys:
                items[k].append(pack[k])
    color, out, response, signals, target = [torch.from_numpy(np.stack(items[k])).to(device) for k in keys]
    if not all(torch.isfinite(t).all() for t in (color, out, response, signals, target)):
        raise ValueError('Nonfinite data')
    return context(color), context(out), context(response), context(signals), target


def report(pred, label):
    n = pred.shape[-1]
    top = pred.argmax(-1)
    true = label.argmax(-1)
    mat = np.bincount((true*n+top).ravel(), minlength=n*n).reshape(n, n)
    correct = mat.diagonal()
    iou = correct/np.maximum(mat.sum(0)+mat.sum(1)-correct, 1)
    return dict(agreement=float((top == true).mean()), miou=float(iou.mean()), iou=iou.tolist(),
                ce=float(-(label*np.log(np.maximum(pred, 1.e-9))).sum(-1).mean()),
                confidence=float(pred.max(-1).mean()))


def select(t, idx):
    return t[idx].reshape(-1, t.shape[-1])


def fit(train, label, steps, device, rank=0, base=None):
    # Fixed protocol across the spatial groups. No validation feedback.
    g = torch.Generator(device=device).manual_seed(1029)
    n, d = train.shape
    classes = label.shape[-1]
    if rank:
        # Optional low-rank update to our own frozen linear probe only.
        a = (torch.randn((d, rank), generator=g, device=device)/d**.5).requires_grad_()
        b = torch.zeros((rank, classes), device=device, requires_grad=True)
        params = [a, b]
        w, bias = base
    else:
        w = torch.zeros((d, classes), device=device, requires_grad=True)
        bias = torch.zeros(classes, device=device, requires_grad=True)
        params = [w, bias]
    opt = torch.optim.AdamW(params, lr=(.008 if rank else .022)*(48/max(48, d))**.5,
                            weight_decay=.05, fused=device == 'cuda')
    for i in range(steps):
        ids = torch.randint(n, (3072,), device=device, generator=g)
        x = train[ids]
        logits = x @ w + bias
        if rank:
            logits = logits + (x @ a) @ b
        loss = -(label[ids]*logits.log_softmax(-1)).sum(-1).mean()
        if i == steps*3//4:
            opt.param_groups[0]['lr'] *= .2
        opt.zero_grad(set_to_none=True)
        loss.backward()
        opt.step()
    if rank:
        return (w + a.detach() @ b.detach(), bias), (a.detach(), b.detach())
    return (w.detach(), bias.detach()), None


def probe(x, target, groups, device, steps, rank=0, export=None, shift=False):
    y = torch.zeros_like(target)
    adapted = torch.zeros_like(target) if rank else None
    shifted = torch.zeros_like(target) if shift else None
    ids = np.array(groups)
    for k in list(dict.fromkeys(groups)) + ([None] if export else []):
        tr = np.where(ids != k)[0].tolist() if k else list(range(len(groups)))
        test = np.where(ids == k)[0].tolist() if k else []
        tx = select(x, tr)
        ty = select(target, tr)
        std, mean = torch.std_mean(tx, 0)
        std.clamp_(min=.002)
        tx.sub_(mean).div_(std).clamp_(-5, 5)
        base, _ = fit(tx, ty, steps, device)
        if rank:
            delta, ab = fit(tx, ty, steps//2, device, rank=rank, base=base)
        if test:
            vx = ((x[test]-mean)/std).clamp_(-5, 5)
            run = lambda feat, state: (feat @ state[0] + state[1]).softmax(-1)
            y[test] = run(vx, base)
            if rank:
                adapted[test] = run(vx, delta)
            if shift:
                # Spatial mismatch control, retain this frame's feature statistics.
                shifted[test] = run(torch.roll(vx, (25, 49), (1, 2)), base)
        else:
            weights = dict(mean=mean, std=std, weight=base[0], bias=base[1])
            if rank:
                weights.update(adapter_a=ab[0], adapter_b=ab[1])
            save_file({n: v.cpu().contiguous() for n, v in weights.items()}, str(export),
                      metadata={'format':'bz-lab-ht-1024x576-v1', 'training':'segformer-ade-soft'})
        del tx, ty
    return tuple(p.cpu().numpy() if p is not None else None for p in (y, adapted, shifted))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('scenes', type=Path)
    p.add_argument('out', type=Path)
    p.add_argument('--steps', type=int, default=360)
    args = p.parse_args()
    if args.steps < 20:
        raise ValueError('steps')
    start = time.monotonic()
    torch.manual_seed(371)
    device = 'cuda' if torch.cuda.is_available() else 'cpu'
    torch.set_float32_matmul_precision('high')
    args.out.mkdir()
    meta = json.loads((args.scenes/'scenes.json').read_text())
    groups = meta['groups']
    if len(set(groups)) < 3 or not all(groups):
        raise ValueError('At least three distinct scene groups required')
    c, post, resp, signals, target = data(args.scenes, groups, device)
    truth = target.cpu().numpy()
    result = dict(groups=groups, labels=meta['labels'], steps=args.steps, runs={})
    def record(name, pred):
        if not np.isfinite(pred).all():
            raise ValueError(name)
        metrics = report(pred, truth)
        metrics['by_group'] = {g: report(pred[np.array(groups)==g], truth[np.array(groups)==g])
                               for g in dict.fromkeys(groups)}
        result['runs'][name] = metrics
        np.save(args.out/(name+'.oof.npy'), pred, allow_pickle=False)
        print('%-16s mIoU %.4f  agreement %.4f  CE %.4f' %
              (name, metrics['miou'], metrics['agreement'], metrics['ce']), np.round(metrics['iou'], 3))
    for name, pack in [('input', [c]), ('display', [c, post]), ('sweeps', [c, post, resp]),
                       ('workspace', [signals]), ('combined', [c, post, signals])]:
        x = pack[0] if len(pack) == 1 else torch.cat(pack, -1)
        print(name, 'features', x.shape[-1])
        out, delta, shift = probe(x, target, groups, device, args.steps,
                                  rank=2 if name=='workspace' else 0, shift=name=='workspace',
                                  export=args.out/'readout.safetensors' if name=='workspace' else None)
        record(name, out)
        if delta is not None:
            record('rank2', delta)
            record('shifted', shift)
        del x
    if device == 'cuda':
        result['peak_mib'] = torch.cuda.max_memory_allocated()/2**20
        print('peak allocated MiB', round(result['peak_mib'], 1))
    result['seconds'] = time.monotonic()-start
    print('total seconds', round(result['seconds'], 2))
    (args.out/'metrics.json').write_text(json.dumps(result, indent=2, allow_nan=False), 'utf8')


if __name__ == '__main__':
    main()
