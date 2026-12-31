// The menu's glue (M3): the hotkeys, the model under one lock, the file writer. See menu.h.

#include "menu.h"

#include <windows.h>

#include <atomic>
#include <cmath>

#include "freeze.h"
#include "imgui.h"
#include "log.h"
#include "menu_model.h"
#include "nr_dx12.h"
#include "overlay_dx12.h"
#include "settings.h"
#include "settings_write.h"

#ifdef BZ_MENU_TEST
void MenuTestBeforeEvaluateLock();
void MenuTestBeforeWrite();
#endif

namespace
{
SRWLOCK g_lock = SRWLOCK_INIT; // the model, the edges, the overlay, ImGui (menu.h: MenuLock)
MenuModel g_model;
bool g_inited = false;
KeyEdge g_menuEdge;
KeyEdge g_toggleEdge;
KeyEdge g_freezeEdge;

// One writer drains the latest snapshot, including the last change at shutdown.
SRWLOCK g_writeLock = SRWLOCK_INIT;
CONDITION_VARIABLE g_writeReady = CONDITION_VARIABLE_INIT;
HANDLE g_writeThread = nullptr;
Settings g_writePending;
bool g_writeWanted = false;
// The file that was read could not be written, so the menu writes its own copy (settings.h, SettingsUserPath) for
// the rest of the session: the file that was read, with the menu's keys merged in. Being the newer of the two, the
// copy is what the next start reads.
std::atomic<bool> g_toCopy { false };

void WriteNow(const Settings& s)
{
    const wchar_t* path = SettingsPath();
    unsigned long error = 0;
    const char* step = "";
    if (!g_toCopy.load(std::memory_order_relaxed))
    {
        if (SettingsWriteIni(path, s, &error, nullptr, &step))
        {
            SettingsNoteWritten();
            Log("menu: wrote %ls", path);
            return;
        }
        Log("menu: could not write %ls (error %lu %s)", path, error, step);
    }
    wchar_t copy[MAX_PATH];
    if (!SettingsUserPath(copy, MAX_PATH, true) || _wcsicmp(copy, path) == 0)
        return; // no copy to be had, or the copy is the file that failed: said above
    if (SettingsWriteIni(copy, s, &error, path, &step))
    {
        if (!g_toCopy.exchange(true, std::memory_order_relaxed))
            Log("menu: wrote %ls instead; the next start reads it, being the newer", copy);
        else
            Log("menu: wrote %ls", copy);
    }
    else
        Log("menu: could not write %ls either (error %lu %s)", copy, error, step);
}

DWORD WINAPI Writer(void*)
{
    for (;;)
    {
        AcquireSRWLockExclusive(&g_writeLock);
        while (!g_writeWanted && g_writeThread != nullptr)
            SleepConditionVariableSRW(&g_writeReady, &g_writeLock, INFINITE, 0);
        const bool wanted = g_writeWanted;
        const Settings s = g_writePending;
        g_writeWanted = false;
        ReleaseSRWLockExclusive(&g_writeLock);
        if (!wanted)
            return 0;
#ifdef BZ_MENU_TEST
        MenuTestBeforeWrite();
#endif
        WriteNow(s);
    }
}

// Called under the menu lock. The writer never takes it.
void RequestWrite(const Settings& s)
{
    AcquireSRWLockExclusive(&g_writeLock);
    if (g_writeThread == nullptr)
        g_writeThread = CreateThread(nullptr, 0, &Writer, nullptr, 0, nullptr);
    g_writePending = s;
    g_writeWanted = g_writeThread != nullptr;
    ReleaseSRWLockExclusive(&g_writeLock);
    if (g_writeThread != nullptr)
        WakeConditionVariable(&g_writeReady);
    else
        WriteNow(s); // no thread to be had: here, then
}

// Under g_lock. Publishes the draft and logs what changed.
void CommitLocked(const char* why)
{
    // A user edit supersedes a pending reading. A cancelled generation can
    // never overwrite a later slider drag, A/B toggle or file reload.
    g_model.whiteStatus = NrWhite::State::Idle;
    if (g_model.published.autoWhites)
        g_model.draft.autoWhites = false;
    if (!g_model.open || g_model.abOff || !g_model.draft.enabled || g_model.draft.detailStrength <= 0.0f)
        g_model.draft.autoWhites = g_model.draft.showSky = false;
    const Settings before = g_model.published;
    const Settings after = MenuModelCommit(&g_model, LogClock(), &SettingsPublish);
    char diff[512];
    SettingsDiff(before, after, diff, sizeof diff);
    if (!diff[0] && before.autoWhites != after.autoWhites)
        Log("menu: auto whites %s (settings #%u)", after.autoWhites ? "requested" : "ended", after.generation);
    else if (!diff[0] && before.showSky != after.showSky)
        Log("menu: sky overlay %s", after.showSky ? "on" : "off");
    else
        Log("menu%s%s: %s", why != nullptr ? " " : "", why != nullptr ? why : "", diff[0] != '\0' ? diff : "no change");
}

constexpr double kWhiteTimeout = 5.0;

void ReadWhiteResult(double now)
{
    if (!g_model.draft.autoWhites) return;
    const auto result = now - g_model.lastCommitAt >= kWhiteTimeout
        ? NrWhite::Result{ NrWhite::State::Timeout, 0 } : NrWhite::Poll(g_model.generation);
    if (result.state == NrWhite::State::Idle) return;
    if (result.state == NrWhite::State::Applied)
        g_model.draft.highlightProtection = float(result.percent);
    g_model.draft.autoWhites = false;
    CommitLocked("auto whites");
    g_model.whiteStatus = result.state;
}

// A slider being dragged: each step is published as it happens and the drag is logged once, when it ends.
Settings g_dragFrom;     // what was published before the drag's first step
bool g_dragging = false; // a step was published and the drag has not been logged yet

// Under g_lock. The drag ended (the mouse let go, or the menu closed under it): one line for all its steps.
void DragEndedLocked()
{
    if (!g_dragging)
        return;
    g_dragging = false;
    char diff[512];
    SettingsDiff(g_dragFrom, g_model.published, diff, sizeof diff);
    Log("menu slider: %s", diff[0] != '\0' ? diff : "back where it started");
}

// Under g_lock. `list` is the game's command list when there is one (the overlay learns the device from it).
void SetOpenLocked(bool open, ID3D12GraphicsCommandList* list)
{
    if (g_model.open == open)
        return;
    if (open && !OverlayOpen(list))
        return; // said why in the log; the hotkeys still work without a menu
    g_model.open = open;
    if (!open)
        DragEndedLocked();
    Log("menu: %s", open ? "opened" : "closed");
    if (!open)
    {
        MenuPanelCancelInput();
        OverlayClose();
        FreezeRequest(false); // a frozen frame never outlives the menu: it would look like a hang
        if (g_model.draft.showSky || g_model.draft.autoWhites)
            CommitLocked("test overlay off with the menu");
        if (MenuModelWriteDue(g_model, LogClock()))
        {
            RequestWrite(g_model.draft);
            MenuModelWritten(&g_model);
        }
    }
}

// The hotkeys count only while a window of this process is in front.
bool InFront()
{
    const HWND window = GetForegroundWindow();
    if (window == nullptr)
        return false;
    DWORD process = 0;
    GetWindowThreadProcessId(window, &process);
    return process == GetCurrentProcessId();
}

bool KeyDown(unsigned vk) { return vk != 0 && vk < 256 && (GetAsyncKeyState(int(vk)) & 0x8000) != 0; }
} // namespace

