// The panel: what the menu shows. Runs under the menu's lock, between ImGui::NewFrame and ImGui::Render, and works
// on the model (menu.cpp). A slider publishes every step while it is dragged, so the picture follows the mouse, and
// the drag is logged once, when the mouse lets go; a typed number, a box, a choice, a right-click (back to the
// default) and "reset all" commit at once.

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "freeze.h"
#include "imgui.h"
#include "keys.h"
#include "menu.h"
#include "menu_model.h"
#include "menu_style.h"
#include "nr_dx12.h"
#include "nr_shared.h"
#include "adaptive_shared.h"
#include "overlay_dx12.h"
#include "settings.h"
#include "settings_write.h"

namespace
{
const Settings g_defaults;

#ifdef BZ_MENU_TEST
// Where each control was drawn, for menutest, which builds this file with BZ_MENU_TEST; the DLL records nothing.
struct ItemRect
{
    char key[64]; // own generated combo-option keys as well as literal control keys
    ImVec2 min;
    ImVec2 max;
    bool disabled;
    unsigned frame; // the draw it was last part of: a control on a page that is not showing is not found
};
ItemRect g_items[192];
unsigned g_itemCount = 0;
unsigned g_frame = 0;

void RecordRect(const char* key, ImVec2 min, ImVec2 max)
{
    for (unsigned i = 0; i < g_itemCount; ++i)
    {
        if (strcmp(g_items[i].key, key) == 0)
        {
            g_items[i].min = min;
            g_items[i].max = max;
            g_items[i].disabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
            g_items[i].frame = g_frame;
            return;
        }
    }
    if (g_itemCount < sizeof g_items / sizeof g_items[0])
    {
        ItemRect& item = g_items[g_itemCount++];
        snprintf(item.key, sizeof item.key, "%s", key);
        item.min = min;
        item.max = max;
        item.disabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
        item.frame = g_frame;
    }
}

void Record(const char* key) { RecordRect(key, ImGui::GetItemRectMin(), ImGui::GetItemRectMax()); }
#else
void RecordRect(const char*, ImVec2, ImVec2) {}
void Record(const char*) {}
#endif

// All three pages use the same column for labels and a shared right edge for values.
void Label(const char* label)
{
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + ImGui::GetFontSize() * 8.0f);
}

// A choice: ImGui's combo, its options recorded for menutest.
bool ComboBox(const char* key, const char* label, int* v, const char* const* names, int count, unsigned unavailable = 0)
{
    if (label) Label(label);
    ImGui::PushID(key);
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const float width = label ? ImGui::GetContentRegionAvail().x : 5.85f*ImGui::GetFontSize();
    const ImVec2 max(min.x + width, min.y + ImGui::GetFrameHeight());
    ImGui::SetNextItemWidth(width);
    bool changed = false;
    if (ImGui::BeginCombo("##value", names[*v]))
    {
        for (int i = 0; i < count; ++i)
        {
            ImGui::BeginDisabled((unavailable & (1u << i)) != 0);
            if (ImGui::Selectable(names[i], i == *v))
            {
                *v = i;
                changed = true;
            }
#ifdef BZ_MENU_TEST
            char optionKey[64];
            snprintf(optionKey, sizeof optionKey, "%s/option/%d", key, i);
            Record(optionKey); // lets headless tests click the real dropdown choices
#endif
            ImGui::EndDisabled();
            if (i == *v)
                ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    RecordRect(key, min, max);
    ImGui::PopID();
    return changed;
}

// The track is the drag target. The number doubles as an exact entry button.
// A right-click on either restores the default. Model defaults have a hollow thumb.
struct SliderState
{
    bool edited = false;   // the value changed under the mouse this frame: a step of the drag
    bool released = false; // the mouse let go after moving it: the drag is over
    bool typed = false;    // a number was typed and entered
    bool right = false;    // right-clicked
};

ImGuiID g_dragId = 0;      // the slider under the mouse button
bool g_dragEdited = false; // it moved
float g_typed = 0.0f;      // the number being typed
bool g_editingValue = false; // keep the numeric editor's keys out of the game hotkey poll
bool g_dragStep = false;   // this frame: a slider moved under the mouse (published at once, menu.h MenuDragStepLocked)
bool g_dragEnded = false;  // this frame: a slider that moved was let go (the drag is logged)

SliderState Notches(const char* key, const char* label, float* v, float lo, float hi, int notches, bool centred,
                    const char* format, const char* text, bool ghost, float typeLo,
                    const NrBudget::Profile* hints = nullptr)
{
    SliderState state;
    const ImGuiStyle& style = ImGui::GetStyle();
    const ImGuiIO& io = ImGui::GetIO();
    const float fs = ImGui::GetFontSize();
    Label(label);
    const float row = ImGui::GetContentRegionAvail().x;
    const float numberWidth = 4.4f * fs;
    const float width = std::fmax(fs, row - numberWidth - style.ItemInnerSpacing.x);
    const float height = ImGui::GetFrameHeight();
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const ImVec2 max(min.x + width, min.y + height);
    ImGui::PushID(key);
    ImGui::InvisibleButton("slider", ImVec2(row, height));
    RecordRect(key, min, max);
#ifdef BZ_MENU_TEST
    char valueKey[64];
    snprintf(valueKey, sizeof valueKey, "%s/value", key);
    RecordRect(valueKey, ImVec2(min.x + row - numberWidth, min.y), ImVec2(min.x + row, max.y));
#endif
    const ImGuiID id = ImGui::GetItemID();
    const bool disabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
    const bool hovered = !disabled && ImGui::IsItemHovered();
    const bool active = !disabled && ImGui::IsItemActive();
    const bool explain = ghost && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal);
    const float radius = fs * 0.30f;
    const float x0 = min.x + radius;
    const float x1 = max.x - radius;
    const bool onNumber = hovered && io.MousePos.x >= min.x + row - numberWidth;
    const float step = (hi - lo) / float(notches - 1);
    auto at = [&](float value) { return x0 + (x1 - x0) * ((value - lo) / (hi - lo)); };

    if (!disabled && ImGui::IsItemActivated() && (io.KeyCtrl || onNumber))
    {
        g_typed = *v;
        ImGui::OpenPopup("type");
    }
    const bool typing = ImGui::IsPopupOpen("type");
    if (active && !typing)
    {
        float t = (io.MousePos.x - x0) / (x1 - x0);
        t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
        if (g_dragId != id)
        {
            g_dragId = id;
            g_dragEdited = false;
        }
        const int notch = int(t * float(notches - 1) + 0.5f);
        float snapped = notch == 0 ? lo : notch == notches - 1 ? hi :
                              (centred && notch * 2 == notches - 1) ? (lo + hi) * 0.5f :
                              lo + step * float(notch);
        if (hints && !io.KeyShift)
        {
            const float radiusMs = (hi - lo) * fs * .27f / std::fmax(1.f,x1 - x0);
            snapped = NrBudget::Snap(*hints, snapped, radiusMs);
        }
        if (snapped != *v)
        {
            *v = snapped;
            state.edited = true;
            g_dragEdited = true;
        }
    }
    if ((disabled || ImGui::IsItemDeactivated()) && g_dragId == id)
    {
        state.released = g_dragEdited;
        g_dragId = 0;
        g_dragEdited = false;
    }
    state.right = hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);

    // The ticks show major divisions only. More precise steps remain available.
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float cy = min.y + 0.5f * height;
    const float track = fs * 0.18f;
    const float gx = at(*v < lo ? lo : *v > hi ? hi : *v);
    const float origin = centred ? 0.5f * (x0 + x1) : x0;
    const ImU32 accent = ImGui::GetColorU32(disabled ? ImGuiCol_TextDisabled :
                                           active || hovered ? ImGuiCol_SliderGrabActive : ImGuiCol_SliderGrab);
    draw->AddLine(ImVec2(x0, cy), ImVec2(x1, cy), ImGui::GetColorU32(ImGuiCol_TextDisabled, 0.48f), track);
    if (!ghost && gx != origin)
        draw->AddLine(ImVec2(origin, cy), ImVec2(gx, cy), accent, track);
    for (int i = 0; i <= 4; ++i)
    {
        const float x = x0 + (x1 - x0) * float(i) * 0.25f;
        const bool middle = centred && i == 2;
        const float half = (middle ? 0.26f : 0.14f) * fs;
        draw->AddLine(ImVec2(x, cy - half), ImVec2(x, cy + half),
                      ImGui::GetColorU32(ImGuiCol_TextDisabled, middle ? 0.95f : 0.55f), std::fmax(1.0f, fs * 0.07f));
    }
    if (hints && !disabled)
        for (unsigned i = 0; i < NrBudget::full; ++i)
        {
            auto kind = NrBudget::Hint(*hints,i);
            if (kind == NrBudget::Mark::None) continue;
            const float cost = NrBudget::MarkCost(*hints,i);
            if (cost < lo || cost > hi) continue;
            const float x = at(cost);
            const ImU32 tint = kind == NrBudget::Mark::Fidelity ? IM_COL32(255,189,62,255) : IM_COL32(57,158,255,255);
            draw->AddLine(ImVec2(x,cy-fs*.34f),ImVec2(x,cy+fs*.34f),tint,fs*.11f);
        }
    const ImVec2 handle(gx, cy);
    draw->AddCircleFilled(handle, radius + 1.0f, ImGui::GetColorU32(ImGuiCol_WindowBg));
    if (ghost)
        draw->AddCircle(handle, radius * 0.85f, accent, 0, fs * 0.10f);
    else
        draw->AddCircleFilled(handle, active ? radius * 1.15f : radius, accent);

    char number[32];
    if (!text)
    {
        snprintf(number, sizeof number, format, double(*v));
        text = number;
        if (*v == 0 && (*text == '+' || *text == '-'))
            ++text;
    }
    const ImVec2 valueMin(min.x + row - numberWidth, min.y), valueMax(min.x + row, max.y);
    draw->AddRectFilled(valueMin, valueMax, ImGui::GetColorU32(onNumber || typing ? ImGuiCol_FrameBgHovered :
                        ImGuiCol_FrameBg), style.FrameRounding);
    const ImVec2 size = ImGui::CalcTextSize(text);
    draw->AddText(ImVec2(valueMin.x + (numberWidth - size.x) * 0.5f, cy - size.y * 0.5f),
                  ImGui::GetColorU32(ghost ? ImGuiCol_TextDisabled : ImGuiCol_Text), text);
    if (explain && !typing)
        ImGui::SetTooltip("%s", "The model's own default. Click or drag to take over, right-click to hand it back.");

    if (ImGui::BeginPopup("type"))
    {
        if (disabled)
        {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            ImGui::PopID();
            return state;
        }
        g_editingValue = true;
        if (ImGui::IsWindowAppearing())
            ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(fs * 6.0f);
        if (ImGui::InputFloat("##value", &g_typed, 0.0f, 0.0f, "%.3f",
                              ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll))
        {
            if (std::isfinite(g_typed))
            {
                *v = g_typed < typeLo ? typeLo : g_typed > hi ? hi : g_typed;
                state.typed = true;
            }
            ImGui::CloseCurrentPopup();
            g_editingValue = false;
        }
        else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopID();
    return state;
}

bool RightClicked() { return ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right); }

