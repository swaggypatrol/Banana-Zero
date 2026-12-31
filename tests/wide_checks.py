"""Analytic wide-colour strips in late_test.inl, away from the HUD."""
import numpy as np


def check_wide(before, after, scrgb):
    def linear(data):
        rgb = data[..., :3].astype('f8')
        if scrgb:
            return rgb
        t = rgb ** (32 / 2523)
        pq = 125 * (np.maximum(t - 3424/4096, 0) / (2413/128 - (2392/128)*t)) ** (16384/2610)
        return pq @ np.array([[1.660491, -.587641, -.072850], [-.12455, 1.1329, -.00835],
                             [-.018151, -.100579, 1.118730]]).T

    for x in (704, 960):
        region = np.s_[2:30, x+2:x+254]
        a, b = linear(before[region]), linear(after[region])
        assert np.all(a.min(2) < -.025*a.max(2))
        changed = np.any(a != b, axis=2).mean()
        ratio = b.max(2)/a.max(2)
        error = np.abs(b/ratio[..., None] - a).max()
        assert changed > .1, (x, 'no detail response', changed)
        assert ratio.min() > .73 and ratio.max() < 1.27, (x, ratio.min(), ratio.max())
        # 10-bit PQ quantizes the three primaries independently.
        assert error < (.002 if scrgb else .008), (x, 'hue drift', error)
