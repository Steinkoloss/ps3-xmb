#include "Renderer.h"
#include "OriginalImage.h"
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QtEndian>
#include <array>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <tuple>
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#endif

namespace {
[[noreturn]] void error(const QString& text) { throw std::runtime_error(text.toStdString()); }
GLenum pixelFormat(const QString& name) {
    if (name == "rgba8") return GL_RGBA8;
    if (name == "rg8") return GL_RG8;
    if (name == "rgba16f") return GL_RGBA16F;
    if (name == "rgba32f") return GL_RGBA32F;
    error("Unknown render-target format: " + name);
}
// Mesa's AMD driver takes video memory for anything up to 1 MB in blocks of 2 MB, one per size
// (rounded up to a power of two or three quarters of one). So the small things here are kept to
// few sizes: vertices stay in system memory, which is what this hint comes to, constant banks
// have one buffer size (GlProgram), and small textures are padded to one (storage).
constexpr GLenum systemMemory = GL_STREAM_DRAW;
constexpr int smallTexture = 65536;
}

Renderer::Renderer(const QString& directory, const QString& graphPath) :
    Renderer(directory, readObject(graphPath), QFileInfo(graphPath).absolutePath()) {}

// The pass graph is resolved here once (programs, targets, samplers, vertex arrays), so a
// frame only binds and draws.
Renderer::Renderer(const QString& directory, QJsonObject graph, QString resourceRoot) : root_(std::move(resourceRoot)) {
    if (!initializeOpenGLFunctions()) error("OpenGL 4.3 is required for the original-program baseline");
    if (graph.value("schema").toString() != "moyou.render-graph.v1") error("Unsupported render graph");
    const auto manifest = readObject(QDir(directory).filePath("manifest.json"));
    if (manifest.value("schema").toString() != "moyou.native-shaders.v1") error("Unsupported shader manifest");
    const auto programs = manifest.value("programs").toObject();
    createQuads();
    if (graph.contains("mesh")) bindMesh(QDir(root_).filePath(graph.value("mesh").toString()));
    const auto specifications = graph.value("passes").toArray();
    using ProgramKey = std::tuple<QString, QString, bool, bool, bool, bool>;
    std::map<ProgramKey, std::shared_ptr<GlProgram::Compiled>> compiledPrograms;
    std::map<QString, QByteArray> sourceCache;
    for (const auto& value : specifications) {
        const auto spec = value.toObject();
        Pass pass;
        pass.name = spec.value("name").toString();
        if (pass.name.isEmpty()) error("Render pass has no name");
        if (passIndex(pass.name, passes_.size()) >= 0) error("Duplicated original pass name: " + pass.name);
        const bool final = passes_.size() + 1 == size_t(specifications.size());
        const QString vertex = spec.value("vertex").toString(), fragment = spec.value("fragment").toString();
        const bool alphaGreaterZero = spec.value("alphaTest").toString() == "greater0";
        const bool windowBottomUp = spec.value("windowBottomUp").toBool();
        const bool areaSampled = spec.value("areaSampled").toBool();
        const bool opaque = spec.value("opaque").toBool();
        const ProgramKey key{vertex, fragment, alphaGreaterZero, windowBottomUp, areaSampled, opaque};
        auto& compiled = compiledPrograms[key];
        if (!compiled) compiled = GlProgram::compile(directory, programs, vertex, fragment,
            alphaGreaterZero, windowBottomUp, areaSampled, opaque, &sourceCache);
        pass.program = std::make_unique<GlProgram>(static_cast<QOpenGLFunctions_4_3_Core&>(*this), compiled);
        const auto uniforms = spec.value("uniforms").toObject();
        for (auto i = uniforms.begin(); i != uniforms.end(); ++i) pass.program->set(i.key(), i.value().toArray());
        pass.size = QSize(spec.value("width").toInt(),spec.value("height").toInt());   // 0: the output's
        pass.heightDivisor = std::max(1, spec.value("heightDivisor").toInt(1));
        pass.format = pixelFormat(spec.value("format").toString("rgba8"));
        pass.type = spec.value("rectangle").toBool() ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D;
        const auto geometry = spec.value("geometry").toString();
        pass.geometry = geometry == "sheet" ? Geometry::Sheet : geometry == "particles" ? Geometry::Particles : Geometry::Quad;
        pass.particleBit = unsigned(spec.value("particleBit").toInt(1));
        pass.bottomUp = spec.value("bottomUp").toBool();
        pass.mipmaps = spec.value("mipmaps").toBool();
        pass.cached = spec.value("cached").toBool();
        if (pass.mipmaps && (final || pass.type != GL_TEXTURE_2D)) error("Original mipmap source needs an intermediate 2D target");
        pass.add = spec.value("blend").toString() == "add";
        if (spec.contains("blend") && !pass.add) error("Unadapted original blend mode");
        const auto earlier = [&](const char* key) {
            if (!spec.contains(key)) return -1;
            const int index = passIndex(spec.value(key).toString(), passes_.size());
            if (index < 0) error("Original blend pass has no base framebuffer");
            return index;
        };
        pass.over = earlier("over");
        pass.into = earlier("into");
        while (pass.into >= 0 && passes_[size_t(pass.into)].into >= 0) pass.into = passes_[size_t(pass.into)].into;
        pass.output = spec.value("output").toBool();
        const auto banded = spec.value("banded").toString();
        pass.banded = banded == "slice" ? Banded::Slice : banded == "rows" ? Banded::Rows : Banded::No;
        if (pass.output && (pass.into >= 0 || final)) error("The output pass needs a target of its own");
        if (pass.banded != Banded::No && (pass.into >= 0 || pass.over >= 0 || spec.contains("levelOf") || pass.type != GL_TEXTURE_2D ||
                (pass.banded == Banded::Slice && pass.mipmaps) || (pass.banded == Banded::Rows && pass.add)))
            error("Original pass cannot run in bands");
        pass.levelOf = earlier("levelOf");
        if (pass.levelOf >= 0) {
            auto& base = passes_[size_t(pass.levelOf)];
            pass.level = spec.value("level").toInt();
            if (pass.level < 1 || base.size.isEmpty() || pass.into >= 0 || pass.mipmaps || final || base.mipmaps || base.levelOf >= 0 || base.into >= 0 ||
                base.format != pass.format || base.type != GL_TEXTURE_2D || pass.type != GL_TEXTURE_2D ||
                QSize(std::max(1,base.size.width() >> pass.level),std::max(1,base.size.height() >> pass.level)) != pass.size)
                error("Pass target is not a level of its base's");
            base.levels = std::max(base.levels,pass.level + 1);
        }
        const auto textures = spec.value("textures").toObject();
        for (const auto& [unit, type] : pass.program->samplers()) {
            (void)type;
            if (!textures.contains(QString::number(unit))) error("Original texture binding is missing in " + pass.name);
        }
        bool staticBindings = true;
        for (auto i = textures.begin(); i != textures.end(); ++i) {
            bool valid;
            Binding binding;
            binding.unit = i.key().toUInt(&valid);
            if (!valid || !pass.program->samplers().contains(binding.unit)) error("Invalid original texture unit");
            binding.type = pass.program->samplers().at(binding.unit);
            const auto source = i.value().toObject();
            binding.repeat = source.value("repeat").toBool();
            bool mipmapped = false;
            int level = source.value("level").toInt(-1);
            if (source.contains("native")) {
                binding.supplied = source.value("native").toString();
                staticBindings = false;
            } else if (source.contains("pass")) {
                staticBindings = false;
                binding.pass = passIndex(source.value("pass").toString(), passes_.size());
                if (binding.pass < 0) error("Original pass samples a missing predecessor");
                // Targets have their first row at the bottom; quads run texture v downwards.
                binding.flip = !pass.bottomUp;
                const auto& sampled = passes_[size_t(binding.pass)];
                if (sampled.into >= 0) binding.pass = sampled.into;
                mipmapped = sampled.mipmaps || sampled.levelOf >= 0;
                if (sampled.levelOf >= 0) level = sampled.level;
                // Only as many levels as the passes read; all of them where the hardware picks one.
                if (sampled.mipmaps) {
                    auto& levels = passes_[size_t(binding.pass)].levels;
                    levels = std::max(levels,level >= 0 ? level + 1 : 32);
                }
                if (passes_[size_t(binding.pass)].type != binding.type) error("Original pass samples an incompatible texture target");
            } else {
                binding.file = imageTexture(QDir(root_).filePath(source.value("file").toString()),
                    binding.repeat ? GL_REPEAT : GL_CLAMP_TO_EDGE, binding.type);
                binding.fileSize = imageSizes_.at(binding.file);
            }
            binding.flip = source.value("flipY").toBool(binding.flip);
            const auto wrap = [&](const char* key) -> GLint {
                if (binding.type != GL_TEXTURE_2D) return GL_CLAMP_TO_EDGE;   // the shader adapter repeats
                const auto mode = source.value(key).toString(binding.repeat ? "repeat" : "clamp");
                if (mode == "repeat") return GL_REPEAT;
                if (mode == "mirror") return GL_MIRRORED_REPEAT;
                if (mode != "clamp") error("Unknown texture addressing: " + mode);
                return GL_CLAMP_TO_EDGE;
            };
            binding.sampler = sampler(mipmapped ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR,
                wrap("wrapS"), wrap("wrapT"), level);
            pass.bindings.push_back(std::move(binding));
        }
        if (pass.cached && (pass.into >= 0 || pass.over >= 0 || pass.banded != Banded::No ||
                pass.geometry != Geometry::Quad || pass.output || final || !staticBindings))
            pass.cached = false;
        passes_.push_back(std::move(pass));
    }
    if (passes_.empty()) error("Render graph has no original programs");
}