// A word on the control just drawn, shown while the mouse rests on it: what it does, never what state it is in.
void Explain(const char* text)
{
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", text);
}

// A slider's drag, for the end of the panel: each step is published as it happens, the end is logged.
void Dragged(const SliderState& state)
{
    g_dragStep |= state.edited;
    g_dragEnded |= state.released;
}

// A setting's slider: each step of a drag is published at once; a typed number commits, and so does a right-click,
// which puts the default back.
bool Float(const char* key, const char* label, float* v, float lo, float hi, int notches, bool centred, float fallback,
           const char* format)
{
    const SliderState state = Notches(key, label, v, lo, hi, notches, centred, format, nullptr, false, lo);
    Dragged(state);
    if (state.right)
        *v = fallback;
    return state.typed || state.right;
}

// A model parameter: "model default" until it is touched; a right-click makes it the model's default again. With
// `below`, a value under zero means that text (skin structure follows local structure) and can be typed as -1.
bool TunableFloat(const char* key, const char* label, Tunable<float>* t, float lo, float hi, int notches, float nominal,
                  const char* format, const char* below = nullptr)
{
    float v = t->set ? t->value : nominal;
    const char* text = !t->set ? "Default" : (below != nullptr && v < 0.0f) ? below : nullptr;
    // Centred (the fill from the middle notch) only when the nominal value is the middle one.
    const bool centred = nominal > (lo + hi) * 0.5f - 1e-6f && nominal < (lo + hi) * 0.5f + 1e-6f;
    const SliderState state =
        Notches(key, label, &v, lo, hi, notches, centred, format, text, !t->set, below != nullptr ? -1.0f : lo);
    if (state.edited || state.typed)
    {
        t->set = true;
        t->value = below != nullptr && v < 0.0f ? -1.0f : v;
    }
    Dragged(state);
    if (state.right)
        t->set = false;
    return state.typed || state.right;
}

// A model parameter picked from names: shows `fallback`, the model's own default, until it is picked; a right-click
// hands it back to the model. A value past the last name shows as the last (the model reads Style 3 and up as 2).
bool TunableChoice(const char* key, const char* label, Tunable<unsigned>* t, unsigned fallback,
                   const char* const* names, int count)
{
    const unsigned raw = t->set ? t->value : fallback;
    const int last = count - 1;
    int v = raw < unsigned(count) ? int(raw) : last; // avoid signed wrap and names[-1] for large INI values
    bool commit = ComboBox(key, label, &v, names, count);
    if (commit)
    {
        t->set = true;
        t->value = unsigned(v);
    }
    if (RightClicked())
    {
        t->set = false;
        commit = true;
    }
    return commit;
}

template <typename E>
bool Choice(const char* key, const char* label, E* value, E fallback, const char* const* names, int count,
            unsigned unavailable = 0)
{
    int v = int(*value);
    if (v >= count)
        v = 0;
    bool commit = ComboBox(key, label, &v, names, count, unavailable);
    if (commit)
        *value = E(v);
    if (RightClicked())
    {
        *value = fallback;
        commit = true;
    }
    return commit;
}

bool Bool(const char* key, const char* label, bool* v, bool fallback)
{
    const bool disabled = ImGui::GetStyle().Alpha < 1.0f;
    if (disabled)
    {
        ImGui::PushStyleColor(ImGuiCol_CheckMark, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::PushStyleColor(ImGuiCol_CheckboxSelectedBg, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
    }
    bool commit = ImGui::Checkbox(label, v);
    if (disabled)
        ImGui::PopStyleColor(2);
    Record(key);
    if (RightClicked())
    {
        *v = fallback;
        commit = true;
    }
    return commit;
}

// The key bindings: press the key to bind while the button waits.
int g_listening = -1;     // which binding waits: 0 menu, 1 toggle, 2 freeze
bool g_wasDown[256] = {}; // keys down when the wait began: not those

bool KeyBinding(const char* key, int slot, const char* label, unsigned* vk)
{
    char name[16];
    KeyName(*vk, name, sizeof name);
    bool commit = false;
    ImGui::PushID(key);
    Label(label);
    if (g_listening == slot)
    {
        ImGui::Button("Press a key (Esc cancels)");
        Record(key);
        for (unsigned k = 8; k < 255; ++k)
        {
            if (k == VK_LBUTTON || k == VK_RBUTTON || k == VK_MBUTTON || k == VK_XBUTTON1 || k == VK_XBUTTON2)
                continue;
            const bool down = (GetAsyncKeyState(int(k)) & 0x8000) != 0;
            if (!down)
            {
                g_wasDown[k] = false;
                continue;
            }
            if (g_wasDown[k])
                continue;
            g_listening = -1;
            if (k != VK_ESCAPE)
            {
                *vk = k;
                commit = true;
            }
            break;
        }
    }
    else
    {
        if (ImGui::Button(name, ImVec2(ImGui::GetFontSize() * 7.0f, 0.0f)))
        {
            g_listening = slot;
            for (unsigned k = 0; k < 256; ++k)
                g_wasDown[k] = (GetAsyncKeyState(int(k)) & 0x8000) != 0;
        }
        Record(key);
        ImGui::SameLine();
        // Keep a way back into the menu even after resetting every shortcut.
        if (ImGui::Button(slot == 0 ? "Default" : "Clear"))
        {
            *vk = slot == 0 ? g_defaults.menuKey : 0;
            commit = true;
        }
        if (slot == 0)
        {
            Record("DefaultMenuKey");
            Explain("Restore End as the menu shortcut.");
        }
    }
    ImGui::PopID();
    return commit;
}

enum class Page { Pure, Model, Settings };

// The tabs stay above the comparison controls. Inserting a divider or opening a
// section never moves the tab targets. Selection belongs to this ImGui context.
Page Pages()
{
    const char* const titles[] = { "Pure NR+", "Model", "Settings" };
    const char* const keys[] = { "TabPure", "TabModel", "TabSettings" };
    const ImGuiID id = ImGui::GetID("SelectedPage");
    ImGuiStorage* storage = ImGui::GetStateStorage();
    int page = storage->GetInt(id, 0);
    const auto& style = ImGui::GetStyle();
    const float width = std::floor((ImGui::GetContentRegionAvail().x - 2.0f * style.ItemSpacing.x) / 3.0f);
    const float fs = ImGui::GetFontSize();
    for (int i = 0; i < 3; ++i)
    {
        if (i)
            ImGui::SameLine();
        const bool selected = i == page;
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(selected ? ImGuiCol_TabSelected : ImGuiCol_Tab));
        if (ImGui::Button(titles[i], ImVec2(width, 1.75f * fs)))
        {
            storage->SetInt(id, i);
            page = i;
        }
        Record(keys[i]);
        ImGui::PopStyleColor();
        if (selected)
        {
            const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x + 0.4f * fs, b.y - 0.12f * fs),
                   ImVec2(b.x - 0.4f * fs, b.y), ImGui::GetColorU32(ImGuiCol_TabSelectedOverline));
        }
    }
    return Page(page);
}

void AlignRight(float width)
{
    const float x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - width;
    ImGui::SameLine(x);
}

