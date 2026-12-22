// SPDX-License-Identifier: GPL-2.0-or-later
// What the Windows desktop is doing, for pausing the wallpaper when nobody can see it:
// screens covered by windows, a locked session, displays switched off, battery power. And
// whether Explorer has finished starting after sign-in, for when to go behind the icons.
// Plain Win32 (no Qt) so dev/desktop_state_check.cpp can test it under MinGW and Wine.
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <dwmapi.h>
#include <atomic>
#include <cwchar>
#include <vector>

namespace desktop_state {

// Rectangles left of `area` after taking `cut` away (at most four).
inline void subtract(std::vector<RECT>& area, const RECT& cut) {
    std::vector<RECT> left;
    for (const RECT& r : area) {
        if (cut.right <= r.left || cut.left >= r.right || cut.bottom <= r.top || cut.top >= r.bottom) {
            left.push_back(r);
            continue;
        }
        if (cut.top > r.top) left.push_back({r.left, r.top, r.right, cut.top});
        if (cut.bottom < r.bottom) left.push_back({r.left, cut.bottom, r.right, r.bottom});
        const LONG top = cut.top > r.top ? cut.top : r.top, bottom = cut.bottom < r.bottom ? cut.bottom : r.bottom;
        if (cut.left > r.left) left.push_back({r.left, top, cut.left, bottom});
        if (cut.right < r.right) left.push_back({cut.right, top, r.right, bottom});
    }
    area.swap(left);
}

// A top-level window that hides what is behind it: shown, not minimized, not cloaked (other
// virtual desktops, suspended Store apps), not click-through or see-through (overlays), not
// part of the desktop itself.
inline bool opaqueWindow(HWND window) {
    if (!IsWindowVisible(window) || IsIconic(window)) return false;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) return false;
    const LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if (ex & WS_EX_TRANSPARENT) return false;
    if (ex & WS_EX_LAYERED) {
        // Per-pixel alpha windows (UpdateLayeredWindow) report nothing: count them as see-through.
        BYTE alpha = 0;
        DWORD flags = 0;
        COLORREF key = 0;
        if (!GetLayeredWindowAttributes(window, &key, &alpha, &flags)) return false;
        if ((flags & LWA_COLORKEY) || ((flags & LWA_ALPHA) && alpha < 255)) return false;
    }
    wchar_t name[64] = {};
    GetClassNameW(window, name, 64);
    return wcscmp(name, L"Progman") && wcscmp(name, L"WorkerW");
}

struct Coverage { int screens = 0, covered = 0; };

// Screens whose work area (without the taskbar) windows cover completely, by one maximized
// window or several side by side. `own` (the wallpaper in a normal window) does not count.
inline Coverage coverage(HWND own = nullptr) {
    struct Scan { HWND own; std::vector<std::vector<RECT>> visible; } scan{own, {}};
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
        MONITORINFO info{};
        info.cbSize = sizeof info;
        if (GetMonitorInfoW(monitor, &info))
            reinterpret_cast<Scan*>(data)->visible.push_back({info.rcWork});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&scan));
    EnumWindows([](HWND window, LPARAM data) -> BOOL {
        auto& scan = *reinterpret_cast<Scan*>(data);
        if (window == scan.own || !opaqueWindow(window)) return TRUE;
        RECT bounds{};
        // The visible frame, without the invisible resize borders around it.
        if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof bounds)) &&
            !GetWindowRect(window, &bounds))
            return TRUE;
        for (auto& screen : scan.visible) subtract(screen, bounds);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&scan));
    Coverage result;
    for (const auto& screen : scan.visible) {
        ++result.screens;
        if (screen.empty()) ++result.covered;
    }
    return result;
}

// The lock screen, sign-in screen or a UAC prompt is up (the input desktop is not ours).
inline bool sessionLocked() {
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) return true;
    wchar_t name[64] = {};
    const bool named = GetUserObjectInformationW(input, UOI_NAME, name, sizeof name, nullptr);
    CloseDesktop(input);
    return named && _wcsicmp(name, L"Default") != 0;
}

inline bool onBattery() {
    SYSTEM_POWER_STATUS power{};
    return GetSystemPowerStatus(&power) && power.ACLineStatus == 0;
}

