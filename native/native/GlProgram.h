#pragma once

#include <QJsonObject>
#include <QOpenGLFunctions_4_3_Core>
#include <QOpenGLShaderProgram>
#include <QString>
#include <QSize>
#include <array>
#include <map>
#include <vector>

class GlProgram {
public:
    // alphaGreaterZero: RSX alpha test GREATER 0 (cellGcmSetAlphaTestEnable) on an 8-bit target.
    // windowBottomUp: window positions (WPOS) count from the bottom of the target.
    // areaSampled: texture 0 is averaged over the pixel's footprint. The console reduces its bloom
    // source with 16x anisotropic filtering, which comes to that; drivers' own filters vary.
    // opaque: the program writes alpha 1.
    GlProgram(QOpenGLFunctions_4_3_Core& gl, const QString& directory,
              const QJsonObject& manifest, const QString& vertex, const QString& fragment,
              bool alphaGreaterZero = false, bool windowBottomUp = false, bool areaSampled = false, bool opaque = false);
    ~GlProgram();
    GlProgram(const GlProgram&) = delete;
    GlProgram& operator=(const GlProgram&) = delete;
    // Constant-bank locations of one parameter name for one stage mask (resolved once).
    struct Bindings { bool found = false; std::vector<int> vertex; std::vector<size_t> fragment; };
    // stages: bit 0 vertex, bit 1 fragment.
    const Bindings& bindings(const QString& name, unsigned stages = 3);
    void set(const QString& name, const QJsonArray& values, unsigned stages = 3);
    void set(const Bindings& bindings, const float* values, int count);
    void bind();
    void orientTexture(GLuint unit, bool flip, QSize size, bool repeat);
    const std::map<GLuint, GLenum>& samplers() const { return samplers_; }
    const std::array<float, 512 * 4>& vertexConstants() const { return vertexConstants_; }
    const std::vector<float>& fragmentConstants() const { return fragmentConstants_; }
private:
    void initializeConstants(const QJsonObject& metadata, bool vertex);
    std::map<std::pair<QString, unsigned>, Bindings> bindings_;
    QOpenGLFunctions_4_3_Core& gl_;
    QOpenGLShaderProgram program_;
    QJsonObject vertexMetadata_, fragmentMetadata_;
    std::array<float, 512 * 4> vertexConstants_{};
    std::vector<float> fragmentConstants_;
    GLuint buffers_[2]{};
    bool dirty_[2]{true, true};   // constant banks changed since their last upload
    struct Orientation { int transform = -1, period = -1; bool set = false, flip = false, repeat = false; QSize size; };
    std::map<GLuint, Orientation> orientations_;
    std::map<GLuint, GLenum> samplers_;
};

QByteArray readBytes(const QString& path);
QJsonObject readObject(const QString& path);
