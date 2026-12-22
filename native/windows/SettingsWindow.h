// SPDX-License-Identifier: GPL-2.0-or-later
// The app's options and the window that changes them.
#pragma once
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QSettings>
#include <QSlider>
#include <QVBoxLayout>
#include <algorithm>
#include <functional>

// Kept between starts (HKCU\Software\PS3 XMB). Every change is saved at once.
struct Options {
    int month = 0;              // 1-12, 0 follows the calendar
    double hour = -1;           // 0-24, negative follows the clock
    int sparkleAmount = 100, sparkles = 100;   // number and intensity, percent of the console's
    bool cursor = true;
    int frameRate = 60;
    bool pauseFullscreen = true, pauseMaximized = false, pauseBattery = false;
    bool checkUpdates = true;

    void load() {
        month = std::clamp(store_.value("Month", month).toInt(), 0, 12);
        hour = store_.value("Hour", hour).toDouble();
        sparkleAmount = std::clamp(store_.value("SparkleAmount", sparkleAmount).toInt(), 0, 200);
        sparkles = std::clamp(store_.value("Sparkles", sparkles).toInt(), 0, 200);
        cursor = store_.value("Cursor", cursor).toBool();
        frameRate = std::clamp(store_.value("FrameRate", frameRate).toInt(), 10, 60);
        pauseFullscreen = store_.value("PauseFullscreen", pauseFullscreen).toBool();
        pauseMaximized = store_.value("PauseMaximized", pauseMaximized).toBool();
        pauseBattery = store_.value("PauseBattery", pauseBattery).toBool();
        checkUpdates = store_.value("CheckUpdates", checkUpdates).toBool();
    }
    template<class T> void set(T& option, const T& value, const char* key) { option = value; store_.setValue(key, value); }
    // The daily update check: when it last got an answer, and the version it last told about.
    QDateTime lastUpdateCheck() const { return QDateTime::fromString(store_.value("LastUpdateCheck").toString(), Qt::ISODate); }
    void setLastUpdateCheck(const QDateTime& time) { store_.setValue("LastUpdateCheck", time.toString(Qt::ISODate)); }
    QString announcedVersion() const { return store_.value("AnnouncedVersion").toString(); }
    void setAnnouncedVersion(const QString& version) { store_.setValue("AnnouncedVersion", version); }
private:
    QSettings store_{"PS3 XMB", "PS3 XMB"};
};

