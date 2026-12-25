#include "XmbItem.h"
#include "DesktopLayout.h"
#include <QTime>
#include "OriginalScene.h"
#include "LocalClock.h"
#include <QCursor>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFunctions>
#include <QQuickOpenGLUtils>
#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <QScreen>
#include <QGuiApplication>
#include <QStandardPaths>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <functional>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

// Hand-over between the simulation thread and the scene-graph renderers.
struct XmbChannel {
    std::mutex mutex;
    QString shaders, reference, preset;
    std::optional<OriginalSimulation::Constants> constants;
    std::shared_ptr<const OriginalSimulation::Frame> frame;   // latest; every screen reads it
    SceneFrame scene;   // where the latest frame lies on the desktop (DesktopLayout.h)
    uint64_t frameId = 0, consumed = 0;
    // Wakes the simulation when a renderer takes a frame.
    std::function<void()> taken;
    // Reports a renderer failure to the items (queued to the GUI thread).
    std::function<void(QString)> failed;
};

// One simulation per process (the translated firmware has a single guest memory), shared
// by every wallpaper item with the same data and preset. It is simulated for the union of
// their screens, and each screen shows its part, so the scene spans a multi-monitor desktop.
class XmbSimulator {
public:
    static std::shared_ptr<XmbSimulator> acquire(const QString& data, const QString& preset, double hour) {
        static std::map<QString, std::weak_ptr<XmbSimulator>> simulators;
        auto& slot = simulators[data + QLatin1Char('\n') + preset];
        if (auto shared = slot.lock()) return shared;
        std::shared_ptr<XmbSimulator> created(new XmbSimulator(data, preset, hour));
        // Renderers keep the channel; its callbacks must not outlive the simulator.
        created->channel_->failed = [weak = std::weak_ptr<XmbSimulator>(created)](const QString& message) {
            if (auto simulator = weak.lock()) simulator->fail(message);
        };
        created->start();
        slot = created;
        return created;
    }
    ~XmbSimulator() {
        { std::lock_guard lock(control_->mutex); stop_ = true; }
        control_->wake.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    static QSurfaceFormat format() {
        QSurfaceFormat format;
        format.setVersion(4,3);
        format.setProfile(QSurfaceFormat::CoreProfile);
        return format;
    }
    std::shared_ptr<XmbChannel> channel() const { return channel_; }
    // Subscribers (GUI thread): updated after every frame, told about failures. The
    // simulation runs while any of them runs, for the union of their desktop rectangles.
    void subscribe(XmbItem* item, QRectF area, bool running) {
        { std::lock_guard lock(items_); subscribers_[item] = {area, running, {}}; }
        refresh();
    }
    void unsubscribe(XmbItem* item) {
        { std::lock_guard lock(items_); subscribers_.erase(item); }
        refresh();
    }
    void setArea(XmbItem* item, QRectF area) {
        { std::lock_guard lock(items_); if (subscribers_.count(item)) subscribers_[item].area = area; }
        refresh();
    }
    void setRunning(XmbItem* item, bool running) {
        { std::lock_guard lock(items_); if (subscribers_.count(item)) subscribers_[item].running = running; }
        refresh();
    }
    void setHour(double hour) { hour_ = hour; }
    // Cursor over a subscriber, in desktop millimetres (or none when it is elsewhere).
    void setPointer(XmbItem* item, std::optional<QPointF> pointer) {
        std::lock_guard lock(items_);
        if (subscribers_.count(item)) subscribers_[item].pointer = pointer;
    }
    void setAxis(SceneAxis axis) { axis_ = axis; refresh(); }
    void setFrameRate(int rate) { rate_ = rate; }
    void setSparkleAmount(double amount) { amount_ = float(amount); }
    void fail(const QString& message) {
        std::lock_guard lock(items_);
        for (const auto& [item, state] : subscribers_)
            QMetaObject::invokeMethod(item,"fail",Qt::QueuedConnection,Q_ARG(QString,message));
    }
private:
    struct Subscriber { QRectF area; bool running = true; std::optional<QPointF> pointer; };
    struct Control { std::mutex mutex; std::condition_variable wake; };
    XmbSimulator(const QString& data, const QString& preset, double hour) :
        channel_(std::make_shared<XmbChannel>()), control_(std::make_shared<Control>()), root_(data), hour_(hour) {
        channel_->shaders = root_.filePath("shaders");
        channel_->reference = root_.filePath("reference");
        channel_->preset = preset;
        channel_->taken = [control = control_] { { std::lock_guard lock(control->mutex); } control->wake.notify_all(); };
        surface_.setFormat(format());
        surface_.create();
    }
    void start() {
        thread_ = std::thread([this, cpu = root_.filePath("cpu"), spline = root_.filePath("spline/original-ls.bin")] { run(cpu,spline); });
    }
    void refresh() {
        std::vector<QRectF> areas;
        bool running = false;
        {
            std::lock_guard lock(items_);
            for (const auto& [item, state] : subscribers_) {
                running = running || state.running;
                if (!state.area.isEmpty()) areas.push_back(state.area);
            }
        }
        { std::lock_guard lock(canvasMutex_); scene_ = areas.empty() ? SceneFrame{} : sceneFrame(areas,axis_); }
        { std::lock_guard lock(control_->mutex); running_ = running; }
        control_->wake.notify_all();
    }
    void updateItems() {
        std::lock_guard lock(items_);
        for (const auto& [item, state] : subscribers_)   // a paused screen keeps its last frame
            if (state.running) QMetaObject::invokeMethod(item,&XmbItem::frameReady,Qt::QueuedConnection);
    }
    void run(const QString& cpu, const QString& spline) {
        try {
            QOpenGLContext context;
            context.setFormat(format());
            if (!context.create() || !context.makeCurrent(&surface_))
                throw std::runtime_error("Cannot create the simulation OpenGL context");
            const double fixed = hour_;
            OriginalSimulation simulation(channel_->shaders,channel_->reference,cpu,spline,channel_->preset,
                fixed >= 0 ? fixed : LocalClock::hour());
            { std::lock_guard lock(channel_->mutex); channel_->constants = simulation.constants(); }
            updateItems();
            using Clock = std::chrono::steady_clock;
            auto last = Clock::now(), next = last;
            for (;;) {
                {
                    std::unique_lock lock(control_->mutex);
                    if (!running_) {
                        control_->wake.wait(lock,[&] { return running_ || stop_; });
                        last = next = Clock::now();
                    }
                    if (stop_) break;
                }
                const auto now = Clock::now();
                const auto seconds = std::min(0.25,std::chrono::duration<double>(now - last).count());
                last = now;
                SceneFrame scene;
                { std::lock_guard lock(canvasMutex_); scene = scene_; }
                const double fixed = hour_;
                simulation.setHour(fixed >= 0 ? fixed : LocalClock::hour());
                simulation.setAmount(amount_);
                {
                    std::optional<QPointF> pointer;
                    { std::lock_guard lock(items_); for (const auto& [item, state] : subscribers_) if (state.pointer) pointer = state.pointer; }
                    if (pointer) {
                        const auto c = scene.canvas(*pointer);
                        simulation.setPointer(std::array<float,2>{float(2 * c.x() - 1),float(1 - 2 * c.y())});
                    } else simulation.setPointer(std::nullopt);
                }
                auto frame = std::make_shared<const OriginalSimulation::Frame>(simulation.step(seconds,
                    QSize(std::max(1,int(std::lround(scene.aspect() * 1000))),1000)));
                {
                    std::lock_guard lock(channel_->mutex);
                    channel_->frame = std::move(frame);
                    channel_->scene = scene;
                    ++channel_->frameId;
                }
                updateItems();
                const auto period = std::chrono::nanoseconds(1'000'000'000 / std::clamp(rate_.load(),10,60));
                next = std::max(next + period,Clock::now() - period);
                std::unique_lock lock(control_->mutex);
                control_->wake.wait_until(lock,next,[&] { return stop_; });
                // Simulate only frames that get shown: wait until a screen takes this one.
                control_->wake.wait(lock,[&] {
                    if (stop_ || !running_) return true;
                    std::lock_guard frameLock(channel_->mutex);
                    return channel_->consumed + 1 >= channel_->frameId;  // one frame in flight
                });
                if (stop_) break;
            }
            context.doneCurrent();
        } catch (const std::exception& error) {
            fail(QString::fromUtf8(error.what()));
        }
    }
    std::shared_ptr<XmbChannel> channel_;
    std::shared_ptr<Control> control_;
    QDir root_;
    QOffscreenSurface surface_;
    std::thread thread_;
    std::mutex items_;
    std::map<XmbItem*, Subscriber> subscribers_;
    bool running_ = false, stop_ = false;
    std::mutex canvasMutex_;
    SceneFrame scene_;
    std::atomic<SceneAxis> axis_{SceneAxis::Automatic};
    std::atomic<double> hour_{-1};
    std::atomic<int> rate_{60};
    std::atomic<float> amount_{1};
};

namespace {
class XmbRenderer final : public QQuickFramebufferObject::Renderer {
public:
    void synchronize(QQuickFramebufferObject* object) override {
        auto item = static_cast<XmbItem*>(object);
        auto channel = item->channel();
        if (channel != channel_) { channel_ = std::move(channel); display_.reset(); shown_ = 0; failed_ = false; }
        month_ = item->month();
        hour_ = item->hour();
        sparkles_ = float(item->sparkles());
        area_ = item->desktopArea();
        running_ = item->running();
    }
    QOpenGLFramebufferObject* createFramebufferObject(const QSize& size) override {
        QOpenGLFramebufferObjectFormat format;
        format.setInternalTextureFormat(GL_RGBA8);
        return new QOpenGLFramebufferObject(size,format);
    }
    void render() override {
        auto& gl = *QOpenGLContext::currentContext()->functions();
        const auto size = framebufferObject()->size();
        bool drawn = false;
        if (channel_ && !failed_) {
            try { drawn = draw(size); }
            catch (const std::exception& error) {
                failed_ = true; display_.reset();
                if (channel_->failed) channel_->failed(QString::fromUtf8(error.what()));
            }
        }
        framebufferObject()->bind();
        if (!drawn) { gl.glClearColor(0,0,0,1); gl.glClear(GL_COLOR_BUFFER_BIT); }
        // A covered screen keeps its picture (this framebuffer) and gives the rest back.
        if (!running_ && display_) display_->releaseTargets();
        // Development: touching $XDG_RUNTIME_DIR/ps3-xmb-dump saves each screen's next frame there.
        if (drawn) {
            const QDir runtime(qEnvironmentVariable("XDG_RUNTIME_DIR","/tmp"));
            if (QFile::exists(runtime.filePath("ps3-xmb-dump"))) {
                const auto name = runtime.filePath(QString("ps3-xmb-%1x%2.png").arg(size.width()).arg(size.height()));
                if (!QFile::exists(name)) framebufferObject()->toImage().save(name);
            }
        }
        QQuickOpenGLUtils::resetOpenGLState();
    }
private:
    bool draw(QSize size) {
        const double month = month_ > 0 ? month_ : LocalClock::month();
        const double hour = hour_ >= 0 ? hour_ : LocalClock::hour();
        std::shared_ptr<const OriginalSimulation::Frame> frame;
        SceneFrame scene;
        uint64_t id;
        {
            std::lock_guard lock(channel_->mutex);
            if (!display_ && channel_->constants) {
                display_ = std::make_unique<OriginalDisplay>(channel_->shaders,channel_->reference,channel_->preset,
                    *channel_->constants,month,hour);
                monthShown_ = month; hourShown_ = hour;
            }
            id = channel_->frameId;
            if (display_ && id != shown_) { frame = channel_->frame; scene = channel_->scene; }
            channel_->consumed = std::max(channel_->consumed, id);
        }
        if (channel_->taken) channel_->taken();
        if (!display_) return false;
        if (month != monthShown_ || std::abs(hour - hourShown_) > 1.0 / 3600) {
            display_->setTime(month,hour);
            monthShown_ = month; hourShown_ = hour;
            if (frame) shown_ = 0;
        }
        display_->setSparkles(sparkles_);
        if (frame && frame->sheet) {
            // This screen's part of the scene the frame was simulated for.
            std::array<QPointF,4> corners{QPointF(0,0),QPointF(1,0),QPointF(1,1),QPointF(0,1)};
            double aspect = double(size.width()) / size.height();
            if (!area_.isEmpty()) { corners = scene.corners(area_); aspect = scene.aspect(); }
            if (corners != corners_) {
                corners_ = corners;
                qInfo("PS3 XMB background: scene axis %.1f deg, canvas %.0fx%.0f mm; screen %.0f,%.0f %.0fx%.0f mm at "
                      "(%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f), target %dx%d",
                    scene.angle * 57.29577951308232,scene.uMax - scene.uMin,2 * scene.half,
                    area_.x(),area_.y(),area_.width(),area_.height(),corners[0].x(),corners[0].y(),corners[1].x(),corners[1].y(),
                    corners[2].x(),corners[2].y(),corners[3].x(),corners[3].y(),size.width(),size.height());
            }
            display_->setScreen(corners,aspect);
            display_->show(*frame,size);
            shown_ = id;
        }
        else if (!shown_) return false;
        display_->render(framebufferObject()->handle(),size,framebufferObject()->texture());
        return true;
    }
    std::shared_ptr<XmbChannel> channel_;
    std::unique_ptr<OriginalDisplay> display_;
    uint64_t shown_ = 0;
    int month_ = 0;
    double hour_ = -1;
    double monthShown_ = 0;
    double hourShown_ = 0;
    bool failed_ = false, running_ = true;
    float sparkles_ = 1;
    QRectF area_;
    std::array<QPointF,4> corners_{};
};
}

XmbItem::XmbItem(QQuickItem* parent) : QQuickFramebufferObject(parent) {
    // The scene graph shows this framebuffer's first row at the top; the original passes render
    // with OpenGL's bottom-up rows (as the preview's captures read them), so mirror it.
    setMirrorVertically(true);
}
XmbItem::~XmbItem() { if (simulator_) simulator_->unsubscribe(this); }

QQuickFramebufferObject::Renderer* XmbItem::createRenderer() const { return new XmbRenderer; }

// The picture is opaque, so the scene graph need not blend it over what is behind.
QSGNode* XmbItem::updatePaintNode(QSGNode* old, UpdatePaintNodeData* data) {
    auto* node = QQuickFramebufferObject::updatePaintNode(old,data);
    if (auto* picture = dynamic_cast<QSGSimpleTextureNode*>(node); picture && picture->opaqueMaterial() &&
            picture->opaqueMaterial()->flags().testFlag(QSGMaterial::Blending)) {
        picture->opaqueMaterial()->setFlag(QSGMaterial::Blending,false);
        picture->markDirty(QSGNode::DirtyMaterial);
    }
    return node;
}

std::shared_ptr<XmbChannel> XmbItem::channel() const { return simulator_ ? simulator_->channel() : nullptr; }

void XmbItem::setDataDirectory(const QString& directory) {
    if (directory == dataDirectory_) return;
    dataDirectory_ = directory; emit sourceChanged(); restart();
}
void XmbItem::setPreset(const QString& preset) {
    if (preset == preset_) return;
    preset_ = preset; emit sourceChanged(); restart();
}
void XmbItem::setMonth(int month) {
    if (month == month_ || month < 0 || month > 12) return;
    month_ = month; emit timeChanged(); update();
}
void XmbItem::setHour(double hour) {
    if (hour == hour_ || hour > 24) return;
    hour_ = hour; emit timeChanged(); update();
    if (simulator_) simulator_->setHour(hour);
}
void XmbItem::setRunning(bool running) {
    if (running == running_) return;
    running_ = running;
    if (simulator_) simulator_->setRunning(this, running);
    trackPointer();
    if (!running) update();   // one more frame, after which the renderer frees its targets
    emit runningChanged();
}

void XmbItem::setCursor(bool enabled) {
    if (enabled == cursor_) return;
    cursor_ = enabled;
    trackPointer();
    emit cursorChanged();
}

// The cursor pushes the scene: sampled once a frame while it is over this screen.
void XmbItem::frameReady() {
    if (cursor_ && running_) samplePointer();
    update();
}

void XmbItem::trackPointer() {
    if (!(cursor_ && running_) && simulator_) simulator_->setPointer(this,std::nullopt);
}

void XmbItem::setFrameRate(int rate) {
    rate = std::clamp(rate, 10, 60);
    if (rate == frameRate_) return;
    frameRate_ = rate;
    if (simulator_) simulator_->setFrameRate(rate);
    emit frameRateChanged();
}

void XmbItem::setSparkles(double scale) {
    scale = std::clamp(scale, 0.0, 2.0);
    if (scale == sparkles_) return;
    sparkles_ = scale;
    emit sparklesChanged();
    update();
}

void XmbItem::setSparkleAmount(double amount) {
    amount = std::clamp(amount, 0.0, 2.0);
    if (amount == sparkleAmount_) return;
    sparkleAmount_ = amount;
    if (simulator_) simulator_->setSparkleAmount(amount);
    emit sparkleAmountChanged();
}

void XmbItem::setSceneAxis(const QString& mode) {
    if (mode == sceneAxis_) return;
    sceneAxis_ = mode;
    if (simulator_) simulator_->setAxis(::sceneAxis(mode));
    emit sceneAxisChanged();
}

void XmbItem::componentComplete() {
    QQuickFramebufferObject::componentComplete();
    restart();
}

void XmbItem::geometryChange(const QRectF& next, const QRectF& previous) {
    QQuickFramebufferObject::geometryChange(next,previous);
    areaChanged();
}

// This screen's place in the physical desktop (DesktopLayout.h), from every screen's
// logical geometry and reported size.
static QRectF physicalScreen(const QScreen* target) {
    const auto screens = QGuiApplication::screens();
    std::vector<LayoutScreen> layout;
    size_t reference = 0, index = screens.size();
    for (qsizetype i = 0; i < screens.size(); ++i) {
        layout.push_back({screens[i]->geometry(), screens[i]->physicalSize()});
        if (screens[i] == QGuiApplication::primaryScreen()) reference = size_t(i);
        if (screens[i] == target) index = size_t(i);
    }
    if (index == size_t(screens.size())) return {};
    return physicalLayout(layout, reference)[index];
}

QRectF XmbItem::desktopArea() const {
    std::lock_guard lock(areaMutex_);
    return area_;
}

void XmbItem::samplePointer() {
    if (!simulator_ || !window()) return;
    const QPointF local = mapFromGlobal(QCursor::pos(window()->screen()));
    std::optional<QPointF> pointer;
    const auto area = desktopArea();
    if (!area.isEmpty() && QRectF(QPointF(),size()).contains(local) && width() > 0)
        pointer = area.topLeft() + QPointF(local.x() / width() * area.width(),local.y() / height() * area.height());
    simulator_->setPointer(this,pointer);
}

void XmbItem::areaChanged() {
    QRectF area;
    // Development: MOYOU_DEBUG_SCREENS="x,y,w,h;..." (mm) with MOYOU_DEBUG_SCREEN=<index> per
    // process, or the item's objectName "screen<index>", stands in for the desktop layout.
    if (const auto screens = qEnvironmentVariable("MOYOU_DEBUG_SCREENS"); !screens.isEmpty()) {
        bool valid = false;
        auto index = objectName().startsWith("screen") ? objectName().mid(6).toInt(&valid) : -1;
        if (!valid) index = qEnvironmentVariableIntValue("MOYOU_DEBUG_SCREEN");
        const auto rects = screens.split(';');
        if (index >= 0 && index < rects.size()) {
            const auto f = rects[index].split(',');
            if (f.size() == 4) area = QRectF(f[0].toDouble(),f[1].toDouble(),f[2].toDouble(),f[3].toDouble());
        }
        { std::lock_guard lock(areaMutex_); area_ = area; }
        if (simulator_) simulator_->setArea(this, area);
        update();
        return;
    }
    if (auto* w = window(); w && w->screen()) {
        const auto screen = physicalScreen(w->screen());
        if (!screen.isEmpty()) {
            const double p = layoutPitch({w->screen()->geometry(), w->screen()->physicalSize()});
            area = QRectF(screen.topLeft() + mapToScene(QPointF()) * p,size() * p);
        }
    }
    { std::lock_guard lock(areaMutex_); area_ = area; }
    if (simulator_) simulator_->setArea(this, area);
    update();
}

void XmbItem::itemChange(ItemChange change, const ItemChangeData& data) {
    QQuickFramebufferObject::itemChange(change,data);
    if (change != ItemSceneChange) return;
    for (const auto& connection : layoutConnections_) QObject::disconnect(connection);
    layoutConnections_.clear();
    if (!data.window) return;
    // Any change to the desktop layout (screens added, removed, moved, resized, rescaled)
    // re-places every screen, so watch them all.
    const auto watchAll = [this] {
        for (const auto& connection : screenConnections_) QObject::disconnect(connection);
        screenConnections_.clear();
        for (auto* screen : QGuiApplication::screens()) {
            screenConnections_.push_back(connect(screen,&QScreen::geometryChanged,this,[this] { areaChanged(); }));
            screenConnections_.push_back(connect(screen,&QScreen::physicalSizeChanged,this,[this] { areaChanged(); }));
        }
        areaChanged();
    };
    layoutConnections_.push_back(connect(data.window,&QWindow::screenChanged,this,[this] { areaChanged(); }));
    layoutConnections_.push_back(connect(qGuiApp,&QGuiApplication::screenAdded,this,watchAll));
    layoutConnections_.push_back(connect(qGuiApp,&QGuiApplication::screenRemoved,this,watchAll));
    layoutConnections_.push_back(connect(qGuiApp,&QGuiApplication::primaryScreenChanged,this,[this] { areaChanged(); }));
    watchAll();
}

void XmbItem::restart() {
    if (!isComponentComplete()) return;
    if (simulator_) simulator_->unsubscribe(this);
    simulator_.reset();
    if (!error_.isEmpty()) { error_.clear(); emit errorChanged(); }
    auto data = dataDirectory_;
    if (data.isEmpty()) data = QStandardPaths::locate(QStandardPaths::GenericDataLocation,"ps3-xmb",QStandardPaths::LocateDirectory);
    if (data.isEmpty()) { fail("PS3 data missing: run ps3-xmb-import once (downloads it from Sony), or the installer"); return; }
    // The base menus lack the background's day/night entries; the console always applies a
    // set, so an unset preset follows the clock like the console.
    simulator_ = XmbSimulator::acquire(data,preset_.isEmpty() ? QStringLiteral("clock") : preset_,hour_);
    QTimer::singleShot(120000,this,[this] { if (error_.isEmpty()) retryDelay_ = 2; });
    simulator_->subscribe(this,desktopArea(),running_);
    if (hour_ >= 0) simulator_->setHour(hour_);
    simulator_->setAxis(::sceneAxis(sceneAxis_));
    simulator_->setFrameRate(frameRate_);
    simulator_->setSparkleAmount(sparkleAmount_);
    update();
}

void XmbItem::fail(const QString& message) {
    // Keep the wallpaper alive: restart the simulation, backing off on repeated failures.
    qWarning("PS3 XMB background: %s; restarting in %d s",qUtf8Printable(message),retryDelay_);
    error_ = message;
    emit errorChanged();
    QTimer::singleShot(retryDelay_ * 1000,this,[this] { restart(); });
    retryDelay_ = std::min(retryDelay_ * 2,60);
}
