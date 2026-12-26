#include "GlProgram.h"
#include <algorithm>
#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QVector4D>
#include <QVector2D>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace {
[[noreturn]] void error(const QString& text) { throw std::runtime_error(text.toStdString()); }
float bits(const QJsonValue& value) { return std::bit_cast<float>(static_cast<uint32_t>(value.toDouble())); }
}

QByteArray readBytes(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) error("Cannot read " + path + ": " + file.errorString());
    return file.readAll();
}

QJsonObject readObject(const QString& path) {
    QJsonParseError parse;
    auto document = QJsonDocument::fromJson(readBytes(path), &parse);
    if (parse.error != QJsonParseError::NoError || !document.isObject()) error("Invalid JSON: " + path);
    return document.object();
}

GlProgram::GlProgram(QOpenGLFunctions_4_3_Core& gl, const QString& directory,
                     const QJsonObject& manifest, const QString& vertex, const QString& fragment,
                     bool alphaGreaterZero, bool windowBottomUp, bool areaSampled, bool opaque) : gl_(gl) {
    vertexMetadata_ = manifest.value(vertex).toObject();
    fragmentMetadata_ = manifest.value(fragment).toObject();
    if (vertexMetadata_.isEmpty() || fragmentMetadata_.isEmpty()) error("Original shader is absent from the manifest");
    for (auto stage : {std::pair{QOpenGLShader::Vertex, vertexMetadata_},
                       std::pair{QOpenGLShader::Fragment, fragmentMetadata_}}) {
        auto source = QDir(directory).filePath(stage.second.value("glsl").toString());
        auto bytes = readBytes(source);
        auto digest = stage.second.value("glsl_sha256").toString().toLatin1();
        if (digest.size() != 64 || QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != digest)
            error("Generated original shader was modified: " + source);
        const auto append = [&](const char* statement) {   // after the original program
            const auto end = bytes.lastIndexOf('}');
            if (end < 0) error("Unexpected generated fragment program: " + source);
            bytes.insert(end, statement);
        };
        // Fixed-function alpha test: the 8-bit alpha must exceed 0.
        if (alphaGreaterZero && stage.first == QOpenGLShader::Fragment)
            append("if (!(round(clamp(colour0.a, 0.0, 1.0) * 255.0) > 0.0)) discard;\n");
        if (opaque && stage.first == QOpenGLShader::Fragment) append("colour0.a = 1.0;\n");
        if (windowBottomUp && stage.first == QOpenGLShader::Fragment) {
            const QByteArray origin("layout(origin_upper_left) in vec4 gl_FragCoord;");
            if (!bytes.contains(origin)) error("Unexpected window origin in " + source);
            bytes.replace(origin,"");
            // The target may be a slice of the output that starts further up.
            const QByteArray entry("void main() {");
            if (bytes.count(entry) != 1) error("Unexpected generated fragment program: " + source);
            bytes.replace("gl_FragCoord","(gl_FragCoord + windowOrigin)");
            bytes.replace(entry,"uniform vec4 windowOrigin;\n" + entry);
        }
        if (areaSampled && stage.first == QOpenGLShader::Fragment) {
            const QByteArray fetch("texture(tex0, "), entry("void main() {");
            if (bytes.count(fetch) != 1 || bytes.count(entry) != 1) error("Unexpected texture reads in " + source);
            bytes.replace(fetch,"areaSample(tex0, ");
            bytes.replace(entry,
                "vec4 areaSample(sampler2D image, vec2 centre) {\n"
                "    vec2 size = vec2(textureSize(image, 0));\n"
                "    vec2 span = max(vec2(abs(dFdx(centre.x)), abs(dFdy(centre.y))) * size, vec2(1.0));\n"
                "    vec2 low = centre * size - 0.5 * span, high = low + span;\n"
                "    ivec2 first = ivec2(floor(low + 0.001)), last = ivec2(ceil(high - 0.001)) - 1;\n"
                "    vec4 sum = vec4(0.0); float total = 0.0;\n"
                "    for (int y = first.y; y <= last.y; ++y) for (int x = first.x; x <= last.x; ++x) {\n"
                "        vec2 covered = min(vec2(x, y) + 1.0, high) - max(vec2(x, y), low);\n"
                "        float weight = covered.x * covered.y;\n"
                "        sum += weight * texelFetch(image, clamp(ivec2(x, y), ivec2(0), ivec2(size) - 1), 0);\n"
                "        total += weight;\n"
                "    }\n"
                "    return sum / total;\n"
                "}\n"
                "void main() {");
        }
        if (!program_.addShaderFromSourceCode(stage.first, bytes)) error(source + ": " + program_.log());
    }
    if (!program_.link()) error("Original program link failed: " + program_.log());
    const auto slotCount = fragmentMetadata_.value("domain").toObject().value("instruction_slots").toInt();
    if (slotCount <= 0 || slotCount > 4096) error("Invalid original fragment constant bank");
    fragmentConstants_.resize(static_cast<size_t>(slotCount) * 4);
    const auto samplers = fragmentMetadata_.value("samplers").toObject();
    for (auto i = samplers.begin(); i != samplers.end(); ++i) {
        bool valid;
        auto unit = i.key().toUInt(&valid);
        auto type = i.value().toInt();
        if (!valid || unit >= 16 || (type != 1066 && type != 1068)) error("Original sampler needs a texture adapter");
        samplers_.emplace(unit, type == 1068 ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D);
    }
    initializeConstants(vertexMetadata_, true);
    initializeConstants(fragmentMetadata_, false);
    gl_.glGenBuffers(1, &buffer_);
    bufferSize_ = GLsizeiptr(std::bit_ceil(sizeof vertexConstants_ + fragmentConstants_.size() * sizeof(float)));
}

