// SPDX-License-Identifier: GPL-2.0-or-later
// PS3 XMB wallpaper as a standalone app: one OpenGL window spanning every monitor, placed
// behind the desktop icons on Windows (the WorkerW layer that Explorer paints the wallpaper
// in), with a tray icon and a settings window. On first start it imports the renderer's data from Sony's PS3 system
// software (downloaded from Sony unless a PS3UPDAT.PUP is given) with the bundled Python.
//   ps3-xmb [--window] [--settings] [--import PS3UPDAT.PUP] [--snapshot frame.png]
// It needs OpenGL 4.3 from the graphics driver and says so when the driver has less.
#include "OriginalScene.h"
#include "Autostart.h"
#include "DesktopState.h"
#include "LocalClock.h"
#include "SettingsWindow.h"
#include "UpdateCheck.h"
#include <QApplication>
#include <QCommandLineParser>
#include <QCursor>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLockFile>
#include <QMenu>
#include <QMessageBox>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLWindow>
#include <QPainter>
#include <QPainterPath>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QSysInfo>
#include <QSystemTrayIcon>
#include <QTime>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

namespace {
QString dataDirectory() {
    return QDir(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)).filePath("ps3-xmb");
}
bool imported() { return QFile::exists(QDir(dataDirectory()).filePath("cpu/renderer-image.bin")); }
double hourNow() { return QTime::currentTime().msecsSinceStartOfDay() / 3.6e6; }

// Qt messages and errors go to ps3-xmb.log in the data directory (for problem reports).
void logMessage(QtMsgType, const QMessageLogContext&, const QString& message) {
    QDir().mkpath(dataDirectory());
    QFile log(QDir(dataDirectory()).filePath("ps3-xmb.log"));
    if (log.size() > (1 << 20)) log.remove();
    const auto line = (QDateTime::currentDateTime().toString(Qt::ISODateWithMs) + " " + message + "\n").toUtf8();
    if (log.open(QIODevice::Append | QIODevice::Text)) log.write(line);
    std::fputs(line.constData(), stderr);
}

