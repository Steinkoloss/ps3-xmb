#pragma once
#include <array>
#include "OriginalSimulation.h"
#include "Renderer.h"

// The original background, ribbon, composition and glare pass graph.
class OriginalDisplay {
public:
    OriginalDisplay(const QString& shaders, const QString& reference, const QString& preset,
                    OriginalSimulation::Constants constants, double month, double hour);
    // Month 1-12, its fraction blending into the next month (LocalClock.h); hour 0-24, or negative for the preset's fixed hour.
    void setTime(double month, double hour);
    // Sparkle intensity (1 = original brightness, 0 = none, up to 2).
    void setSparkles(float scale) { sparkles_ = scale; if (display_) display_->particleScale(scale); }
    // Part of the simulated canvas this display shows (top-left origin, 0-1): screens of a
    // multi-monitor desktop each show their slice of one wider scene.
    void setViewport(QRectF viewport) {
        setScreen({viewport.topLeft(),viewport.topRight(),viewport.bottomRight(),viewport.bottomLeft()},1);
    }
    // General form: the screen's corners (top-left, top-right, bottom-right, bottom-left) on the
    // canvas (0-1, top-left origin) of the given width/height aspect. A rotated screen renders
    // the corners' bounding box and maps it onto the target.
    void setScreen(const std::array<QPointF,4>& corners, double canvasAspect) { corners_ = corners; aspect_ = canvasAspect; }
    void show(const OriginalSimulation::Frame& frame, QSize size);
    // Leaves the target's alpha at 1.
    void render(GLuint target, QSize size) { display_->render(target,size); }
    // Free the render targets while nothing is drawn; the next render makes them again.
    void releaseTargets() { display_->releaseTargets(); }
    QImage capture(QSize size);
private:
    void build();
    QJsonObject backgroundTime() const;
    void applyMenus(const OriginalSimulation::Frame& frame);
    unsigned menus_ = 0;
    QString shaders_, reference_, preset_;
    OriginalSimulation::Constants constants_;
    std::map<QString,float> line_, background_, hdr_;
    double month_ = 0;
    double hour_ = 0;
    float sparkles_ = 1;
    std::array<QPointF,4> corners_{QPointF(0,0),QPointF(1,0),QPointF(1,1),QPointF(0,1)};
    double aspect_ = 1;
    std::unique_ptr<Renderer> display_;
    // Per-frame parameters, resolved by build().
    struct Vector { Renderer::Parameter parameter; int index; int count; bool fragment; };
    struct ParticleParameters { Renderer::Parameter projection, view, lightPack; std::array<Renderer::Parameter,4> lightRows; std::vector<Vector> vectors; };
    std::array<Renderer::Parameter,4> colours_;
    float gradient_[4][3]{};   // 1..4 RGB from background_ menu (cached to avoid per-frame map/QString lookups)
    Renderer::Parameter texel_;
    std::array<ParticleParameters,2> particles_;
    decltype(OriginalSimulation::Frame::exposure) exposure_;   // tables the textures hold
    QRectF backgroundCrop_;
};

// Simulation and display sharing one context and thread (preview and captures).
class OriginalScene {
public:
    OriginalScene(const QString& shaders, const QString& reference, const QString& cpu,
                  const QString& spline, const QString& preset, double month = 7, double hour = -1);
    void advance(double seconds, QSize size);
    // Simulate for the whole canvas, display only the viewport (pixels within the canvas).
    void advance(double seconds, QSize canvas, QRect viewport);
    // Simulate for a canvas (only its aspect matters) and show one screen of it: corners on the
    // canvas as OriginalDisplay::setScreen, rendered at the screen's pixel size.
    void advance(double seconds, QSize canvas, const std::array<QPointF,4>& corners, QSize screen);
    void render(GLuint target, QSize size) { display_.render(target,size); }
    void releaseTargets() { display_.releaseTargets(); }
    QImage capture(QSize size) { return display_.capture(size); }
    std::vector<float> mesh() const;   // 9 floats per vertex, for checkpoints
    void setPointer(std::optional<std::array<float,2>> pointer) { simulation_.setPointer(pointer); }
    // Month colour and time of day (the "clock" preset follows the hour).
    void setTime(double month, double hour) { simulation_.setHour(hour); display_.setTime(month, hour); }
    void setSparkles(float scale) { display_.setSparkles(scale); }
    void setSparkleAmount(float amount) { simulation_.setAmount(amount); }
    // Development: show a captured console frame's sheet, particles and dither noise (32x32 RGBA)
    // instead of the simulated ones.
    void replay(const std::vector<float>& mesh, std::vector<float> particles, std::vector<uint8_t> noise);
private:
    void simulate(double seconds, QSize canvas);
    std::shared_ptr<const SurfaceEvaluator::Mesh> replayMesh_;
    std::vector<float> replayParticles_;
    std::vector<uint8_t> replayNoise_;
    OriginalSimulation simulation_;
    OriginalDisplay display_;
    OriginalSimulation::Frame frame_;
};
