// SPDX-License-Identifier: GPL-2.0-or-later
// Checks windows/DesktopState.h without Qt: the rectangle subtraction behind "windows cover
// every screen", then one pass over the live desktop (run under Wine or on Windows).
//   x86_64-w64-mingw32-g++ -std=c++17 -O2 -static -I native/windows
//       native/dev/desktop_state_check.cpp -ldwmapi -o desktop_state_check.exe
//   wine desktop_state_check.exe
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
    return failures ? 1 : 0;
}
