// Settings: see settings.h. The ini parser is our own: a line is `key = value`, `;` or `#` starts
// a comment, `[section]` lines are accepted and ignored, keys and word values are matched ignoring case. Anything
// else is logged and skipped; the file is never written here (that is the menu's job from M3 on).

#include "settings.h"

#include <windows.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <new>
#include <type_traits>

#include "ini_locale.h"
#include "keys.h"
#include "log.h"

namespace
{
// The snapshot in use: copied in and out under its own lock, which guards nothing else, so a reader waits at most for
// one copy.
Settings g_current;
SRWLOCK g_currentLock = SRWLOCK_INIT;

Settings Current()
{
    AcquireSRWLockShared(&g_currentLock);
    const Settings s = g_current;
    ReleaseSRWLockShared(&g_currentLock);
    return s;
}

void SetCurrent(const Settings& s)
{
    AcquireSRWLockExclusive(&g_currentLock);
    g_current = s;
    ReleaseSRWLockExclusive(&g_currentLock);
}

// The file last read and its stamp, for SettingsReloadIfChanged: the path is set by SettingsLoad, the stamp by every
// load and by SettingsNoteWritten (the menu's thread, after its own write).
wchar_t g_path[MAX_PATH] = {};
FILETIME g_stamp = {};
ULONGLONG g_size = ~0ull;
unsigned g_generation = 0;
// Guards the path and its stamp and the generation counter, and keeps a generation and its snapshot together: loads run
// on the background thread, SettingsPublish (the menu, M3) on the present thread and the render thread.
SRWLOCK g_publishLock = SRWLOCK_INIT;

// Reads a whole file, NUL-terminated; nullptr if it does not exist or cannot be read. Freed with delete[].
char* ReadFileText(const wchar_t* path, size_t* size)
{
    const HANDLE file =
        CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    0, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return nullptr;
    LARGE_INTEGER length = {};
    char* text = nullptr;
    if (GetFileSizeEx(file, &length) && length.QuadPart < 1 << 20)
    {
        text = new (std::nothrow) char[size_t(length.QuadPart) + 1];
        DWORD read = 0;
        if (text != nullptr && ReadFile(file, text, DWORD(length.QuadPart), &read, nullptr))
        {
            text[read] = '\0';
            *size = read;
        }
        else
        {
            delete[] text;
            text = nullptr;
        }
    }
    CloseHandle(file);
    return text;
}

// The file's time stamp and size; false (and zeroes) when it does not exist.
bool Stat(const wchar_t* path, FILETIME* stamp, ULONGLONG* size)
{
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &data))
    {
        *stamp = {};
        *size = 0;
        return false;
    }
    *stamp = data.ftLastWriteTime;
    *size = (ULONGLONG(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    return true;
}

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

// Trims both ends in place; returns the start.
char* Trim(char* text)
{
    while (IsSpace(*text))
        ++text;
    size_t length = strlen(text);
    while (length > 0 && IsSpace(text[length - 1]))
        text[--length] = '\0';
    return text;
}

bool ParseBool(const char* value, bool* out)
{
    if (IniEqual(value, "1") || IniEqual(value, "true") || IniEqual(value, "on") ||
        IniEqual(value, "yes"))
        *out = true;
    else if (IniEqual(value, "0") || IniEqual(value, "false") || IniEqual(value, "off") ||
             IniEqual(value, "no"))
        *out = false;
    else
        return false;
    return true;
}

bool ParseFloat(const char* value, float* out)
{
    char* end = nullptr;
    const float parsed = _strtof_l(value, &end, IniLocale());
    if (end == value || *end != '\0' || !std::isfinite(parsed))
        return false;
    *out = parsed;
    return true;
}

bool ParseUnsigned(const char* value, unsigned* out)
{
    if (*value == '-')
        return false;
    char* end = nullptr;
    const unsigned long parsed = strtoul(value, &end, 10);
    if (end == value || *end != '\0' || parsed > 0xFFFFFFFFul)
        return false;
    *out = unsigned(parsed);
    return true;
}

// A float within [low, high]: out-of-range values are brought inside and the problem says so.
bool ParseRange(const char* value, float low, float high, float* out, const char** problem)
{
    float parsed = 0.0f;
    if (!ParseFloat(value, &parsed))
        return false;
    if (parsed < low || parsed > high)
    {
        parsed = parsed < low ? low : high;
        *problem = "out of range, clamped";
    }
    *out = parsed;
    return true;
}

// One of `names` (ignoring case) or its index as a number.
template <typename Enum, size_t N>
bool ParseChoice(const char* value, const char* const (&names)[N], const unsigned (&values)[N], Enum* out)
{
    for (size_t i = 0; i < N; ++i)
    {
        if (IniEqual(value, names[i]))
        {
            *out = Enum(values[i]);
            return true;
        }
    }
    unsigned number = 0;
    if (!ParseUnsigned(value, &number))
        return false;
    for (size_t i = 0; i < N; ++i)
    {
        if (values[i] == number)
        {
            *out = Enum(number);
            return true;
        }
    }
    return false;
}

template <typename T> bool ParseTunable(const char* value, Tunable<T>* out)
{
    T parsed {};
    const bool ok = [&] {
        if constexpr (std::is_same_v<T, float>)
            return ParseFloat(value, &parsed);
        else
            return ParseUnsigned(value, &parsed);
    }();
    if (ok)
    {
        out->set = true;
        out->value = parsed;
    }
    return ok;
}

const char* const kInputNames[] = { "auto", "linear", "hdr", "tonemapped", "sdr" };
const unsigned kInputValues[] = { 0, 1, 1, 2, 2 };
const char* const kWhiteNames[] = { "auto", "exposure", "game", "scene", "manual" };
const unsigned kWhiteValues[] = { 3, 0, 0, 2, 1 };
const char* const kPreviewNames[] = { "off", "input", "output" };
const unsigned kPreviewValues[] = { 0, 1, 2 };
const char* const kExposureStabilityNames[] = { "off", "nr", "scene", "game" };
const unsigned kExposureStabilityValues[] = { 0, 1, 2, 3 };
const char* const kMenuColourNames[] = { "auto", "sdr", "hdr" };
const unsigned kMenuColourValues[] = { 0, 1, 2 };
const char* const kMenuThemeNames[] = { "dark", "paper" };
const unsigned kMenuThemeValues[] = { 0, 1 };

bool ParseKey(const char* value, unsigned* out) { return KeyFromName(value, out); }

// One `key = value` line into the snapshot. False if the key is unknown or the value does not parse; a value it
// accepted but changed (clamped into range) leaves a note in *problem.
bool Apply(Settings* s, const char* key, const char* value, const char** problem)
{
    *problem = nullptr;
    if (IniEqual(key, "MaterialMask")) return ParseBool(value, &s->materialMask);
    if (IniEqual(key, "SecondPass")) return ParseBool(value, &s->secondPass);
    if (IniEqual(key, "PreFG")) return ParseBool(value, &s->preFG);
    if (IniEqual(key, "PassDetail")) return ParseRange(value, 0.0f, 1.6f, &s->passDetail, problem);
    if (IniEqual(key, "PassLight")) return ParseRange(value, 0.0f, 1.0f, &s->passLight, problem);
    if (IniEqual(key, "PassTone")) return ParseRange(value, 0.0f, 1.5f, &s->passTone, problem);
    if (IniEqual(key, "PassStructure")) return ParseRange(value, 0.0f, 1.5f, &s->passStructure, problem);
    if (IniEqual(key, "PassIntensity")) return ParseRange(value, 0.0f, 1.0f, &s->passIntensity, problem);
    if (IniEqual(key, "LateNR"))
    {
        static const char* const names[] = { "probe", "hdr10", "scrgb", "sdr", "auto", "off" };
        static const unsigned values[] = { 0, 1, 2, 3, kStageAuto, 0 };
        return ParseChoice(value, names, values, &s->lateNR);
    }

    if (IniEqual(key, "Enabled"))
        return ParseBool(value, &s->enabled);
    if (IniEqual(key, "Badge"))
        return ParseRange(value, 0.0f, 10.0f, &s->badgeSeconds, problem);

    ModelSettings& m = s->model;
    if (IniEqual(key, "Preset"))
        return ParseTunable(value, &m.preset);
    if (IniEqual(key, "Intensity"))
        return ParseTunable(value, &m.intensity);
    if (IniEqual(key, "MaskBlendMode") && IniEqual(value, "auto"))
    {
        m.maskBlendMode = {}; // Auto: picked from the sky and skin sliders (model_config.h), also when absent
        return true;
    }
    if (IniEqual(key, "Style") || IniEqual(key, "MaskBlendMode"))
    {
        unsigned parsed = 0;
        const bool blend = IniEqual(key, "MaskBlendMode");
        if (!ParseUnsigned(value, &parsed) || parsed > (blend ? 3u : 2u))
            return false; // reject without leaving an invalid value in the published snapshot
        (blend ? m.maskBlendMode : m.style) = { true, parsed };
        return true;
    }
    if (IniEqual(key, "LocalStructure"))
        return ParseTunable(value, &m.localStructure);
    if (IniEqual(key, "LocalTone"))
        return ParseTunable(value, &m.localTone);
    if (IniEqual(key, "SkinStructure"))
        return ParseTunable(value, &m.skinStructure);
    if (IniEqual(key, "AutoMask"))
    {
        bool on = false;
        if (!ParseBool(value, &on))
            return false;
        m.autoMask.set = true;
        m.autoMask.value = on ? 1u : 0u;
        return true;
    }

    if (IniEqual(key, "InputType"))
        return ParseChoice(value, kInputNames, kInputValues, &s->inputType);
    if (IniEqual(key, "WhiteSource"))
        return ParseChoice(value, kWhiteNames, kWhiteValues, &s->whiteSource);
    if (IniEqual(key, "WhiteEV"))
        return ParseRange(value, -4.0f, 4.0f, &s->whiteEV, problem);
    if (IniEqual(key, "Shoulder"))
        return ParseRange(value, 0.5f, 0.95f, &s->shoulder, problem);
    if (IniEqual(key, "OutputMode") || IniEqual(key, "NRContrast"))
        return true; // old selectors never change the Pure NR+ output
    if (IniEqual(key, "HighlightProtection"))
        return true; // obsolete manual highlight roll-off, accepted in existing INIs
    if (IniEqual(key, "MatchRange")) return ParseBool(value, &s->matchRange);
    if (IniEqual(key, "NRSky"))
        return ParseBool(value, &s->nrSky);
    if (IniEqual(key, "ExposureStability"))
    {
        // Preserve explicit Off, upgrade all previous enabled modes, including Game light.
        unsigned legacy = 0;
        if (!ParseChoice(IniEqual(value, "adaptive") ? "scene" : value,
                         kExposureStabilityNames, kExposureStabilityValues, &legacy))
            return false;
        s->adaptive = legacy != 0;
        return true;
    }
    if (IniEqual(key, "HighlightTest"))
        return true; // retired sun chart, never start calibration from an old INI
    if (IniEqual(key, "DetailStrength"))
        return ParseRange(value, 0.0f, 2.0f, &s->detailStrength, problem);
    if (IniEqual(key, "ColourStrength") || IniEqual(key, "ColorStrength"))
        return ParseRange(value, 0.0f, 2.0f, &s->colourStrength, problem);
    if (IniEqual(key, "GradeEnabled"))
        return ParseBool(value, &s->grade.enabled);
    if (IniEqual(key, "Hue"))
        return ParseRange(value, -180.0f, 180.0f, &s->grade.hue, problem);
    if (IniEqual(key, "Warmth"))
        return ParseRange(value, -0.25f, 0.25f, &s->grade.warmth, problem);
    if (IniEqual(key, "Colour") || IniEqual(key, "Color"))
    {
        float amount;
        if (!ParseRange(value, -1.0f, 1.0f, &amount, problem))
            return false;
        s->grade.colour = amount; // resolve after reading the whole file, in either key order
        return true;
    }
    if (IniEqual(key, "Tint"))
        return ParseRange(value, -0.25f, 0.25f, &s->grade.tint, problem);
    if (IniEqual(key, "Vibrance"))
        return ParseRange(value, -1.0f, 1.0f, &s->grade.vibrance, problem);
    if (IniEqual(key, "Foliage"))
        return ParseRange(value, -1.0f, 1.0f, &s->grade.foliage, problem);
    if (IniEqual(key, "Firelight"))
        return ParseRange(value, -1.0f, 1.0f, &s->grade.firelight, problem);
    if (IniEqual(key, "WaterSky"))
        return ParseRange(value, -1.0f, 1.0f, &s->grade.waterSky, problem);
    if (IniEqual(key, "Stone"))
        return ParseRange(value, 0.0f, 1.0f, &s->grade.stone, problem);
    if (IniEqual(key, "MaxGainEV"))
        return ParseRange(value, 0.0f, 2.0f, &s->maxGainEV, problem);
    if (IniEqual(key, "GlobalColour") || IniEqual(key, "GlobalColor"))
        return ParseRange(value, 0.0f, 1.0f, &s->globalColour, problem);
    if (IniEqual(key, "HighlightColour") || IniEqual(key, "HighlightColor"))
        return ParseRange(value, 0.0f, 6.0f, &s->highlightColour, problem);
    if (IniEqual(key, "FaceLock") || IniEqual(key, "AutoColour") || IniEqual(key, "AutoColor"))
        return true; // retired experimental controls
    // Retired in v0.3.0 and still in older files: read and dropped without a word.
    if (IniEqual(key, "HighlightRestore") || IniEqual(key, "GlobalBrightness"))
        return true;

    if (IniEqual(key, "Preview"))
        return ParseChoice(value, kPreviewNames, kPreviewValues, &s->preview);
    if (IniEqual(key, "Zebra"))
        return ParseBool(value, &s->zebra);
    if (IniEqual(key, "CardCorner") || IniEqual(key, "Card"))
        return true; // removed input chart
    if (IniEqual(key, "StatsLog"))
    {
        if (!ParseRange(value, 0.0f, 3600.0f, &s->statsSeconds, problem))
            return false;
        if (s->statsSeconds > 0.0f && s->statsSeconds < 0.5f)
        {
            s->statsSeconds = 0.5f;
            *problem = "out of range, clamped";
        }
        return true;
    }
    if (IniEqual(key, "DumpEvery"))
    {
        if (!ParseRange(value, 0.0f, 3600.0f, &s->dumpSeconds, problem))
            return false;
        if (s->dumpSeconds > 0.0f && s->dumpSeconds < 5.0f)
        {
            s->dumpSeconds = 5.0f;
            *problem = "out of range, clamped";
        }
        return true;
    }

    // The menu's own keys (M3).
    if (IniEqual(key, "Compare"))
        return ParseBool(value, &s->compare);
    if (IniEqual(key, "CompareSplit"))
        return ParseRange(value, 10.0f, 90.0f, &s->compareSplit, problem);
    if (IniEqual(key, "MenuKey"))
        return ParseKey(value, &s->menuKey);
    if (IniEqual(key, "ToggleKey"))
        return ParseKey(value, &s->toggleKey);
    if (IniEqual(key, "FreezeKey"))
        return ParseKey(value, &s->freezeKey);
    if (IniEqual(key, "MenuColour") || IniEqual(key, "MenuColor"))
        return ParseChoice(value, kMenuColourNames, kMenuColourValues, &s->menuColour);
    if (IniEqual(key, "MenuNits"))
        return ParseRange(value, 80.0f, 400.0f, &s->menuNits, problem);
    if (IniEqual(key, "MenuTheme"))
        return ParseChoice(value, kMenuThemeNames, kMenuThemeValues, &s->menuTheme);

    // What the game's depth adds.
    if (IniEqual(key, "DilateMotion"))
        return ParseBool(value, &s->dilateMotion);
    if (IniEqual(key, "SkyTone"))
        return ParseRange(value, 0.0f, 2.0f, &s->skyTone, problem);
    if (IniEqual(key, "SkyStructure"))
        return ParseRange(value, 0.0f, 2.0f, &s->skyStructure, problem);
    if (IniEqual(key, "ShowSky"))
        return true; // temporary sky overlay

    // Speed.
    if (IniEqual(key, "NRBudgetMs")) return ParseRange(value, 0.0f, 50.0f, &s->budgetMs, problem);
    if (IniEqual(key, "NRBudgetAuto")) return ParseBool(value, &s->budgetAuto);
    if (IniEqual(key, "ModelScale"))
    {
        if (!ParseRange(value, 33.3f, 100.0f, &s->modelScale, problem))
            return false;
        s->modelScale = ModelScaleStep(s->modelScale);
        return true;
    }
    *problem = "unknown key";
    return false;
}

void Append(char* out, size_t size, size_t* length, const char* format, ...)
{
    if (*length + 1 >= size)
        return;
    va_list args;
    va_start(args, format);
    const int written = vsnprintf(out + *length, size - *length, format, args);
    va_end(args);
    if (written > 0)
        *length += size_t(written) < size - *length ? size_t(written) : size - *length - 1;
}

template <typename T> void DescribeTunable(char* out, size_t size, size_t* length, bool* any, const char* name,
                                           const Tunable<T>& t)
{
    if (!t.set)
        return;
    const char* separator = *any ? ", " : " ";
    *any = true;
    if constexpr (std::is_same_v<T, float>)
        Append(out, size, length, "%s%s %.3g", separator, name, double(t.value));
    else
        Append(out, size, length, "%s%s %u", separator, name, unsigned(t.value));
}

const char* const kInputText[] = { "auto", "linear", "tonemapped" };
const char* const kWhiteText[] = { "exposure", "manual", "scene", "auto" };
const char* const kPreviewText[] = { "off", "input", "output" };
const char* const kMenuColourText[] = { "auto", "sdr", "hdr" };
const char* const kMenuThemeText[] = { "dark", "paper" };
} // namespace

