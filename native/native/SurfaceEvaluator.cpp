#include "SurfaceEvaluator.h"
#include "SpuRuntime.h"
#include "SpuEstimate.h"
#include <algorithm>
#include <immintrin.h>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#ifndef MOYOU_ORIGINAL_SPU
// Built without the private SPU translations: the original surface stages are unavailable
// (the native ones need nothing from the SPU program).
extern "C" {
const char* moyou_spu_error(void) { return "Built without the original SPU translations (MOYOU_SPU_DIRECTORY)"; }
int moyou_spu_open(unsigned, const char*) { return 0; }
int moyou_spu_publish(void) { return 0; }
int moyou_spu_attach(void) { return 0; }
int moyou_spu_call(uint32_t, uint64_t) { return 0; }
int moyou_spu_write(uint32_t, const void*, size_t) { return 0; }
int moyou_spu_read(uint32_t, void*, size_t) { return 0; }
int moyou_spu_set_register(unsigned, const uint32_t*) { return 0; }
int moyou_spu_get_register(unsigned, uint32_t*) { return 0; }
uint64_t moyou_spu_instructions(void) { return 0; }
}
#endif

namespace {
void checked(int success) { if (!success) throw std::runtime_error(moyou_spu_error()); }
void argument(unsigned reg, uint32_t value) {
    uint32_t words[] = {value,0,0,0};
    checked(moyou_spu_set_register(reg, words));
}
void vectorArgument(unsigned reg, const SurfaceEvaluator::Vector& vector) {
    uint32_t words[4];
    for (unsigned i = 0; i < 4; ++i) words[i] = std::bit_cast<uint32_t>(vector[i]);
    checked(moyou_spu_set_register(reg, words));
}
SurfaceEvaluator::Vector result() {
    uint32_t words[4];
    checked(moyou_spu_get_register(3, words));
    SurfaceEvaluator::Vector vector;
    for (unsigned i = 0; i < 4; ++i) vector[i] = std::bit_cast<float>(words[i]);
    return vector;
}
std::array<uint8_t, 16> bigEndian(const SurfaceEvaluator::Vector& vector) {
    std::array<uint8_t, 16> bytes;
    for (unsigned i = 0; i < 4; ++i) {
        if (!std::isfinite(vector[i])) throw std::runtime_error("Non-finite original surface input");
        const auto word = std::bit_cast<uint32_t>(vector[i]);
        for (unsigned j = 0; j < 4; ++j) bytes[i * 4 + j] = word >> (24 - j * 8);
    }
    return bytes;
}
float word(const uint8_t* bytes) {
    return std::bit_cast<float>(uint32_t(bytes[0]) << 24 | uint32_t(bytes[1]) << 16 |
        uint32_t(bytes[2]) << 8 | bytes[3]);
}
}

SurfaceEvaluator::SurfaceEvaluator(const std::string& original, unsigned threads) {
    if (const auto* mode = std::getenv("MOYOU_SURFACE")) original_ = !std::strcmp(mode, "original");
    verify_ = std::getenv("MOYOU_VERIFY_NATIVE") != nullptr;
    // The native stages need no SPU: the translation and its local store are opened only to
    // run or compare with the original.
    localStore_ = original;
    errors_.resize(1);   // one context until workers are started below
    if (!original_ && !verify_) return;
    openOriginal();
    if (const auto* forced = std::getenv("MOYOU_SPU_THREADS")) threads = unsigned(std::atoi(forced));
    if (!threads) threads = std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
    threads = std::clamp(threads, 1u, 16u);
    errors_.resize(threads);
    if (threads == 1) return;
    // Every context starts from the initialized one; per-call results do not depend on
    // which context ran earlier calls (checked bit-identical against one thread).
    checked(moyou_spu_publish());
    start_ = std::make_unique<std::barrier<>>(threads);
    done_ = std::make_unique<std::barrier<>>(threads);
    for (unsigned worker = 1; worker < threads; ++worker) workers_.emplace_back([this, worker] { work(worker); });
}