Renderer::~Renderer() {
    for (auto& pass : passes_) {
        destroyTarget(pass.target);
        if (pass.cropArray) glDeleteVertexArrays(1, &pass.cropArray);
        if (pass.cropBuffer) glDeleteBuffers(1, &pass.cropBuffer);
    }
    glDeleteTextures(static_cast<GLsizei>(ownedTextures_.size()), ownedTextures_.data());
    for (const auto& [key, id] : samplers_) glDeleteSamplers(1, &id);
    const GLuint buffers[] = {quadBuffers_[0], quadBuffers_[1], meshVertices_, meshLayout_, particleRecords_, particleCorners_, mappedQuad_};
    glDeleteBuffers(7, buffers);
    const GLuint arrays[] = {quadArrays_[0], quadArrays_[1], meshArray_, particleArray_, mappedArray_};
    glDeleteVertexArrays(5, arrays);
    if (mappedProgram_) glDeleteProgram(mappedProgram_);
    destroyTarget(mappedTarget_);
}

int Renderer::passIndex(const QString& name, size_t before) const {
    for (size_t i = 0; i < before; ++i) if (passes_[i].name == name) return int(i);
    return -1;
}

Renderer::Pass& Renderer::pass(const QString& name) {
    const int index = passIndex(name, passes_.size());
    if (index < 0) error("Missing original pass: " + name);
    return passes_[size_t(index)];
}