// Keep the top row independent of the selected page. A short explanation is
// always visible without requiring a tooltip or interpreting a colour alone.
struct InputMessage
{
    const char* title;
    const char* detail;
    MenuTone tone;
};

InputMessage InputSummary(const MenuModel& m, const NrStatusState& st, bool have)
{
    const NrInputs& i = st.inputs;
    if (st.nativeNR) return { "Game NR", "Game has its own active NR pass", MenuTone::Info };
    if (st.off)
        return { "DLSS only", "NR stopped. See diagnostics.", MenuTone::Warn };
    if (st.block == NrBlock::Source)
        return { "Waiting", NrBlockReason(st.block), MenuTone::Info };
    if (st.block != NrBlock::None)
        return { "DLSS only", NrBlockReason(st.block), MenuTone::Warn };
    if (m.abOff || !m.draft.enabled || m.draft.detailStrength == 0.0f)
        return { "Paused", m.abOff ? "Comparing original DLSS" :
                           !m.draft.enabled ? "NR is switched off" : "Restore NR output below", MenuTone::Info };
    if (!have || !st.haveFeature)
        return { "Waiting", have ? "Preparing the NR model" : "Waiting for DLSS", MenuTone::Info };
    if (st.pending)
        return { "Waiting", "Waiting for the next NR frame", MenuTone::Info };
    if (i.motion == NrMotion::Frozen)
        return { "Frozen", "Motion tracking paused", MenuTone::Info };
    if (i.lightingFailed)
        return { "Reduced", "Adaptive history unavailable", MenuTone::Attention };
    if (i.depth == NrDepth::None && i.motion != NrMotion::Scaled)
        return { "Reduced", "No depth or motion for Adaptive.", MenuTone::Attention };
    if (i.depth == NrDepth::None)
        return { "Reduced", "Motion only. Depth view unavailable.", MenuTone::Attention };
    if (i.depth == NrDepth::Linear)
        return { "Reduced", "Linear depth. Sky detection off.", MenuTone::Attention };
    if (i.depth == NrDepth::Relative)
        return { "Reduced", "Depth direction unknown. Sky off.", MenuTone::Attention };
    if (i.motion != NrMotion::Scaled)
        return { "Reduced", i.motion == NrMotion::NoScale ? "No motion scale. Tracking off." :
                            i.motion == NrMotion::BadScale ? "Invalid scale. Tracking off." :
                            i.motion == NrMotion::UncertainSize ? "Motion extent uncertain. Tracking off." :
                            "Motion view unavailable. Tracking off.", MenuTone::Attention };
    if (i.maskFailed || i.dilateFailed || i.previewFailed)
        return { "Reduced", i.maskFailed ? "Sky control mask unavailable" :
                            i.dilateFailed ? "Motion dilation unavailable" : "Preview unavailable", MenuTone::Attention };
    if (st.lateStage)
        return { st.lateStage==1 ? "HDR10" : st.lateStage==2 ? "scRGB" : "SDR",
                 st.uiRole==69 ? "Clean scene with separate UI alpha" :
                 st.uiRole ? "Clean scene with RGBA interface" :
                 st.paired ? "Matched display and HUD-less copy" :
                 st.lensAligned ? "Lens-aligned depth and motion" : "Verified scene before UI", MenuTone::Info };
    if (st.linear && i.meterFailed && (m.draft.whiteSource == WhiteSource::Scene ||
        (m.draft.whiteSource == WhiteSource::Auto && !i.texture) || st.white == WhiteSource::Manual) &&
        m.draft.whiteSource != WhiteSource::Manual)
        return { "Reduced", st.white == WhiteSource::Manual ? "No meter. Manual white." : "No meter. Game white.",
                 MenuTone::Attention };
    if (st.linear && st.white == WhiteSource::Scene && m.draft.whiteSource != WhiteSource::Scene)
        return { "Reduced", i.badTexture ? "Invalid exposure. Scene meter." : "No game exposure. Scene meter.",
                 MenuTone::Attention };
    if (i.range == NrRange::AssumedMapped)
        return { "Reduced", "Range unknown. Assuming mapped.", MenuTone::Attention };
    if (i.Inferred())
        return { "Inferred", i.highResDepth ? "Using display-resolution depth" :
                 i.projection ? "Depth direction from projection" :
                 i.range == NrRange::ExposureHint ? "HDR from exposure and format" :
                 i.renderScale ? "Motion scale in render pixels" :
                 "Size from texture bounds", MenuTone::Info };
    const char* line = !st.linear ? "Display input. No HDR input fit." :
                       m.draft.adaptive && m.draft.matchRange && !i.meterFailed && !i.lightingFailed ?
                           "Linear HDR with automatic white and shoulder" :
                       st.white == WhiteSource::Manual ? "Linear HDR with manual white" :
                       st.white == WhiteSource::Scene ? "Linear HDR with scene metering" :
                       i.texture ? "Linear HDR with game exposure" : "Linear HDR with pre-exposure";
    return { "Full", line, MenuTone::Ready };
}

void InputLine(const MenuModel& m, const NrStatusState& st, bool have)
{
    const auto info = InputSummary(m, st, have);
    ImGui::TextColored(MenuToneColour(info.tone), "%s", info.title);
    Record(info.title);
    ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + 6.6f * ImGui::GetFontSize());
    ImGui::TextWrapped("%s", info.detail);
    Record("InputDetail");
    Explain("Current DLSS inputs. Open Settings > Preview and diagnostics for details.\n"
            "Unavailable controls keep their values and resume automatically.");
}

// The coloured NR node is an actual completed input, not a requested
// transfer or a candidate. A UI correction still consumes the clean scene.
void Pipeline(MenuModel& m,const NrStatusState& s,bool have,bool& commit)
{
    Settings& d=m.draft;
    const float fs=ImGui::GetFontSize();
    const bool paused=m.abOff || !d.enabled || d.detailStrength==0.0f;
    const bool live=have && s.haveFeature && !s.Blocked() && !s.nativeNR && !s.pending && !paused && s.frames;
    const bool post=live && s.lateStage;
    const bool shared=post && s.uiRole && s.preFGUsed;
    const bool rr=s.feature==13;
    const char* steps[7]{};
    int count=0,active=-1;
    steps[count++]="Scene";
    steps[count++]=have && s.feature ? (rr?"RR":"SR") : "SR/RR";
    if(live && !post){active=count;steps[count++]="NR";}
    steps[count++]=!post && !s.linear ? "Post FX" : "Tone map";
    if(post){active=count;steps[count++]="NR";}
    steps[count++]="UI";
    if(s.preFGSeen || shared)steps[count++]="FG";
    steps[count++]="Display";

    const ImVec2 p=ImGui::GetCursorScreenPos();
    const float w=ImGui::GetContentRegionAvail().x,h=fs*1.55f;
    float textWidth=0;
    for(int i=0;i<count;++i) textWidth+=ImGui::CalcTextSize(steps[i]).x;
    const float gap=std::fmin(1.08f*fs,std::fmax(.45f*fs,(w-textWidth)*.48f/(count-1)));
    const float pad=(w-textWidth-gap*(count-1))/count;
    const ImU32 wire=ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const auto ink=MenuToneU32(MenuTone::Ready);
    auto* draw=ImGui::GetWindowDrawList();
    float x=p.x;
    const float mid=p.y+h*.5f;
    for(int i=0;i<count;++i)
    {
        const ImVec2 size=ImGui::CalcTextSize(steps[i]);
        const float end=x+size.x+pad;
        const bool selected=i==active;
        const ImVec2 lo(x,p.y),hi(end,p.y+h);
        draw->AddRectFilled(lo,hi,selected ? MenuToneU32(MenuTone::Ready,.19f) :
                            ImGui::GetColorU32(ImGuiCol_FrameBg,.72f),.30f*fs);
        if(selected)
        {
            draw->AddRect(lo,hi,ink,.30f*fs,std::fmax(1.f,.085f*fs));
            RecordRect(!post?"StageEarly":s.uiRole?"StageNative":s.paired?"StagePair":"StagePreUI",lo,hi);
        }
        draw->AddText(ImVec2(std::round(x+pad*.5f),std::round(mid-size.y*.5f)),
                      selected?ink:ImGui::GetColorU32(ImGuiCol_Text),steps[i]);
        if(i+1<count)
        {
            const float arrow=end+gap*.86f;
            const float dy=gap*.19f;
            draw->AddLine(ImVec2(end+gap*.14f,mid),ImVec2(arrow-dy,mid),wire,std::fmax(1.f,fs*.07f));
            draw->AddTriangleFilled(ImVec2(arrow,mid),ImVec2(arrow-dy*1.5f,mid-dy),ImVec2(arrow-dy*1.5f,mid+dy),wire);
        }
        x=end+gap;
    }
    ImGui::Dummy(ImVec2(w,h));
    Record("Pipeline");
    Explain("NR marks where the model reads the scene. UI and FG are downstream consumers.\n"
            "Native UI uses the clean scene and protects the interface at composition.\n"
            "FG appears when a frame generation input has been observed.");

    // Keep the requested policy and delivered result side by side.
    const char* const options[]={"Auto","SR/RR","HDR10","scRGB","SDR"};
    const unsigned candidate=s.lateStage ? s.lateStage : s.lateCandidate;
    unsigned disabled=0x1cu;
    if(candidate>=1 && candidate<=3)disabled&=~(1u<<(candidate+1));
    int choice=d.lateNR>=kStageAuto ? 0 : int(d.lateNR+1);
    const bool changed=ComboBox("LateNR",nullptr,&choice,options,5,disabled);
    if(changed || RightClicked())
    {
        d.lateNR=changed && choice ? unsigned(choice-1) : kStageAuto;
        commit=true;
    }
    Explain("Auto checks native UI, paired pre-UI and the direct pre-UI target before falling back to SR/RR.\n"
            "SR/RR pins the early path. HDR10, scRGB and SDR declare a known output transfer.\n"
            "Each route must still pass its frame, resource and UI checks. Right-click for Auto.");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    const char* route=!live ? (s.nativeNR?"Game NR":paused?"Paused":s.Blocked()?"Bypassed":"Waiting") :
                       !post ? (rr?"After RR":"After SR") : s.uiRole ? (shared?"Native UI + FG":"Native UI") :
                       s.paired?"Pre-UI pair":s.lensAligned?"Pre-UI + lens":"Pre-UI";
    ImGui::TextColored(MenuToneColour(live?MenuTone::Ready:MenuTone::Info),"%s",route);
    ImGui::SameLine();
    const char* reason=!live ? (s.nativeNR?"Banana-Zero idle":paused?"Original game frame":
                       s.Blocked()?"See input status":"No current NR frame") :
                       !post ? (!d.lateNR?"Pinned to DLSS output":s.stageNote?s.stageNote:"No matching HUD-less tag") :
                       !s.uiRole ? (s.stageNote?s.stageNote:"No verified UI mask") : shared ? "One NR result shared" :
                       !d.preFG ? "Pre-FG disabled" : d.compare ? "Split view active" : s.preFGSeen ? "FG pairing unverified" : "No FG input";
    ImGui::TextWrapped("%s",reason);
    Record("StageReason");
    Explain(reason);
}