void SurfaceEvaluator::openOriginal() {
    if (spuOpen_) return;
    checked(moyou_spu_open(0, localStore_.c_str()));
    argument(3, 1);
    argument(4, 0xffff);
    checked(moyou_spu_call(0x5fd8, 10000));
    spuOpen_ = true;
    if (latticeReady_) lattice(controls_, scale1_, scale2_, offset_);   // into the local store too
}

SurfaceEvaluator::~SurfaceEvaluator() {
    if (workers_.empty()) return;
    stop_ = true;
    start_->arrive_and_wait();
    for (auto& worker : workers_) worker.join();
}

void SurfaceEvaluator::work(unsigned worker) {
    if (!moyou_spu_attach()) errors_[worker] = moyou_spu_error();
    size_t applied = 0;
    for (;;) {
        start_->arrive_and_wait();
        if (stop_) return;
        try {
            if (!errors_[worker].empty()) throw std::runtime_error(errors_[worker]);
            for (; applied < log_.size(); ++applied)
                checked(moyou_spu_write(log_[applied].address, log_[applied].bytes.data(), log_[applied].bytes.size()));
            job_(worker);
        } catch (const std::exception& error) { errors_[worker] = error.what(); }
        done_->arrive_and_wait();   // main clears the log here
        done_->arrive_and_wait();
        applied = 0;
    }
}

void SurfaceEvaluator::write(uint32_t address, const void* bytes, size_t size) {
    if (!spuOpen_) return;
    checked(moyou_spu_write(address, bytes, size));
    if (!workers_.empty()) log_.push_back({address, std::vector<uint8_t>(static_cast<const uint8_t*>(bytes),
        static_cast<const uint8_t*>(bytes) + size)});
}

void SurfaceEvaluator::run(const std::function<void(unsigned)>& job) {
    if (workers_.empty()) { job(0); return; }
    job_ = job;
    start_->arrive_and_wait();
    try { job(0); } catch (const std::exception& error) { errors_[0] = error.what(); }
    done_->arrive_and_wait();
    // All contexts hold every logged write now; start the next log empty.
    log_.clear();
    done_->arrive_and_wait();
    for (auto& error : errors_)
        if (!error.empty()) { const auto message = error; error.clear(); throw std::runtime_error(message); }
}

void SurfaceEvaluator::lattice(const std::array<Vector, 128>& controls, Vector scale1, Vector scale2, Vector offset) {
    for (unsigned z = 0; z < 7; ++z)
        for (unsigned y = 0; y < 7; ++y)
            for (unsigned x = 0; x < 11; ++x) {
                const auto a = std::clamp(int(x) - 1, 0, 7);
                const auto b = std::clamp(int(y) - 1, 0, 3);
                const auto c = std::clamp(int(z) - 1, 0, 3);
                // Original CPU VMX multiply-add precedes border replication.
                auto control = controls[(c * 4 + b) * 8 + a];
                for (unsigned i = 0; i < 4; ++i) control[i] = std::fma(control[i], scale1[i], offset[i]);
                { const auto bytes = bigEndian(control); write(0xb380 + ((z * 7 + y) * 11 + x) * 16, bytes.data(), bytes.size()); }
            }
    for (unsigned z = 0; z < 7; ++z)
        for (unsigned y = 0; y < 7; ++y)
            for (unsigned x = 0; x < 11; ++x) {
                auto control = controls[(std::clamp(int(z) - 1, 0, 3) * 4 + std::clamp(int(y) - 1, 0, 3)) * 8 + std::clamp(int(x) - 1, 0, 7)];
                for (unsigned i = 0; i < 4; ++i) control[i] = std::fma(control[i], scale1[i], offset[i]);
                lattice_[(z * 7 + y) * 11 + x] = control;
            }
    scale2_ = scale2;
    offset_ = offset;
    // The original divides by the input scale with an estimate (0x3440: frest, fi, then a
    // product with 1.0, which is exact).
    for (unsigned i = 0; i < 4; ++i) reciprocal_[i] = spuReciprocal(scale1[i]);
    controls_ = controls; scale1_ = scale1;
    if (spuOpen_) {
        const Vector ones{1, 1, 1, 1};
        const auto bytes = bigEndian(ones);
        checked(moyou_spu_write(0x12000, bytes.data(), bytes.size()));
        argument(3, 0x12000);
        vectorArgument(4, scale1);
        checked(moyou_spu_call(0x3440, 100));
        const auto original = result();
        if (std::memcmp(original.data(), reciprocal_.data(), sizeof original))
            std::fprintf(stderr, "native reciprocal: 16 bytes differ\n");
    }
    { const auto bytes = bigEndian(scale1); write(0xd590, bytes.data(), bytes.size()); }
    { const auto bytes = bigEndian(scale2); write(0xd5a0, bytes.data(), bytes.size()); }
    { const auto bytes = bigEndian(offset); write(0xd5b0, bytes.data(), bytes.size()); }
    latticeReady_ = true;
}

