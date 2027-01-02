"""Benchmark the two model passes on a fixed cached River frame.

Use a BZ_PAIR_BENCH build of dxgi.dll and nrhost.exe.
For example, from the repository root:

    python tools/river/pair_bench.py SCENE.riv OUT --runtime PATH --widths 3840:2560 2560:3840

The default sweep includes all four orders and reduces either or both
axes of the pair to 2/3 resolution. The first digit is the first model.
1 = HT, 2 = CC Small FP8. "own" compares to the same order at full size,
"ht" to full HT twice. RGB and gradient MAE use 8-bit code equivalents
on River's fixed display curve. Both measure deviation, not preference.
Only a static replay is tested. Report medians of individual GPU intervals
after warmup. Use independent repeats for close calls.
"""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import tempfile

import numpy as np

import river


def file_hash(path):
    sha = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            sha.update(chunk)
    return sha.hexdigest()


def grids(w, h, widths):
    """Keep the aspect close to the output, rounding scaled sides to 8."""
    def size(width):
        if width == w:
            return w, h
        if width % 8 or not w / 2 <= width < w:
            raise ValueError(f"Bad model width {width} for {w}x{h}")
        return width, round(width * h / w / 8) * 8

    small = round(w * 2 / 3 / 8) * 8
    tests = widths or [f"{w}:{small}", f"{small}:{w}", f"{small}:{small}"]
    pairs = [(size(w), size(w))]
    for pair in tests:
        left, right = pair.split(":")
        p = size(int(left)), size(int(right))
        if p not in pairs:
            pairs.append(p)
    return pairs


def metrics(candidate, reference):
    if candidate is reference:
        return (0.0, 0.0)
    diff = candidate - reference
    rgb = np.mean(np.abs(diff))
    # The gradient of the residual compares signed edge strength and position.
    y = diff @ np.array([.2126, .7152, .0722], dtype=np.float32)
    edge = .5 * sum(np.abs(np.diff(y, axis=axis)).mean() for axis in (0, 1))
    return float(255 * rgb), float(255 * edge)


def timing(log, order, first, second):
    token = f"p1={order[0]}@{first[0]}x{first[1]} p2={order[1]}@{second[0]}x{second[1]}"
    if "NR pair: " + token not in log:
        raise RuntimeError(f"Pair not confirmed: {token}. Check BZ_PAIR_BENCH and logs.")
    if (f"preset request {order[0]}, resolved {order[0]}" not in log or
            not re.search(rf"Pass2: created independent history \d+x\d+ preset={order[1]}\b", log) or
            not re.search(rf"Pass2: delivered=\d+ .* model={second[0]}x{second[1]}\b", log)):
        raise RuntimeError(f"Model or second pass grid mismatch for {token}")
    count = re.search(r"Pass2 totals: (\d+) successful evaluations, errors=0", log)
    if not count or int(count[1]) < 16 or "Pass2: evaluation failed" in log:
        raise RuntimeError("Incomplete second pass")
    samples = np.array(re.findall(
        r"NR pair timing: total=([\d.]+)(?:\s*ms)? first=([\d.]+)", log), dtype=float)
    if len(samples) < 3 or not np.isfinite(samples).all() or np.any(samples <= 0):
        raise RuntimeError(f"Missing valid GPU samples for {token}")
    if np.any(samples[:, 1] >= samples[:, 0]):
        raise RuntimeError("First model duration exceeds combined time")
    total, model = np.median(samples, axis=0)
    return dict(total_ms=total, first_ms=model, total_mad_ms=np.median(abs(samples[:, 0] - total)),
                readings=len(samples))


def capture(o, work, env, name, order, first, second, w, h):
    with tempfile.TemporaryDirectory(dir=work) as folder:
        frame = o.frames - 1
        args = [work / "nrhost.exe", "--snippets", work, "--out", folder,
                "--river", "--frames", str(o.frames), "--capture", str(frame)]
        for setting in ("LateNR=auto", "MatchRange=1", "ExposureStability=adaptive", "NRSky=1",
                        "NRBudgetMs=0", "NRBudgetAuto=0", "SecondPass=1", "PassDetail=1",
                        f"PassLight={o.light}", f"Preset={order[0]}"):
            args.extend(("--set", setting))
        request = ",".join(map(str, (*order, *first, *second)))
        text = river.run(args + [o.scene], work, 120, dict(env, BZ_PAIR=request))
        log = (work / "dlssnr.log").read_text(encoding="utf8", errors="replace")
        (o.out / f"{name}.log").write_text(text + "\n" + log, encoding="utf8")
        if not re.search(r"\b0 evaluations failed", text) or not re.search(
                r"\bNR [1-9]\d* frames, .*?\b0 failed; off:", log):
            why = [s.strip() for s in log.splitlines() if "the bridge is build" in s or "NR off for" in s]
            raise RuntimeError(f"NR failed on {name}, check {o.out / (name + '.log')}: {why}")
        data = timing(log, order, first, second)
        source, result = [river.pfm(Path(folder) / f"{frame:04d}.{suffix}.pfm", w, h)
                          for suffix in ("dlss", "nr")]
        if not np.isfinite(result).all() or not np.isfinite(source).all() or np.array_equal(source, result):
            raise RuntimeError(f"Invalid or unchanged output on {name}")
        return data, hashlib.sha256(source[::-1]).hexdigest(), river.display(result)


