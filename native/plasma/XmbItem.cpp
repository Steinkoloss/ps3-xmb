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
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QQuickOpenGLUtils>
#include <QQuickGraphicsConfiguration>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSGRenderNode>
#include <QVector2D>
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
// Draws the picture as part of the window's own frame. A wallpaper covers its window, so the passes
// draw straight into the window's buffer, which saves a screen-sized texture; faded, scaled or
// clipped (Plasma's edit mode, changing wallpapers) it goes through one.
class XmbNode final : public QSGRenderNode {
public:
    ~XmbNode() override { releaseResources(); }
    void synchronize(XmbItem* item) {
        auto channel = item->channel();
        if (channel != channel_) { channel_ = std::move(channel); display_.reset(); shown_ = 0; failed_ = false; }
        month_ = item->month();
        hour_ = item->hour();
        sparkles_ = float(item->sparkles());
        area_ = item->desktopArea();
        running_ = item->running();
        rect_ = QRectF(QPointF(),item->size());
        pixels_ = (item->size() * item->window()->effectiveDevicePixelRatio()).toSize().expandedTo(QSize(1,1));
        stale_ = true;
        markDirty(QSGNode::DirtyMaterial);
    }
    QRectF rect() const override { return rect_; }
    RenderingFlags flags() const override { return BoundedRectRendering | OpaqueRendering; }
    StateFlags changedStates() const override {
        return DepthState | StencilState | ScissorState | ColorState | BlendState | CullState | ViewportState | RenderTargetState;
    }
    void render(const RenderState* state) override {
        auto& gl = *QOpenGLContext::currentContext()->extraFunctions();
        // What Qt Quick is drawing into: the window, or a layer's texture.
        GLint framebuffer = 0, samples = 0, viewport[4] = {};
        gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&framebuffer);
        gl.glGetIntegerv(GL_SAMPLES,&samples);
        gl.glGetIntegerv(GL_VIEWPORT,viewport);
        const QSize target(viewport[2],viewport[3]);
        if (samples <= 1 && !viewport[0] && !viewport[1] && coversTarget(state,target)) {
            paint(gl,GLuint(framebuffer),target);
            stale_ = true;
            if (texture_ && ++direct_ > 120) texture_.reset();   // the effect is over
        } else {
            direct_ = 0;
            if (!texture_ || texture_->size() != pixels_) {
                texture_ = std::make_unique<QOpenGLFramebufferObject>(pixels_,QOpenGLFramebufferObject::NoAttachment,GL_TEXTURE_2D,GL_RGBA8);
                stale_ = true;
            }
            if (stale_) paint(gl,texture_->handle(),pixels_);
            stale_ = false;
            drawTexture(gl,state,GLuint(framebuffer),target);
        }
        // A covered screen is not drawn again until something else on it changes.
        if (!running_ && display_) display_->releaseTargets();
        QQuickOpenGLUtils::resetOpenGLState();
    }
    void releaseResources() override {
        display_.reset(); texture_.reset(); program_.reset();
        if (array_) { QOpenGLContext::currentContext()->extraFunctions()->glDeleteVertexArrays(1,&array_); array_ = 0; }
        shown_ = 0;
    }