float ModelScaleStep(float percent)
{
    if (!(percent < 100.0f)) // and not a number: the whole frame
        return 100.0f;
    if (!(percent > kModelScaleThird))
        return kModelScaleThird;
    // The nearer of the whole percents either side (but 67) and two thirds, or the third, which stands in for 33.
    float best = kModelScaleThird;
    const float below = std::floor(percent);
    for (const float step : { below, below + 1.0f, kModelScaleTwoThirds })
    {
        if (step >= 34.0f && step != 67.0f && std::fabs(step - percent) < std::fabs(best - percent))
            best = step;
    }
    return best;
}

void SettingsDescribe(const Settings& s, char* out, size_t size)
{
    size_t length = 0;
    out[0] = '\0';
    Append(out, size, &length,
           "Enabled %d, Badge %.1f s; HDR InputType %s, WhiteSource %s, WhiteEV %+.2f, Shoulder %.2f; OutputMode pureplus, "
           "ExposureStability %s, NRSky %d, MatchRange %d, DetailStrength %.2f; "
           "GradeEnabled %d, Hue %+.2f, Warmth %+.3f, Colour %+.3f (saved mix %+.3f); "
           "Preview %s, Zebra %d; StatsLog %.1f s, DumpEvery %.0f s; model parameters:",
           s.enabled ? 1 : 0, double(s.badgeSeconds), kInputText[unsigned(s.inputType) % 3],
           kWhiteText[unsigned(s.whiteSource) % 4], double(s.whiteEV), double(s.shoulder),
           s.adaptive ? "adaptive" : "off", int(s.nrSky), int(s.matchRange),
           double(s.detailStrength),
           int(s.grade.enabled), double(s.grade.hue), double(s.grade.warmth), double(s.grade.Amount()),
           double(s.grade.Reference()), kPreviewText[unsigned(s.preview) % 3], s.zebra ? 1 : 0,
           double(s.statsSeconds), double(s.dumpSeconds));
    SettingsDescribeModel(s.model, out + length, size - length);
    length += strlen(out + length);
    char menuKey[16], toggleKey[16], freezeKey[16];
    Append(out, size, &length,
           "; menu Compare %d at %.0f%%, MenuKey %s, ToggleKey %s, FreezeKey %s, MenuColour %s, MenuNits %.0f, MenuTheme %s",
           s.compare ? 1 : 0, double(s.compareSplit), KeyName(s.menuKey, menuKey, sizeof menuKey),
           KeyName(s.toggleKey, toggleKey, sizeof toggleKey), KeyName(s.freezeKey, freezeKey, sizeof freezeKey),
           kMenuColourText[unsigned(s.menuColour) % 3], double(s.menuNits), kMenuThemeText[unsigned(s.menuTheme) % 2]);
    Append(out, size, &length, "; depth DilateMotion %d, SkyTone %.2f, SkyStructure %.2f, ShowSky %d",
           s.dilateMotion ? 1 : 0, double(s.skyTone), double(s.skyStructure), s.showSky ? 1 : 0);
    Append(out, size, &length, "; NR budget %.3g ms (0 native)", double(s.budgetMs));
}