void CompareBar(MenuModel& m, bool& commit, const char*& why, const NrStatusState& st)
{
    const bool blocked = st.Blocked();
    Settings& d = m.draft;
    const float fs = ImGui::GetFontSize();
    const float left = ImGui::GetStyle().WindowPadding.x;
    const float span = ImGui::GetContentRegionAvail().x;
    ImGui::Spacing();
    if (Bool("Enabled", "NR on", &d.enabled, g_defaults.enabled))
    {
        m.abOff = false;
        commit = true;
    }
    Explain("Enable Neural Rendering for this game.");
    ImGui::SameLine(left + span * 0.23f);
    bool frozen = FreezeWanted();
    ImGui::BeginDisabled(!st.CanFreeze(frozen));
    if (ImGui::Checkbox("Freeze", &frozen))
        FreezeRequest(frozen);
    Record("Freeze");
    ImGui::EndDisabled();
    Explain("Hold the current game frame while tuning. Closing the menu releases it.");
    ImGui::SameLine(left + span * 0.47f);
    ImGui::BeginDisabled(blocked || !d.enabled || m.abOff);
    commit |= Bool("Compare", "Split", &d.compare, g_defaults.compare);
    Explain("DLSS on the left, Pure NR+ on the right. Drag the divider slider to compare.");
    ImGui::EndDisabled();
    const float button = fs * 7.5f;
    AlignRight(button);
    ImGui::BeginDisabled(!st.CanCompare(d.enabled, m.abOff));
    if (ImGui::Button(m.abOff ? "Back to NR" : "A/B original", ImVec2(button, 0)))
    {
        m.abOff = !m.abOff;
        commit = true;
        why = m.abOff ? "A/B off" : "A/B on";
    }
    Record("AB");
    Explain("Temporarily view the full DLSS frame. Your NR settings are kept.");
    ImGui::EndDisabled();
    if (d.compare)
    {
        ImGui::BeginDisabled(blocked || !d.enabled || m.abOff);
        commit |= Float("CompareSplit", "DLSS share", &d.compareSplit, 10, 90, 17, true,
                        g_defaults.compareSplit, "%.0f%%");
        ImGui::EndDisabled();
    }
}

void StatusLine(const MenuModel& m, const NrStatusState& st, bool have)
{
    ImGui::AlignTextToFramePadding();
    if (m.abOff || !m.draft.enabled)
        ImGui::TextColored(MenuToneColour(MenuTone::Attention), "%s", m.abOff ? "A/B   Original DLSS" : "NR off");
    else if (st.block != NrBlock::None)
        ImGui::TextDisabled("Original DLSS   NR unavailable");
    else if (!have || !st.haveFeature || st.off)
    {
        ImGui::TextColored(MenuToneColour(st.off ? MenuTone::Warn : MenuTone::Info), "%s",
                           st.off ? "NR stopped" : !have ? "Waiting for DLSS" : "Waiting for the NR model");
        if (st.off && st.offReason)
            Explain(st.offReason);
    }
    else
    {
        char timing[32] = {};
        if (st.haveTiming)
            snprintf(timing, sizeof timing, "   %.2f ms", double(st.gpuMs));
        ImGui::TextDisabled("%ux%u   %s %s   %s%s", st.width, st.height, st.feature == 13 ? "RR" : "SR",
                            st.linear ? "HDR" : st.hdr || st.inputs.range == NrRange::AssumedMapped ? "mapped" : "SDR",
                            st.activePreset ? ModelPresetName(st.activePreset) : "NR", timing);
        Explain("GPU time for NR including the model. See Settings for the breakdown.");
    }
}

const char* Guidance(const NrStatusState& st)
{
    if (!st.adaptive)
        return "Inactive";
    if (st.adaptiveDepth)
        return st.adaptiveMotion ? "Depth + motion" : "Depth";
    return st.adaptiveMotion ? "Motion only" : "Regions only";
}

void Diagnostics(const NrStatusState& st, bool have)
{
    if (!have)
    {
        ImGui::TextDisabled("Waiting for a DLSS frame");
        return;
    }
    ImGui::PushTextWrapPos();
    if (st.off && st.offReason)
        ImGui::TextColored(MenuToneColour(MenuTone::Warn), "%s", st.offReason);
    const NrInputs& i = st.inputs;
    if (st.block != NrBlock::None)
        ImGui::TextColored(MenuToneColour(MenuTone::Warn), "%s", NrBlockReason(st.block));
    if (st.observed && st.block != NrBlock::Source && st.width && st.height)
    {
        ImGui::Text("Flags   %s     Render   %ux%u%s", i.flags == NrFlags::Creation ? "DLSS create" :
                    i.flags == NrFlags::Evaluation ? "DLSS frame" : "Missing",
                    i.renderWidth, i.renderHeight, i.inferredRender ? " inferred" : "");
        ImGui::Text("Depth   %ux%u   %s%s", i.depthWidth, i.depthHeight,
                    NrDepthName(i), i.highResDepth ? " (display)" : "");
        ImGui::Text("Motion   %ux%u   %s%s%s", i.motionWidth, i.motionHeight, NrMotionName(i.motion),
                    i.renderScale ? " (render scale)" : i.inferredMotion ? " (size inferred)" : "",
                    i.jittered ? " (jittered)" : "");
        const char* range = i.range == NrRange::Flag ? "DLSS flag" : i.range == NrRange::Override ?
                            "INI override" : i.range == NrRange::ExposureHint ? "inferred" : "assumed";
        if (st.lateStage)
            ImGui::Text("After tone mapping   %s   %s", st.lateStage == 1 ? "HDR10 / PQ" :
                        st.lateStage == 2 ? "scRGB" : "SDR", !st.uiRole ? (st.paired ? "Paired scene and HUD-less copy" : st.lensAligned ? "Pre-UI + lens" : "Pre-UI") :
                        st.preFGUsed ? "Native UI + Pre-FG" :
                        st.uiRole==69 ? "Native UICorrection / UIAlpha" : "Native UICorrection / UI RGBA");
        else
        {
            ImGui::Text("%s (%s)   White   %s", st.linear ? "Linear HDR" : "Display input", range,
                        st.linear ? NrWhiteName(i, st.white) : "Not used");
        }
    }
    ImGui::TextDisabled("Frames %llu   Failed %llu   Model builds %u", static_cast<unsigned long long>(st.frames),
                        static_cast<unsigned long long>(st.failed), st.creates);
    if (st.model.major != 0)
        ImGui::TextDisabled("DLL %u.%u.%u.%u   Preset %u / %u (%s)%s", st.model.major, st.model.minor,
                            st.model.build, st.model.revision, st.requestedPreset, st.activePreset,
                            ModelPresetName(st.activePreset), st.presetPending ? " pending" :
                            st.model.Known() ? "" : " unverified");
    const auto& caps = st.driverCaps;
    const auto& stats = st.modelStats;
    const bool delivered = st.haveFeature && st.frames && !st.Blocked();
    if (caps.DriverWarning(delivered))
    {
        if (caps.HasMinimum())
            ImGui::TextColored(MenuToneColour(MenuTone::Warn), "Driver update requested   %u.%02u or later",
                               unsigned(caps.major), unsigned(caps.minor));
        else
            ImGui::TextColored(MenuToneColour(MenuTone::Warn), "NGX requests a driver update");
    }
    if (caps.available >= 0 || caps.update >= 0 || caps.initKnown || caps.HasMinimum() || st.haveFeature)
    {
        const char* phase = delivered ? "Rendering" : st.Blocked() ? "Unavailable" : "Waiting";
        if (st.haveFeature && stats.bytesKnown)
            ImGui::TextDisabled("NR   %s    Allocation %.1f MiB", phase, stats.MiB());
        else
            ImGui::TextDisabled("NR   %s    Allocation unavailable", phase);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && ImGui::BeginTooltip())
        {
            ImGui::Text("NGX registry   %s", caps.available < 0 ? "Unknown" : caps.available ? "Listed" : "Unlisted");
            if (caps.initKnown) ImGui::Text("Registry result   0x%08X", caps.init);
            if (caps.HasMinimum()) ImGui::Text("Minimum driver   %u.%02u", unsigned(caps.major), unsigned(caps.minor));
            if (caps.update >= 0) ImGui::Text("Driver update requested   %s", caps.update ? "Yes" : "No");
            if (stats.opt >= 0) ImGui::Text("Runtime optimization level   %d", stats.opt);
            if (stats.dev >= 0) ImGui::Text("Development branch   %s", stats.dev ? "Yes" : "No");
            ImGui::TextDisabled("A working local model can be absent from the NGX registry.");
            if (stats.bytesKnown)
                ImGui::TextDisabled("NR reports allocations at creation. Shared or cached memory\n"
                                    "can remain allocated after a feature is released.");
            ImGui::EndTooltip();
        }
    }
    if (st.modelWidth && !st.Blocked())
        ImGui::TextDisabled("Input %ux%u   Adaptive %s", st.modelWidth, st.modelHeight, Guidance(st));
    if (st.haveTiming)
        ImGui::TextDisabled("GPU   Pass 1 %.2f ms   Rest of NR %.2f ms", double(st.modelMs),
                            double(st.gpuMs - st.modelMs));
    ImGui::TextDisabled("Overlay   %s", OverlayState());
    ImGui::PopTextWrapPos();
}

