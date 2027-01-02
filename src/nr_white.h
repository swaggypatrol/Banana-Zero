#pragma once

#include "nr_shared.h"

namespace NrWhite
{
// Sample the full scene before manual grading and range correction. In
// particular outWidth/outHeight carry the second-pass mix and must survive.
inline NrConstants RangeProbe(NrConstants c)
{
    c.mode = NR_MODE_RANGE_SAMPLE;
    c.flags &= ~(NR_FLAG_GRADE | NR_FLAG_BANDS | NR_FLAG_SHOW_SKY);
    c.reserved &= ~(NR_SHARE_SCENE | NR_MATCH_RANGE | NR_LOCAL_HDR);
    c.splitX = c.badgeSize = 0;
    return c;
}

} // namespace NrWhite