GLuint Renderer::sampler(GLint minify, GLint wrapS, GLint wrapT, int level) {
    auto& id = samplers_[{minify, wrapS, wrapT, level}];
    if (id) return id;
    glGenSamplers(1, &id);
    glSamplerParameteri(id, GL_TEXTURE_MIN_FILTER, minify);
    glSamplerParameteri(id, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(id, GL_TEXTURE_WRAP_S, wrapS);
    glSamplerParameteri(id, GL_TEXTURE_WRAP_T, wrapT);
    if (level >= 0) {
        glSamplerParameterf(id, GL_TEXTURE_MIN_LOD, float(level));
        glSamplerParameterf(id, GL_TEXTURE_MAX_LOD, float(level));
    }
    return id;
}

namespace {
// Position (4) and texture coordinate (2) of a target-filling quad showing "rect" (top-left
// origin) of the texture coordinates; v runs down the target, or up it.
std::array<float,24> quadVertices(const QRectF& rect, bool bottomUp) {
    const float u0 = float(rect.left()), u1 = float(rect.right());
    float top = float(rect.top()), bottom = float(rect.bottom());
    if (bottomUp) { top = 1 - top; bottom = 1 - bottom; }
    return {-1,-1,0,1, u0,bottom, 1,-1,0,1, u1,bottom, -1,1,0,1, u0,top, 1,1,0,1, u1,top};
}
}

void Renderer::createQuads() {
    const auto quad = [&](GLuint array, GLuint buffer, const std::array<float,24>& vertices) {
        glBindVertexArray(array);
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices.data(), systemMemory);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(8);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), nullptr);
        glVertexAttribPointer(8, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), reinterpret_cast<void*>(4 * sizeof(float)));
    };
    glGenVertexArrays(2, quadArrays_);
    glGenBuffers(2, quadBuffers_);
    for (int up = 0; up < 2; ++up) quad(quadArrays_[up], quadBuffers_[up], quadVertices(QRectF(0,0,1,1), up));
    glBindVertexArray(0);
}

void Renderer::drawQuad(const Pass& pass) {
    glBindVertexArray(pass.crop.isEmpty() ? quadArrays_[pass.bottomUp] : pass.cropArray);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// A texture with immutable storage: exactly these levels, and no staging copy when it is a target
// (Mesa makes one for glTexImage2D). Left bound, linear, clamped to its edges.
GLuint Renderer::storage(GLenum type, GLenum format, QSize size, int levels) {
    const int pixel = format == GL_RGBA32F ? 16 : format == GL_RGBA16F ? 8 : format == GL_RGBA8 ? 4 : 2;
    const int copies = levels > 1 ? 1 : std::clamp(smallTexture / (size.width() * size.height() * pixel),1,128);
    GLuint texture;
    glGenTextures(1, &texture);
    if (type == GL_TEXTURE_2D && copies > 1) {
        // The first layer of an array that is as large as every other small texture.
        GLuint array;
        glGenTextures(1, &array);
        glBindTexture(GL_TEXTURE_2D_ARRAY, array);
        glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, format, size.width(), size.height(), copies);
        glTextureView(texture, GL_TEXTURE_2D, array, format, 0, 1, 0, 1);
        glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
        glDeleteTextures(1, &array);   // the view keeps the storage
        glBindTexture(type, texture);
    } else {
        // Rectangle textures have no arrays; the noise is read at texel centres, so what lies
        // beyond its last row does not matter.
        if (type == GL_TEXTURE_RECTANGLE) size.setHeight(size.height() * copies);
        glBindTexture(type, texture);
        glTexStorage2D(type, std::min(levels, int(std::bit_width(unsigned(std::max(size.width(), size.height()))))),
            format, size.width(), size.height());
    }
    glTexParameteri(type, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(type, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(type, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(type, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return texture;
}

Renderer::Target Renderer::createTarget(QSize size, GLenum format, GLenum type, int levels) {
    Target target;
    target.size = size;
    target.type = type;
    target.ownsTexture = true;
    target.texture = storage(type, format, size, levels);
    attach(target, 0);
    return target;
}

void Renderer::attach(Target& target, int level) {
    glGenFramebuffers(1, &target.framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target.type, target.texture, level);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) error("Original pass framebuffer is incomplete");
}

void Renderer::destroyTarget(Target& target) {
    if (target.framebuffer) glDeleteFramebuffers(1, &target.framebuffer);
    if (target.ownsTexture) glDeleteTextures(1, &target.texture);
    target = {};
}

void Renderer::releaseTargets() {
    for (auto& pass : passes_) { destroyTarget(pass.target); pass.cachedValid = false; }
    destroyTarget(mappedTarget_);
    checkErrors_ = true;
}

GLuint Renderer::imageTexture(const QString& path, GLenum wrap, GLenum type) {
    auto key = path + QString::number(wrap) + ":" + QString::number(type);
    if (auto existing = images_.find(key); existing != images_.end()) return existing->second;
    // TGA rows stay in stored order: the firmware uploads them so and ignores the origin bit
    // (measured on a running XMB: the particle iridescence matches only with stored order).
    const QImage image = decodeOriginalImage(path);
    if (image.isNull()) error("Cannot decode original texture: " + path);
    const GLuint texture = storage(type, GL_RGBA8, image.size());
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(type, 0, 0, 0, image.width(), image.height(), GL_RGBA, GL_UNSIGNED_BYTE, image.constBits());
    const auto addressing = type == GL_TEXTURE_RECTANGLE ? GL_CLAMP_TO_EDGE : wrap;
    glTexParameteri(type, GL_TEXTURE_WRAP_S, static_cast<GLint>(addressing));
    glTexParameteri(type, GL_TEXTURE_WRAP_T, static_cast<GLint>(addressing));
    ownedTextures_.push_back(texture);
    images_.emplace(key, texture);
    imageSizes_.emplace(texture,image.size());
    return texture;
}

void Renderer::bindMesh(const QString& path) {
    auto bytes = readBytes(path);
    if (bytes.size() != 128 * 128 * 9 * 4) error("Expected an unmodified 128 x 128 original mesh capture");
    std::vector<float> vertices(128 * 128 * 8), coordinates(128 * 128 * 2);
    for (size_t i = 0; i < 128 * 128 * 9; ++i) {
        const float value = std::bit_cast<float>(qFromLittleEndian<uint32_t>(bytes.constData() + i * 4));
        if (!std::isfinite(value)) error("Non-finite original mesh coordinate");
        const size_t vertex = i / 9, component = i % 9;
        if (component < 7) vertices[vertex * 8 + component] = value;
        else coordinates[vertex * 2 + component - 7] = value;
    }
    mesh(vertices.data());
    meshCoordinates(coordinates);
}

namespace { constexpr GLsizeiptr coordinateBytes = 128 * 128 * 2 * sizeof(float); }

void Renderer::createMesh() {
    if (meshArray_) return;
    std::vector<uint16_t> strips;   // the firmware's 127 strips
    for (unsigned y = 0; y < 127; ++y) {
        for (unsigned x = 0; x < 128; ++x)
            for (unsigned row : {y, y + 1}) strips.push_back(uint16_t(row * 128 + x));
        strips.push_back(0xffff);
    }
    indexCount_ = static_cast<GLsizei>(strips.size());
    glGenVertexArrays(1, &meshArray_);
    glGenBuffers(1, &meshVertices_);
    glGenBuffers(1, &meshLayout_);
    glBindVertexArray(meshArray_);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, meshLayout_);   // the texture coordinates, then the strips
    const auto bytes = static_cast<GLsizeiptr>(strips.size() * sizeof(uint16_t));
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, coordinateBytes + bytes, nullptr, systemMemory);
    glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, coordinateBytes, bytes, strips.data());
    for (GLuint i : {0u, 8u, 9u}) glEnableVertexAttribArray(i);
    glBindBuffer(GL_ARRAY_BUFFER, meshVertices_);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 8 * sizeof(float), nullptr);
    glVertexAttribPointer(9, 3, GL_FLOAT, GL_FALSE, 8 * sizeof(float), reinterpret_cast<void*>(4 * sizeof(float)));
    glBindBuffer(GL_ARRAY_BUFFER, meshLayout_);
    glVertexAttribPointer(8, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
    glBindVertexArray(0);
}