#ifdef _WIN32
// A crash goes to the log with its code and where it happened (module + offset), so a report
// can be traced back to the source.
LONG WINAPI logCrash(EXCEPTION_POINTERS* info) {
    const auto address = reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress);
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(address), &module))
        GetModuleFileNameW(module, name, MAX_PATH);
    const wchar_t* base = wcsrchr(name, L'\\');
    qCritical("Crashed: exception %08lx at %ls+%llx", info->ExceptionRecord->ExceptionCode, base ? base + 1 : name,
              static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(module)));
    return EXCEPTION_CONTINUE_SEARCH;
}
// The window Explorer paints the wallpaper in, behind the icons. Asking Progman for 0x052C
// makes Explorer create it. Before Windows 11 24H2 it is a top-level WorkerW after the one that
// holds SHELLDLL_DefView. Since 24H2 the desktop is "raised": Progman (created with
// WS_EX_NOREDIRECTIONBITMAP) holds SHELLDLL_DefView and a WorkerW child; our window goes into
// Progman just behind the icon view, above that WorkerW, and must be a layered child to be
// composited at all (as Lively Wallpaper does).
struct DesktopLayer { HWND parent = nullptr, iconView = nullptr, worker = nullptr; bool raised = false; };
DesktopLayer desktopLayer() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return {};
    SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, nullptr);
    SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, nullptr);
    if (GetWindowLongPtrW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP)
        return {progman, FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr),
                FindWindowExW(progman, nullptr, L"WorkerW", nullptr), true};
    HWND worker = nullptr;
    EnumWindows([](HWND top, LPARAM result) -> BOOL {
        if (FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr))
            *reinterpret_cast<HWND*>(result) = FindWindowExW(nullptr, top, L"WorkerW", nullptr);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&worker));
    if (worker) return {worker, nullptr};
    return {progman, FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr)};
}
// For problem reports: Progman, its children (in z-order) and our window.
void logDesktop(HWND ours) {
    const auto describe = [](HWND window) {
        wchar_t name[64] = {};
        GetClassNameW(window, name, 64);
        RECT r{};
        GetWindowRect(window, &r);
        qInfo("  %ls %p: %s, style %08llx ex %08llx, %ld,%ld %ldx%ld", name, static_cast<void*>(window),
              IsWindowVisible(window) ? "visible" : "hidden",
              static_cast<unsigned long long>(GetWindowLongPtrW(window, GWL_STYLE)),
              static_cast<unsigned long long>(GetWindowLongPtrW(window, GWL_EXSTYLE)),
              r.left, r.top, r.right - r.left, r.bottom - r.top);
    };
    qInfo("Desktop windows:");
    if (HWND progman = FindWindowW(L"Progman", nullptr)) {
        describe(progman);
        for (HWND child = GetWindow(progman, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) describe(child);
    }
    qInfo("Ours:");
    describe(ours);
}
// A foreground window covering its whole monitor (a game, a video): pause to leave it the GPU.
// The desktop itself (Progman, WorkerW and their children, which includes our window) is not.
bool fullscreenAppInFront(WId own) {
    HWND front = GetForegroundWindow();
    if (!front || front == GetShellWindow() || front == HWND(own)) return false;
    HWND root = GetAncestor(front, GA_ROOT);
    wchar_t name[64] = {};
    GetClassNameW(root ? root : front, name, 64);
    if (!wcscmp(name, L"Progman") || !wcscmp(name, L"WorkerW")) return false;
    RECT window;
    MONITORINFO monitor{};
    monitor.cbSize = sizeof monitor;
    if (!GetWindowRect(front, &window) || !GetMonitorInfoW(MonitorFromWindow(front, MONITOR_DEFAULTTONEAREST), &monitor))
        return false;
    const bool covers = window.left <= monitor.rcMonitor.left && window.top <= monitor.rcMonitor.top &&
                        window.right >= monitor.rcMonitor.right && window.bottom >= monitor.rcMonitor.bottom;
    static HWND reported = nullptr;
    if (covers && front != reported) {   // for reports: which window paused the wallpaper
        reported = front;
        wchar_t frontName[64] = {}, title[128] = {};
        GetClassNameW(front, frontName, 64);
        GetWindowTextW(front, title, 128);
        qInfo("Fullscreen window in front: %ls \"%ls\"", frontName, title);
    }
    return covers;
}
#endif

QRect virtualDesktop() {
    QRect all;
    for (auto* screen : QGuiApplication::screens()) all = all.united(screen->geometry());
    return all;
}

class Wallpaper final : public QOpenGLWindow {
public:
    explicit Wallpaper(QString data, QString snapshot = {}) : data_(std::move(data)), snapshot_(std::move(snapshot)) {
        frameTimer_.setSingleShot(true);
        frameTimer_.setTimerType(Qt::PreciseTimer);
        QObject::connect(&frameTimer_, &QTimer::timeout, this, [this] { update(); });
        pace_.start();
    }
    ~Wallpaper() override { makeCurrent(); scene_.reset(); doneCurrent(); }
    void setPaused(bool paused) {
        if (paused == paused_) return;
        paused_ = paused;
        if (paused_) { frameTimer_.stop(); releaseTargets(); }
        else { clock_.restart(); due_ = pace_.nsecsElapsed(); update(); }
    }
    bool paused() const { return paused_; }
    // The window keeps its last picture; what it was drawn with goes back while nothing moves.
    void releaseTargets() {
        if (!scene_ || !isValid()) return;
        makeCurrent();
        scene_->releaseTargets();
        doneCurrent();
    }
    // The cursor nudging the flakes (not on the console) and a fixed month (1-12, 0 follows the
    // calendar) or hour (0-24, negative follows the clock).
    void setCursorPush(bool on) { cursorPush_ = on; }
    void setTime(int month, double hour) { month_ = month; hour_ = hour; minutes_.invalidate(); update(); }
    // Frames per second (10-60; the motion stays real-time) and the sparkles' number and intensity (1 = original).
    void setFrameRate(int rate) { frameRate_ = std::clamp(rate, 10, 60); }
    void setSparkleAmount(float amount) { sparkleAmount_ = amount; if (scene_) scene_->setSparkleAmount(amount); update(); }
    void setSparkles(float scale) { sparkles_ = scale; if (scene_) scene_->setSparkles(scale); update(); }
private:
    // Next frame: at the display's refresh rate (vsync paces it) or, below it, on a timer.
    void scheduleFrame() {
        const double refresh = screen() ? screen()->refreshRate() : 60;
        if (frameRate_ >= refresh - 0.5) { update(); return; }
        const qint64 now = pace_.nsecsElapsed();
        due_ = std::max(due_ + qint64(1e9 / frameRate_), now);
        frameTimer_.start(int((due_ - now) / 1000000));
    }
    bool event(QEvent* event) override {
        switch (event->type()) {
        case QEvent::Close: qInfo("Window: close requested"); break;
        case QEvent::Hide: qInfo("Window: hidden"); break;
        case QEvent::Expose: if (!exposed_) qInfo("Window: first shown (%s)", isExposed() ? "visible" : "not visible"); exposed_ = true; break;
        default: break;
        }
        return QOpenGLWindow::event(event);
    }
    bool exposed_ = false;
    void initializeGL() override {
        try {
            QElapsedTimer work;
            work.start();
            const QDir data(data_);
            scene_ = std::make_unique<OriginalScene>(data.filePath("shaders"), data.filePath("reference"),
                data.filePath("cpu"), QString(), "clock", month_ > 0 ? month_ : LocalClock::month(),
                hour_ >= 0 ? hour_ : hourNow());
            scene_->setSparkles(sparkles_);
            scene_->setSparkleAmount(sparkleAmount_);
            qInfo("Renderer ready after %.1f s", work.elapsed() / 1e3);   // files and shader compilation
            clock_.start();
        } catch (const std::exception& error) {
            qCritical("Could not start: %s", error.what());
            QMessageBox::critical(nullptr, "PS3 XMB", QString("The wallpaper could not start:\n%1").arg(error.what()));
            QApplication::exit(1);
        }
    }
    void paintGL() override {
        if (!scene_) return;
        try {
            if (!minutes_.isValid() || minutes_.elapsed() >= 60000) {   // follow the clock and month
                scene_->setTime(month_ > 0 ? month_ : LocalClock::month(), hour_ >= 0 ? hour_ : hourNow());
                minutes_.start();
            }
            const QPoint cursor = mapFromGlobal(QCursor::pos());
            if (cursorPush_ && QRect(QPoint(), size()).contains(cursor))
                scene_->setPointer(std::array<float,2>{2.0f * cursor.x() / width() - 1, 1 - 2.0f * cursor.y() / height()});
            else scene_->setPointer(std::nullopt);
            QElapsedTimer work;
            work.start();
            const auto size = this->size() * devicePixelRatio();
            scene_->advance(std::min(0.25, clock_.nsecsElapsed() / 1e9), size);
            clock_.restart();
            scene_->render(defaultFramebufferObject(), size);
            // Frame cost in the log every 600 frames.
            spent_ += work.nsecsElapsed();
            if (++counted_ == 600) {
                qInfo("%dx%d: %.2f ms per frame", size.width(), size.height(), spent_ / 600 / 1e6);
                spent_ = 0; counted_ = 0;
            }
            // Testing: save the 300th frame (about five seconds in) and quit.
            if (!snapshot_.isEmpty() && ++frames_ == 300) {
                grabFramebuffer().save(snapshot_);
                QTimer::singleShot(0, qApp, &QApplication::quit);
            }
        } catch (const std::exception& error) {
            scene_.reset();
            qCritical("Stopped: %s", error.what());
            QMessageBox::critical(nullptr, "PS3 XMB", QString("The wallpaper stopped:\n%1").arg(error.what()));
            QApplication::exit(1);
            return;
        }
        if (!paused_) scheduleFrame();
        else scene_->releaseTargets();
    }
    QString data_, snapshot_;
    QTimer frameTimer_;
    QElapsedTimer pace_;
    qint64 due_ = 0;
    int frameRate_ = 60;
    float sparkles_ = 1, sparkleAmount_ = 1;
    qint64 spent_ = 0;
    unsigned counted_ = 0;
    unsigned frames_ = 0;
    std::unique_ptr<OriginalScene> scene_;
    QElapsedTimer clock_, minutes_;
    bool paused_ = false, cursorPush_ = true;
    int month_ = 0;
    double hour_ = -1;
};

// First start: take the renderer's data from Sony's PS3 system software with the bundled
// importer (tools/import_data.py) and Python.
class ImportDialog final : public QDialog {
public:
    explicit ImportDialog(QString firmware) {
        setWindowTitle("PS3 XMB");
        auto* layout = new QVBoxLayout(this);
        text_ = new QLabel(firmware.isEmpty()
            ? "The wallpaper is drawn by the PS3's own renderer, so it needs a few files from Sony's free\n"
              "PS3 system software. Download it from Sony now (about 200 MB, deleted afterwards)?"
            : "Importing the renderer's data from " + firmware + "...");
        layout->addWidget(text_);
        progress_ = new QProgressBar;
        progress_->setRange(0, 100);
        progress_->hide();
        layout->addWidget(progress_);
        auto* buttons = new QHBoxLayout;
        download_ = new QPushButton("Download from Sony");
        auto* choose = new QPushButton("Use a PS3UPDAT.PUP...");
        cancel_ = new QPushButton("Cancel");
        buttons->addWidget(download_); buttons->addWidget(choose); buttons->addStretch(); buttons->addWidget(cancel_);
        layout->addLayout(buttons);
        connect(download_, &QPushButton::clicked, this, [this] { start(QString()); });
        connect(choose, &QPushButton::clicked, this, [this] {
            const auto file = QFileDialog::getOpenFileName(this, "PS3 system software", QString(), "PS3UPDAT.PUP (*.PUP *.pup)");
            if (!file.isEmpty()) start(file);
        });
        connect(cancel_, &QPushButton::clicked, this, [this] { process_.kill(); reject(); });
        connect(&process_, &QProcess::readyReadStandardOutput, this, [this] { output(process_.readAllStandardOutput()); });
        connect(&process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            if (status == QProcess::NormalExit && code == 0 && imported()) { accept(); return; }
            text_->setText("The import failed:\n" + QString::fromUtf8(process_.readAllStandardError()).trimmed().right(600));
            download_->setEnabled(true);
        });
        if (!firmware.isEmpty()) QTimer::singleShot(0, this, [this, firmware] { start(firmware); });
    }
private:
    void start(const QString& firmware) {
        const QDir app(QCoreApplication::applicationDirPath());
#ifdef _WIN32
        const QString python = app.filePath("python/python.exe");
#else
        const QString python = "python3";
#endif
        QStringList arguments{app.filePath("tools/import_data.py")};
        if (!firmware.isEmpty()) arguments << firmware;
        arguments << "--output" << dataDirectory();
        download_->setEnabled(false);
        progress_->show();
        text_->setText("Starting...");
        process_.start(python, arguments);
    }
    void output(const QByteArray& bytes) {
        for (const auto& part : QString::fromUtf8(bytes).split(QRegularExpression("[\r\n]"), Qt::SkipEmptyParts)) {
            const auto percent = QRegularExpression("(\\d+)%").match(part);
            if (percent.hasMatch()) progress_->setValue(percent.captured(1).toInt());
            text_->setText(part.trimmed());
        }
    }
    QLabel* text_;
    QProgressBar* progress_;
    QPushButton *download_, *cancel_;
    QProcess process_;
};

