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

namespace {
bool surfaceAvx2() {
    static const bool ok = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && !std::getenv("MOYOU_BASELINE_CPU");
    return ok;
}

[[gnu::target("avx2,fma,prefer-vector-width=128")]]
void scaleControlsFused(const std::array<SurfaceEvaluator::Vector, 128>& controls,
                        SurfaceEvaluator::Vector scale1, SurfaceEvaluator::Vector offset,
                        std::array<SurfaceEvaluator::Vector, 128>& out) {
    const __m128 s = _mm_loadu_ps(scale1.data()), o = _mm_loadu_ps(offset.data());
    for (unsigned i = 0; i < 128; ++i)
        _mm_storeu_ps(out[i].data(), _mm_fmadd_ps(_mm_loadu_ps(controls[i].data()), s, o));
}
}

void SurfaceEvaluator::lattice(const std::array<Vector, 128>& controls, Vector scale1, Vector scale2, Vector offset) {
    // Original CPU VMX multiply-add precedes border replication: compute the 128 unique controls once.
    std::array<Vector, 128> scaled;
    if (surfaceAvx2()) {
        scaleControlsFused(controls, scale1, offset, scaled);
    } else {
        for (unsigned i = 0; i < 128; ++i)
            for (unsigned c = 0; c < 4; ++c) scaled[i][c] = std::fma(controls[i][c], scale1[c], offset[c]);
    }
    for (unsigned z = 0; z < 7; ++z) {
        const unsigned cz = unsigned(std::clamp(int(z) - 1, 0, 3)) * 4;
        for (unsigned y = 0; y < 7; ++y) {
            const unsigned cy = (cz + unsigned(std::clamp(int(y) - 1, 0, 3))) * 8;
            auto* dst = &lattice_[(z * 7 + y) * 11];
            dst[0] = scaled[cy];
            std::copy_n(&scaled[cy], 8, dst + 1);
            dst[9] = scaled[cy + 7];
            dst[10] = scaled[cy + 7];
        }
    }
    scale2_ = scale2;
    offset_ = offset;
    // The original divides by the input scale with an estimate (0x3440: frest, fi, then a
    // product with 1.0, which is exact).
    if (!latticeReady_ || scale1_ != scale1)
        for (unsigned i = 0; i < 4; ++i) reciprocal_[i] = spuReciprocal(scale1[i]);
    controls_ = controls; scale1_ = scale1;
    if (spuOpen_) {
        for (unsigned i = 0; i < 7 * 7 * 11; ++i) {
            const auto bytes = bigEndian(lattice_[i]);
            write(0xb380 + i * 16, bytes.data(), bytes.size());
        }
        const Vector ones{1, 1, 1, 1};
        const auto bytes = bigEndian(ones);
        checked(moyou_spu_write(0x12000, bytes.data(), bytes.size()));
        argument(3, 0x12000);
        vectorArgument(4, scale1);
        checked(moyou_spu_call(0x3440, 100));
        const auto original = result();
        if (std::memcmp(original.data(), reciprocal_.data(), sizeof original))
            std::fprintf(stderr, "native reciprocal: 16 bytes differ\n");
        { const auto b = bigEndian(scale1); write(0xd590, b.data(), b.size()); }
        { const auto b = bigEndian(scale2); write(0xd5a0, b.data(), b.size()); }
        { const auto b = bigEndian(offset); write(0xd5b0, b.data(), b.size()); }
    }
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

namespace {
struct PatchBasis {
    alignas(16) float b[8][4], d[8][4];
    PatchBasis() {
        for (unsigned k = 0; k < 8; ++k) {
            const auto bk = basis(float(k) * 16.0f / 127.0f), dk = slope(float(k) * 16.0f / 127.0f);
            for (unsigned i = 0; i < 4; ++i) { b[k][i] = bk[i]; d[k][i] = dk[i]; }
        }
    }
};
const PatchBasis patchBasis;

// FFD (0x3c68) + camera matrix (0x3bf0), factored along x/y/z in SIMD; identical IEEE rounding
// on baseline SSE2 and AVX2 (no FMA contraction).
inline void projectImpl(const SurfaceEvaluator::Grid& nodes, const SurfaceEvaluator::Matrix& matrix,
                        const std::array<SurfaceEvaluator::Vector, 7 * 7 * 11>& lattice,
                        const SurfaceEvaluator::Vector& offset, const SurfaceEvaluator::Vector& reciprocal,
                        const SurfaceEvaluator::Vector& scale2, SurfaceEvaluator::Grid& projected) {
    static constexpr float extent[] = {8, 4, 4};
    const __m128 vOff = _mm_loadu_ps(offset.data());
    const __m128 vRec = _mm_loadu_ps(reciprocal.data());
    const __m128 vScale2 = _mm_loadu_ps(scale2.data());
    const __m128 m0 = _mm_loadu_ps(matrix.data());
    const __m128 m1 = _mm_loadu_ps(matrix.data() + 4);
    const __m128 m2 = _mm_loadu_ps(matrix.data() + 8);
    const __m128 m3 = _mm_loadu_ps(matrix.data() + 12);
    for (unsigned node = 0; node < nodes.size(); ++node) {
        const __m128 vn = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(nodes[node].data()), vOff), vRec);
        alignas(16) float n[4];
        _mm_store_ps(n, vn);
        int cell[3];
        std::array<float, 4> weight[3];
        for (unsigned a = 0; a < 3; ++a) {
            const float u = n[a] * extent[a];
            cell[a] = std::clamp(int(u), 0, int(extent[a]) - 1);
            weight[a] = basis(std::clamp(u - float(cell[a]), 0.0f, 1.0f));
        }
        const __m128 wx0 = _mm_set1_ps(weight[0][0]), wx1 = _mm_set1_ps(weight[0][1]);
        const __m128 wx2 = _mm_set1_ps(weight[0][2]), wx3 = _mm_set1_ps(weight[0][3]);
        const __m128 wy0 = _mm_set1_ps(weight[1][0]), wy1 = _mm_set1_ps(weight[1][1]);
        const __m128 wy2 = _mm_set1_ps(weight[1][2]), wy3 = _mm_set1_ps(weight[1][3]);
        const auto rowDot = [&](const SurfaceEvaluator::Vector* row) {
            const __m128 p0 = _mm_add_ps(_mm_mul_ps(wx0, _mm_loadu_ps(row[0].data())),
                                         _mm_mul_ps(wx1, _mm_loadu_ps(row[1].data())));
            const __m128 p1 = _mm_add_ps(_mm_mul_ps(wx2, _mm_loadu_ps(row[2].data())),
                                         _mm_mul_ps(wx3, _mm_loadu_ps(row[3].data())));
            return _mm_add_ps(p0, p1);
        };
        __m128 slices[4];
        for (unsigned k = 0; k < 4; ++k) {
            const auto* base = &lattice[((cell[2] + k) * 7 + cell[1]) * 11 + cell[0]];
            const __m128 s0 = _mm_add_ps(_mm_mul_ps(wy0, rowDot(base)), _mm_mul_ps(wy1, rowDot(base + 11)));
            const __m128 s1 = _mm_add_ps(_mm_mul_ps(wy2, rowDot(base + 22)), _mm_mul_ps(wy3, rowDot(base + 33)));
            slices[k] = _mm_add_ps(s0, s1);
        }
        const __m128 z0 = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(weight[2][0]), slices[0]),
                                     _mm_mul_ps(_mm_set1_ps(weight[2][1]), slices[1]));
        const __m128 z1 = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(weight[2][2]), slices[2]),
                                     _mm_mul_ps(_mm_set1_ps(weight[2][3]), slices[3]));
        const __m128 deformed = _mm_mul_ps(_mm_add_ps(_mm_add_ps(z0, z1), vn), vScale2);
        const __m128 d0 = _mm_shuffle_ps(deformed, deformed, 0x00);
        const __m128 d1 = _mm_shuffle_ps(deformed, deformed, 0x55);
        const __m128 d2 = _mm_shuffle_ps(deformed, deformed, 0xaa);
        const __m128 d3 = _mm_shuffle_ps(deformed, deformed, 0xff);
        const __m128 c01 = _mm_add_ps(_mm_mul_ps(m0, d0), _mm_mul_ps(m1, d1));
        const __m128 c23 = _mm_add_ps(_mm_mul_ps(m2, d2), _mm_mul_ps(m3, d3));
        _mm_storeu_ps(projected[node].data(), _mm_add_ps(c01, c23));
    }
}