// Live meshes come from SurfaceEvaluator, which rejects non-finite results; captures are
// checked where they are read.
void Renderer::mesh(const float* vertices) {
    // Per-row and overall vertical NDC bounds while vertices are still warm in CPU cache:
    // bands only draw strips that overlap them.
    meshLow_ = INFINITY; meshHigh_ = -INFINITY;
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
    const __m128 zero = _mm_setzero_ps(), posInf = _mm_set1_ps(INFINITY), negInf = _mm_set1_ps(-INFINITY);
    const __m128 allOnes = _mm_cmpeq_ps(zero, zero);
    for (int r = 0; r < 128; ++r) {
        __m128 vmin = posInf, vmax = negInf, good = allOnes;
        const float* p = vertices + size_t(r) * 128 * 8;
        for (int c = 0; c < 32; ++c, p += 32) {
            const __m128 a = _mm_loadu_ps(p), b = _mm_loadu_ps(p + 8), c2 = _mm_loadu_ps(p + 16), d = _mm_loadu_ps(p + 24);
            const __m128 ab = _mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));
            const __m128 cd = _mm_shuffle_ps(c2, d, _MM_SHUFFLE(3, 1, 3, 1));
            const __m128 vy = _mm_shuffle_ps(ab, cd, _MM_SHUFFLE(2, 0, 2, 0));
            const __m128 vw = _mm_shuffle_ps(ab, cd, _MM_SHUFFLE(3, 1, 3, 1));
            good = _mm_and_ps(good, _mm_cmpgt_ps(vw, zero));
            const __m128 ndc = _mm_div_ps(vy, vw);
            vmin = _mm_min_ps(vmin, ndc);
            vmax = _mm_max_ps(vmax, ndc);
        }
        if (_mm_movemask_ps(good) != 15) {
            rowLow_[size_t(r)] = -INFINITY; rowHigh_[size_t(r)] = INFINITY;
        } else {
            vmin = _mm_min_ps(vmin, _mm_movehl_ps(vmin, vmin));
            vmin = _mm_min_ss(vmin, _mm_shuffle_ps(vmin, vmin, 1));
            vmax = _mm_max_ps(vmax, _mm_movehl_ps(vmax, vmax));
            vmax = _mm_max_ss(vmax, _mm_shuffle_ps(vmax, vmax, 1));
            rowLow_[size_t(r)] = _mm_cvtss_f32(vmin);
            rowHigh_[size_t(r)] = _mm_cvtss_f32(vmax);
        }
        meshLow_ = std::min(meshLow_, rowLow_[size_t(r)]);
        meshHigh_ = std::max(meshHigh_, rowHigh_[size_t(r)]);
    }
