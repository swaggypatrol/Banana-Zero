"""Regression coverage for the runtime statistics emitted by LogSample."""
from pathlib import Path
import runpy
import tempfile
import unittest


load = runpy.run_path(str(Path(__file__).resolve().parents[1] / "tools" / "bzstats.py"))["load"]

HIST = (
    "; largest channel / W in EV: p1 black, p10 -6.00, p50 -2.00, p90 -0.25, "
    "p99 +1.50, p99.9 +2.00, max +2.00 (value 8); luminance / W: p50 -2.50, p99 +1.25"
)
HDR = ("stats: frame 42, RR 1920x1080, linear HDR: W 2 (WhiteSource exposure, "
       "pre-exposure 1, exposure 0.5, WhiteEV +0.00)") + HIST
SHOULDER = "; Shoulder 0.70: in it 5.00%, compressed >3 EV 0.25%"
COUNTS = "; 0 in 8 bits 1.50%, black 1.10%, negative 0.10%, not finite 2"
SAMPLE = COUNTS + (
    "; Pure NR+ (exposure stability adaptive + depth + motion, proxy gain for reference only)"
    "; regions (valid, tracked, active) 120, 90, 40, peak 0.1500 EV, layers 130/95/45, multi 10"
    "; sky NR 25.00%, correction EV (dim, bright) -0.0500, +0.0300 (200 samples), "
    "sky mean abs step EV/frame (input, NR gain) 0.0010, 0.0020"
    "; model change x DetailStrength 1.00 in EV: p1 -0.30, p50 +0.01, p99 +0.33, "
    "beyond MaxGainEV 1.00: 0.10% / 0.20%, colour changed 80.00%; settings #23"
)


class StatsTest(unittest.TestCase):
    def test_runtime_formats(self):
        lines = [
            HDR + " [auto HDR input]" + SHOULDER + SAMPLE,
            HDR + SHOULDER + SAMPLE,
            "stats: frame 43, SR 1280x720, tonemapped" + HIST + COUNTS +
            "; the model did not deliver this frame; settings #24",
        ]
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "dlssnr.log"
            path.write_text("\n".join(lines), encoding="utf-8")
            current, legacy, sdr = load(path)
        self.assertEqual(current, legacy)
        for key, expected in {
            "W": 2, "lum99": 1.25, "shoulder": 0.70, "inShoulder": 5, "heavy": 0.25,
            "nonfinite": 2, "activeRegions": 40, "activeLayers": 45, "multiCells": 10,
            "skyDim": -0.05, "skyBright": 0.03, "skyInputStep": 0.001, "skyGainStep": 0.002,
            "gain50": 0.01, "high": 0.20, "colour": 80, "generation": 23,
        }.items():
            self.assertEqual(current[key], expected, key)
        self.assertFalse(sdr["linear"])
        self.assertEqual(sdr["generation"], 24)
        for key in ("W", "shoulder", "gain50", "skyDim", "skyGainStep"):
            self.assertIsNone(sdr[key], key)


if __name__ == "__main__":
    unittest.main()