[[gnu::target("avx2,prefer-vector-width=128"), gnu::flatten]]
void projectAvx2(const SurfaceEvaluator::Grid& nodes, const SurfaceEvaluator::Matrix& matrix,
                 const std::array<SurfaceEvaluator::Vector, 7 * 7 * 11>& lattice,
                 const SurfaceEvaluator::Vector& offset, const SurfaceEvaluator::Vector& reciprocal,
                 const SurfaceEvaluator::Vector& scale2, SurfaceEvaluator::Grid& projected) {
    projectImpl(nodes, matrix, lattice, offset, reciprocal, scale2, projected);
}

inline void subdivideAlong(const SurfaceEvaluator::Grid& grid, __m128 (&along)[19][128], __m128 (&alongSlope)[19][128]) {
    const auto& b = patchBasis.b;
    const auto& d = patchBasis.d;
    for (unsigned r = 0; r < 19; ++r)
        for (unsigned pc = 0; pc < 16; ++pc) {
            const __m128 c0 = _mm_loadu_ps(grid[r * 19 + pc + 0].data());
            const __m128 c1 = _mm_loadu_ps(grid[r * 19 + pc + 1].data());
            const __m128 c2 = _mm_loadu_ps(grid[r * 19 + pc + 2].data());
            const __m128 c3 = _mm_loadu_ps(grid[r * 19 + pc + 3].data());
            for (unsigned x = 0; x < 8; ++x) {
                const __m128 p01 = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(b[x][0]), c0), _mm_mul_ps(_mm_set1_ps(b[x][1]), c1));
                const __m128 p23 = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(b[x][2]), c2), _mm_mul_ps(_mm_set1_ps(b[x][3]), c3));
                const __m128 s01 = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(d[x][0]), c0), _mm_mul_ps(_mm_set1_ps(d[x][1]), c1));
                const __m128 s23 = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(d[x][2]), c2), _mm_mul_ps(_mm_set1_ps(d[x][3]), c3));
                along[r][pc * 8 + x] = _mm_add_ps(p01, p23);
                alongSlope[r][pc * 8 + x] = _mm_add_ps(s01, s23);
            }
        }
}