#else
    for (int r = 0; r < 128; ++r) {
        float lo = INFINITY, hi = -INFINITY;
        const float* p = vertices + size_t(r) * 128 * 8;
        for (int c = 0; c < 128; ++c, p += 8) {
            const float y = p[1], w = p[3];
            if (!(w > 0)) { lo = -INFINITY; hi = INFINITY; break; }
            lo = std::min(lo, y / w); hi = std::max(hi, y / w);
        }
        rowLow_[size_t(r)] = lo; rowHigh_[size_t(r)] = hi;
        meshLow_ = std::min(meshLow_, lo); meshHigh_ = std::max(meshHigh_, hi);
    }
#endif
    createMesh();
    glBindBuffer(GL_ARRAY_BUFFER, meshVertices_);
    glBufferData(GL_ARRAY_BUFFER, 128 * 128 * 8 * sizeof(float), vertices, systemMemory);
    meshReady_ = true;
}

void Renderer::meshCoordinates(const std::vector<float>& coordinates) {
    if (coordinates.size() != 128 * 128 * 2) error("Wrong-sized original sheet coordinates");
    createMesh();
    glBindBuffer(GL_ARRAY_BUFFER, meshLayout_);
    glBufferSubData(GL_ARRAY_BUFFER, 0, coordinateBytes, coordinates.data());
}

void Renderer::texture(const QString& name, QSize size, const void* rgba, bool floating, bool rectangle) {
    if (name.isEmpty() || size.isEmpty() || size.width() > 8192 || size.height() > 8192) error("Invalid native texture input");
    auto& texture = suppliedTextures_[name];
    const GLenum type = rectangle ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D;
    if (!texture.texture) {
        texture.texture = storage(type, floating ? GL_RGBA32F : GL_RGBA8, size);
        texture.type = type;
        texture.size = size;
        ownedTextures_.push_back(texture.texture);
    }
    if (texture.type != type || texture.size != size) error("Original texture changed its shape");
    glBindTexture(type, texture.texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(type, 0, 0, 0, size.width(), size.height(), GL_RGBA, floating ? GL_FLOAT : GL_UNSIGNED_BYTE, rgba);
}

void Renderer::uniform(const QString& name, const QString& parameter, const QJsonArray& values) {
    pass(name).program->set(parameter, values);
}

Renderer::Parameter Renderer::parameter(const QString& name, const QString& parameter, unsigned stages) {
    auto& program = *pass(name).program;
    const auto& bindings = program.bindings(parameter, stages);
    if (!bindings.found) error("Unknown original parameter: " + parameter);
    return {&program, &bindings};
}

void Renderer::quadRect(const QString& name, QRectF rect) {
    auto& target = pass(name);
    if (target.crop == rect) return;
    target.crop = rect;
    target.cachedValid = false;
    if (rect.isEmpty()) return;
    const auto vertices = quadVertices(rect, target.bottomUp);
    if (!target.cropArray) {
        glGenVertexArrays(1, &target.cropArray);
        glGenBuffers(1, &target.cropBuffer);
        glBindVertexArray(target.cropArray);
        glBindBuffer(GL_ARRAY_BUFFER, target.cropBuffer);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(8);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), nullptr);
        glVertexAttribPointer(8, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), reinterpret_cast<void*>(4 * sizeof(float)));
        glBindVertexArray(0);
    }
    glBindBuffer(GL_ARRAY_BUFFER, target.cropBuffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices.data(), systemMemory);
}

void Renderer::particles(const std::vector<float>& records) {
    if (records.size() % 8 || records.size() / 8 > 0x4000) error("Wrong-sized original particle records");
    if (!particleArray_) {
        glGenVertexArrays(1, &particleArray_);
        glGenBuffers(1, &particleRecords_);
        glGenBuffers(1, &particleCorners_);
        glBindVertexArray(particleArray_);
        // Original corner stream (renderer image 0x0209bff0), attribute 8.
        constexpr float corners[] = {0,0, 1,0, 1,1, 0,1};
        glBindBuffer(GL_ARRAY_BUFFER, particleCorners_);
        glBufferData(GL_ARRAY_BUFFER, sizeof corners, corners, systemMemory);
        glEnableVertexAttribArray(8);
        glVertexAttribPointer(8, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
        // RSX frequency dividers: corners per vertex, particle records per quad.
        glBindBuffer(GL_ARRAY_BUFFER, particleRecords_);
        for (GLuint i : {0u, 11u}) {
            glEnableVertexAttribArray(i);
            glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, 8 * sizeof(float), reinterpret_cast<void*>(i ? 4 * sizeof(float) : 0));
            glVertexAttribDivisor(i, 1);
        }
        glBindVertexArray(0);
    }
    glBindBuffer(GL_ARRAY_BUFFER, particleRecords_);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(records.size() * sizeof(float)), records.data(), systemMemory);
    particleCount_ = static_cast<GLsizei>(records.size() / 8);
}

void Renderer::drawParticles() {
    glBindVertexArray(particleArray_);
    // The blend constant clamps to 1, so an intensity above it takes a second draw.
    for (float scale = particleScale_; scale > 0; scale -= 1) {
        if (scale >= 1) {
            if (blendState_ != 1) { glBlendFunc(GL_ONE, GL_ONE); blendState_ = 1; }
        } else {
            glBlendColor(scale, scale, scale, scale);
            glBlendFunc(GL_CONSTANT_COLOR, GL_ONE);
            blendState_ = 2;
        }
        glDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, particleCount_);
    }
}

