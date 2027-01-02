#pragma once

// Values, never borrowed pointers. This describes the same frame for the renderer,
// the menu and the log, including when a requested option cannot be applied.
#include "settings.h"

enum class NrDepth { None, Hardware, Linear, Relative };
enum class NrMotion { Unreadable, Scaled, NoScale, BadScale, UncertainSize, Frozen };
enum class NrFlags { Absent, Creation, Evaluation };
enum class NrRange { AssumedMapped, Flag, ExposureHint, Override };
enum class NrBlock { None, Source, Params, Output, Depth, Motion, Layout, Format, Writable, State, Model };

struct NrInputs
{
    NrFlags flags = NrFlags::Absent;
    NrRange range = NrRange::AssumedMapped;
    NrDepth depth = NrDepth::None;
    NrMotion motion = NrMotion::Unreadable;
    bool inverted = false;
    bool projection = false; // inferred from an unambiguous RR projection
    bool highResDepth = false;
    bool inferredRender = false;
    bool inferredOutput = false;
    bool inferredMotion = false;
    bool lowResMotion = false;
    bool renderScale = false; // display-size vectors, scale in render pixels
    bool jittered = false;
    bool texture = false;
    bool badTexture = false;
    bool preExposure = false; // a usable non-unit value, not Streamline's neutral default
    bool meterFailed = false;
    bool maskFailed = false;
    bool dilateFailed = false;
    bool lightingFailed = false;
    bool previewFailed = false;
    unsigned renderWidth = 0, renderHeight = 0;
    unsigned depthWidth = 0, depthHeight = 0;
    unsigned motionWidth = 0, motionHeight = 0;

    float StepX(float scale) const
    {
        const unsigned width = renderScale ? renderWidth : motionWidth;
        return motion == NrMotion::Scaled && width ? scale / float(width) : 0.0f;
    }
    float StepY(float scale) const
    {
        const unsigned height = renderScale ? renderHeight : motionHeight;
        return motion == NrMotion::Scaled && height ? scale / float(height) : 0.0f;
    }
    bool Sky() const { return depth == NrDepth::Hardware; }
    bool Mask() const { return Sky() && !maskFailed; }
    bool CanDilate() const { return Sky() && motion == NrMotion::Scaled && !dilateFailed; }
    bool GameWhite() const { return texture || preExposure; }
    bool Inferred() const
    {
        return projection || highResDepth || inferredRender || inferredOutput || inferredMotion || renderScale ||
               range == NrRange::ExposureHint || range == NrRange::AssumedMapped;
    }

    // Keep the user's choice intact. A missing texture in Auto uses the scene meter,
    // since pre-exposure alone is not the same as the game's full exposure signal.
    WhiteSource White(WhiteSource requested) const
    {
        if (requested == WhiteSource::Manual)
            return WhiteSource::Manual;
        if ((requested == WhiteSource::Exposure && GameWhite()) || (requested == WhiteSource::Auto && texture))
            return WhiteSource::Exposure;
        if (!meterFailed)
            return WhiteSource::Scene;
        return GameWhite() ? WhiteSource::Exposure : WhiteSource::Manual;
    }
};

inline const char* NrBlockReason(NrBlock block)
{
    switch (block)
    {
    case NrBlock::Source: return "Waiting for a new DLSS frame";
    case NrBlock::Params: return "Missing DLSS parameters";
    case NrBlock::Output: return "Missing DLSS output";
    case NrBlock::Depth: return "Missing depth";
    case NrBlock::Motion: return "Missing motion vectors";
    case NrBlock::Layout: return "Unsupported texture or subrect";
    case NrBlock::Format: return "Unsupported output format";
    case NrBlock::Writable: return "Output cannot be read and written";
    case NrBlock::State: return "Waiting for a usable command list";
    case NrBlock::Model: return "The NR model did not return a frame";
    default: return "";
    }
}

inline const char* NrDepthName(const NrInputs& i)
{
    switch (i.depth)
    {
    case NrDepth::Hardware:
        if (i.projection)
            return i.inverted ? "Reversed (projection)" : "Forward (projection)";
        return i.inverted ? "Reversed" : "Forward";
    case NrDepth::Linear: return "Linear, layers only";
    case NrDepth::Relative: return "Unknown direction, layers only";
    default: return "No readable depth view";
    }
}

inline const char* NrMotionName(NrMotion mode)
{
    switch (mode)
    {
    case NrMotion::Scaled: return "Scaled";
    case NrMotion::NoScale: return "Scale missing";
    case NrMotion::BadScale: return "Invalid scale";
    case NrMotion::UncertainSize: return "Uncertain extent";
    case NrMotion::Frozen: return "Frozen";
    default: return "No readable signed motion view";
    }
}

inline const char* NrWhiteName(const NrInputs& i, WhiteSource source)
{
    switch (source)
    {
    case WhiteSource::Exposure: return i.texture ? "Game texture" : "Pre-exposure";
    case WhiteSource::Scene: return "Scene meter";
    case WhiteSource::Manual: return "Manual";
    default: return "Auto";
    }
}