// Resolve against the same model capabilities and sky overrides as the render path.
void SkyAutoMask(Settings& d, const NrStatusState& st, bool* commit)
{
    if (!st.model.MaskBlend())
        return;
    ModelSettings& mm = d.model;
    const ModelSkyMask sky { (d.materialMask && st.materialUsed) ||
        (st.inputs.Mask() && (d.skyTone != 1.0f || d.skyStructure != 1.0f)), d.skyStructure };
    const char* const names[] = { "Auto", "External only", "Average", "Keep the lower", "Keep the higher" };
    int v = mm.maskBlendMode.set ? int(mm.maskBlendMode.value <= 3 ? mm.maskBlendMode.value : 0) + 1 : 0;
    if (ComboBox("MaskBlendMode", "Mask blend", &v, names, 5))
    {
        mm.maskBlendMode = v == 0 ? Tunable<unsigned> {} : Tunable<unsigned> { true, unsigned(v - 1) };
        *commit = true;
    }
    if (RightClicked())
    {
        mm.maskBlendMode = {};
        *commit = true;
    }
    Explain("Combine material or sky guidance with the skin mask. Sky tone stays independent.\n"
            "Auto keeps verified two-way material detail. External only disables the skin mask.");
    if (ModelMaskBlendActive(st.model, mm, sky) && !mm.maskBlendMode.set)
        ImGui::TextDisabled("Active blend   %s%s", ModelBlendName(ModelMaskBlendMode(st.model, mm, sky)),
            st.materialUsed && (st.adaptiveFlags&(AD_HALF_B|AD_DOUBLE_B)) ? "   /   Two-way detail" : "");
}

void PurePage(MenuModel& m, const NrStatusState& st, bool have, bool& commit)
{
    Settings& d = m.draft;
    const Settings& def = g_defaults;
    const float fs = ImGui::GetFontSize();
    const bool live = d.enabled && !m.abOff && d.detailStrength > 0.0f && !st.Blocked();
    if (d.detailStrength == 0.0f)
    {
        if (ImGui::Button("Restore NR output"))
        {
            d.detailStrength = def.detailStrength;
            commit = true;
        }
        Record("RestoreStrength");
        Explain("The old DetailStrength setting is zero. Restore the full NR result.");
    }
    ImGui::SeparatorText("Lighting");
    ImGui::BeginDisabled(st.inputs.lightingFailed);
    commit |= Bool("ExposureStability", "Adaptive", &d.adaptive, def.adaptive);
    Explain("Reduce sudden NR brightness changes by region and depth.\n"
            "Enables full-frame range matching. HDR light protection also works on its own.");
    if (d.adaptive)
    {
        const bool status = live && have && st.haveFeature && !st.off;
        ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + 8.0f * fs);
        ImGui::BeginDisabled(!st.inputs.Sky() || !live);
        commit |= Bool("NRSky", "Keep NR sky", &d.nrSky, def.nrSky);
        Explain(!st.inputs.Sky() ? "Requires a readable depth buffer with a known sky endpoint.\n"
                "Other regions can still be stabilised." :
                "Use the stabilised NR sky. Turn off for the original sky.");
        ImGui::EndDisabled();
        if (status)
        {
            const char* text = Guidance(st);
            AlignRight(ImGui::CalcTextSize(text).x);
            ImGui::TextDisabled("%s", text);
            Explain("Inputs actually used by Adaptive. Without a sky mask, clouds follow their region.");
        }
    }
    ImGui::EndDisabled();
    const bool hdrLight = st.lateStage ? st.lateStage == 1 || st.lateStage == 2 : st.linear;
    const bool fullRange = d.adaptive && !st.inputs.lightingFailed;
    ImGui::BeginDisabled((!fullRange && !hdrLight) || !have || st.Blocked());
    commit |= Bool("MatchRange", "Match game range", &d.matchRange, def.matchRange);
    if (!fullRange && hdrLight)
        Explain("Protect existing HDR lights locally. Enable Adaptive for full-scene matching.");
    else
        Explain("Adaptive fits input white and shoulder on scene-linear HDR.\n"
                "Match shadows, preserve bright lights and soften extreme NR peaks.\n"
                "Depth-identified sky keeps its own lighting history.");
    ImGui::EndDisabled();
    ImGui::Separator();
    commit |= Bool("GradeEnabled", "Filters", &d.grade.enabled, def.grade.enabled);
    Explain("Bypass the three colour controls together. The model and lighting settings stay active.");
    AlignRight(7.5f * fs);
    if (ImGui::Button("Reset filters", ImVec2(7.5f * fs, 0)))
    {
        d.grade.hue = d.grade.warmth = 0.0f;
        d.grade.SetAmount(0.0f);
        commit = true;
    }
    Record("ResetGrade");
    Explain("Set all three sliders to neutral. Your saved colour mix remains available.");
    ImGui::BeginDisabled(!d.grade.enabled);
    NrGrade& g = d.grade;
    commit |= Float("Hue", "Hue", &g.hue, -30, 30, 121, true, def.grade.hue, "%+.1f\xC2\xB0");
    Explain("Rotate hue without changing brightness. Positive turns red towards yellow.");
    commit |= Float("Warmth", "Warmth", &g.warmth, -0.25f, 0.25f, 51, true, def.grade.warmth, "%+.2f");
    Explain("Left cools the image. Right warms it.");
    float percent = g.Amount() * 100.0f;
    const float before = percent;
    commit |= Float("Colour", "Colour", &percent, -100, 100, 201, true, 0.0f, "%+.0f%%");
    if (percent != before)
        g.SetAmount(percent / 100.0f);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
    {
        const float reference = g.Reference();
        if (reference != 0.0f)
            ImGui::SetTooltip("Saved mix at %+.2f%%. Move towards zero to soften it.\n"
                              "Zero is neutral. The other side uses the standard mix.", double(reference * 100.0f));
        else
            ImGui::SetTooltip("Right restores muted colours, including foliage, fire, water and sky.\n"
                              "Left softens them. Whites stay neutral.");
    }
    ImGui::EndDisabled();
}