void Renderer::render(GLuint destination, QSize size) {
    static const bool alwaysCheck = qEnvironmentVariableIsSet("MOYOU_CHECK_GL");
    const bool check = checkErrors_ || alwaysCheck;
    if (check) while (glGetError() != GL_NO_ERROR) {}
    if (mappedSize_.isEmpty()) {
        renderGraph(destination, size);
    } else {
        if (mappedTarget_.size != mappedSize_) {
            destroyTarget(mappedTarget_);
            mappedTarget_ = createTarget(mappedSize_, GL_RGBA8);
            checkErrors_ = true;
        }
        renderGraph(mappedTarget_.framebuffer, mappedSize_);
        drawMapped(destination, size);
    }
    if (check || checkErrors_) {
        if (auto status = glGetError(); status != GL_NO_ERROR)
            error("Original passes failed, OpenGL error " + QString::number(status, 16));
        checkErrors_ = false;
    }
}

void Renderer::drawMapped(GLuint destination, QSize size) {
    if (!mappedProgram_) {
        const char* vertex = "#version 430 core\n"
            "layout(location=0) in vec2 position; layout(location=1) in vec2 coordinate; out vec2 uv;\n"
            "void main() { uv = coordinate; gl_Position = vec4(position, 0.0, 1.0); }\n";
        const char* fragment = "#version 430 core\n"
            "in vec2 uv; layout(binding=0) uniform sampler2D image; out vec4 colour;\n"
            "void main() { colour = texture(image, uv); }\n";
        mappedProgram_ = glCreateProgram();
        for (const auto& [type, source] : {std::pair{GL_VERTEX_SHADER, vertex}, std::pair{GL_FRAGMENT_SHADER, fragment}}) {
            const GLuint shader = glCreateShader(type);
            glShaderSource(shader, 1, &source, nullptr);
            glCompileShader(shader);
            GLint ok = 0;
            glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
            if (!ok) error("Mapped output shader failed to compile");
            glAttachShader(mappedProgram_, shader);
            glDeleteShader(shader);
        }
        glLinkProgram(mappedProgram_);
        GLint ok = 0;
        glGetProgramiv(mappedProgram_, GL_LINK_STATUS, &ok);
        if (!ok) error("Mapped output shader failed to link");
        glGenVertexArrays(1, &mappedArray_);
        glGenBuffers(1, &mappedQuad_);
        glBindVertexArray(mappedArray_);
        glBindBuffer(GL_ARRAY_BUFFER, mappedQuad_);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void*>(2 * sizeof(float)));
    }
    // Corners in fan order; the offscreen texture's row 0 is the image bottom.
    const std::array<QPointF, 4> positions{QPointF(-1, 1), QPointF(1, 1), QPointF(1, -1), QPointF(-1, -1)};
    float quad[16];
    for (unsigned i = 0; i < 4; ++i) {
        quad[i * 4 + 0] = float(positions[i].x()); quad[i * 4 + 1] = float(positions[i].y());
        quad[i * 4 + 2] = float(mappedCorners_[i].x()); quad[i * 4 + 3] = float(1 - mappedCorners_[i].y());
    }
    glBindVertexArray(mappedArray_);
    glBindFramebuffer(GL_FRAMEBUFFER, destination);
    glViewport(0, 0, size.width(), size.height());
    glDisable(GL_BLEND);
    glUseProgram(mappedProgram_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, mappedTarget_.texture);
    glBindBuffer(GL_ARRAY_BUFFER, mappedQuad_);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, systemMemory);
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    glBindVertexArray(0);
    glUseProgram(0);
}

namespace {
// Bands of at most 360 rows; the 64 rows of the bloom source split evenly into them.
int bandCount(int height) {
    int bands = 1;
    while (bands < 16 && height > bands * 360) bands *= 2;
    return bands;
}
// Rows a slice holds on either side of its band: the ribbon is sampled between pixels, and a
// pixel of the bloom reduction may cover part of the next band's rows.
constexpr int bandMargin = 4;
}

void Renderer::renderGraph(GLuint destination, QSize size) {
    // A host scene graph may share this context; establish the state the passes assume.
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_FRAMEBUFFER_SRGB);
    glDisable(GL_DITHER);
    glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    glBlendEquation(GL_FUNC_ADD);
    boundProgram_ = 0;
    boundFramebuffer_ = ~0u;
    blendState_ = -1;
    boundSamplers_.fill(0);
    static const bool dumping = qEnvironmentVariableIsSet("MOYOU_DUMP_PASSES");   // whole targets
    const int bands = dumping ? 1 : bandCount(size.height());
    for (size_t index = 0; index < passes_.size();) {
        size_t end = index;
        while (end < passes_.size() && passes_[end].banded != Banded::No) ++end;
        for (int band = 0; band < bands; ++band)
            for (size_t i = index; i < end; ++i) drawPass(i,destination,size,band,bands,dumping);
        if (end == index) drawPass(end++,destination,size,0,1,dumping);
        index = end;
    }
    // Leave nothing behind that a host scene graph would not expect.
    for (GLuint unit = 0; unit < 16; ++unit) if (boundUnits_ & (1u << unit)) glBindSampler(unit,0);
    boundUnits_ = 0;
    glBindVertexArray(0);
    if (boundProgram_) glUseProgram(0);
    glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
    if (blendState_ != 0) glDisable(GL_BLEND);
}