GlProgram::~GlProgram() { gl_.glDeleteBuffers(1, &buffer_); }

void GlProgram::windowOrigin(int row) {
    if (row == windowRow_) return;
    if (windowLocation_ < 0) windowLocation_ = program_.uniformLocation("windowOrigin");
    if (windowLocation_ >= 0) program_.setUniformValue(windowLocation_, QVector4D(0,float(row),0,0));
    windowRow_ = row;
}

void GlProgram::orientTexture(GLuint unit, bool flip, QSize size, bool repeat, float scale, float offset) {
    auto& state = orientations_[unit];
    if (state.set && state.flip == flip && state.repeat == repeat && state.size == size && state.scale == scale && state.offset == offset) return;
    if (!state.set) {
        state.transform = program_.uniformLocation(QString("textureTransform[%1]").arg(unit).toLatin1().constData());
        state.period = program_.uniformLocation(QString("texturePeriod[%1]").arg(unit).toLatin1().constData());
        if (state.transform < 0) error("Original shader needs the framebuffer orientation adapter");
        if (state.period < 0) error("Original shader needs the rectangle wrapping adapter");
    }
    const bool rectangle = samplers_.at(unit) == GL_TEXTURE_RECTANGLE, wrapped = repeat && rectangle;
    if (wrapped && size.isEmpty()) error("Repeated original rectangle texture has no dimensions");
    if (rectangle && (scale != 1 || offset != 0)) error("Original rectangle texture cannot be a slice");
    program_.setUniformValue(state.transform, QVector4D(1, flip ? -scale : scale, 0, (flip ? (rectangle ? float(size.height()) : scale) : 0) + offset));
    program_.setUniformValue(state.period,QVector2D(wrapped ? size.width() : 0,wrapped ? size.height() : 0));
    state = {state.transform,state.period,true,flip,repeat,size,scale,offset};
}