void SettingsDescribeModel(const ModelSettings& m, char* out, size_t size)
{
    size_t length = 0;
    out[0] = '\0';
    bool any = false;
    DescribeTunable(out, size, &length, &any, "Preset", m.preset);
    DescribeTunable(out, size, &length, &any, "Intensity", m.intensity);
    DescribeTunable(out, size, &length, &any, "Style", m.style);
    DescribeTunable(out, size, &length, &any, "LocalStructure", m.localStructure);
    DescribeTunable(out, size, &length, &any, "LocalTone", m.localTone);
    DescribeTunable(out, size, &length, &any, "SkinStructure", m.skinStructure);
    DescribeTunable(out, size, &length, &any, "AutoMask", m.autoMask);
    DescribeTunable(out, size, &length, &any, "MaskBlendMode", m.maskBlendMode);
    if (!any)
        Append(out, size, &length, " the model's defaults");
}

// The settings the file at `path` holds into `*settings` (the defaults), for whatever it has. Each line it cannot use is
// logged. `found`: the file exists; `applied`, `problems`: the lines used and the lines ignored.
void ParseIni(const wchar_t* path, Settings* settings, bool* foundOut, unsigned* appliedOut, unsigned* problemsOut)
{

    size_t size = 0;
    char* text = ReadFileText(path, &size);
    const bool found = text != nullptr;
    unsigned applied = 0, problems = 0;
    if (found)
    {
        unsigned lineNumber = 0;
        for (char* line = text; line != nullptr && *line != '\0';)
        {
            ++lineNumber;
            char* next = strchr(line, '\n');
            if (next != nullptr)
                *next++ = '\0';
            char* content = line;
            if (char* comment = strpbrk(content, ";#"))
                *comment = '\0';
            content = Trim(content);
            line = next;
            if (*content == '\0' || *content == '[')
                continue;
            char* equals = strchr(content, '=');
            if (equals == nullptr)
            {
                Log("%ls line %u: not `key = value`, ignored", path, lineNumber);
                ++problems;
                continue;
            }
            *equals = '\0';
            const char* key = Trim(content);
            const char* value = Trim(equals + 1);
            const char* problem = nullptr;
            if (Apply(settings, key, value, &problem))
            {
                ++applied;
                if (problem != nullptr)
                    Log("%ls line %u: %s (%s = %s)", path, lineNumber, problem, key, value);
            }
            else
            {
                Log("%ls line %u: %s (%s = %s), ignored", path, lineNumber, problem != nullptr ? problem : "bad value",
                    key, value);
                ++problems;
            }
        }
        delete[] text;
    }
    if (settings->grade.colour)
        settings->grade.SetAmount(*settings->grade.colour);
    *foundOut = found;
    *appliedOut = applied;
    *problemsOut = problems;
}

