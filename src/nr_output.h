#pragma once

#include "nr_shared.h"
#include "settings.h"
#include <dxgiformat.h>

// Effective values for one frame. Never write these overrides into the saved slider positions.
inline void NrSetOutput(NrConstants& c, const Settings& s, DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN)
{
    c.flags &= ~(NR_FLAG_UNRESTRICTED | NR_FLAG_GAME_LIGHT | NR_FLAG_NR_SKY | NR_FLAG_HIGHLIGHT_TEST |
                 NR_FLAG_TEST_U8 | NR_FLAG_TEST_R11 | NR_FLAG_GRADE | NR_FLAG_BANDS | NR_FLAG_CAST);
    c.flags |= NR_FLAG_PURE | NR_FLAG_PROTECT;
    // 0% bypasses the curve, 50% reproduces the original Pure NR+ exactly. Keep a finite,
    // positive slope at 100% so adjusting the upper end never installs a hard clip.
    c.highlightCompression = s.highlightProtection / std::fmax(1.0f, 100.0f - s.highlightProtection);
    c.nrContrast = 0.0f;
    c.lightCols = c.lightRows = 0;
    if (s.adaptive && s.detailStrength > 0.0f)
    {
        if (s.nrSky)
            c.flags |= NR_FLAG_NR_SKY;
        const unsigned cols = c.width / 64, rows = c.height / 64;
        c.lightCols = cols > NR_LIGHT_MAX_COLS ? NR_LIGHT_MAX_COLS : cols ? cols : 1;
        c.lightRows = rows > NR_LIGHT_MAX_ROWS ? NR_LIGHT_MAX_ROWS : rows ? rows : 1;
    }
    if (s.highlightTest && s.enabled && s.detailStrength > 0.0f)
    {
        c.flags |= NR_FLAG_HIGHLIGHT_TEST;
        if (view == DXGI_FORMAT_R8G8B8A8_UNORM || view == DXGI_FORMAT_B8G8R8A8_UNORM)
            c.flags |= NR_FLAG_TEST_U8;
        if (view == DXGI_FORMAT_R11G11B10_FLOAT)
            c.flags |= NR_FLAG_TEST_R11;
    }
    c.detail = s.detailStrength != 0.0f ? 1.0f : 0.0f;
    c.colour = 1.0f;
    c.maxGain = s.maxGainEV; // retained for comparisons in the statistics
    c.peak = std::exp2(s.highlightColour);
    c.castColour = 0.0f;
    NrSetColour(c, s.grade);
}