def benchmark(o, work):
    header = np.fromfile(o.scene, "<u4", count=3)
    if len(header) != 3 or header[0] != 0x32564952:
        raise ValueError("Expected a River RIV2 frame")
    w, h = map(int, header[1:])
    cases = grids(w, h, o.widths)
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("BZ_")}
    (work / "profile").mkdir()
    env["LOCALAPPDATA"] = str(work / "profile")
    files = {}
    binaries = ["dxgi.dll", "nrhost.exe", "nvngx_dlss.dll", "nvngx_dlssnr.dll"]
    if o.legacy_bridge:
        binaries.append("banana.nvngx.dll")
    for f in binaries:
        path = o.runtime / f
        if not path.exists() and f.startswith("nvngx"):
            path = river.WORK / "runtime" / f
        shutil.copyfile(path, work / f)
        files[f] = file_hash(work / f)
    cfg = dict(vars(o), runtime_hashes=files, scene_hash=file_hash(o.scene))
    (o.out / "run.json").write_text(json.dumps(cfg, default=str, indent=2), encoding="utf8")
    reference_hash = None
    ht = None
    own = {}
    rows = None
    with (o.out / "results.csv").open("x", newline="", encoding="utf8") as out:
        orders = list(dict.fromkeys(["11", *o.orders]))
        for repeat in range(o.repeats):
            plan = [(order, first, second) for first, second in cases for order in orders
                    if order in o.orders or first == second == (w, h)]
            for order, first, second in (reversed(plan) if repeat % 2 else plan):
                name = f"{repeat}-{order}-{first[0]}-{second[0]}"
                perf, fingerprint, image = capture(o, work, env, name, order, first, second, w, h)
                if reference_hash is None:
                    reference_hash = fingerprint
                    ht = image
                if fingerprint != reference_hash:
                    raise RuntimeError(f"DLAA reference changed across runs at {name}")
                if order not in own:
                    own[order] = image
                rgb, edge = metrics(image, own[order])
                ht_rgb, ht_edge = (rgb, edge) if order == "11" else metrics(image, ht)
                result = dict(trial=repeat, order=order, w1=first[0], h1=first[1],
                              w2=second[0], h2=second[1], **perf, own_rgb=rgb,
                              own_edge=edge, ht_rgb=ht_rgb, ht_edge=ht_edge, dlaa_sha256=fingerprint)
                if rows is None:
                    rows = csv.DictWriter(out, fieldnames=list(result))
                    rows.writeheader()
                rows.writerow(result)
                out.flush()
                print(f"{name} {perf['total_ms']:.3f} ms, RGB/edge vs own {rgb:.3f}/{edge:.3f}, "
                      f"vs HT {ht_rgb:.3f}/{ht_edge:.3f}", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("scene", type=Path)
    p.add_argument("out", type=Path, help="new directory for measurements and logs")
    p.add_argument("--runtime", type=Path, required=True, help="directory of the test binaries")
    p.add_argument("--legacy-bridge", action="store_true",
                   help="stage a matching banana.nvngx.dll only for an older two-DLL baseline")
    p.add_argument("--orders", choices=["11", "12", "21", "22"], nargs="+", default=["11", "12", "21", "22"])
    p.add_argument("--widths", nargs="+", help="pass widths W1:W2, full-size controls are automatic")
    p.add_argument("--light", type=float, default=0.0)
    p.add_argument("--frames", type=int, default=48)
    p.add_argument("--repeats", type=int, default=1)
    o = p.parse_args()
    if not 0 <= o.light <= 1 or o.frames < 32 or o.repeats < 1:
        p.error("Use light in [0, 1], at least 32 frames and at least one repeat")
    o.scene = o.scene.resolve(strict=True)
    o.runtime = o.runtime.resolve(strict=True)
    o.out = o.out.resolve()
    o.out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(dir=o.out, ignore_cleanup_errors=True) as tmp:
        benchmark(o, Path(tmp))


if __name__ == "__main__":
    main()