// Reads the file at `path`, whose stamp and size were `stamp` and `size` just before, and publishes what it holds as the
// next generation, logged. With `ifChanged`, only when its values differ from those in use: a file saved again as it
// was (or only its comments changed) leaves the generation, and so the menu's unsaved edits, alone. Either way the
// stamp is noted. True, with the settings published in `*out`, when some were.
bool Publish(const wchar_t* path, FILETIME stamp, ULONGLONG size, bool ifChanged, Settings* out)
{
    bool found = false;
    unsigned applied = 0, problems = 0;
    Settings settings;
    ParseIni(path, &settings, &found, &applied, &problems);
    char described[1024];
    SettingsDescribe(settings, described, sizeof described);

    AcquireSRWLockExclusive(&g_publishLock);
    g_stamp = stamp;
    g_size = size;
    bool publish = true;
    if (ifChanged)
    {
        Settings same = Current();
        same.generation = settings.generation;
        same.showSky = false; // preserve the overlay on comment-only edits
        publish = !(same == settings);
    }
    if (publish)
    {
        settings.generation = ++g_generation;
        SetCurrent(settings);
    }
    ReleaseSRWLockExclusive(&g_publishLock);
    if (!publish)
        return false;
    Log("settings%s: %s%ls (%u keys%s): %s", settings.generation > 1 ? " reloaded" : "", found ? "" : "no file at ", path,
        applied, problems != 0 ? ", some ignored, see above" : "", described);
    *out = settings;
    return true;
}