class SettingsWindow final : public QDialog {
public:
    struct Actions {
        std::function<void()> changed;             // an option has a new value
        std::function<bool()> startsWithWindows;   // empty where there is no such thing
        std::function<bool(bool)> setStartWithWindows;
        std::function<void()> checkForUpdates;
    };
    SettingsWindow(Options& options, Actions actions, const QString& version) : options_(options), actions_(std::move(actions)) {
        setWindowTitle("PS3 XMB settings");
        auto* layout = new QVBoxLayout(this);

        auto* look = form(layout, "Background");
        auto* month = new QComboBox;
        month->addItem("Follow the calendar");
        for (int m = 1; m <= 12; ++m) month->addItem(QLocale().standaloneMonthName(m));
        month->setCurrentIndex(options.month);
        connect(month, &QComboBox::currentIndexChanged, this, [this](int m) { set(options_.month, m, "Month"); });
        look->addRow("Month colour", month);
        auto* hour = new QComboBox;
        const std::pair<const char*, double> times[] = {{"Follow the clock", -1}, {"Night (0:00)", 0}, {"Dawn (6:00)", 6},
            {"Morning (9:00)", 9}, {"Day (12:00)", 12}, {"Afternoon (15:00)", 15}, {"Dusk (18:00)", 18}, {"Evening (21:00)", 21}};
        for (const auto& [label, value] : times) hour->addItem(label, value);
        hour->setCurrentIndex(std::max(0, hour->findData(options.hour)));
        connect(hour, &QComboBox::currentIndexChanged, this, [this, hour] { set(options_.hour, hour->currentData().toDouble(), "Hour"); });
        look->addRow("Time of day", hour);
        const auto percent = [](int v) { return v ? QString("%1%").arg(v) : QString("Off"); };
        look->addRow("Sparkles", slider(0, 200, 5, options.sparkleAmount, percent, [this](int v) { set(options_.sparkleAmount, v, "SparkleAmount"); }));
        look->addRow("Sparkle intensity", slider(0, 200, 5, options.sparkles, percent, [this](int v) { set(options_.sparkles, v, "Sparkles"); }));
        look->addRow(QString(), check("Cursor moves the sparkles (not on the console)", options.cursor, "Cursor"));

        auto* speed = form(layout, "Performance");
        speed->addRow("Frame rate", slider(10, 60, 1, options.frameRate, [](int v) { return QString("%1 fps").arg(v); },
                                           [this](int v) { set(options_.frameRate, v, "FrameRate"); }));
        speed->addRow("Pause", check("Behind fullscreen apps and games", options.pauseFullscreen, "PauseFullscreen"));
        speed->addRow(QString(), check("When a window is maximized on any screen", options.pauseMaximized, "PauseMaximized"));
        speed->addRow(QString(), check("On battery power", options.pauseBattery, "PauseBattery"));
        speed->addRow(QString(), note("It always pauses when windows cover every screen, the PC is locked\nor the displays are off."));

        auto* start = form(layout, "Start-up and updates");
        if (actions_.startsWithWindows) {
            autostart_ = new QCheckBox("Start with Windows");
            connect(autostart_, &QCheckBox::clicked, this, [this](bool on) {
                const bool done = actions_.setStartWithWindows(on);
                autostartNote_->setText("Windows refused the change. The log (ps3-xmb.log) says more.");
                autostartNote_->setVisible(!done);
                autostart_->setChecked(actions_.startsWithWindows());
            });
            start->addRow(autostart_);
            start->addRow(autostartNote_ = note(QString()));
            autostartNote_->hide();
        }
        start->addRow(check("Look for a new version once a day", options.checkUpdates, "CheckUpdates"));
        auto* row = new QHBoxLayout;
        update_ = new QLabel("Version " + version);
        update_->setOpenExternalLinks(true);
        checkNow_ = new QPushButton("Check now");
        connect(checkNow_, &QPushButton::clicked, this, [this] { actions_.checkForUpdates(); });
        row->addWidget(update_, 1);
        row->addWidget(checkNow_);
        start->addRow(row);

        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        layout->addWidget(buttons);
        layout->setSizeConstraint(QLayout::SetFixedSize);
    }
    void open() override {
        // Task Manager can change this one behind our back.
        if (autostart_) autostart_->setChecked(actions_.startsWithWindows());
        show();
        raise();
        activateWindow();
    }
    void showUpdateStatus(const QString& html, bool busy) { update_->setText(html); checkNow_->setEnabled(!busy); }

private:
    template<class T> void set(T& option, T value, const char* key) { options_.set(option, value, key); actions_.changed(); }
    static QFormLayout* form(QVBoxLayout* layout, const QString& title) {
        auto* box = new QGroupBox(title);
        layout->addWidget(box);
        return new QFormLayout(box);
    }
    static QLabel* note(const QString& text) {
        auto* label = new QLabel(text);
        label->setEnabled(false);
        return label;
    }
    QCheckBox* check(const QString& text, bool& option, const char* key) {
        auto* box = new QCheckBox(text);
        box->setChecked(option);
        connect(box, &QCheckBox::toggled, this, [this, &option, key](bool on) { set(option, on, key); });
        return box;
    }
    // A slider with its value next to it, snapped to `step`.
    QWidget* slider(int from, int to, int step, int value, std::function<QString(int)> label, std::function<void(int)> changed) {
        auto* row = new QWidget;
        auto* layout = new QHBoxLayout(row);
        layout->setContentsMargins(0, 0, 0, 0);
        auto* bar = new QSlider(Qt::Horizontal);
        bar->setRange(from, to);
        bar->setSingleStep(step);
        bar->setPageStep(step * 5);
        bar->setValue(value);
        auto* text = new QLabel(label(value));
        const auto metrics = fontMetrics();
        bar->setMinimumWidth(metrics.averageCharWidth() * 32);
        text->setMinimumWidth(metrics.horizontalAdvance("200% "));
        layout->addWidget(bar, 1);
        layout->addWidget(text);
        connect(bar, &QSlider::valueChanged, this, [=](int v) {
            const int snapped = from + (v - from + step / 2) / step * step;
            if (snapped != v) { bar->setValue(snapped); return; }
            text->setText(label(v));
            changed(v);
        });
        return row;
    }
    Options& options_;
    Actions actions_;
    QCheckBox* autostart_ = nullptr;
    QLabel* autostartNote_ = nullptr;
    QLabel* update_;
    QPushButton* checkNow_;
};