// Use a private drag preview. Publishing every mouse step would reset NR's
// history at every resolution crossed by a single gesture.
void BudgetRow(Settings& d, const NrStatusState& st, bool have, bool& commit)
{
    using namespace NrBudget;
    const Profile& live = st.budget;
    const char* why = live.block == Block::TypedLoad ? "No FP16 UAV loads." :
        live.block == Block::Rejected ? "Model rejected scaling." :
        live.block == Block::Model ? "Unverified model subrect support." :
        live.block == Block::Size ? "Input too small to scale." :
        !have || !st.haveFeature || st.off || live.block != Block::None || !live.nativeMs ?
            "Waiting for GPU timing." : nullptr;
    bool enabled = d.budgetMs > 0;
    ImGui::BeginDisabled(why && !enabled);
    if (Bool("TimeBudget", "NR time budget", &enabled, false))
    {
        d.budgetMs = enabled ? std::clamp(std::ceil(live.nativeMs*100.f)*.01f,.1f,maxMs) : 0.f;
        commit = true;
    }
    ImGui::EndDisabled();
    Explain("Set a soft GPU time target for both passes and UI correction.\n"
            "Input sizes stay locked as the scene changes. Live cost can vary.\n"
            "Turn off to restore native size and refresh calibration.");
    if (why)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("%s",why);
        return;
    }
    if (!enabled) return;

    static Profile frozen;
    static float preview{}, top{};
    static bool dragging = false;
    if (!dragging || !g_dragId)
    {
        frozen = live;
        preview = d.budgetMs;
        top = std::clamp(std::ceil(std::fmax(preview, live.nativeMs * 1.15f)), 1.f, maxMs);
        dragging = false;
    }
    const auto state = Notches("NRBudgetMs", "Target cost", &preview, .1f, top, int(top*100.f)-9,
                               false, "%.2f ms", nullptr, false, .1f, st.model.KnownMulti() ? &frozen : nullptr);
    if (state.edited) dragging = true;
    if (state.released || state.typed || state.right)
    {
        dragging = false;
        d.budgetMs = state.right ? 0.f : preview;
        commit = true;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("River tests compare each mark with both neighbors at +/-1 point of scale.\n"
                          "Gold = closer to full-size NR. Blue = consistently faster.\n"
                          "Adjusted = avoids a measured problem size before locking.\n"
                          "Release to choose once. Shift skips snapping. Running time may vary.\n"
                          "Click the number for exact entry. Right-click turns the budget off.\n"
                          "Example at 120 FPS before NR, GPU-bound without FG: about %.0f FPS.",
                          1000.0 / (1000.0 / 120.0 + double(preview)));
    const bool supported=(live.testedPreset==1 || live.testedPreset==2) && live.width>=320 && live.height>=180;
    ImGui::BeginDisabled(!supported);
    commit |= Bool("NRBudgetAuto","Auto calibrate",&d.budgetAuto,true);
    ImGui::EndDisabled();
    Explain("On release, compare one frozen scene against full-size NR.\n"
            "With two passes, keep your pass 1 model and test input sizes for each pass.\n"
            "Pass 2 can use either model when available. The chosen pair stays locked.\n"
            "A large quality gain can use up to 3% extra estimated time.\n"
            "Tests briefly use extra GPU time and VRAM. Full size skips them.\n"
            "Turn off to choose a shared size from the cost estimate.");
    if(d.budgetAuto && supported)
    {
        ImGui::SameLine();
        ImGui::BeginDisabled(dragging || live.Choose(d.budgetMs)==full ||
                             (!d.secondPass && d.budgetMs<=live.Estimate(0)+.005f));
        if(ImGui::Button("Recalibrate")) focusRequest.fetch_add(1,std::memory_order_relaxed);
        Record("NRRecalibrate");
        ImGui::EndDisabled();
        Explain("Take a new sample with the current view and settings.");
    }
    const auto phase=st.focus.phase;
    const bool busy=phase==Phase::Testing || phase==Phase::Waiting;
    // The slider previews a shared grid. Once calibrated, show the actual
    // ordered pair instead of attributing a shared-size mark to both passes.
    if (!dragging && d.budgetAuto && d.secondPass && st.secondActive &&
        (phase==Phase::Locked || phase==Phase::NoFit) &&
        st.modelWidth && st.modelHeight && st.secondWidth && st.secondHeight)
    {
        const auto model = [](unsigned p) { return p==2 ? "FP8" : ModelPresetName(p); };
        ImGui::PushTextWrapPos();
        ImGui::TextDisabled("P1 %s %ux%u  ->  P2 %s %ux%u", model(st.activePreset), st.modelWidth, st.modelHeight,
                            model(st.secondPreset), st.secondWidth, st.secondHeight);
        Explain("Actual input sizes in processing order. FP8 means CC Small FP8.");
        if (phase==Phase::NoFit)
            ImGui::TextDisabled("Fastest pair locked. Over budget at %.2f ms estimated.", double(st.focus.projected));
        else if (st.haveTiming)
            ImGui::TextDisabled("Locked   %.2f ms live   %.2f ms estimated", double(st.gpuMs), double(st.focus.projected));
        else
            ImGui::TextDisabled("Pair locked   %.2f ms estimated", double(st.focus.projected));
        ImGui::PopTextWrapPos();
        return;
    }
    const unsigned selected = dragging ? frozen.Choose(preview) : live.tier;
    const float ms = dragging ? frozen.Estimate(selected) : st.gpuMs;
    const Size grid = dragging || !st.modelWidth ? frozen.Grid(selected) : Size{st.modelWidth,st.modelHeight};
    const bool floor = grid==frozen.Grid(0) && ms > preview * 1.07f;
    const bool adjusted = grid==frozen.Grid(selected) && grid != frozen.Raw(selected);
    Mark hint=Mark::None;
    if(st.model.KnownMulti())
        for(unsigned i=0;i<full;++i)
            if(grid==frozen.Grid(i) && Hint(frozen,i)!=Mark::None) hint=Hint(frozen,i);
    const char* suffix = floor ? "   Minimum size" : hint == Mark::Fidelity ? "   Fidelity" :
                         hint == Mark::Speed ? "   Efficient" : "";
    ImGui::TextDisabled("%s %ux%u   %.2f ms%s%s", dragging ? "Estimate" : busy ? "Current" : st.haveTiming ? "Locked" : "Settling",
                        grid.w,grid.h,double(ms),suffix,adjusted ? "   Adjusted" : "");
    if(dragging || !d.budgetAuto) return;
    if(!supported) ImGui::TextDisabled("Scene test unavailable. Using cost estimate.");
    else if(phase==Phase::Waiting) ImGui::TextDisabled("Waiting for stable NR settings...");
    else if(phase==Phase::Testing) ImGui::TextDisabled("Comparing frozen scene   %u / %u",st.focus.done,st.focus.count);
    else if(phase==Phase::Locked) ImGui::TextDisabled("Scene calibrated   %.2f ms estimated",double(st.focus.projected));
    else if(phase==Phase::NoFit) ImGui::TextDisabled("Over budget. Fastest tested size locked.");
    else if(phase==Phase::NoScene) ImGui::TextDisabled("Too little detail. Using cost estimate.");
    else if(phase==Phase::NoMemory) ImGui::TextDisabled("Low VRAM headroom. Using cost estimate.");
    else if(phase==Phase::Failed) ImGui::TextDisabled("Scene test unavailable. Using cost estimate.");
}