SurfaceEvaluator::Grid SurfaceEvaluator::projectOriginal(const Grid& nodes, const Matrix& matrix) {
    openOriginal();
    if (!latticeReady_) throw std::runtime_error("The original surface requires its live FFD lattice");
    for (unsigned column = 0; column < 4; ++column) {
        Vector v;
        for (unsigned row = 0; row < 4; ++row) v[row] = matrix[column * 4 + row];
        const auto bytes = bigEndian(v);
        write(0xb300 + column * 16, bytes.data(), bytes.size());
    }
    Grid projected;
    const auto count = unsigned(errors_.size());
    run([&](unsigned worker) {
        for (unsigned node = worker; node < 361; node += count) {
            vectorArgument(3, nodes[node]);
            checked(moyou_spu_call(0x3c68, 20000));
            vectorArgument(4, result());
            argument(3, 0xb300);
            checked(moyou_spu_call(0x3bf0, 1000));
            projected[node] = result();
        }
    });
    return projected;
}

SurfaceEvaluator::Mesh SurfaceEvaluator::subdivideOriginal(const Grid& grid) {
    openOriginal();
    for (unsigned node = 0; node < grid.size(); ++node) {
        const auto bytes = bigEndian(grid[node]);
        write(0x9c00 + node * 16, bytes.data(), bytes.size());
    }
    Mesh mesh(128 * 128);
    const auto count = unsigned(errors_.size());
    run([&](unsigned worker) {
    for (unsigned patch = worker; patch < 256; patch += count) {
        const uint8_t index[] = {0,0,0,static_cast<uint8_t>(patch)};
        checked(moyou_spu_write(0xe640, index, sizeof index));
        argument(3, 0x12000);
        checked(moyou_spu_call(0x45c0, 20000));
        uint8_t vertices[0x800];
        checked(moyou_spu_read(0x12000, vertices, sizeof vertices));
        for (unsigned y = 0; y < 8; ++y)
            for (unsigned x = 0; x < 8; ++x) {
                auto& vertex = mesh[((patch / 16) * 8 + y) * 128 + (patch % 16) * 8 + x];
                for (unsigned c = 0; c < 8; ++c) {
                    vertex[c] = word(vertices + (y * 8 + x) * 32 + c * 4);
                    if (!std::isfinite(vertex[c])) throw std::runtime_error("Non-finite original surface result");
                }
            }
    }
    });
    return mesh;
}