void Renderer::drawPass(size_t index, GLuint destination, QSize size, int band, int bands, bool dumping) {
    auto& pass = passes_[index];
    const bool final = index + 1 == passes_.size(), onOutput = pass.into >= 0 && passes_[size_t(pass.into)].output;
    const bool direct = onOutput || (final && pass.into < 0 && !pass.add && !pass.output);
    const QSize dimensions(pass.size.width() > 0 ? pass.size.width() : size.width(),
        pass.size.height() > 0 ? pass.size.height() : std::max(1,size.height() / pass.heightDivisor));
    const int height = dimensions.height(), begin = int(qint64(height) * band / bands), finish = int(qint64(height) * (band + 1) / bands);
    if ((final || pass.output) && dimensions != size) error("Final original pass size differs from its output surface");
    auto& target = pass.into >= 0 ? passes_[size_t(pass.into)].target : pass.target;
    if (pass.into >= 0 && !onOutput && target.size != dimensions) error("Original blend pass differs in size from its base");
    if (!direct && pass.into < 0) {
        QSize own = dimensions;
        if (pass.banded == Banded::Slice && bands > 1) own.setHeight(std::min(height,(height + bands - 1) / bands + 1 + 2 * bandMargin));
        // The bloom reduction's comes to the size of the exposure textures (see systemMemory).
        if (pass.banded == Banded::Slice && pass.size.width() > 0) own.setHeight(std::min(height,int(std::bit_ceil(unsigned(own.height())))));
        if (target.size != own) {
            destroyTarget(target);
            if (pass.levelOf >= 0) {
                target.texture = passes_[size_t(pass.levelOf)].target.texture;
                target.size = own;
                attach(target, pass.level);
            } else target = createTarget(own, pass.format, pass.type, pass.levels);
            boundFramebuffer_ = target.framebuffer;
            pass.cachedValid = false;
            checkErrors_ = true;
        }
        // Against an edge of the output the slice ends there too, so its sampler clamps the same.
        target.first = std::clamp(begin - bandMargin,0,height - own.height());
        target.rows = height;
    }
    if (pass.cached && pass.cachedValid && !pass.program->isDirty() && !dumping) return;
    const auto framebuffer = direct ? destination : target.framebuffer;
    const int first = direct || pass.into >= 0 ? 0 : target.first;
    if (framebuffer != boundFramebuffer_) {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        boundFramebuffer_ = framebuffer;
    }
    if (pass.over >= 0) {
        const auto& base = passes_[size_t(pass.over)].into >= 0 ? passes_[size_t(passes_[size_t(pass.over)].into)].target
                                                                : passes_[size_t(pass.over)].target;
        glBindFramebuffer(GL_READ_FRAMEBUFFER,base.framebuffer);
        glBlitFramebuffer(0,0,base.size.width(),base.size.height(),
            0,0,dimensions.width(),dimensions.height(),GL_COLOR_BUFFER_BIT,GL_NEAREST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER,framebuffer);
    } else if (pass.into < 0 && (pass.geometry != Geometry::Quad || pass.add)) {
        glClearColor(0,0,0,0);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    QRect viewport(0,-first,dimensions.width(),height);
    if (pass.geometry != Geometry::Quad && geometryViewport_ != QRectF(0,0,1,1)) {
        const double width = dimensions.width() / geometryViewport_.width(), whole = height / geometryViewport_.height();
        viewport = QRect(int(std::lround(-geometryViewport_.left() * width)),
            int(std::lround(-(1 - geometryViewport_.bottom()) * whole)) - first, int(std::lround(width)), int(std::lround(whole)));
    }
    bool nothing = pass.geometry == Geometry::Particles &&
        (!particleCount_ || !(particleMask_ & pass.particleBit) || particleScale_ <= 0);
    if (pass.geometry == Geometry::Sheet && bands > 1) {
        const auto row = [&](float y) { return viewport.y() + (double(y) + 1) / 2 * viewport.height(); };
        nothing = row(meshHigh_) < -1 || row(meshLow_) > target.size.height() + 1;
    }
    if (!nothing) {
        glViewport(viewport.x(), viewport.y(), viewport.width(), viewport.height());
        bool scissored = false;
        if (pass.banded == Banded::Rows && bands > 1) {
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, begin, dimensions.width(), finish - begin);
            scissored = true;
        } else if (pass.banded == Banded::Slice && pass.size.width() > 0 && bands > 1) {
            // Fixed-width slice targets are padded up to bit_ceil for VRAM pooling; skip rows
            // outside what the next pass reads while staying inside the upstream bandMargin.
            constexpr int sliceMargin = 2;
            const int low = std::max(0, begin - sliceMargin - first);
            const int high = std::min(target.size.height(), finish + sliceMargin - first);
            if (low > 0 || high < target.size.height()) {
                glEnable(GL_SCISSOR_TEST);
                glScissor(0, low, dimensions.width(), high - low);
                scissored = true;
            }
        }
        if (pass.add) {
            if (blendState_ != 1) {
                if (blendState_ != 2) glEnable(GL_BLEND);
                glBlendFunc(GL_ONE, GL_ONE);
                blendState_ = 1;
            }
        } else if (blendState_ != 0) {
            glDisable(GL_BLEND);
            blendState_ = 0;
        }
        pass.program->bind(boundProgram_);
        pass.program->windowOrigin(first);
        for (auto& binding : pass.bindings) {
            GLuint texture = binding.file;
            QSize sourceSize = binding.fileSize;
            float scale = 1, offset = 0;
            if (!texture) {
                const Target* source = nullptr;
                if (binding.pass >= 0) source = &passes_[size_t(binding.pass)].target;
                else {
                    source = binding.suppliedTarget;
                    if (!source) {
                        if (const auto supplied = suppliedTextures_.find(binding.supplied); supplied != suppliedTextures_.end()) {
                            source = &supplied->second;
                            if (source->texture) binding.suppliedTarget = source;
                        }
                    }
                }
                if (!source || !source->texture || source->type != binding.type)
                    error("Missing or incompatible native texture in " + pass.name);
                texture = source->texture;
                sourceSize = source->size;
                if (source->rows > sourceSize.height()) {
                    scale = float(source->rows) / float(sourceSize.height());
                    offset = -float(source->first) / float(sourceSize.height());
                }
            }
            pass.program->orientTexture(binding.unit, binding.flip, sourceSize, binding.repeat, scale, offset);
            glActiveTexture(GL_TEXTURE0 + binding.unit);
            glBindTexture(binding.type, texture);
            if (boundSamplers_[binding.unit] != binding.sampler) {
                glBindSampler(binding.unit, binding.sampler);
                boundSamplers_[binding.unit] = binding.sampler;
            }
            boundUnits_ |= 1u << binding.unit;
        }
        switch (pass.geometry) {
        case Geometry::Quad: drawQuad(pass); break;
        case Geometry::Particles: drawParticles(); break;
        case Geometry::Sheet:
            if (!meshReady_) error("Original sheet pass has no mesh source");
            glBindVertexArray(meshArray_);
            if (bands > 1) {
                const double ndcLow = (-1.0 - viewport.y()) / viewport.height() * 2.0 - 1.0 - 1e-5;
                const double ndcHigh = (target.size.height() + 1.0 - viewport.y()) / viewport.height() * 2.0 - 1.0 + 1e-5;
                constexpr GLsizeiptr stripIndices = 128 * 2 + 1;
                for (int s = 0; s < 127;) {
                    const float lo = std::min(rowLow_[size_t(s)], rowLow_[size_t(s + 1)]);
                    const float hi = std::max(rowHigh_[size_t(s)], rowHigh_[size_t(s + 1)]);
                    if (!(double(hi) >= ndcLow && double(lo) <= ndcHigh)) { ++s; continue; }
                    const int start = s++;
                    while (s < 127) {
                        const float nextLo = std::min(rowLow_[size_t(s)], rowLow_[size_t(s + 1)]);
                        const float nextHi = std::max(rowHigh_[size_t(s)], rowHigh_[size_t(s + 1)]);
                        if (!(double(nextHi) >= ndcLow && double(nextLo) <= ndcHigh)) break;
                        ++s;
                    }
                    const auto offset = coordinateBytes + GLsizeiptr(start) * stripIndices * GLsizeiptr(sizeof(uint16_t));
                    const auto count = GLsizei((s - start) * stripIndices - 1);
                    glDrawElements(GL_TRIANGLE_STRIP, count, GL_UNSIGNED_SHORT, reinterpret_cast<void*>(offset));
                }
            } else {
                glDrawElements(GL_TRIANGLE_STRIP, indexCount_, GL_UNSIGNED_SHORT, reinterpret_cast<void*>(coordinateBytes));
            }
            break;
        }
        if (scissored) glDisable(GL_SCISSOR_TEST);
    }
    if (pass.mipmaps && band + 1 == bands) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D,target.texture);
        glGenerateMipmap(GL_TEXTURE_2D);
    }
    if (pass.cached) pass.cachedValid = true;
    if (dumping && (!direct || onOutput)) dump(pass,framebuffer,dimensions);
    if (pass.output || (final && !direct)) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER,target.framebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,destination);
        glBlitFramebuffer(0,begin - first,size.width(),finish - first,0,begin,size.width(),finish,GL_COLOR_BUFFER_BIT,GL_NEAREST);
        boundFramebuffer_ = ~0u;
    }
}

