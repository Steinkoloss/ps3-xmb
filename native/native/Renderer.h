#pragma once

#include "GlProgram.h"
#include <QImage>
#include <QRectF>
#include <QSize>
#include <algorithm>
#include <array>
#include <map>
#include <memory>

class Renderer : protected QOpenGLFunctions_4_3_Core {
public:
    Renderer(const QString& shaderDirectory, const QString& graphPath);
    Renderer(const QString& shaderDirectory, QJsonObject graph, QString resourceRoot);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    void render(GLuint destination, QSize size);
    // Free the targets while nothing is drawn; the next render makes them again.
    void releaseTargets();
    QImage capture(QSize size);
    std::vector<float> captureFloat(QSize size);
    // The 128 x 128 sheet: 8 floats per vertex (clip position, normal, unused) every frame, and
    // its texture coordinates (2 floats), which never change.
    void mesh(const float* vertices);
    void meshCoordinates(const std::vector<float>& coordinates);
    // Original particle records: 8 floats each (position+size, rotation), drawn as instanced quads.
    void particles(const std::vector<float>& records);
    // Firmware draw mask: a particle pass draws when its "particleBit" is set.
    void particleMask(unsigned mask) { particleMask_ = mask; }
    // Sparkle intensity: particle passes add scale x their colour (1 is the original, 0 skips
    // the draw). The blend constant clamps to 1 on their 8-bit target; above 1 they draw twice.
    void particleScale(float scale) { particleScale_ = std::max(0.0f, scale); }
    void texture(const QString& name, QSize size, const void* rgba, bool floating = false, bool rectangle = false);
    void uniform(const QString& pass, const QString& parameter, const QJsonArray& values);
    // Per-frame parameters: resolve the name once, then set plain floats. stages as GlProgram::set.
    struct Parameter { GlProgram* program = nullptr; const GlProgram::Bindings* bindings = nullptr; };
    Parameter parameter(const QString& pass, const QString& name, unsigned stages = 3);
    void set(const Parameter& parameter, const float* values, int count) { parameter.program->set(*parameter.bindings, values, count); }
    // Fullscreen pass texture coordinates over a sub-rectangle (top-left origin, 0-1): a
    // screen showing one part of a wider canvas. Empty restores the full quad.
    void quadRect(const QString& pass, QRectF rect);
    // Geometry passes (sheet, particles) rasterize a canvas-sized viewport offset so only this
    // rectangle (top-left origin, 0-1) lands in the target; shaders see unchanged clip space.
    void geometryViewport(QRectF rect) { geometryViewport_ = rect; }
    // Render the graph at source size offscreen, then draw it into the destination so each
    // destination corner (top-left, top-right, bottom-right, bottom-left) shows the given
    // source point (0-1, top-left origin): a rotated slice of a tilted canvas. Empty source
    // size renders directly.
    void mapping(QSize source, const std::array<QPointF, 4>& corners) { mappedSize_ = source; mappedCorners_ = corners; }
private:
    // Targets that are a level of another target's texture don't own it. A slice holds the rows
    // of its pass from "first" on.
    struct Target { GLuint texture=0, framebuffer=0; QSize size; GLenum type=GL_TEXTURE_2D; bool ownsTexture=false; int first=0, rows=0; };
    enum class Geometry { Quad, Sheet, Particles };
    // One texture of a pass: an earlier pass's target, a supplied texture or a decoded file.
    struct Binding { GLuint unit=0, sampler=0, file=0; QSize fileSize; GLenum type=GL_TEXTURE_2D; int pass=-1;
        QString supplied; const Target* suppliedTarget=nullptr; bool flip=false, repeat=false; };
    // Screen-sized targets would take most of the video memory, so the passes that need them run
    // once for each of a few horizontal bands: "slice" targets hold one band with a margin, "rows"
    // targets are whole and get one band's rows at a time.
    enum class Banded { No, Slice, Rows };
    // A pass draws into its own target, into an earlier pass's ("into": what is there stays, as
    // the firmware blends onto the framebuffer), or, last and without blending, into the output.
    // "output": the pass covers the output, and its picture is copied there (band by band); what
    // later passes draw into it goes straight to the output.
    // "levelOf": the target is mipmap "level" of an earlier pass's texture, which saves a separate
    // allocation (drivers round small targets up to 256 KB each).
    struct Pass { QString name; std::unique_ptr<GlProgram> program; Target target; std::vector<Binding> bindings;
        QSize size; int heightDivisor=1; GLenum format=GL_RGBA8, type=GL_TEXTURE_2D; Geometry geometry=Geometry::Quad;
        unsigned particleBit=1; int into=-1, over=-1, levelOf=-1, level=0, levels=1;
        bool add=false, mipmaps=false, bottomUp=false, output=false, cached=false, cachedValid=false;
        Banded banded=Banded::No;
        QRectF crop; GLuint cropArray=0, cropBuffer=0; };
    Pass& pass(const QString& name);
    int passIndex(const QString& name, size_t before) const;
    GLuint sampler(GLint minify, GLint wrapS, GLint wrapT, int level);
    void dump(const Pass& pass, GLuint framebuffer, QSize size);
    Target createTarget(QSize size, GLenum format, GLenum type=GL_TEXTURE_2D, int levels=1);
    GLuint storage(GLenum type, GLenum format, QSize size, int levels=1);
    void attach(Target& target, int level);
    GLuint imageTexture(const QString& path, GLenum wrap, GLenum type);
    void destroyTarget(Target& target);
    void bindMesh(const QString& path);
    void createQuads();
    void drawQuad(const Pass& pass);
    void renderGraph(GLuint destination, QSize size);
    void drawPass(size_t index, GLuint destination, QSize size, int band, int bands, bool dumping);
    void drawMapped(GLuint destination, QSize size);
    void drawParticles();
    std::vector<Pass> passes_;
    std::map<QString, GLuint> images_;
    std::map<GLuint,QSize> imageSizes_;
    std::map<QString, Target> suppliedTextures_;
    std::vector<GLuint> ownedTextures_;
    // Vertex arrays: full quads (texture v running down or up the target), sheet, particles.
    GLuint quadArrays_[2]{}, quadBuffers_[2]{}, meshArray_=0, particleArray_=0, meshVertices_=0, meshLayout_=0;
    std::map<std::array<int,4>, GLuint> samplers_;
    void createMesh();
    GLsizei indexCount_=0, particleCount_=0;
    bool meshReady_=false, checkErrors_=true;
    float meshLow_=0, meshHigh_=0;
    std::array<float, 128> rowLow_{}, rowHigh_{};
    GLuint particleRecords_=0, particleCorners_=0;
    QRectF geometryViewport_{0,0,1,1};
    QSize mappedSize_;
    std::array<QPointF, 4> mappedCorners_{};
    Target mappedTarget_;
    GLuint mappedProgram_=0, mappedArray_=0, mappedQuad_=0;
    unsigned particleMask_=~0u, boundUnits_=0;
    float particleScale_=1;
    GLuint boundProgram_=0, boundFramebuffer_=~0u;
    int blendState_=-1;
    std::array<GLuint, 16> boundSamplers_{};
    QString root_;
};