namespace {
// Uniform cubic B-spline weights and their derivatives (the original basis, 0xd5c0).
std::array<float, 4> basis(float t) {
    const float s = 1 - t;
    return {s * s * s / 6, (3 * t * t * t - 6 * t * t + 4) / 6, (-3 * t * t * t + 3 * t * t + 3 * t + 1) / 6, t * t * t / 6};
}
std::array<float, 4> slope(float t) {
    const float s = 1 - t;
    return {-s * s / 2, (3 * t * t - 4 * t) / 2, (-3 * t * t + 2 * t + 1) / 2, t * t / 2};
}
template <class Values> float largest(const Values& a, const Values& b) {
    float error = 0;
    for (size_t i = 0; i < a.size(); ++i)
        for (size_t c = 0; c < a[i].size(); ++c) error = std::max(error, std::abs(a[i][c] - b[i][c]) / std::max(1.0f, std::abs(b[i][c])));
    return error;
}
}

// FFD (0x3c68): lattice coordinates (node - offset) / inputScale * (8,4,4), clamped to the
// lattice; cubic B-spline over the 11 x 7 x 7 bordered controls, plus the normalised
// coordinate, times the output scale. Then the camera matrix (0x3bf0).
SurfaceEvaluator::Grid SurfaceEvaluator::projectNative(const Grid& nodes, const Matrix& matrix) const {
    if (!latticeReady_) throw std::runtime_error("The original surface requires its live FFD lattice");
    static constexpr float extent[] = {8, 4, 4};
    Grid projected;
    for (unsigned node = 0; node < nodes.size(); ++node) {
        Vector n;
        for (unsigned i = 0; i < 4; ++i) n[i] = (nodes[node][i] - offset_[i]) * reciprocal_[i];
        int cell[3];
        std::array<float, 4> weight[3];
        for (unsigned a = 0; a < 3; ++a) {
            const float u = n[a] * extent[a];
            cell[a] = std::clamp(int(u), 0, int(extent[a]) - 1);
            weight[a] = basis(std::clamp(u - float(cell[a]), 0.0f, 1.0f));
        }
        Vector sum{};
        for (unsigned k = 0; k < 4; ++k)
            for (unsigned j = 0; j < 4; ++j) {
                const float wz = weight[2][k] * weight[1][j];
                const auto* row = &lattice_[((cell[2] + k) * 7 + cell[1] + j) * 11 + cell[0]];
                for (unsigned i = 0; i < 4; ++i) {
                    const float w = wz * weight[0][i];
                    for (unsigned c = 0; c < 4; ++c) sum[c] += w * row[i][c];
                }
            }
        Vector deformed;
        for (unsigned c = 0; c < 4; ++c) deformed[c] = (sum[c] + n[c]) * scale2_[c];
        for (unsigned r = 0; r < 4; ++r)
            projected[node][r] = matrix[r] * deformed[0] + matrix[4 + r] * deformed[1] + matrix[8 + r] * deformed[2] + matrix[12 + r] * deformed[3];
    }
    return projected;
}