// Displays off (power saving): Windows tells a window that asked for GUID_CONSOLE_DISPLAY_STATE.
inline std::atomic<bool>& displaysOff() { static std::atomic<bool> off{false}; return off; }
inline void watchDisplays() {
    static const GUID consoleDisplayState = {0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};
    WNDCLASSW type{};
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"PS3XmbDisplayState";
    type.lpfnWndProc = [](HWND window, UINT message, WPARAM w, LPARAM l) -> LRESULT {
        if (message == WM_POWERBROADCAST && w == PBT_POWERSETTINGCHANGE) {
            const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(l);
            if (IsEqualGUID(setting->PowerSetting, consoleDisplayState) && setting->DataLength >= sizeof(DWORD))
                displaysOff() = *reinterpret_cast<const DWORD*>(setting->Data) == 0;   // 0 off, 1 on, 2 dimmed
            return TRUE;
        }
        return DefWindowProcW(window, message, w, l);
    };
    RegisterClassW(&type);
    // A hidden top-level window: power notifications go to windows, and this one is never shown.
    HWND window = CreateWindowExW(0, type.lpszClassName, L"", 0, 0, 0, 0, 0, nullptr, nullptr, type.hInstance, nullptr);
    if (window) RegisterPowerSettingNotification(window, &consoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
}

// The window that holds the desktop icons: in Progman, or in a WorkerW once a wallpaper app split them.
inline HWND iconView() {
    HWND view = nullptr;
    EnumWindows([](HWND top, LPARAM result) -> BOOL {
        HWND found = FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr);
        if (found) *reinterpret_cast<HWND*>(result) = found;
        return !found;
    }, reinterpret_cast<LPARAM>(&view));
    return view;
}

// Seconds since Explorer (the process that owns the desktop) started, and its CPU time so far.
struct ExplorerTimes { bool known = false; double age = 0, cpu = 0; };
inline ExplorerTimes explorerTimes() {
    DWORD id = 0;
    GetWindowThreadProcessId(GetShellWindow(), &id);
    HANDLE process = id ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id) : nullptr;
    if (!process) return {};
    FILETIME created{}, ended{}, kernel{}, user{}, now{};
    const bool known = GetProcessTimes(process, &created, &ended, &kernel, &user);
    CloseHandle(process);
    GetSystemTimeAsFileTime(&now);
    const auto seconds = [](const FILETIME& t) { return ((ULONGLONG(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 1e7; };
    return {known, seconds(now) - seconds(created), seconds(kernel) + seconds(user)};
}

// Right after sign-in Explorer is busy loading the taskbar and icons. Starting then took up to 17 s
// for compiling the shaders and attaching to its desktop together (attaching ties the two threads
// to each other), and froze the icons and the sign-in animation meanwhile (issue #2). Poll this twice a second and go on once it returns true:
// at once when Explorer has been up for a while, otherwise when it is 12 s old (the reporter's
// PC was fine with 10-15 s), shows its taskbar and icons, and has been quiet for two seconds.
// A setup without a taskbar or icons (Wine, kiosks) is waited for until 30 s.
class ExplorerSettled {
public:
    static constexpr double startsWithin = 120, youngest = 12, complete = 30;
    static bool justStarted() {
        const auto now = explorerTimes();
        return now.known ? now.age < startsWithin : !GetShellWindow();
    }
    bool poll() {
        const auto now = explorerTimes();
        if (!now.known) return GetShellWindow() != nullptr;   // someone else's Explorer: nothing to go by
        if (now.age >= startsWithin) return true;
        HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
        const bool there = (taskbar && iconView()) || now.age >= complete;
        const bool answers = there && (!taskbar || answer(taskbar)) && answer(GetShellWindow());
        const bool idle = now.age > last_.age && now.cpu - last_.cpu < 0.1 * (now.age - last_.age);   // a tenth of a core
        quiet_ = last_.known && answers && idle ? quiet_ + 1 : 0;
        last_ = now;
        return now.age >= youngest && quiet_ >= 4;
    }
private:
    static bool answer(HWND window) { return SendMessageTimeoutW(window, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 100, nullptr) != 0; }
    ExplorerTimes last_;
    int quiet_ = 0;
};

}  // namespace desktop_state
#endif
