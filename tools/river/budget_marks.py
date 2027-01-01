"""Recompute the 310.9.16 budget detents offline. No inference in the UI."""
import csv
from math import isfinite
from pathlib import Path
from statistics import median

HERE = Path(__file__).parent
CASES = {(scene, model) for scene in ("base", "mat", "alpine", "dusk", "dual")
         for model in ("ht", "fp")}
REVERSE = {("reverse", "ht"), ("reverse", "fp")}
RATIOS = (0.5, 0.6, 0.625, 2/3, 0.75, 0.8, 5/6, 0.875)


def margin(values):
    """Smaller is better. A tie with either neighbor is a loss."""
    left, center, right = map(float, values)
    if not all(isfinite(v) and v > 0 for v in (left, center, right)):
        raise ValueError("Missing or invalid measurement")
    return 1 - center / min(left, right)


def classify(samples):
    if samples.keys() != CASES | REVERSE:
        return None
    if all(rgb > 0 and edge > 0 for rgb, edge, _ in samples.values()):
        return "Fidelity"
    if (all(gpu > 0 for _, _, gpu in samples.values())
            and median(samples[k][2] for k in CASES) >= .005):
        return "Speed"
    return None


def pair(text):
    w, h = map(int, text.split("x"))
    return w, h


def read_probes(path):
    groups = {}
    with path.open(newline="") as f:
        for row in csv.DictReader(f):
            output = pair(row["output"])
            sizes = tuple(pair(row[k]) for k in ("left", "center", "right"))
            if not any(sizes == tuple(tuple(int(side*(r+d)/8 + .5)*8 for side in output)
                                      for d in (-.01, 0, .01)) for r in RATIOS):
                raise ValueError(f"Unexpected probe spacing {sizes}")
            samples = groups.setdefault((output, sizes[1]), {})
            key = row["scene"], row["model"]
            if key in samples or key not in CASES | REVERSE:
                raise ValueError(f"Duplicate or unknown case {key} for {sizes[1]}")
            samples[key] = tuple(margin(row[f"{k}_{s}"] for s in "lcr") for k in ("rgb","edge","gpu"))
    return groups


def repairs(path):
    # Each row is a comparison with the same native NR reference. Require
    # improvement in both paths and reject even a single negative RGB result.
    trials = {}
    with path.open(newline="") as f:
        for row in csv.DictReader(f):
            raw, alt = pair(row["input"]), pair(row["candidate"])
            if (not all(0 <= a-b <= 16 for a,b in zip(raw,alt)) or raw == alt
                    or any(n < 64 or n % 8 for n in (*raw,*alt))):
                continue
            preset = {"ht": 1, "fp": 2}[row["model"]]
            errors = [float(row[k]) for k in ("rgb", "new_rgb", "edge", "new_edge")]
            if not all(isfinite(v) and v > 0 for v in errors):
                raise ValueError("Invalid pair errors")
            rgb, new_rgb, edge, new_edge = errors
            trials.setdefault((raw, preset, alt), []).append(
                (row["path"], 1-new_rgb/rgb, 1-new_edge/edge))

    choices = {}
    for (raw, preset, alt), runs in trials.items():
        paths, gains, edges = zip(*runs)
        if (set(paths) == {"sdr", "hdr2"} and min(gains) > 0 and
                median(gains) >= .20 and min(edges) >= -.02):
            choices.setdefault((raw, preset), []).append(alt)

    # Never chain substitutions. Prefer the most widely retested option,
    # then the smallest change in aspect and area.
    table = {}
    for (raw, preset), options in choices.items():
        def rank(alt):
            x, y = alt
            return (-len(trials[raw, preset, alt]), abs(x/raw[0]-y/raw[1]), -x*y)
        valid = [alt for alt in options if (alt, preset) not in choices]
        if valid:
            target = (raw, min(valid, key=rank))
            table[target] = table.get(target, 0) | preset
    return ["    {%d,%d,%d,%d,%d}," % (*raw, *alt, mask)
            for (raw, alt), mask in sorted(table.items())]


def main():
    rows = []
    groups = read_probes(HERE / "budget_probes.csv")
    for (output, center), samples in sorted(groups.items()):
        if not CASES <= samples.keys():
            raise ValueError(f"Incomplete survey at {output} / {center}")
        kind = classify(samples)
        if not kind:
            continue
        metric = 0 if kind == "Fidelity" else 2
        gain = median(samples[k][metric] for k in CASES)
        print(f"{output} {center} {kind} 10/10 + 2/2, median vs better neighbor {gain:.2%}")
        rows.append("    {{%d,%d},{%d,%d},Mark::%s}," % (*output, *center, kind))
    fixes = repairs(HERE / "budget_pairs.csv")
    print(f"{len(fixes)} measured size substitutions")
    source = (HERE.parents[1] / "src/nr_budget.h").read_text()
    for key, expected in (("Finding marks", rows), ("Repair repairs", fixes)):
        block = source.split("constexpr " + key + "[] = {\n", 1)[1].split("};", 1)[0]
        if block.splitlines() != expected:
            raise SystemExit("Review " + key + ". Qualified rows follow.\n" + "\n".join(expected))


if __name__ == "__main__":
    main()
