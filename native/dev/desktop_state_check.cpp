// SPDX-License-Identifier: GPL-2.0-or-later
// Checks windows/DesktopState.h and windows/Autostart.h without Qt: the rectangle subtraction
// behind "windows cover every screen", "Start with Windows" (under a name of its own, removed
// again), then one pass over the live desktop. Run under Wine or on Windows.
//   x86_64-w64-mingw32-g++ -std=c++17 -O2 -static -I native/windows
//       native/dev/desktop_state_check.cpp -ldwmapi -lole32 -luuid -o desktop_state_check.exe
//   wine desktop_state_check.exe
#include "Autostart.h"
#include "DesktopState.h"
#include <cstdio>

namespace {
int failures = 0;
long long area(const std::vector<RECT>& rects) {
    long long sum = 0;
    for (const RECT& r : rects) sum += (long long)(r.right - r.left) * (r.bottom - r.top);
    return sum;
}
void expect(const char* name, std::vector<RECT> screen, std::initializer_list<RECT> cuts, long long left) {
    for (const RECT& cut : cuts) desktop_state::subtract(screen, cut);
    const long long got = area(screen);
    if (got != left) { std::printf("FAIL %s: %lld px left, expected %lld\n", name, got, left); ++failures; }
    else std::printf("ok   %s\n", name);
}
void check(const char* name, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", name);
    failures += !ok;
}

void checkAutostart() {
    const std::wstring name = L"PS3 XMB check";
    const autostart::Entry entry(name);
    wchar_t program[MAX_PATH] = {}, other[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, program, MAX_PATH);
    GetWindowsDirectoryW(other, MAX_PATH);
    wcscat(other, L"\\explorer.exe");
    const auto exists = [&] { return GetFileAttributesW(entry.shortcut().c_str()) != INVALID_FILE_ATTRIBUTES; };
    const auto approve = [](const wchar_t* list, const std::wstring& value, BYTE state) {
        const BYTE data[12] = {state};
        RegSetKeyValueW(HKEY_CURRENT_USER, (std::wstring(autostart::approvedKey) + list).c_str(), value.c_str(), REG_BINARY, data, sizeof data);
    };
    const auto runValue = [&] {
        return RegGetValueW(HKEY_CURRENT_USER, autostart::runKey, name.c_str(), RRF_RT_ANY, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    };
    const auto addRunValue = [&] {
        const std::wstring command = L"\"" + std::wstring(program) + L"\"";
        RegSetKeyValueW(HKEY_CURRENT_USER, autostart::runKey, name.c_str(), REG_SZ, command.c_str(), DWORD((command.size() + 1) * sizeof(wchar_t)));
    };
    entry.disable();
    check("autostart: off", !entry.enabled(program) && !exists());
    entry.update(program);
    check("autostart: stays off", !entry.enabled(program) && !exists());
    check("autostart: switched on", entry.enable(program) && entry.enabled(program) && exists());
    approve(L"StartupFolder", name + L".lnk", 3);
    check("autostart: switched off in Task Manager", !entry.enabled(program));
    entry.update(program);
    check("autostart: left off", !entry.enabled(program));
    check("autostart: on again", entry.enable(program) && entry.enabled(program));
    approve(L"StartupFolder", name + L".lnk", 2);
    check("autostart: on in Task Manager", entry.enabled(program));
    entry.enable(other);
    check("autostart: starts another program", !entry.enabled(program));
    entry.update(program);
    check("autostart: follows the program", entry.enabled(program));
    check("autostart: switched off", entry.disable() && !entry.enabled(program) && !exists());
    addRunValue();
    entry.update(program);
    check("autostart: Run value becomes a shortcut", entry.enabled(program) && !runValue());
    entry.disable();
    addRunValue();
    approve(L"Run", name, 3);
    entry.update(program);
    check("autostart: disabled Run value goes away", !entry.enabled(program) && !exists() && !runValue());
    RegDeleteKeyValueW(HKEY_CURRENT_USER, (std::wstring(autostart::approvedKey) + L"StartupFolder").c_str(), (name + L".lnk").c_str());
}
}

int main() {
    const RECT screen{0, 0, 2560, 1400};
    expect("maximized window", {screen}, {{0, 0, 2560, 1400}}, 0);
    expect("larger than the screen", {screen}, {{-8, -8, 2568, 1408}}, 0);
    expect("two halves", {screen}, {{0, 0, 1280, 1400}, {1280, 0, 2560, 1400}}, 0);
    expect("four quarters", {screen}, {{0, 0, 1280, 700}, {1280, 0, 2560, 700}, {0, 700, 1280, 1400}, {1280, 700, 2560, 1400}}, 0);
    expect("gap of one column", {screen}, {{0, 0, 1279, 1400}, {1280, 0, 2560, 1400}}, 1400);
    expect("window in the middle", {screen}, {{100, 100, 200, 300}}, 2560LL * 1400 - 100 * 200);
    expect("window elsewhere", {screen}, {{3000, 0, 4000, 1000}}, 2560LL * 1400);
    expect("overlapping windows", {screen}, {{0, 0, 2000, 1400}, {1000, 0, 2560, 1400}}, 0);
    expect("corner left", {screen}, {{0, 0, 2560, 1000}, {0, 1000, 2000, 1400}}, 560LL * 400);

    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    checkAutostart();

    // Live desktop: every call runs and returns something sensible.
    desktop_state::watchDisplays();
    MSG message;
    for (int i = 0; i < 10; ++i) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        Sleep(20);
    }
    const auto covered = desktop_state::coverage();
    std::printf("screens %d, covered %d, locked %d, battery %d, displays off %d\n", covered.screens, covered.covered,
                desktop_state::sessionLocked(), desktop_state::onBattery(), bool(desktop_state::displaysOff()));
    if (covered.screens < 1) { std::printf("FAIL no screens\n"); ++failures; }
    const auto explorer = desktop_state::explorerTimes();
    std::printf("Explorer: known %d, up %.1f s, CPU %.1f s, icons %d\n", explorer.known, explorer.age, explorer.cpu, desktop_state::iconView() != nullptr);
    if (GetShellWindow()) {   // settled at once when it has been up for a while, within a minute otherwise
        desktop_state::ExplorerSettled settled;
        const ULONGLONG start = GetTickCount64();
        bool done = false;
        while (!(done = settled.poll()) && GetTickCount64() - start < 60000) Sleep(500);
        std::printf("Explorer settled after %.1f s\n", (GetTickCount64() - start) / 1e3);
        check("Explorer settles", done);
    }
    return failures ? 1 : 0;
}