bool ModelPage(MenuModel& m, const NrStatusState& st, bool have, bool& commit)
{
    Settings& d = m.draft;
    ModelSettings& mm = d.model;
    const Settings& def = g_defaults;
    ImGui::Separator();
    const char* const presets[] = { st.model.KnownMulti() ? "Default (CC Small FP8)" :
                                   st.model.Legacy() ? "Default (HT)" : "DLL default",
                                   "HT", "CC Small FP8" };
    Tunable<unsigned> fallback { true, st.model.Legacy() ? 1u : 0u };
    ImGui::BeginDisabled(!st.model.MultiPreset());
    commit |= TunableChoice("Preset", "Weights", st.model.MultiPreset() ? &mm.preset : &fallback, 0, presets, 3);
    ImGui::EndDisabled();
    if (!st.model.MultiPreset())
        ImGui::TextDisabled("%s", st.model.Legacy() ? "Only HT is available." :
                            !have || !st.ready ? "Waiting for the model DLL." : "Unverified model DLL.");
    else if (st.presetPending)
        ImGui::TextColored(MenuToneColour(MenuTone::Attention), "Switching weights. Using %s for now.",
                           ModelPresetName(st.activePreset));
    else if (!st.model.Known())
        ImGui::TextDisabled("Unverified DLL. Preset order follows 310.9.16.");
    else
        Explain("Choose the model for pass 1. Auto calibrate can select another model for pass 2.\n"
                "Switching weights keeps both models in VRAM until the output size changes.");
    BudgetRow(d, st, have, commit);
    const char* const styles[] = { "Standard", "Natural", "Cinematic" };
    commit |= TunableChoice("Style", "Style", &mm.style, 0, styles, 3);
    commit |= TunableFloat("Intensity", "Intensity", &mm.intensity, 0, 1, 21, 1, "%.2f");
    commit |= TunableFloat("LocalTone", "Local tone", &mm.localTone, 0, 1.5f, 25, 1, "%.2f");
    commit |= TunableFloat("LocalStructure", "Local structure", &mm.localStructure, 0, 1.5f, 25, 1, "%.2f");
    ImGui::Separator();
    const unsigned mat=st.materialAvailable;
    const bool hasGuides=(mat&(NR_MAT_PRIMARY|NR_MAT_EFFECT))!=0;
    const bool legacyAuto=ModelAutoMaskOn(mm) && !st.model.MaskBlend() && d.skyTone==1.f && d.skyStructure==1.f;
    const bool blocked=!hasGuides || legacyAuto || st.inputs.maskFailed;
    const bool partial=(mat&NR_MAT_PRIMARY)!=NR_MAT_PRIMARY;
    const char* materialLabel=blocked?"Adaptive (n/a)###MaterialMask":
        !(mat&NR_MAT_PRIMARY)?"Effects only###MaterialMask":
        partial?"Adaptive (part)###MaterialMask":"Adaptive mask###MaterialMask";
    ImGui::BeginDisabled(blocked);
    commit |= Bool("MaterialMask", materialLabel, &d.materialMask, def.materialMask);
    if(blocked) Explain(legacyAuto?"Disable Auto mask to use external guides on this model.":
        st.inputs.maskFailed?"No writable mask. Using normal NR.":"No usable material or effect guides on this evaluation. Regular NR is unchanged.");
    else if(ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal|ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Adaptive mask / %s\nMaterial:%s%s%s%s%s%s\nEffects:%s%s%s%s%s%s%s%s%s"
            "\nLight separation: %s  |  Controls: %s\nTemporal: %s\nMissing or invalid signals are ignored. No colour frames are blended.",
            !d.materialMask?"off":!st.materialUsed?"waiting":partial?"partial":"active",
            mat&NR_MAT_DIFFUSE?" diffuse":"",mat&NR_MAT_SPECULAR?" specular":"",
            mat&NR_MAT_NORMALS?" normals":"",mat&NR_MAT_ROUGHNESS?" roughness":"",
            mat&NR_MAT_HIT?" hit":"",mat&NR_MAT_SSS?" SSS":"",
            st.adaptiveFX&1?" reveal":"",st.adaptiveFX&2?" response":"",st.adaptiveFX&4?" glass":"",
            st.adaptiveFX&8?" particles/fog":"",st.adaptiveFX&16?" refraction/DoF":"",
            st.adaptiveFX&32?" reflection":"",st.adaptiveFX&64?" emission":"",st.adaptiveFX&128?" scattering":"",
            st.adaptiveFX?"":" no dedicated guides",
            (st.adaptiveFlags&AD_SIGNALS)&&(mat&NR_MAT_DIFFUSE)?"scene + albedo":"limited",
            !st.materialUsed?"idle":st.adaptiveFlags&AD_TABLE?"HT calibrated":st.adaptiveFlags&AD_CC_TABLE?"FP8 matte":"generic",
            !st.materialUsed?"idle":st.adaptiveFlags&AD_REUSE?(st.adaptiveFlags&AD_CAMERA_ONLY?"camera + depth":"motion + depth"):
            st.adaptiveFlags&AD_STORE?"new history":"spatial only");
    ImGui::EndDisabled();
    ImGui::SameLine();
    commit |= Bool("SecondPass", "Pass 2", &d.secondPass, def.secondPass);
    ImGui::SameLine();
    ImGui::BeginDisabled(!st.preFGSeen || !st.uiRole);
    commit |= Bool("PreFG", "Pre-FG", &d.preFG, def.preFG);
    Explain(st.preFGUsed ? "Shared scene active for DLSS-G." :
            !st.preFGSeen ? "No DLSS-G frame." : !st.uiRole ? "Requires verified Native UI." :
            !d.preFG ? "Share the corrected scene with DLSS-G." : "Waiting for a matching DLSS-G scene.");
    ImGui::EndDisabled();
    if (d.secondPass)
    {
        if (st.secondFailed) ImGui::TextDisabled("Unavailable on this input. Using pass 1.");
        else if (!d.passIntensity) ImGui::TextDisabled("PassIntensity is zero in dlssnr.ini.");
        else if (!d.passDetail && !d.passLight) ImGui::TextDisabled("Both at zero. Pass 2 is idle.");
        else if (!st.secondActive) ImGui::TextDisabled("Waiting for a second history.");
        else if (st.layerFallback) ImGui::TextDisabled("Locked at baseline. No reliable sample.");
        else if (st.layerLocked) ImGui::TextDisabled("Calibration locked for this model.");
        else ImGui::TextDisabled("Calibrating from stable frames (%u/9)", st.layerSamples);
        ImGui::BeginDisabled(st.secondFailed);
        commit |= Float("PassDetail", "Texture", &d.passDetail, 0, 1.6f, 33, false, def.passDetail, "%.2f");
        commit |= Float("PassLight", "Lighting", &d.passLight, 0, 1, 21, false, def.passLight, "%.2f");
        Explain("Lighting at zero keeps only fine texture. Set both to zero to skip pass 2.");
        ImGui::EndDisabled();
    }
    ImGui::Separator();

    const ModelSkyMask sky { (d.materialMask && st.materialUsed) ||
        (st.inputs.Mask() && (d.skyTone != 1.0f || d.skyStructure != 1.0f)), d.skyStructure };
    const bool excludesAuto = ModelExternalExcludesAuto(st.model, mm, sky);
    const char* const masks[] = { "Off", "On" };
    ImGui::BeginDisabled(excludesAuto);
    commit |= TunableChoice("AutoMask", "Auto mask", &mm.autoMask, 0, masks, 2);
    ImGui::EndDisabled();
    if (excludesAuto)
        ImGui::TextDisabled("The external mask has priority over the auto mask.");
    else if (ModelAutoMaskOn(mm))
    {
        commit |= TunableFloat("SkinStructure", "Skin structure", &mm.skinStructure, 0, 1.5f, 25, -1, "%.2f", "Linked");
        Explain("Set skin detail for the NR model. Type -1 to follow Local structure.");
    }

    const bool expanded = ImGui::CollapsingHeader("Depth and sky");
    Record("DepthSky");
    const bool canShowSky = expanded && st.inputs.Sky() && !st.Blocked() && d.enabled && !m.abOff &&
                            d.detailStrength > 0.0f;
    if (expanded)
    {
        const NrInputs& i = st.inputs;
        if (!i.Sky())
            ImGui::TextDisabled("%s. Sky controls unavailable.", NrDepthName(i));
        else if (i.maskFailed)
            ImGui::TextDisabled("The model sky mask could not be created.");
        ImGui::BeginDisabled(!i.Mask());
        commit |= Float("SkyTone", "Sky tone", &d.skyTone, 0, 2, 33, true, def.skyTone, "%.2f");
        Explain("Multiplies local tone on the sky. At 1 it matches the scene.");
        commit |= Float("SkyStructure", "Sky structure", &d.skyStructure, 0, 2, 33, true, def.skyStructure, "%.2f");
        Explain("Multiplies local structure on the sky. At 1 it matches the scene.");
        SkyAutoMask(d, st, &commit);
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!i.CanDilate());
        commit |= Bool("DilateMotion", "Dilate motion", &d.dilateMotion, def.dilateMotion);
        Explain(!i.CanDilate() ? "Requires known near/far depth, scaled motion vectors and a writable motion copy." :
                               "Use the nearer object's motion at moving edges. Judge this while moving.");
        ImGui::EndDisabled();
        ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + 11.0f * ImGui::GetFontSize());
        ImGui::BeginDisabled(!canShowSky);
        commit |= Bool("ShowSky", "Show sky mask", &d.showSky, def.showSky);
        Explain("Mark the depth mask with purple stripes while this section is open.");
        ImGui::EndDisabled();
    }
    if (ImGui::Button("Reset model"))
    {
        mm = {};
        d.materialMask = def.materialMask;
        d.secondPass = def.secondPass;
        d.budgetMs = def.budgetMs;
        d.budgetAuto = def.budgetAuto;
        d.preFG = def.preFG;
        d.passDetail = def.passDetail;
        d.passLight = def.passLight;
        d.passTone = def.passTone;
        d.passStructure = def.passStructure;
        d.passIntensity = def.passIntensity;
        d.skyTone = def.skyTone;
        d.skyStructure = def.skyStructure;
        d.dilateMotion = def.dilateMotion;
        d.showSky = false;
        commit = true;
    }
    Record("ModelDefaults");
    Explain("Restore model weights, style, strengths, masks and motion. Keep Pure NR+ settings.");
    return canShowSky;
}