// Development: MOYOU_DUMP_PASSES=<directory> writes every pass's target (RGBA32F rows, bottom
// first) and constant banks, to compare with a capture of the console (dev/compare_console.py).
void Renderer::dump(const Pass& pass, GLuint framebuffer, QSize size) {
    const QDir directory(qEnvironmentVariable("MOYOU_DUMP_PASSES"));
    const auto save = [&](const QString& suffix, const void* data, size_t bytes) {
        QFile file(directory.filePath(pass.name + suffix));
        if (!file.open(QIODevice::WriteOnly) || file.write(static_cast<const char*>(data),qint64(bytes)) != qint64(bytes))
            error("Cannot write " + file.fileName());
    };
    std::vector<float> pixels(size_t(size.width()) * size.height() * 4);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,framebuffer);
    glReadPixels(0,0,size.width(),size.height(),GL_RGBA,GL_FLOAT,pixels.data());
    save(QString("-%1x%2.f32").arg(size.width()).arg(size.height()),pixels.data(),pixels.size() * sizeof(float));
    save(".vc",pass.program->vertexConstantsData(),pass.program->vertexConstantsSize() * sizeof(float));
    save(".fc",pass.program->fragmentConstantsData(),pass.program->fragmentConstantsSize() * sizeof(float));
}

QImage Renderer::capture(QSize size) {
    checkErrors_ = true;
    auto target = createTarget(size, GL_RGBA8);
    render(target.framebuffer, size);
    glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
    QImage image(size, QImage::Format_RGBA8888);
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, image.bits());
    destroyTarget(target);
    return image.flipped(Qt::Vertical);
}

std::vector<float> Renderer::captureFloat(QSize size) {
    checkErrors_ = true;
    auto target = createTarget(size, GL_RGBA32F);
    render(target.framebuffer, size);
    glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
    std::vector<float> pixels(static_cast<size_t>(size.width()) * size.height() * 4);
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_FLOAT, pixels.data());
    destroyTarget(target);
    return pixels;
}