inline void subdivideSse(const SurfaceEvaluator::Grid& grid, SurfaceEvaluator::Mesh& mesh) {
    alignas(16) __m128 along[19][128], alongSlope[19][128];
    subdivideAlong(grid, along, alongSlope);
    mesh.resize(128 * 128);
    const auto& b = patchBasis.b;
    const auto& d = patchBasis.d;
    const __m128 xyz = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
    const auto yzx = [](__m128 a) { return _mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 0, 2, 1)); };
    const auto zxy = [](__m128 a) { return _mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 1, 0, 2)); };
    for (unsigned y = 0; y < 128; ++y) {
        const unsigned pr = y / 8, ky = y % 8;
        const __m128 by0 = _mm_set1_ps(b[ky][0]), by1 = _mm_set1_ps(b[ky][1]);
        const __m128 by2 = _mm_set1_ps(b[ky][2]), by3 = _mm_set1_ps(b[ky][3]);
        const __m128 dy0 = _mm_set1_ps(d[ky][0]), dy1 = _mm_set1_ps(d[ky][1]);
        const __m128 dy2 = _mm_set1_ps(d[ky][2]), dy3 = _mm_set1_ps(d[ky][3]);
        const __m128 *a0 = along[pr], *a1 = along[pr + 1], *a2 = along[pr + 2], *a3 = along[pr + 3];
        const __m128 *s0 = alongSlope[pr], *s1 = alongSlope[pr + 1], *s2 = alongSlope[pr + 2], *s3 = alongSlope[pr + 3];
        auto* row = mesh.data() + y * 128;
        for (unsigned x = 0; x < 128; ++x) {
            const __m128 p = _mm_add_ps(_mm_add_ps(_mm_mul_ps(by0, a0[x]), _mm_mul_ps(by1, a1[x])),
                                        _mm_add_ps(_mm_mul_ps(by2, a2[x]), _mm_mul_ps(by3, a3[x])));
            const __m128 u = _mm_add_ps(_mm_add_ps(_mm_mul_ps(by0, s0[x]), _mm_mul_ps(by1, s1[x])),
                                        _mm_add_ps(_mm_mul_ps(by2, s2[x]), _mm_mul_ps(by3, s3[x])));
            const __m128 v = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dy0, a0[x]), _mm_mul_ps(dy1, a1[x])),
                                        _mm_add_ps(_mm_mul_ps(dy2, a2[x]), _mm_mul_ps(dy3, a3[x])));
            const __m128 normal = _mm_and_ps(xyz, _mm_sub_ps(_mm_mul_ps(yzx(v), zxy(u)), _mm_mul_ps(zxy(v), yzx(u))));
            _mm_storeu_ps(row[x].data(), p);
            _mm_storeu_ps(row[x].data() + 4, normal);
        }
    }
}