private:
    // Upright, opaque and unclipped over the whole target.
    bool coversTarget(const RenderState* state, QSize target) const {
        if (inheritedOpacity() < 0.999 || state->stencilEnabled()) return false;
        if (state->scissorEnabled() && !state->scissorRect().contains(QRect(QPoint(),target))) return false;
        const auto matrix = *state->projectionMatrix() * *this->matrix();
        const auto near = [&](QPointF corner, double x, double y) {
            const auto mapped = matrix.map(corner);
            return std::abs(mapped.x() - x) * target.width() < 0.1 && std::abs(mapped.y() - y) * target.height() < 0.1;
        };
        return near(rect_.topLeft(),-1,1) && near(rect_.topRight(),1,1) && near(rect_.bottomLeft(),-1,-1);
    }
    void paint(QOpenGLExtraFunctions& gl, GLuint framebuffer, QSize size) {
        bool drawn = false;
        if (channel_ && !failed_) {
            try { drawn = draw(framebuffer,size); }
            catch (const std::exception& error) {
                failed_ = true; display_.reset();
                if (channel_->failed) channel_->failed(QString::fromUtf8(error.what()));
            }
        }
        gl.glBindFramebuffer(GL_FRAMEBUFFER,framebuffer);
        if (!drawn) {
            gl.glDisable(GL_SCISSOR_TEST);
            gl.glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
            gl.glClearColor(0,0,0,1);
            gl.glClear(GL_COLOR_BUFFER_BIT);
            return;
        }
        // Development: touching $XDG_RUNTIME_DIR/ps3-xmb-dump saves each screen's next frame there.
        const QDir runtime(qEnvironmentVariable("XDG_RUNTIME_DIR","/tmp"));
        if (!QFile::exists(runtime.filePath("ps3-xmb-dump"))) return;
        const auto name = runtime.filePath(QString("ps3-xmb-%1x%2.png").arg(size.width()).arg(size.height()));
        if (QFile::exists(name)) return;
        QImage image(size,QImage::Format_RGBX8888);
        gl.glReadPixels(0,0,size.width(),size.height(),GL_RGBA,GL_UNSIGNED_BYTE,image.bits());
        image.flipped(Qt::Vertical).save(name);
    }
    void drawTexture(QOpenGLExtraFunctions& gl, const RenderState* state, GLuint framebuffer, QSize target) {
        if (!program_) {
            program_ = std::make_unique<QOpenGLShaderProgram>();
            program_->addShaderFromSourceCode(QOpenGLShader::Vertex,"#version 430 core\n"
                "uniform mat4 matrix; uniform vec2 size; out vec2 uv;\n"
                "void main() { vec2 corner = vec2(gl_VertexID & 1,gl_VertexID >> 1); uv = vec2(corner.x,1.0 - corner.y);\n"
                "gl_Position = matrix * vec4(corner * size,0.0,1.0); }\n");
            program_->addShaderFromSourceCode(QOpenGLShader::Fragment,"#version 430 core\n"
                "layout(binding=0) uniform sampler2D image; uniform float opacity; in vec2 uv; out vec4 colour;\n"
                "void main() { colour = vec4(texture(image,uv).rgb,1.0) * opacity; }\n");
            if (!program_->link()) qWarning("PS3 XMB background: %s",qUtf8Printable(program_->log()));
            gl.glGenVertexArrays(1,&array_);
        }
        gl.glBindFramebuffer(GL_FRAMEBUFFER,framebuffer);
        gl.glViewport(0,0,target.width(),target.height());
        gl.glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
        gl.glDisable(GL_DEPTH_TEST);
        gl.glDisable(GL_CULL_FACE);
        gl.glEnable(GL_BLEND);
        gl.glBlendEquation(GL_FUNC_ADD);
        gl.glBlendFunc(GL_ONE,GL_ONE_MINUS_SRC_ALPHA);
        if (state->scissorEnabled()) {
            const auto clip = state->scissorRect();
            gl.glEnable(GL_SCISSOR_TEST);
            gl.glScissor(clip.x(),clip.y(),clip.width(),clip.height());
        } else gl.glDisable(GL_SCISSOR_TEST);
        if (state->stencilEnabled()) {
            gl.glEnable(GL_STENCIL_TEST);
            gl.glStencilMask(0);
            gl.glStencilFunc(GL_EQUAL,state->stencilValue(),0xff);
            gl.glStencilOp(GL_KEEP,GL_KEEP,GL_KEEP);
        } else gl.glDisable(GL_STENCIL_TEST);
        program_->bind();
        program_->setUniformValue("matrix",*state->projectionMatrix() * *matrix());
        program_->setUniformValue("size",QVector2D(float(rect_.width()),float(rect_.height())));
        program_->setUniformValue("opacity",float(inheritedOpacity()));
        gl.glActiveTexture(GL_TEXTURE0);
        gl.glBindTexture(GL_TEXTURE_2D,texture_->texture());
        gl.glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        gl.glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        gl.glBindVertexArray(array_);
        gl.glDrawArrays(GL_TRIANGLE_STRIP,0,4);
        gl.glBindVertexArray(0);
        program_->release();
    }
    bool draw(GLuint framebuffer, QSize size) {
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
        display_->render(framebuffer,size);
        return true;
    }
    std::shared_ptr<XmbChannel> channel_;
    std::unique_ptr<OriginalDisplay> display_;
    uint64_t shown_ = 0;
    int month_ = 0;
    double hour_ = -1;
    double monthShown_ = 0;
    double hourShown_ = 0;
    bool failed_ = false, running_ = true, stale_ = true;   // stale_: the texture lacks the latest frame
    float sparkles_ = 1;
    QRectF area_, rect_;
    QSize pixels_;
    std::unique_ptr<QOpenGLFramebufferObject> texture_;
    std::unique_ptr<QOpenGLShaderProgram> program_;
    GLuint array_ = 0;
    int direct_ = 0;   // frames drawn into the window since the texture was last needed
    std::array<QPointF,4> corners_{};
};
}