Settings SettingsLoad(const wchar_t* iniPath)
{
    wchar_t path[MAX_PATH];
    AcquireSRWLockExclusive(&g_publishLock);
    if (iniPath != g_path)
        wcscpy_s(g_path, MAX_PATH, iniPath);
    wcscpy_s(path, MAX_PATH, g_path);
    ReleaseSRWLockExclusive(&g_publishLock);
    FILETIME stamp = {};
    ULONGLONG size = ~0ull;
    Stat(path, &stamp, &size);
    Settings settings;
    return Publish(path, stamp, size, false, &settings) ? settings : Current();
}

bool SettingsReloadIfChanged()
{
    wchar_t path[MAX_PATH];
    FILETIME noted = {};
    ULONGLONG notedSize = 0;
    AcquireSRWLockShared(&g_publishLock);
    wcscpy_s(path, MAX_PATH, g_path);
    noted = g_stamp;
    notedSize = g_size;
    ReleaseSRWLockShared(&g_publishLock);
    if (path[0] == L'\0')
        return false;
    FILETIME stamp = {};
    ULONGLONG size = 0;
    Stat(path, &stamp, &size);
    if (CompareFileTime(&stamp, &noted) == 0 && size == notedSize)
        return false;
    // Editors save in more than one step; give the file a moment to settle, then look again: what is there now may be
    // the menu's own write, noted meanwhile (SettingsNoteWritten).
    Sleep(100);
    Stat(path, &stamp, &size);
    AcquireSRWLockShared(&g_publishLock);
    const bool ours = CompareFileTime(&stamp, &g_stamp) == 0 && size == g_size;
    ReleaseSRWLockShared(&g_publishLock);
    Settings published;
    return !ours && Publish(path, stamp, size, true, &published);
}

