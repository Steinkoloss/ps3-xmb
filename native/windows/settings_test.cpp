// SPDX-License-Identifier: GPL-2.0-or-later
// The settings window (every control saves its option and says so) and the reading of GitHub's
// release answer. Run by tests/test_settings.py with the offscreen platform and its own HOME.
#include "SettingsWindow.h"
#include "UpdateCheck.h"
#include <QApplication>
#include <cstdio>

namespace {
int failures = 0;
void check(const char* name, bool ok) {
    if (!ok) { std::fprintf(stderr, "FAIL %s\n", name); ++failures; }
}
QCheckBox* box(QWidget& window, const QString& text) {
    for (auto* found : window.findChildren<QCheckBox*>()) if (found->text().startsWith(text)) return found;
    std::fprintf(stderr, "no check box \"%s\"\n", qPrintable(text));
    std::exit(1);
}
QByteArray release(const char* tag, const char* asset) {
    return QByteArray(R"({"tag_name":")") + tag + R"(","assets":[{"name":"ps3-xmb-installer.run"},{"name":")" + asset + R"("}]})";
}
}

int main(int argc, char** argv) {
    QApplication application(argc, argv);
    Options options;
    options.load();
    check("defaults", options.month == 0 && options.hour == -1 && options.frameRate == 60 && options.sparkleAmount == 100 &&
          options.cursor && options.pauseFullscreen && !options.pauseMaximized && options.checkUpdates);
    int changes = 0, updateChecks = 0;
    bool starts = false, refuse = false;
    SettingsWindow window(options, {[&] { ++changes; }, [&] { return starts; },
        [&](bool on) { if (!refuse) starts = on; return !refuse; }, [&] { ++updateChecks; }}, "1.2.3");
    window.open();
    check("opening changes nothing", changes == 0);

    const auto combos = window.findChildren<QComboBox*>();
    const auto sliders = window.findChildren<QSlider*>();
    check("controls", combos.size() == 2 && sliders.size() == 3);
    combos[0]->setCurrentIndex(12);
    combos[1]->setCurrentIndex(1);
    sliders[0]->setValue(33);   // snaps to steps of five
    sliders[1]->setValue(0);
    sliders[2]->setValue(24);
    box(window, "Cursor")->click();
    box(window, "Behind")->click();
    box(window, "When a window")->click();
    box(window, "On battery")->click();
    box(window, "Look for")->click();
    check("each change reported once", changes == 10);
    const auto now = QDateTime::fromString("2026-12-22T19:20:00Z", Qt::ISODate);
    check("never checked", !options.lastUpdateCheck().isValid());
    options.setLastUpdateCheck(now);
    check("last check", options.lastUpdateCheck() == now);
    Options stored;
    stored.load();
    check("month", stored.month == 12 && options.month == 12);
    check("hour", stored.hour == 0);
    check("sparkles", stored.sparkleAmount == 35 && stored.sparkles == 0);
    check("frame rate", stored.frameRate == 24);
    check("check boxes", !stored.cursor && !stored.pauseFullscreen && stored.pauseMaximized && stored.pauseBattery && !stored.checkUpdates);
    SettingsWindow again(stored, {[] {}, {}, {}, [] {}}, "1.2.3");
    check("shown as stored", again.findChildren<QComboBox*>()[0]->currentIndex() == 12 && again.findChildren<QComboBox*>()[1]->currentIndex() == 1 &&
          again.findChildren<QSlider*>()[0]->value() == 35 && again.findChildren<QSlider*>()[2]->value() == 24);

    box(window, "Start with")->click();
    check("autostart on", starts);
    refuse = true;
    box(window, "Start with")->click();
    check("refused change shown as it is", starts && box(window, "Start with")->isChecked());
    for (auto* button : window.findChildren<QPushButton*>()) if (button->text() == "Check now") button->click();
    check("check now", updateChecks == 1);

    const auto read = [](const QByteArray& json, const char* current) { return UpdateCheck::read(json, current); };
    check("newer", read(release("v0.10.0", "PS3-XMB-Setup.exe"), "0.9.1").version == "0.10.0");
    check("same", !read(release("v0.5.0", "PS3-XMB-Setup.exe"), "0.5.0").version && read(release("v0.5.0", "PS3-XMB-Setup.exe"), "0.5.0").error.isEmpty());
    check("older", !read(release("v0.5.0", "PS3-XMB-Setup.exe"), "0.6.0").version);
    check("Windows installer not there yet", !read(release("v0.6.0", "other"), "0.5.0").version);
    check("nonsense", !read("<html>", "0.5.0").error.isEmpty() && !read("{}", "0.5.0").error.isEmpty());
    return failures ? 1 : 0;
}