#ifndef _WIN32
// Two vertices per 256-bit YMM vector; identical balanced tree operations (bit-identical to SSE2).
#pragma GCC push_options
#pragma GCC target("avx2")
[[gnu::flatten]]
void subdivideAvx2(const SurfaceEvaluator::Grid& grid, SurfaceEvaluator::Mesh& mesh) {
    alignas(32) __m128 along[19][128], alongSlope[19][128];
    subdivideAlong(grid, along, alongSlope);
    mesh.resize(128 * 128);
    const auto& b = patchBasis.b;
    const auto& d = patchBasis.d;
    const __m256 xyz = _mm256_castsi256_ps(_mm256_setr_epi32(-1, -1, -1, 0, -1, -1, -1, 0));
    for (unsigned y = 0; y < 128; ++y) {
        const unsigned pr = y / 8, ky = y % 8;
        const __m256 by0 = _mm256_set1_ps(b[ky][0]), by1 = _mm256_set1_ps(b[ky][1]);
        const __m256 by2 = _mm256_set1_ps(b[ky][2]), by3 = _mm256_set1_ps(b[ky][3]);
        const __m256 dy0 = _mm256_set1_ps(d[ky][0]), dy1 = _mm256_set1_ps(d[ky][1]);
        const __m256 dy2 = _mm256_set1_ps(d[ky][2]), dy3 = _mm256_set1_ps(d[ky][3]);
        const float* a0 = reinterpret_cast<const float*>(along[pr]);
        const float* a1 = reinterpret_cast<const float*>(along[pr + 1]);
        const float* a2 = reinterpret_cast<const float*>(along[pr + 2]);
        const float* a3 = reinterpret_cast<const float*>(along[pr + 3]);
        const float* s0 = reinterpret_cast<const float*>(alongSlope[pr]);
        const float* s1 = reinterpret_cast<const float*>(alongSlope[pr + 1]);
        const float* s2 = reinterpret_cast<const float*>(alongSlope[pr + 2]);
        const float* s3 = reinterpret_cast<const float*>(alongSlope[pr + 3]);
        auto* row = mesh.data() + y * 128;
        for (unsigned x = 0; x < 128; x += 2) {
            const unsigned off = x * 4;
            const __m256 A0 = _mm256_load_ps(a0 + off), A1 = _mm256_load_ps(a1 + off);
            const __m256 A2 = _mm256_load_ps(a2 + off), A3 = _mm256_load_ps(a3 + off);
            const __m256 S0 = _mm256_load_ps(s0 + off), S1 = _mm256_load_ps(s1 + off);
            const __m256 S2 = _mm256_load_ps(s2 + off), S3 = _mm256_load_ps(s3 + off);
            const __m256 p = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(by0, A0), _mm256_mul_ps(by1, A1)),
                                           _mm256_add_ps(_mm256_mul_ps(by2, A2), _mm256_mul_ps(by3, A3)));
            const __m256 u = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(by0, S0), _mm256_mul_ps(by1, S1)),
                                           _mm256_add_ps(_mm256_mul_ps(by2, S2), _mm256_mul_ps(by3, S3)));
            const __m256 v = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(dy0, A0), _mm256_mul_ps(dy1, A1)),
                                           _mm256_add_ps(_mm256_mul_ps(dy2, A2), _mm256_mul_ps(dy3, A3)));
            const __m256 vyzx = _mm256_shuffle_ps(v, v, _MM_SHUFFLE(3, 0, 2, 1));
            const __m256 vzxy = _mm256_shuffle_ps(v, v, _MM_SHUFFLE(3, 1, 0, 2));
            const __m256 uyzx = _mm256_shuffle_ps(u, u, _MM_SHUFFLE(3, 0, 2, 1));
            const __m256 uzxy = _mm256_shuffle_ps(u, u, _MM_SHUFFLE(3, 1, 0, 2));
            const __m256 n = _mm256_and_ps(xyz, _mm256_sub_ps(_mm256_mul_ps(vyzx, uzxy), _mm256_mul_ps(vzxy, uyzx)));
            _mm256_storeu_ps(row[x].data(), _mm256_permute2f128_ps(p, n, 0x20));
            _mm256_storeu_ps(row[x + 1].data(), _mm256_permute2f128_ps(p, n, 0x31));
        }
    }
}
#pragma GCC pop_options
#else
[[gnu::target("avx2,prefer-vector-width=128"), gnu::flatten]]
void subdivideAvx2(const SurfaceEvaluator::Grid& grid, SurfaceEvaluator::Mesh& mesh) {
    subdivideSse(grid, mesh);
}
#endif
}