QIcon trayIcon() {
    QPixmap pixmap(64, 64);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setBrush(QColor(20, 60, 140));
    painter.setPen(Qt::NoPen);
    painter.drawRoundedRect(2, 2, 60, 60, 12, 12);
    QPainterPath wave;
    wave.moveTo(6, 40);
    wave.cubicTo(22, 18, 40, 52, 58, 26);
    painter.setPen(QPen(QColor(230, 240, 255), 5, Qt::SolidLine, Qt::RoundCap));
    painter.drawPath(wave);
    return QIcon(pixmap);
}

#ifdef _WIN32
std::wstring programPath() { return QDir::toNativeSeparators(QCoreApplication::applicationFilePath()).toStdWString(); }
const autostart::Entry& autostartEntry() { static const autostart::Entry entry(L"PS3 XMB"); return entry; }
bool startsWithWindows() { return autostartEntry().enabled(programPath()); }
bool setStartWithWindows(bool on) {
    const bool done = on ? autostartEntry().enable(programPath()) : autostartEntry().disable();
    const DWORD error = GetLastError();
    const auto shortcut = QString::fromStdWString(autostartEntry().shortcut());
    if (done) qInfo("Start with Windows switched %s", on ? "on" : "off");
    else qWarning("Start with Windows could not be switched %s (%s, error %lu)", on ? "on" : "off", qPrintable(shortcut), error);
    return done;
}