void MenuOnEvaluate(ID3D12GraphicsCommandList* list)
{
    const double now = LogClock();
#ifdef BZ_MENU_TEST
    MenuTestBeforeEvaluateLock();
#endif
    AcquireSRWLockExclusive(&g_lock);
    // A present may publish while we wait for the menu: read its settings only after taking the same lock.
    const Settings current = SettingsCurrent();
    if (current.generation == 0)
    {
        ReleaseSRWLockExclusive(&g_lock);
        return; // the file has not been read yet (the NR pass reads it on this same evaluation)
    }
    if (!g_inited)
    {
        MenuModelInit(&g_model, current);
        g_inited = true;
    }
    else if (MenuModelSync(&g_model, current))
        Log("menu: the file was read again, the menu follows it");

#ifdef BZ_CAPTURE
    // Exercise the same publication, readback and INI writer in the headless nrhost.
    // No environment trigger or test code in the shipping DLL.
    static unsigned evals{};
    if (++evals == 48 && !g_model.open && GetEnvironmentVariableW(L"BZ_TEST_AUTO_WHITES", nullptr, 0))
    {
        g_model.draft.autoWhites = true;
        MenuModelCommit(&g_model, now, &SettingsPublish);
    }
#endif
    ReadWhiteResult(now);

    const bool front = InFront();
    bool menuEdge = KeyEdgeUpdate(&g_menuEdge, front && KeyDown(g_model.draft.menuKey));
    bool toggleEdge = KeyEdgeUpdate(&g_toggleEdge, front && KeyDown(g_model.draft.toggleKey));
    bool freezeEdge = KeyEdgeUpdate(&g_freezeEdge, front && KeyDown(g_model.draft.freezeKey));
    if (MenuPanelListening())
        menuEdge = toggleEdge = freezeEdge = false; // the key goes to the binding
    if (menuEdge)
        SetOpenLocked(!g_model.open, list);
    if (toggleEdge || freezeEdge)
    {
        // Mirror the visible controls. Do not queue a freeze on an unavailable
        // frame, but always let the user release a freeze or leave A/B.
        NrStatusState status = {};
        NrStatus(&status);
        toggleEdge &= status.CanCompare(g_model.draft.enabled, g_model.abOff);
        freezeEdge &= status.CanFreeze(FreezeWanted());
    }
    if (toggleEdge)
    {
        g_model.abOff = !g_model.abOff;
        CommitLocked(g_model.abOff ? "A/B off" : "A/B on");
    }
    if (freezeEdge)
    {
        const bool freeze = !FreezeWanted();
        FreezeRequest(freeze);
        Log("menu: freeze %s", freeze ? "asked" : "released");
        if (freeze)
            SetOpenLocked(true, list);
    }
    if (MenuModelWriteDue(g_model, now))
    {
        RequestWrite(g_model.draft);
        MenuModelWritten(&g_model);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

MenuModel& MenuModelLocked() { return g_model; }

// The game can still present the menu while paused without evaluating DLSS.
// Expire the request here too so resuming cannot apply a different scene.
void MenuCheckWhiteTimeoutLocked()
{
    if (!g_model.draft.autoWhites) return;
    const double now = LogClock();
    if (now - g_model.lastCommitAt >= kWhiteTimeout && SettingsCurrent().generation == g_model.generation)
        ReadWhiteResult(now);
}

void MenuCommitLocked(const char* why) { CommitLocked(why); }

void MenuDragStepLocked()
{
    g_model.draft.autoWhites = false;
    g_model.whiteStatus = NrWhite::State::Idle;
    if (!g_dragging)
    {
        g_dragFrom = g_model.published;
        g_dragging = true;
    }
    MenuModelCommit(&g_model, LogClock(), &SettingsPublish);
}

void MenuDragEndedLocked() { DragEndedLocked(); }

void MenuCloseLocked() { SetOpenLocked(false, nullptr); }

void MenuLock() { AcquireSRWLockExclusive(&g_lock); }

void MenuUnlock() { ReleaseSRWLockExclusive(&g_lock); }

bool MenuTryLock(unsigned milliseconds)
{
    const ULONGLONG until = GetTickCount64() + milliseconds;
    while (!TryAcquireSRWLockExclusive(&g_lock))
    {
        if (GetTickCount64() >= until)
            return false;
        Sleep(0);
    }
    return true;
}

bool MenuKeyPressedInWindow(unsigned vk)
{
    AcquireSRWLockExclusive(&g_lock);
    const bool close = g_inited && g_model.open && !MenuPanelListening() &&
                       (vk == VK_ESCAPE || (vk != 0 && vk == g_model.draft.menuKey));
    if (close)
    {
        g_menuEdge.down = true; // the poll on the render thread must not see this press as a new one
        SetOpenLocked(false, nullptr);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return close;
}

void MenuKeys(unsigned* menuKey)
{
    AcquireSRWLockShared(&g_lock);
    *menuKey = g_model.draft.menuKey;
    ReleaseSRWLockShared(&g_lock);
}

void MenuSetOpen(bool open)
{
    AcquireSRWLockExclusive(&g_lock);
    if (g_inited)
        SetOpenLocked(open, nullptr);
    ReleaseSRWLockExclusive(&g_lock);
}

bool MenuIsOpen()
{
    AcquireSRWLockShared(&g_lock);
    const bool open = g_model.open;
    ReleaseSRWLockShared(&g_lock);
    return open;
}

void MenuBeforeCoreShutdown()
{
    AcquireSRWLockExclusive(&g_lock);
    OverlayRelease();
    if (g_inited)
    {
        g_model.open = false;
        if (g_model.draft.autoWhites || g_model.draft.showSky)
            CommitLocked("test overlay off with the menu");
        if (g_model.dirty)
        {
            if (g_writeThread != nullptr)
                RequestWrite(g_model.draft);
            else
                WriteNow(g_model.draft);
            MenuModelWritten(&g_model);
        }
        // A queued save already cleared dirty. Finish it even if the menu has no newer edit.
        if (g_writeThread != nullptr)
        {
            AcquireSRWLockExclusive(&g_writeLock);
            const HANDLE writer = g_writeThread;
            g_writeThread = nullptr;
            ReleaseSRWLockExclusive(&g_writeLock);
            WakeConditionVariable(&g_writeReady);
            WaitForSingleObject(writer, INFINITE);
            CloseHandle(writer);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

MenuRect MenuDrawnBounds(const ImDrawData* data, unsigned width, unsigned height)
{
    float x0 = 1.0e30f, y0 = 1.0e30f, x1 = -1.0e30f, y1 = -1.0e30f;
    for (int i = 0; data != nullptr && i < data->CmdLists.Size; ++i)
    {
        for (const ImDrawVert& v : data->CmdLists[i]->VtxBuffer)
        {
            x0 = v.pos.x < x0 ? v.pos.x : x0;
            y0 = v.pos.y < y0 ? v.pos.y : y0;
            x1 = v.pos.x > x1 ? v.pos.x : x1;
            y1 = v.pos.y > y1 ? v.pos.y : y1;
        }
    }
    if (!(x1 > x0 && y1 > y0))
        return {};
    auto held = [](float v, unsigned top) { return v < 0.0f ? 0L : v > float(top) ? long(top) : long(v); };
    const ImVec2 at = data->DisplayPos;
    return { held(std::floor(x0 - at.x), width), held(std::floor(y0 - at.y), height), held(std::ceil(x1 - at.x), width),
             held(std::ceil(y1 - at.y), height) };
}
