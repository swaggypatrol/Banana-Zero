// Manual controls shared by the menu, the ini and the composite. No per-frame state.
#pragma once

#include <cmath>
#include <initializer_list>
#include <optional>

struct NrGrade
{
    bool enabled = true;
    float hue = 0.0f;    // degrees, positive from red towards green
    float warmth = 0.0f; // red up, blue down in EV
    // Retain the six coefficients of an existing installation as one reference mix.
    // A menu edit never replaces these coefficients with a scaled or rounded copy.
    float tint = 0.0f;   // red and blue together relative to green in EV
    float vibrance = 0.0f;
    float foliage = 0.0f;
    float firelight = 0.0f;
    float waterSky = 0.0f;
    float stone = 0.0f;

    // An absent Colour uses the exact original mix, including in old INIs.
    std::optional<float> colour;

    float Reference() const
    {
        // Express the largest adjustment as a signed fraction of its own range.
        float level = vibrance;
        for (float v : { foliage, firelight, waterSky, stone, tint * 4.0f })
            if (std::fabs(v) > std::fabs(level))
                level = v;
        return level;
    }

    float Amount() const { return colour.value_or(Reference()); }

    void SetAmount(float value)
    {
        // Return to the exact saved coefficients at their slider notch.
        if (std::fabs(value - Reference()) <= 1.0e-6f)
            colour.reset();
        else
            colour = value;
    }

    NrGrade Resolved() const
    {
        if (!colour)
            return *this;
        NrGrade out;
        out.enabled = enabled;
        out.hue = hue;
        out.warmth = warmth;
        const float value = *colour;
        if (value == 0.0f)
            return out;
        const float reference = Reference();
        if (reference * value > 0.0f)
        {
            // Preserve relative signs and proportions. Divide first for tiny INI values.
            out.tint = (tint / reference) * value;
            out.vibrance = (vibrance / reference) * value;
            out.foliage = (foliage / reference) * value;
            out.firelight = (firelight / reference) * value;
            out.waterSky = (waterSky / reference) * value;
            out.stone = (stone / reference) * value;
        }
        else
        {
            // Fresh profile or the other side of zero. Avoid inverting cast corrections.
            // Give faded warm lights more help than greens and blues. Neutrals stay neutral.
            out.vibrance = 0.60f * value;
            out.foliage = 0.30f * value;
            out.firelight = 0.60f * value;
            out.waterSky = 0.35f * value;
            out.stone = value > 0.0f ? 0.20f * value : 0.0f;
        }
        return out;
    }

    bool operator==(const NrGrade&) const = default;
};