// Patches (0x45c0): 16 x 16 bicubic B-spline patches over the 19 x 19 controls, each sampled
// 8 x 8 at t = k * 16/127; position, then normal = dv x du (unnormalised), then 0.
void SurfaceEvaluator::subdivideNative(const Grid& grid, Mesh& mesh) const {
    // Same sums in the same order as the scalar form; one SSE register per 4-float vector.
    alignas(16) float b[8][4], d[8][4];
    for (unsigned k = 0; k < 8; ++k) {
        const auto bk = basis(float(k) * 16.0f / 127.0f), dk = slope(float(k) * 16.0f / 127.0f);
        for (unsigned i = 0; i < 4; ++i) { b[k][i] = bk[i]; d[k][i] = dk[i]; }
    }
    // Along u for each of the 19 control rows: position and u-derivative at all 128 columns.
    // Up to four rows of patches use the same control row.
    __m128 along[19][128], alongSlope[19][128];
    for (unsigned r = 0; r < 19; ++r)
        for (unsigned pc = 0; pc < 16; ++pc) {
            __m128 control[4];
            for (unsigned i = 0; i < 4; ++i) control[i] = _mm_loadu_ps(grid[r * 19 + pc + i].data());
            for (unsigned x = 0; x < 8; ++x) {
                __m128 p = _mm_setzero_ps(), s = _mm_setzero_ps();
                for (unsigned i = 0; i < 4; ++i) {
                    p = _mm_add_ps(p, _mm_mul_ps(_mm_set1_ps(b[x][i]), control[i]));
                    s = _mm_add_ps(s, _mm_mul_ps(_mm_set1_ps(d[x][i]), control[i]));
                }
                along[r][pc * 8 + x] = p; alongSlope[r][pc * 8 + x] = s;
            }
        }
    mesh.resize(128 * 128);
    const __m128i exponent = _mm_set1_epi32(0x7f800000);
    const __m128 xyz = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
    __m128i special = _mm_setzero_si128();   // any lane with an all-ones exponent is inf or NaN
    const auto yzx = [](__m128 a) { return _mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 0, 2, 1)); };
    const auto zxy = [](__m128 a) { return _mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 1, 0, 2)); };
    for (unsigned y = 0; y < 128; ++y) {
        const unsigned pr = y / 8;
        __m128 by[4], dy[4];
        for (unsigned r = 0; r < 4; ++r) { by[r] = _mm_set1_ps(b[y % 8][r]); dy[r] = _mm_set1_ps(d[y % 8][r]); }
        auto* row = mesh.data() + y * 128;
        for (unsigned x = 0; x < 128; ++x) {
            __m128 p = _mm_setzero_ps(), u = _mm_setzero_ps(), v = _mm_setzero_ps();
            for (unsigned r = 0; r < 4; ++r) {
                p = _mm_add_ps(p, _mm_mul_ps(by[r], along[pr + r][x]));
                u = _mm_add_ps(u, _mm_mul_ps(by[r], alongSlope[pr + r][x]));
                v = _mm_add_ps(v, _mm_mul_ps(dy[r], along[pr + r][x]));
            }
            const __m128 normal = _mm_and_ps(xyz, _mm_sub_ps(_mm_mul_ps(yzx(v), zxy(u)), _mm_mul_ps(zxy(v), yzx(u))));
            _mm_storeu_ps(row[x].data(), p);
            _mm_storeu_ps(row[x].data() + 4, normal);
            special = _mm_or_si128(special, _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(p), exponent), exponent));
            special = _mm_or_si128(special, _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(normal), exponent), exponent));
        }
    }
    if (_mm_movemask_epi8(special)) throw std::runtime_error("Non-finite original surface result");
}

namespace {
template <class Values> void requireFinite(const Values& values, const char* message) {
    // Branch-free so it vectorizes: any lane with an all-ones exponent is inf or NaN.
    uint32_t special = 0;
    for (const auto& value : values)
        for (float c : value) special |= uint32_t((std::bit_cast<uint32_t>(c) & 0x7f800000u) == 0x7f800000u);
    if (special) throw std::runtime_error(message);
}
}

SurfaceEvaluator::Grid SurfaceEvaluator::project(const Grid& nodes, const Matrix& matrix) {
    if (original_) return projectOriginal(nodes, matrix);
    requireFinite(nodes, "Non-finite original surface input");
    auto native = projectNative(nodes, matrix);
    requireFinite(native, "Non-finite original surface result");
    if (verify_) std::fprintf(stderr, "native project: largest relative difference %.3g\n", largest(native, projectOriginal(nodes, matrix)));
    return native;
}

void SurfaceEvaluator::subdivide(const Grid& grid, Mesh& mesh) {
    if (original_) { mesh = subdivideOriginal(grid); return; }
    requireFinite(grid, "Non-finite original surface input");
    subdivideNative(grid, mesh);
    if (verify_) std::fprintf(stderr, "native subdivide: largest relative difference %.3g\n", largest(mesh, subdivideOriginal(grid)));
}

SurfaceEvaluator::Mesh SurfaceEvaluator::subdivide(const Grid& grid) {
    Mesh mesh;
    subdivide(grid, mesh);
    return mesh;
}
