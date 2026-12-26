#include "GlProgram.h"
#include <algorithm>
#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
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

std::shared_ptr<GlProgram::Compiled> GlProgram::compile(const QString& directory, const QJsonObject& manifest,
    const QString& vertex, const QString& fragment,
    bool alphaGreaterZero, bool windowBottomUp, bool areaSampled, bool opaque,
    std::map<QString, QByteArray>* sourceCache) {
    auto compiled = std::make_shared<Compiled>();
    compiled->vertexMetadata = manifest.value(vertex).toObject();
    compiled->fragmentMetadata = manifest.value(fragment).toObject();
    if (compiled->vertexMetadata.isEmpty() || compiled->fragmentMetadata.isEmpty()) error("Original shader is absent from the manifest");
    for (auto stage : {std::pair{QOpenGLShader::Vertex, compiled->vertexMetadata},
                       std::pair{QOpenGLShader::Fragment, compiled->fragmentMetadata}}) {
        auto source = QDir(directory).filePath(stage.second.value("glsl").toString());
        QByteArray bytes;
        if (sourceCache) {
            if (auto cached = sourceCache->find(source); cached != sourceCache->end()) bytes = cached->second;
        }
        if (bytes.isEmpty()) {
            bytes = readBytes(source);
            auto digest = stage.second.value("glsl_sha256").toString().toLatin1();
            if (digest.size() != 64 || QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != digest)
                error("Generated original shader was modified: " + source);
            if (sourceCache) sourceCache->emplace(source, bytes);
        }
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
            // Pairs adjacent 2x2 texels into single bilinear textureLod taps using exact
            // coverage weights; GL_CLAMP_TO_EDGE matches per-texel clamping across edges.
            bytes.replace(entry,
                "vec4 areaSample(sampler2D image, vec2 centre) {\n"
                "    vec2 size = vec2(textureSize(image, 0));\n"
                "    vec2 invSize = 1.0 / size;\n"
                "    vec2 span = max(vec2(abs(dFdx(centre.x)), abs(dFdy(centre.y))) * size, vec2(1.0));\n"
                "    vec2 low = centre * size - 0.5 * span, high = low + span;\n"
                "    ivec2 first = ivec2(floor(low + 0.001)), last = ivec2(ceil(high - 0.001)) - 1;\n"
                "    vec4 sum = vec4(0.0); float total = 0.0;\n"
                "    for (int y = first.y; y <= last.y; y += 2) {\n"
                "        float wy0 = min(float(y + 1), high.y) - max(float(y), low.y);\n"
                "        float wy1 = y < last.y ? min(float(y + 2), high.y) - max(float(y + 1), low.y) : 0.0;\n"
                "        float wy = wy0 + wy1;\n"
                "        float uy = (float(y) + 0.5 + (wy > 0.0 ? wy1 / wy : 0.0)) * invSize.y;\n"
                "        for (int x = first.x; x <= last.x; x += 2) {\n"
                "            float wx0 = min(float(x + 1), high.x) - max(float(x), low.x);\n"
                "            float wx1 = x < last.x ? min(float(x + 2), high.x) - max(float(x + 1), low.x) : 0.0;\n"
                "            float wx = wx0 + wx1;\n"
                "            float ux = (float(x) + 0.5 + (wx > 0.0 ? wx1 / wx : 0.0)) * invSize.x;\n"
                "            float weight = wx * wy;\n"
                "            sum += weight * textureLod(image, vec2(ux, uy), 0.0);\n"
                "            total += weight;\n"
                "        }\n"
                "    }\n"
                "    return sum / total;\n"
                "}\n"
                "void main() {");
        }
        if (!compiled->program.addShaderFromSourceCode(stage.first, bytes)) error(source + ": " + compiled->program.log());
    }
    if (!compiled->program.link()) error("Original program link failed: " + compiled->program.log());
    compiled->programId = compiled->program.programId();
    if (windowBottomUp) compiled->windowLocation = compiled->program.uniformLocation("windowOrigin");
    const auto slotCount = compiled->fragmentMetadata.value("domain").toObject().value("instruction_slots").toInt();
    if (slotCount <= 0 || slotCount > 4096) error("Invalid original fragment constant bank");
    compiled->initialFragmentConstants.resize(static_cast<size_t>(slotCount) * 4);
    const auto samplers = compiled->fragmentMetadata.value("samplers").toObject();
    for (auto i = samplers.begin(); i != samplers.end(); ++i) {
        bool valid;
        auto unit = i.key().toUInt(&valid);
        auto type = i.value().toInt();
        if (!valid || unit >= 16 || (type != 1066 && type != 1068)) error("Original sampler needs a texture adapter");
        compiled->samplers.emplace(unit, type == 1068 ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D);
    }
    for (const auto& value : compiled->vertexMetadata.value("parameters").toArray()) {
        auto p = value.toObject();
        auto initial = p.value("default_bits").toArray();
        auto index = p.value("resource_index").toInt(-1);
        if (initial.size() == 4 && index >= 0 && index < 512)
            for (int i = 0; i < 4; ++i) compiled->initialVertexConstants[index * 4 + i] = bits(initial[i]);
    }
    const auto constants = compiled->fragmentMetadata.value("constants").toObject();
    for (auto i = constants.begin(); i != constants.end(); ++i) {
        const auto offset = i.key().toUInt() * 4;
        const auto initial = i.value().toArray();
        if (offset + 4 > compiled->initialFragmentConstants.size() || initial.size() != 4) error("Invalid inline constant slot");
        for (int lane = 0; lane < 4; ++lane) compiled->initialFragmentConstants[offset + lane] = bits(initial[lane]);
    }
    return compiled;
}