Settings SettingsCurrent() { return Current(); }

Settings SettingsPublish(const Settings& settings)
{
    Settings copy = settings;
    AcquireSRWLockExclusive(&g_publishLock);
    copy.generation = ++g_generation;
    SetCurrent(copy);
    ReleaseSRWLockExclusive(&g_publishLock);
    return copy;
}

void SettingsNoteWritten()
{
    AcquireSRWLockExclusive(&g_publishLock);
    if (g_path[0] != L'\0')
        Stat(g_path, &g_stamp, &g_size);
    ReleaseSRWLockExclusive(&g_publishLock);
}

const wchar_t* SettingsPath() { return g_path; }

bool SettingsUserPath(wchar_t* out, size_t size, bool create)
{
    wchar_t exe[MAX_PATH];
    const DWORD exeLength = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (exeLength == 0 || exeLength >= MAX_PATH)
        return false;
    wchar_t* name = wcsrchr(exe, L'\\');
    name = name != nullptr ? name + 1 : exe;
    if (wchar_t* dot = wcsrchr(name, L'.'))
        *dot = L'\0';
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", out, DWORD(size));
    const size_t total = length + wcslen(L"\\Banana-Zero\\") + wcslen(name) + wcslen(L"\\dlssnr.ini");
    if (*name == L'\0' || length == 0 || total >= size)
        return false;
    wcscat_s(out, size, L"\\Banana-Zero");
    if (create)
        CreateDirectoryW(out, nullptr);
    wcscat_s(out, size, L"\\");
    wcscat_s(out, size, name);
    if (create)
        CreateDirectoryW(out, nullptr);
    wcscat_s(out, size, L"\\dlssnr.ini");
    return true;
}

bool SettingsPreferCopy(const wchar_t* beside, const wchar_t* copy)
{
    FILETIME copyStamp = {}, besideStamp = {};
    ULONGLONG size = 0;
    if (!Stat(copy, &copyStamp, &size))
        return false;
    if (beside == nullptr || !Stat(beside, &besideStamp, &size))
        return true;
    return CompareFileTime(&copyStamp, &besideStamp) > 0;
}
