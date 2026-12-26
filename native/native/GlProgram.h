#pragma once

#include <QJsonObject>
#include <QOpenGLFunctions_4_3_Core>
#include <QOpenGLShaderProgram>
#include <QString>
#include <QSize>
#include <array>
#include <map>
#include <memory>
#include <vector>

class GlProgram {
public:
    // Constant-bank locations of one parameter name for one stage mask (resolved once).
    struct Bindings { bool found = false; std::vector<int> vertex; std::vector<size_t> fragment; };
    // Shared linked GL shader program, metadata, constant defaults, and active uniform state.
    struct Compiled {
        struct Orientation {
            int transform = -1, period = -1;
            bool set = false, flip = false, repeat = false, wrapped = false;
            QSize size, periodSize;
            float scale = 1, offset = 0;
        };
        QOpenGLShaderProgram program;
        GLuint programId = 0;
        QJsonObject vertexMetadata, fragmentMetadata;
        std::array<float, 512 * 4> initialVertexConstants{};
        std::vector<float> initialFragmentConstants;
        std::map<std::pair<QString, unsigned>, Bindings> bindings;
        std::map<GLuint, GLenum> samplers;
        std::array<Orientation, 16> orientations{};
        int windowLocation = -1, windowRow = 0;
    };
    static std::shared_ptr<Compiled> compile(const QString& directory, const QJsonObject& manifest,
        const QString& vertex, const QString& fragment,
        bool alphaGreaterZero = false, bool windowBottomUp = false, bool areaSampled = false, bool opaque = false,
        std::map<QString, QByteArray>* sourceCache = nullptr);
    // alphaGreaterZero: RSX alpha test GREATER 0 (cellGcmSetAlphaTestEnable) on an 8-bit target.
    // windowBottomUp: window positions (WPOS) count from the bottom of the output, of which the
    // target may be a slice (windowOrigin).
    // areaSampled: texture 0 is averaged over the pixel's footprint. The console reduces its bloom
    // source with 16x anisotropic filtering, which comes to that; drivers' own filters vary.
    // opaque: the program writes alpha 1.
    GlProgram(QOpenGLFunctions_4_3_Core& gl, const QString& directory,
              const QJsonObject& manifest, const QString& vertex, const QString& fragment,
              bool alphaGreaterZero = false, bool windowBottomUp = false, bool areaSampled = false, bool opaque = false);
    GlProgram(QOpenGLFunctions_4_3_Core& gl, std::shared_ptr<Compiled> compiled);
    ~GlProgram();
    GlProgram(const GlProgram&) = delete;
    GlProgram& operator=(const GlProgram&) = delete;
    // stages: bit 0 vertex, bit 1 fragment.
    const Bindings& bindings(const QString& name, unsigned stages = 3);
    void set(const QString& name, const QJsonArray& values, unsigned stages = 3);
    void set(const Bindings& bindings, const float* values, int count);
    bool isDirty() const { return dirty_; }
    void bind();
    void bind(GLuint& boundProgram);
    // scale, offset: where the texture's rows lie in it (a target holding a slice of its pass).
    void orientTexture(GLuint unit, bool flip, QSize size, bool repeat, float scale = 1, float offset = 0);
    void windowOrigin(int row);   // the output row of the target's first
    const std::map<GLuint, GLenum>& samplers() const { return shared_->samplers; }
    const float* vertexConstantsData() const { return constants_.data(); }
    size_t vertexConstantsSize() const { return vertexFloats; }
    const float* fragmentConstantsData() const { return constants_.data() + vertexFloats; }
    size_t fragmentConstantsSize() const { return fragmentFloats_; }
private:
    static constexpr size_t vertexFloats = 512 * 4;
    QOpenGLFunctions_4_3_Core& gl_;
    std::shared_ptr<Compiled> shared_;
    // Both constant banks laid out contiguously in one vector sized to bufferSize_; a small round
    // size, as drivers keep a pool of memory for every size in use.
    std::vector<float> constants_;
    size_t fragmentFloats_ = 0;
    GLuint buffer_ = 0;
    GLsizeiptr bufferSize_ = 0;
    bool dirty_ = true;   // changed since the last upload
};

QByteArray readBytes(const QString& path);
QJsonObject readObject(const QString& path);