// FFD (0x3c68): lattice coordinates (node - offset) / inputScale * (8,4,4), clamped to the
// lattice; cubic B-spline over the 11 x 7 x 7 bordered controls, plus the normalised
// coordinate, times the output scale. Then the camera matrix (0x3bf0).
SurfaceEvaluator::Grid SurfaceEvaluator::projectNative(const Grid& nodes, const Matrix& matrix) const {
    if (!latticeReady_) throw std::runtime_error("The original surface requires its live FFD lattice");
    Grid projected;
    if (surfaceAvx2()) projectAvx2(nodes, matrix, lattice_, offset_, reciprocal_, scale2_, projected);
    else projectImpl(nodes, matrix, lattice_, offset_, reciprocal_, scale2_, projected);
    return projected;
}

// Patches (0x45c0): 16 x 16 bicubic B-spline patches over the 19 x 19 controls, each sampled
// 8 x 8 at t = k * 16/127; position, then normal = dv x du (unnormalised), then 0.
void SurfaceEvaluator::subdivideNative(const Grid& grid, Mesh& mesh) const {
    if (surfaceAvx2()) subdivideAvx2(grid, mesh);
    else subdivideSse(grid, mesh);
}

namespace {
template <class Values> void requireFinite(const Values& values, const char* message) {
    // Branch-free so it vectorizes: any lane with an all-ones exponent is inf or NaN.
    uint32_t special = 0;
    for (const auto& value : values)
        for (float c : value) special |= uint32_t((std::bit_cast<uint32_t>(c) & 0x7f800000u) == 0x7f800000u);
    if (special) throw std::runtime_error(message);
}
// Returns true if every input coordinate is finite AND small enough (< 1e18) that no bicubic
// B-spline position or cross-product normal can overflow float32.
bool requireFiniteAndCheckBound(const SurfaceEvaluator::Grid& grid, const char* message) {
    uint32_t special = 0, large = 0;
    constexpr uint32_t boundBits = 0x5d5e0b6bu;   // ~1e18f
    for (const auto& value : grid)
        for (float c : value) {
            const uint32_t bits = std::bit_cast<uint32_t>(c) & 0x7fffffffu;
            special |= uint32_t((bits & 0x7f800000u) == 0x7f800000u);
            large |= uint32_t(bits >= boundBits);
        }
    if (special) throw std::runtime_error(message);
    return !large;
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
    const bool safeBound = requireFiniteAndCheckBound(grid, "Non-finite original surface input");
    subdivideNative(grid, mesh);
    if (!safeBound) requireFinite(mesh, "Non-finite original surface result");
    if (verify_) std::fprintf(stderr, "native subdivide: largest relative difference %.3g\n", largest(mesh, subdivideOriginal(grid)));
}

SurfaceEvaluator::Mesh SurfaceEvaluator::subdivide(const Grid& grid) {
    Mesh mesh;
    subdivide(grid, mesh);
    return mesh;
}