void SettingsPage(Settings& d, const NrStatusState& st, bool have, bool& commit, const char*& why)
{
    const Settings& def = g_defaults;
    const float fs = ImGui::GetFontSize();
    ImGui::SeparatorText("Shortcuts");
    commit |= KeyBinding("MenuKey", 0, "Menu", &d.menuKey);
    commit |= KeyBinding("ToggleKey", 1, "A/B original", &d.toggleKey);
    commit |= KeyBinding("FreezeKey", 2, "Freeze", &d.freezeKey);
    ImGui::SeparatorText("Interface");
    const char* const themes[] = { "Dark", "Kraft paper" };
    commit |= Choice("MenuTheme", "Theme", &d.menuTheme, def.menuTheme, themes, 2);
    const char* const colours[] = { "Auto", "SDR", "HDR" };
    commit |= Choice("MenuColour", "Menu output", &d.menuColour, def.menuColour, colours, 3);
    if (d.menuColour != MenuColour::Sdr)
    {
        commit |= Float("MenuNits", "HDR menu", &d.menuNits, 80, 400, 33, false, def.menuNits, "%.0f nit");
        Explain("White level of this menu on an HDR display. The game image is unchanged.");
    }
    commit |= Float("Badge", "Start badge", &d.badgeSeconds, 0, 10, 21, false, def.badgeSeconds, "%.1f s");
    Explain("How long the green square appears when NR starts. Choose zero to hide it.");

    const bool expanded = ImGui::CollapsingHeader("Preview and diagnostics");
    Record("Diagnostics");
    if (expanded)
    {
        const char* const previews[] = { "Off", "Model input", "Model output" };
        ImGui::BeginDisabled(st.Blocked() || st.inputs.previewFailed);
        commit |= Choice("Preview", "Preview", &d.preview, def.preview, previews, 3);
        if (d.preview == Preview::Input)
        {
            ImGui::BeginDisabled(have && !st.linear);
            commit |= Bool("Zebra", "Highlight stripes in preview", &d.zebra, def.zebra);
            Explain(st.linear ? "Magenta marks compression in the input. Red marks strong compression." :
                                "Only linear HDR input has a compression shoulder.");
            ImGui::EndDisabled();
        }
        ImGui::EndDisabled();
        const ImVec2 spacing=ImGui::GetStyle().ItemSpacing;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,ImVec2(spacing.x,spacing.y*.46f));
        Diagnostics(st, have);
        ImGui::PopStyleVar();
    }
    if (ImGui::Button("Reset all tuning..."))
        ImGui::OpenPopup("Reset all tuning?");
    Record("Defaults");
    if (ImGui::BeginPopupModal("Reset all tuning?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextUnformatted("Reset NR, filters, the saved mix and model settings?\n"
                               "Shortcuts and interface settings will stay the same.");
        if (ImGui::Button("Reset", ImVec2(fs * 6.0f, 0.0f)))
        {
            Settings reset = def;
            reset.generation = d.generation;
            reset.menuKey = d.menuKey;
            reset.toggleKey = d.toggleKey;
            reset.freezeKey = d.freezeKey;
            reset.menuColour = d.menuColour;
            reset.menuNits = d.menuNits;
            reset.menuTheme = d.menuTheme;
            reset.badgeSeconds = d.badgeSeconds;
            reset.statsSeconds = d.statsSeconds;
            reset.dumpSeconds = d.dumpSeconds;
            d = reset;
            commit = true;
            why = "all defaults";
            ImGui::CloseCurrentPopup();
        }
        Record("DefaultsYes");
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(fs * 6.0f, 0.0f)))
            ImGui::CloseCurrentPopup();
        Record("DefaultsNo");
        ImGui::EndPopup();
    }
}

void PreviewWindow(MenuModel& m)
{
    const float fs = ImGui::GetFontSize();
    const ImGuiIO& io = ImGui::GetIO();
    // Reserve the full window width, including padding. Long statistics must wrap
    // inside it instead of pushing the right edge off-screen at smaller resolutions.
    const float margin = 1.25f * fs;
    const float width = std::fmin(io.DisplaySize.x - 2.0f * margin,
                                  std::fmax(21.0f * fs, io.DisplaySize.x * 0.2f + 2.0f * ImGui::GetStyle().WindowPadding.x));
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - width - margin, margin), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, io.DisplaySize.y - 2.0f * margin));
    const bool open = ImGui::Begin("Model preview", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
    if (!open)
    {
        ImGui::End();
        return;
    }
    ImGui::PushTextWrapPos();
    NrPreviewState p = {};
    const bool have = NrPreview(&p);
    if (!have || p.picture == nullptr)
        ImGui::TextDisabled("%s", "Waiting for a picture (NR has to be running)");
    else
    {
        const ImTextureID id = OverlayPreviewTexture(p.picture, p.generation, DXGI_FORMAT_R16G16B16A16_FLOAT);
        const float imageWidth = ImGui::GetContentRegionAvail().x;
        if (id != ImTextureID(0) && p.width != 0)
            ImGui::Image(ImTextureRef(id), ImVec2(imageWidth, imageWidth * float(p.height) / float(p.width)));
        ImGui::TextDisabled("%s", m.draft.preview == Preview::Output ? "What the model returns, before Pure NR+ adjustments"
                                                                     : "What the model sees");
    }
    if (have && p.haveStats)
    {
        if (!p.linearHdr)
            ImGui::TextDisabled("%s", "The histogram is available with linear HDR input.");
        else
        {
            // -12 to +6 EV of the -16 .. +8 EV histogram, 1/8 EV bins.
            constexpr int kFirst = (-12 - kNrPreviewEvMin) * int(kNrPreviewBinsPerEv);
            constexpr int kCount = 18 * int(kNrPreviewBinsPerEv);
            float values[kCount];
            float top = 1.0f;
            for (int i = 0; i < kCount; ++i)
            {
                values[i] = float(p.histogram[kFirst + i]);
                if (values[i] > top)
                    top = values[i];
            }
            ImGui::PlotHistogram("##histogram", values, kCount, 0, nullptr, 0.0f, top, ImVec2(-FLT_MIN, fs * 4.0f));
            const ImVec2 min = ImGui::GetItemRectMin();
            const ImVec2 max = ImGui::GetItemRectMax();
            ImDrawList* draw = ImGui::GetWindowDrawList();
            const float whiteX = min.x + (max.x - min.x) * (12.0f / 18.0f);
            const float shoulderEv = p.shoulder > 0.0f ? log2f(p.shoulder) : -12.0f;
            const float shoulderX = min.x + (max.x - min.x) * ((shoulderEv + 12.0f) / 18.0f);
            draw->AddLine(ImVec2(whiteX, min.y), ImVec2(whiteX, max.y), ImGui::GetColorU32(ImGuiCol_Text, 0.8f), 1.0f);
            draw->AddLine(ImVec2(shoulderX, min.y), ImVec2(shoulderX, max.y), MenuToneU32(MenuTone::Accent, 0.8f),
                          1.0f);
            ImGui::TextDisabled("%s", "Range -12 to +6 EV. White marks 0 EV. The coloured line marks the shoulder.");
            const float pixels = p.pixels != 0 ? float(p.pixels) : 1.0f;
            ImGui::Text("White %.4g   In shoulder %.1f%%\nCompressed 3+ EV %.1f%%   Crushed %.1f%%", p.white,
                        100.0f * float(p.inShoulder) / pixels, 100.0f * float(p.heavy) / pixels,
                        100.0f * float(p.dark) / pixels);
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::End();
}
} // namespace

bool MenuPanelListening() { return g_listening >= 0 || g_editingValue; }

void MenuPanelCancelInput()
{
    g_listening = -1;
    g_editingValue = false;
    g_dragId = 0;
    g_dragEdited = false;
}

#ifdef BZ_MENU_TEST
bool MenuItemDisabled(const char* key)
{
    for (unsigned i = 0; i < g_itemCount; ++i)
        if (g_items[i].frame == g_frame && strcmp(g_items[i].key, key) == 0)
            return g_items[i].disabled;
    return false;
}

bool MenuItemRect(const char* key, float* x0, float* y0, float* x1, float* y1)
{
    for (unsigned i = 0; i < g_itemCount; ++i)
    {
        if (strcmp(g_items[i].key, key) != 0 || g_items[i].frame != g_frame)
            continue;
        *x0 = g_items[i].min.x;
        *y0 = g_items[i].min.y;
        *x1 = g_items[i].max.x;
        *y1 = g_items[i].max.y;
        return true;
    }
    return false;
}
#endif

void MenuDraw()
{
#ifdef BZ_MENU_TEST
    ++g_frame;
#endif
    MenuModel& m = MenuModelLocked();
    Settings& d = m.draft;
    const float fs = ImGui::GetFontSize();
    const ImGuiIO& io = ImGui::GetIO();
    NrStatusState st = {};
    const bool haveStatus = NrStatus(&st);
    bool commit = false;
    const char* why = "panel";
    g_dragStep = false;
    g_dragEnded = false;
    g_editingValue = false;

    const float margin = 1.25f * fs;
    const float width = std::fmin(30.0f * fs, io.DisplaySize.x - 2.0f * margin);
    ImGui::SetNextWindowPos(ImVec2(margin, margin), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, io.DisplaySize.y - 2.0f * margin));
    const bool open = ImGui::Begin("Banana-Zero", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
    bool skyVisible = false, close = false;
    if (open)
    {
        const Page page = Pages();
        if (page != Page::Settings)
            g_listening = -1;
        const bool blocked = st.Blocked();
        CompareBar(m, commit, why, st);
        Pipeline(m, st, haveStatus, commit);
        InputLine(m, st, haveStatus);
        const bool canFixModel = !st.off && st.block == NrBlock::Model && page == Page::Model;
        ImGui::BeginDisabled(blocked && page != Page::Settings && !canFixModel);
        switch (page)
        {
        case Page::Pure:
            PurePage(m, st, haveStatus, commit);
            break;
        case Page::Model:
            skyVisible = ModelPage(m, st, haveStatus, commit);
            break;
        case Page::Settings:
            SettingsPage(d, st, haveStatus, commit, why);
            break;
        }
        ImGui::EndDisabled();

        ImGui::Separator();
        StatusLine(m, st, haveStatus);
        AlignRight(5.0f * fs);
        close = ImGui::Button("Close", ImVec2(5.0f * fs, 0));
        Record("Close");
    }
    else
        g_listening = -1;
    ImGui::End();

    if (!skyVisible && d.showSky)
    {
        d.showSky = false;
        commit = true;
    }
    if (commit)
        MenuCommitLocked(why); // a step of a drag in the same frame goes with it
    else if (g_dragStep)
        MenuDragStepLocked();
    if (g_dragEnded)
        MenuDragEndedLocked();
    if (close)
        MenuCloseLocked();
    else if (open && !st.Blocked() && !st.inputs.previewFailed && d.preview != Preview::Off && d.enabled && !m.abOff)
        PreviewWindow(m);
}