void GlProgram::initializeConstants(const QJsonObject& metadata, bool vertex) {
    if (vertex) {
        for (const auto& value : metadata.value("parameters").toArray()) {
            auto p = value.toObject();
            auto initial = p.value("default_bits").toArray();
            auto index = p.value("resource_index").toInt(-1);
            if (initial.size() == 4 && index >= 0 && index < 512)
                for (int i = 0; i < 4; ++i) vertexConstants_[index * 4 + i] = bits(initial[i]);
        }
    } else {
        const auto constants = metadata.value("constants").toObject();
        for (auto i = constants.begin(); i != constants.end(); ++i) {
            const auto offset = i.key().toUInt() * 4;
            const auto initial = i.value().toArray();
            if (offset + 4 > fragmentConstants_.size() || initial.size() != 4) error("Invalid inline constant slot");
            for (int lane = 0; lane < 4; ++lane) fragmentConstants_[offset + lane] = bits(initial[lane]);
        }
    }
}

const GlProgram::Bindings& GlProgram::bindings(const QString& name, unsigned stages) {
    const auto key = std::make_pair(name, stages);
    if (auto cached = bindings_.find(key); cached != bindings_.end()) return cached->second;
    Bindings result;
    for (int stage = 0; stage < 2; ++stage) {
        if (!(stages & (1u << stage))) continue;
        const auto& metadata = stage == 0 ? vertexMetadata_ : fragmentMetadata_;
        for (const auto& value : metadata.value("parameters").toArray()) {
            auto parameter = value.toObject();
            if (parameter.value("name").toString() != name) continue;
            result.found = true;
            if (stage == 0) {
                auto index = parameter.value("resource_index").toInt(-1);
                if (index >= 0) result.vertex.push_back(index);
            } else {
                for (const auto& patch : parameter.value("constant_offsets").toArray())
                    result.fragment.push_back(static_cast<size_t>(patch.toInt() / 4));
            }
        }
    }
    return bindings_.emplace(key, std::move(result)).first->second;
}

void GlProgram::set(const QString& name, const QJsonArray& values, unsigned stages) {
    if (values.isEmpty() || values.size() > 16) error("Invalid original parameter value: " + name);
    const auto& found = bindings(name, stages);
    if (!found.found) error("Unknown original parameter: " + name);
    float numbers[16];
    const int count = int(values.size());
    for (int i = 0; i < count; ++i) numbers[i] = static_cast<float>(values[i].toDouble());
    set(found, numbers, count);
}

void GlProgram::set(const Bindings& found, const float* values, int count) {
    const auto write = [&](float* destination) {
        if (!std::memcmp(values, destination, size_t(count) * sizeof(float))) return;
        std::copy_n(values, count, destination);
        dirty_ = true;
    };
    for (int index : found.vertex) {
        if (index * 4 + count > static_cast<int>(vertexConstants_.size())) error("Vertex parameter exceeds bank");
        write(vertexConstants_.data() + index * 4);
    }
    for (size_t offset : found.fragment) {
        if (count > 4 || offset + count > fragmentConstants_.size()) error("Fragment parameter exceeds bank");
        write(fragmentConstants_.data() + offset);
    }
}

void GlProgram::bind() {
    if (!program_.bind()) error("Cannot bind original shader program");
    constexpr GLsizeiptr vertexBytes = sizeof vertexConstants_;   // a multiple of any offset alignment (at most 256)
    const auto fragmentBytes = GLsizeiptr(fragmentConstants_.size() * sizeof(float));
    if (dirty_) {
        gl_.glBindBuffer(GL_UNIFORM_BUFFER, buffer_);
        gl_.glBufferData(GL_UNIFORM_BUFFER, bufferSize_, nullptr, GL_DYNAMIC_DRAW);
        gl_.glBufferSubData(GL_UNIFORM_BUFFER, 0, vertexBytes, vertexConstants_.data());
        gl_.glBufferSubData(GL_UNIFORM_BUFFER, vertexBytes, fragmentBytes, fragmentConstants_.data());
        dirty_ = false;
    }
    gl_.glBindBufferRange(GL_UNIFORM_BUFFER, 0, buffer_, 0, vertexBytes);
    gl_.glBindBufferRange(GL_UNIFORM_BUFFER, 1, buffer_, vertexBytes, fragmentBytes);
}