// Started at sign-in: leave Explorer alone until its taskbar and icons are up.
void waitForExplorer() {
    if (!desktop_state::ExplorerSettled::justStarted()) return;
    qInfo("Explorer has just started: waiting until it has settled");
    desktop_state::ExplorerSettled explorer;
    QElapsedTimer waited;
    waited.start();
    bool settled = false;
    while (!(settled = explorer.poll()) && waited.elapsed() < 60000) {
        QEventLoop pause;
        QTimer::singleShot(500, &pause, &QEventLoop::quit);
        pause.exec();
    }
    qInfo("%s after %.1f s", settled ? "Explorer has settled" : "Explorer is still busy, going on anyway", waited.elapsed() / 1e3);
}
#endif

// Back to the normal wallpaper when the app ends (Explorer repaints its layer).
void restoreDesktop() {
#ifdef _WIN32
    wchar_t path[MAX_PATH] = {};
    if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0))
        SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, path, SPIF_SENDCHANGE);
#endif
}
}

int main(int argc, char** argv) {
    // Desktop pixels as they are: the window spans monitors of different scale factors.
    qputenv("QT_ENABLE_HIGHDPI_SCALING", "0");
    QSurfaceFormat format;
    format.setVersion(4, 3);
    format.setProfile(QSurfaceFormat::CoreProfile);
    format.setDepthBufferSize(0);   // nothing here uses them, and they take 5 bytes per pixel
    format.setStencilBufferSize(0);
    format.setSwapInterval(1);
    QSurfaceFormat::setDefaultFormat(format);
    qInstallMessageHandler(logMessage);
#ifdef _WIN32
    SetUnhandledExceptionFilter(logCrash);
#endif
    QApplication application(argc, argv);
    application.setApplicationName("PS3 XMB");
    qInfo("PS3 XMB starting (%s)", qPrintable(QSysInfo::prettyProductName()));
    application.setQuitOnLastWindowClosed(false);
    QCommandLineParser parser;
    parser.setApplicationDescription("PS3 XMB wave background as the desktop wallpaper.");
    parser.addHelpOption();
    parser.addOptions({{"window", "Show in a normal window instead of behind the desktop icons"},
                       {"import", "Import from this PS3UPDAT.PUP instead of downloading", "file"},
                       {"settings", "Open the settings window"},
                       {"snapshot", "Testing: save the 300th frame to this PNG file and quit", "file"}});
    parser.process(application);

    QLockFile lock(QDir(QDir::tempPath()).filePath("ps3-xmb.lock"));
    if (!lock.tryLock(100)) {   // already running: say so instead of starting a second copy
        qInfo("Already running");
#ifdef _WIN32
        // Two autostart entries at sign-in (ours and one made by hand): nobody asked for a message.
        if (desktop_state::ExplorerSettled::justStarted()) return 0;
#endif
        QMessageBox::information(nullptr, "PS3 XMB", "PS3 XMB is already running.\n\nIts icon is in the system tray "
            "(the ^ arrow next to the clock): right-click it for the settings, to pause or to quit.");
        return 0;
    }

    if (!imported() || parser.isSet("import")) {
        ImportDialog dialog(parser.value("import"));
        if (dialog.exec() != QDialog::Accepted) return 0;
#ifdef _WIN32
        if (!startsWithWindows()) setStartWithWindows(true);   // default on, switch off in the settings
#endif
    }
#ifdef _WIN32
    autostartEntry().update(programPath());
    qInfo("Start with Windows: %s", startsWithWindows() ? "on" : "off");
    if (!parser.isSet("window") && !parser.isSet("snapshot")) waitForExplorer();
#endif

    // OpenGL 4.3 first: without it the window would stay empty, so say what is missing.
    {
        QOffscreenSurface surface;
        surface.create();
        QOpenGLContext probe;
        const bool created = probe.create() && probe.makeCurrent(&surface);
        const auto version = created ? probe.format().version() : qMakePair(0, 0);
        if (created) {
            auto* gl = probe.functions();
            qInfo("OpenGL %s, %s, %s", reinterpret_cast<const char*>(gl->glGetString(GL_VERSION)),
                  reinterpret_cast<const char*>(gl->glGetString(GL_RENDERER)), reinterpret_cast<const char*>(gl->glGetString(GL_VENDOR)));
            probe.doneCurrent();
        }
        if (version < qMakePair(4, 3)) {
            const auto message = created
                ? QString("Your graphics driver offers OpenGL %1.%2; the wallpaper needs OpenGL 4.3.").arg(version.first).arg(version.second)
                : QString("The graphics driver gave no OpenGL at all; the wallpaper needs OpenGL 4.3.");
            const auto advice = "\n\nInstall or update the driver for your graphics card from AMD, NVIDIA or Intel "
                "(any GPU from about 2012 on has OpenGL 4.3). Virtual machines and Remote Desktop sessions usually don't provide it.";
            qCritical("%s", qPrintable(message));
            QMessageBox::critical(nullptr, "PS3 XMB", message + advice);
            return 1;
        }
    }

    qInfo("Creating the wallpaper window");
    Wallpaper wallpaper(dataDirectory(), parser.value("snapshot"));
    const QRect desktop = virtualDesktop();
#ifdef _WIN32
    const auto layer = parser.isSet("window") ? DesktopLayer{} : desktopLayer();
    if (layer.parent) {
        wallpaper.setFlags(Qt::FramelessWindowHint);
        if (layer.raised) {
            // A layered child before it is parented (DWM composites it under Progman's
            // NOREDIRECTIONBITMAP surface only then).
            wallpaper.create();
            HWND own = HWND(wallpaper.winId());
            SetWindowLongPtrW(own, GWL_EXSTYLE, GetWindowLongPtrW(own, GWL_EXSTYLE) | WS_EX_LAYERED);
            SetLayeredWindowAttributes(own, 0, 255, LWA_ALPHA);
        }
        wallpaper.setParent(QWindow::fromWinId(WId(layer.parent)));
        wallpaper.setGeometry(0, 0, desktop.width(), desktop.height());
        wallpaper.show();
        HWND own = HWND(wallpaper.winId());
        if (layer.raised && !(GetWindowLongPtrW(own, GWL_EXSTYLE) & WS_EX_LAYERED)) {
            SetWindowLongPtrW(own, GWL_EXSTYLE, GetWindowLongPtrW(own, GWL_EXSTYLE) | WS_EX_LAYERED);
            SetLayeredWindowAttributes(own, 0, 255, LWA_ALPHA);
        }
        // Progman's client area starts at the virtual screen's corner.
        SetWindowPos(own, nullptr, 0, 0, GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (layer.iconView)
            SetWindowPos(own, layer.iconView, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (layer.worker && GetWindow(layer.parent, GW_CHILD) && GetWindow(GetWindow(layer.parent, GW_CHILD), GW_HWNDLAST) != layer.worker)
            SetWindowPos(layer.worker, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        logDesktop(own);
        wchar_t parent[64] = {};
        GetClassNameW(GetParent(HWND(wallpaper.winId())), parent, 64);
        qInfo("Behind the desktop icons: parent %ls%s%s, %dx%d", parent, layer.raised ? " (raised desktop)" : "",
              layer.iconView ? " (below the icon view)" : "", desktop.width(), desktop.height());
    } else
#endif
    {
        if (!parser.isSet("window")) qWarning("No desktop layer found: showing a normal window");
        wallpaper.setTitle("PS3 XMB");
        wallpaper.resize(parser.isSet("window") ? QSize(1280, 720) : desktop.size());
        wallpaper.show();
    }

    qInfo("Window shown; starting the tray icon");
    Options options;
    options.load();
    const auto apply = [&] {
        wallpaper.setTime(options.month, options.hour);
        wallpaper.setSparkleAmount(options.sparkleAmount / 100.0f);
        wallpaper.setSparkles(options.sparkles / 100.0f);
        wallpaper.setCursorPush(options.cursor);
        wallpaper.setFrameRate(options.frameRate);
    };
    apply();

    QSystemTrayIcon tray(trayIcon());
    QMenu menu;
    auto* openSettings = menu.addAction("Settings...");
    menu.setDefaultAction(openSettings);
    auto* pause = menu.addAction("Pause");
    pause->setCheckable(true);
    auto* download = menu.addAction(QString());   // shown once there is a newer version
    download->setVisible(false);
    menu.addSeparator();
    auto* quit = menu.addAction("Quit");
    tray.setContextMenu(&menu);
    tray.setToolTip("PS3 XMB");
    tray.show();
    const bool testing = parser.isSet("snapshot");
    if (!testing)
        tray.showMessage("PS3 XMB", "The PS3 background is running. Right-click this icon for the settings, to pause or to quit.",
                         QSystemTrayIcon::Information, 6000);
    QObject::connect(quit, &QAction::triggered, &application, &QApplication::quit);

    UpdateCheck updates(PS3_XMB_VERSION);
    SettingsWindow* settings = nullptr;
    bool updateMessage = false;   // the last tray message was about an update: a click opens the download page
    const auto openDownload = [] { QDesktopServices::openUrl(QUrl(releasesPage)); };
    const auto checkForUpdates = [&] {
        settings->showUpdateStatus("Checking...", true);
        updates.start([&](const UpdateCheck::Result& result) {
            const QString current = "Version " PS3_XMB_VERSION;
            if (!result.error.isEmpty()) {
                qWarning("Update check failed: %s", qPrintable(result.error));
                settings->showUpdateStatus(current + ". Could not reach GitHub.", false);
                return;
            }
            options.setLastUpdateCheck(QDateTime::currentDateTimeUtc());
            if (!result.version) { settings->showUpdateStatus(current + " is the newest.", false); return; }
            const QString version = *result.version;
            settings->showUpdateStatus(QString("%1. <a href=\"%2\">Download %3</a>").arg(current, releasesPage, version.toHtmlEscaped()), false);
            download->setText("Download version " + version + "...");
            download->setVisible(true);
            if (options.announcedVersion() == version || settings->isVisible()) return;   // tell once
            qInfo("Version %s is available", qPrintable(version));
            options.setAnnouncedVersion(version);
            updateMessage = true;
            tray.showMessage("PS3 XMB " + version + " is available", "Click here to open the download page.", QSystemTrayIcon::Information, 10000);
        });
    };
    QObject::connect(download, &QAction::triggered, openDownload);
    QObject::connect(&tray, &QSystemTrayIcon::messageClicked, [&] { if (updateMessage) openDownload(); });
    // Once a day, first a minute after the start; hourly again while GitHub can't be reached.
    QTimer updateTimer;
    QObject::connect(&updateTimer, &QTimer::timeout, [&] {
        updateTimer.start(3600 * 1000);
        const auto last = options.lastUpdateCheck();
        if (options.checkUpdates && (!last.isValid() || last.secsTo(QDateTime::currentDateTimeUtc()) >= 24 * 3600)) checkForUpdates();
    });
    if (!testing) updateTimer.start(60 * 1000);

    // Paused by hand, or automatically while nobody would see it move. --snapshot (testing) only
    // logs what would pause it.
    QTimer watch;
    QString pauseReason = "?";
#ifdef _WIN32
    desktop_state::watchDisplays();
    timeBeginPeriod(1);   // frame-rate limit: timers to the millisecond
#endif
    const auto follow = [&] {
        QString reason;
#ifdef _WIN32
        const auto covered = desktop_state::coverage(GetAncestor(HWND(wallpaper.winId()), GA_ROOT));
        if (pause->isChecked()) reason = "paused by hand";
        else if (desktop_state::sessionLocked()) reason = "PC locked";
        else if (desktop_state::displaysOff()) reason = "displays off";
        else if (options.pauseBattery && desktop_state::onBattery()) reason = "on battery power";
        else if (options.pauseFullscreen && fullscreenAppInFront(wallpaper.winId())) reason = "fullscreen app in front";
        else if (covered.screens && covered.covered == covered.screens) reason = "windows cover every screen";
        else if (options.pauseMaximized && covered.covered) reason = "a window covers a screen";
#else
        if (pause->isChecked()) reason = "paused by hand";
#endif
        if (reason == pauseReason) return;
        pauseReason = reason;
        if (reason.isEmpty()) qInfo("Running");
        else qInfo("Paused: %s", qPrintable(reason));
        tray.setToolTip(reason.isEmpty() ? QString("PS3 XMB") : QString("PS3 XMB (paused: %1)").arg(reason));
        if (!testing) wallpaper.setPaused(!reason.isEmpty());
    };
    QObject::connect(&watch, &QTimer::timeout, follow);
    QObject::connect(pause, &QAction::toggled, follow);
    watch.start(500);
    follow();

    SettingsWindow::Actions actions{[&] { apply(); follow(); }, {}, {}, checkForUpdates};
#ifdef _WIN32
    actions.startsWithWindows = startsWithWindows;
    actions.setStartWithWindows = setStartWithWindows;
#endif
    SettingsWindow settingsWindow(options, actions, PS3_XMB_VERSION);
    settingsWindow.setWindowIcon(trayIcon());
    settings = &settingsWindow;
    QObject::connect(openSettings, &QAction::triggered, [&] { settingsWindow.open(); });
    QObject::connect(&tray, &QSystemTrayIcon::activated, [&](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::DoubleClick) settingsWindow.open();
    });
    if (parser.isSet("settings")) settingsWindow.open();

    QObject::connect(&application, &QGuiApplication::lastWindowClosed, [] { qInfo("Last window closed"); });
    const int result = application.exec();
    qInfo("Event loop ended (%d)", result);
    wallpaper.destroy();
    restoreDesktop();
    return result;
}