GlProgram::GlProgram(QOpenGLFunctions_4_3_Core& gl, const QString& directory,
                     const QJsonObject& manifest, const QString& vertex, const QString& fragment,
                     bool alphaGreaterZero, bool windowBottomUp, bool areaSampled, bool opaque) :
    GlProgram(gl, compile(directory, manifest, vertex, fragment, alphaGreaterZero, windowBottomUp, areaSampled, opaque)) {}

GlProgram::GlProgram(QOpenGLFunctions_4_3_Core& gl, std::shared_ptr<Compiled> compiled) :
    gl_(gl), shared_(std::move(compiled)), fragmentFloats_(shared_->initialFragmentConstants.size()) {
    bufferSize_ = GLsizeiptr(std::bit_ceil((vertexFloats + fragmentFloats_) * sizeof(float)));
    constants_.resize(size_t(bufferSize_) / sizeof(float), 0.0f);
    std::copy(shared_->initialVertexConstants.begin(), shared_->initialVertexConstants.end(), constants_.begin());
    std::copy(shared_->initialFragmentConstants.begin(), shared_->initialFragmentConstants.end(), constants_.begin() + vertexFloats);
    gl_.glGenBuffers(1, &buffer_);
}

GlProgram::~GlProgram() { gl_.glDeleteBuffers(1, &buffer_); }

void GlProgram::windowOrigin(int row) {
    if (row == shared_->windowRow) return;
    if (shared_->windowLocation >= 0) gl_.glUniform4f(shared_->windowLocation, 0.0f, float(row), 0.0f, 0.0f);
    shared_->windowRow = row;
}

void GlProgram::orientTexture(GLuint unit, bool flip, QSize size, bool repeat, float scale, float offset) {
    auto& state = shared_->orientations[unit];
    const bool rectangle = shared_->samplers.at(unit) == GL_TEXTURE_RECTANGLE, wrapped = repeat && rectangle;
    if (state.set && state.flip == flip && state.repeat == repeat && state.size == size && state.scale == scale && state.offset == offset) return;
    if (!state.set) {
        state.transform = shared_->program.uniformLocation(QString("textureTransform[%1]").arg(unit).toLatin1().constData());
        state.period = shared_->program.uniformLocation(QString("texturePeriod[%1]").arg(unit).toLatin1().constData());
        if (state.transform < 0) error("Original shader needs the framebuffer orientation adapter");
        if (state.period < 0) error("Original shader needs the rectangle wrapping adapter");
    }
    if (wrapped && size.isEmpty()) error("Repeated original rectangle texture has no dimensions");
    if (rectangle && (scale != 1 || offset != 0)) error("Original rectangle texture cannot be a slice");
    if (!state.set || state.flip != flip || state.scale != scale || state.offset != offset || (rectangle && state.size != size))
        gl_.glUniform4f(state.transform, 1.0f, flip ? -scale : scale, 0.0f,
            (flip ? (rectangle ? float(size.height()) : scale) : 0.0f) + offset);
    if (!state.set || state.wrapped != wrapped || (wrapped && state.periodSize != size)) {
        gl_.glUniform2f(state.period, wrapped ? float(size.width()) : 0.0f, wrapped ? float(size.height()) : 0.0f);
        state.wrapped = wrapped;
        state.periodSize = size;
    }
    state.set = true;
    state.flip = flip;
    state.repeat = repeat;
    state.size = size;
    state.scale = scale;
    state.offset = offset;
}

const GlProgram::Bindings& GlProgram::bindings(const QString& name, unsigned stages) {
    const auto key = std::make_pair(name, stages);
    if (auto cached = shared_->bindings.find(key); cached != shared_->bindings.end()) return cached->second;
    Bindings result;
    for (int stage = 0; stage < 2; ++stage) {
        if (!(stages & (1u << stage))) continue;
        const auto& metadata = stage == 0 ? shared_->vertexMetadata : shared_->fragmentMetadata;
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
    return shared_->bindings.emplace(key, std::move(result)).first->second;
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
        if (index * 4 + count > static_cast<int>(vertexFloats)) error("Vertex parameter exceeds bank");
        write(constants_.data() + index * 4);
    }
    for (size_t offset : found.fragment) {
        if (count > 4 || offset + count > fragmentFloats_) error("Fragment parameter exceeds bank");
        write(constants_.data() + vertexFloats + offset);
    }
}

void GlProgram::bind() {
    GLuint none = 0;
    bind(none);
}

void GlProgram::bind(GLuint& boundProgram) {
    if (boundProgram != shared_->programId) {
        gl_.glUseProgram(shared_->programId);
        boundProgram = shared_->programId;
    }
    constexpr GLsizeiptr vertexBytes = vertexFloats * sizeof(float);   // a multiple of any offset alignment (at most 256)
    const auto fragmentBytes = GLsizeiptr(fragmentFloats_ * sizeof(float));
    if (dirty_) {
        gl_.glBindBuffer(GL_UNIFORM_BUFFER, buffer_);
        gl_.glBufferData(GL_UNIFORM_BUFFER, bufferSize_, constants_.data(), GL_DYNAMIC_DRAW);
        dirty_ = false;
    }
    gl_.glBindBufferRange(GL_UNIFORM_BUFFER, 0, buffer_, 0, vertexBytes);
    gl_.glBindBufferRange(GL_UNIFORM_BUFFER, 1, buffer_, vertexBytes, fragmentBytes);
}