XmbItem::XmbItem(QQuickItem* parent) : QQuickItem(parent) { setFlag(ItemHasContents); }
XmbItem::~XmbItem() { if (simulator_) simulator_->unsubscribe(this); }

QSGNode* XmbItem::updatePaintNode(QSGNode* old, UpdatePaintNodeData*) {
    auto* node = static_cast<XmbNode*>(old);
    const bool usable = window()->rendererInterface()->graphicsApi() == QSGRendererInterface::OpenGL;
    if (static bool told = false; !usable && !told) {
        told = true;
        qWarning("PS3 XMB background: Qt Quick is not drawing with OpenGL here, so there is no picture");
    }
    if (size().isEmpty() || !usable) { delete node; return nullptr; }
    if (!node) node = new XmbNode;
    node->synchronize(this);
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
    QQuickItem::componentComplete();
    restart();
}

void XmbItem::geometryChange(const QRectF& next, const QRectF& previous) {
    QQuickItem::geometryChange(next,previous);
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

// A widget turned on the desktop may clip its contents, which takes the stencil buffer. Plasma
// stores each widget's place as "Applet-12:x,y,width,height,rotation;".
static bool rotatedWidgets() {
    QFile file(QStandardPaths::locate(QStandardPaths::GenericConfigLocation,"plasma-org.kde.plasma.desktop-appletsrc"));
    if (!file.open(QIODevice::ReadOnly)) return false;
    for (const auto& line : file.readAll().split('\n')) {
        if (!line.startsWith("ItemGeometries")) continue;
        for (const auto& widget : line.mid(line.indexOf('=') + 1).split(';'))
            if (const auto place = widget.split(','); place.size() > 4 && place[4].toDouble() != 0) return true;
    }
    return false;
}

void XmbItem::itemChange(ItemChange change, const ItemChangeData& data) {
    QQuickItem::itemChange(change,data);
    if (change != ItemSceneChange) return;
    for (const auto& connection : layoutConnections_) QObject::disconnect(connection);
    layoutConnections_.clear();
    if (!data.window) return;
    if (trimWindow_ && !data.window->handle() && !data.window->isSceneGraphInitialized() && !rotatedWidgets()) {
        auto format = data.window->requestedFormat();
        format.setDepthBufferSize(0);
        format.setStencilBufferSize(0);
        data.window->setFormat(format);
        auto configuration = data.window->graphicsConfiguration();
        configuration.setDepthBufferFor2D(false);
        data.window->setGraphicsConfiguration(configuration);
    }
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
