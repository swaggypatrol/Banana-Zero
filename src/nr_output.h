#pragma once

#include "nr_shared.h"
#include "settings.h"

// Effective values for one frame. Never write these overrides into the saved slider positions.
inline void NrSetOutput(NrConstants& c, const Settings& s)
{
    c.flags &= ~(NR_FLAG_UNRESTRICTED | NR_FLAG_GAME_LIGHT | NR_FLAG_NR_SKY |
                 NR_FLAG_GRADE | NR_FLAG_BANDS | NR_FLAG_CAST);
    c.flags |= NR_FLAG_PURE | NR_FLAG_PROTECT;
    c.highlightCompression = NrHighlightCompression(s.highlightProtection);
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
    c.detail = s.detailStrength != 0.0f ? 1.0f : 0.0f;
    c.colour = 1.0f;
    c.maxGain = s.maxGainEV; // retained for comparisons in the statistics
    c.peak = std::exp2(s.highlightColour);
    c.castColour = 0.0f;
    NrSetColour(c, s.grade);
}
