// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// CPU evaluator for the straight-line NV40/RSX fragment programs used by the FFD deformation
// pass (reference/lines/lib/moyou/ffd_shader*.fpo). Decodes the public Cg binary layout
// (see tools/cg.py and tools/glsl_fragment.py; RPCS3 CgBinaryProgram.h / RSXFragmentProgram.h)
// and evaluates the 128 lattice points without needing an OpenGL context or GPU readback.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

class FfdEvaluator {
public:
    using Vector = std::array<float, 4>;

    explicit FfdEvaluator(const std::string& path) {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) throw std::runtime_error("Cannot read original FFD program: " + path);
        const auto size = file.tellg();
        if (size < 32 || size > 0x100000) throw std::runtime_error("Invalid original FFD program size: " + path);
        std::vector<uint8_t> data(static_cast<size_t>(size));
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(data.data()), size))
            throw std::runtime_error("Cannot read original FFD program: " + path);
        parse(data);
        buildInputs();
    }

    void evaluate(float time, std::array<Vector, 128>& out) const {
        static const bool fused = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && !std::getenv("MOYOU_BASELINE_CPU");
        if (fused) evaluateFused(time, out);
        else evaluateImpl(time, out);
    }

private:
    enum Op : uint8_t { Mov, Mul, Add, Mad, Dp2, Dp3, Dp4, Min, Max, Frc, Flr, Tex, Rcp, Rsq, Ex2, Lg2, Cos, Sin, Div, DivSq };
    struct Source {
        uint8_t kind = 0;       // 0 = reg, 1 = input, 2 = literal
        uint8_t reg = 0;
        bool half = false;
        uint8_t swizzle[4]{0, 1, 2, 3};
        uint8_t precision = 0;
        bool absolute = false;
        bool negate = false;
    };
    struct Instruction {
        Op op = Mov;
        uint8_t dst = 0, mask = 0, attr = 0, clampMode = 0, operands = 0;
        bool halfDst = false, noDst = false;
        float scale = 1.0f;
        uint16_t literalSlot = 0;
        Source src[3]{};
    };
    union Channel {
        alignas(16) float f[128];
        alignas(16) uint32_t u[128];
    };
    struct State {
        Channel regs[16][4]{};
        bool varies[16][4]{};
    };

    static uint32_t be32(const std::vector<uint8_t>& d, size_t off) {
        if (off + 4 > d.size()) throw std::runtime_error("Truncated Cg binary");
        return (uint32_t(d[off]) << 24) | (uint32_t(d[off + 1]) << 16) | (uint32_t(d[off + 2]) << 8) | d[off + 3];
    }
    static uint32_t field(uint32_t w, unsigned shift, unsigned width = 1) {
        return (w >> shift) & ((1u << width) - 1u);
    }
    static uint16_t floatToHalf(float value) {
        // IEEE-754 binary32 -> binary16, round to nearest even (matching GLSL packHalf2x16).
        const uint32_t bits = std::bit_cast<uint32_t>(value);
        const uint32_t sign = (bits >> 16) & 0x8000u;
        const uint32_t absBits = bits & 0x7fffffffu;
        if (absBits >= 0x47800000u) {
            if (absBits > 0x7f800000u) return uint16_t(sign | 0x7e00u | ((absBits >> 13) & 0x3ffu));
            return uint16_t(sign | 0x7c00u);
        }
        if (absBits < 0x38800000u) {
            if (absBits < 0x33000000u) return uint16_t(sign);
            const uint32_t exp = absBits >> 23;
            const uint32_t mant = (absBits & 0x7fffffu) | 0x800000u;
            const uint32_t shift = 126u - exp;
            const uint32_t roundBit = 1u << (shift - 1u);
            const uint32_t sticky = (mant & (roundBit - 1u)) != 0;
            uint32_t h = mant >> shift;
            if ((mant & roundBit) && (sticky || (h & 1u))) ++h;
            return uint16_t(sign | h);
        }
        const uint32_t hExp = ((absBits >> 23) - 112u) << 10;
        const uint32_t mant = absBits & 0x7fffffu;
        const uint32_t roundBit = 0x1000u;
        const uint32_t sticky = (mant & 0xfffu) != 0;
        uint32_t h = hExp | (mant >> 13);
        if ((mant & roundBit) && (sticky || (h & 1u))) ++h;
        return uint16_t(sign | h);
    }
    static float halfToFloat(uint16_t h) {
        const uint32_t sign = uint32_t(h & 0x8000u) << 16;
        uint32_t exp = (h >> 10) & 0x1fu, mant = h & 0x3ffu;
        if (exp == 31u) return std::bit_cast<float>(sign | 0x7f800000u | (mant << 13));
        if (exp == 0u) {
            if (!mant) return std::bit_cast<float>(sign);
            int shift = 0;
            while (!(mant & 0x400u)) { mant <<= 1; ++shift; }
            return std::bit_cast<float>(sign | (uint32_t(113 - shift) << 23) | ((mant & 0x3ffu) << 13));
        }
        return std::bit_cast<float>(sign | ((exp + 112u) << 23) | (mant << 13));
    }
    static void clampRange(uint8_t mode, float& lo, float& hi) {
        if (mode == 1) { lo = -65504.0f; hi = 65504.0f; }
        else if (mode == 2) { lo = -2.0f; hi = 2.0f; }
        else if (mode == 3) { lo = -1.0f; hi = 1.0f; }
        else { lo = 0.0f; hi = 1.0f; }
    }

    // Load one swizzled source lane into dst[0..n-1] (n = 1 if uniform, else uniqueCount_).
    inline bool loadLane(const Source& src, unsigned lane, const State& s, const Vector* constants,
                         uint16_t literalSlot, uint8_t attr, unsigned count, float* dst) const {
        const uint8_t sw = src.swizzle[lane];
        bool varying = false;
        if (src.kind == 0) {
            if (src.half) {
                const uint8_t r = src.reg / 2u;
                const unsigned word = (src.reg & 1u) * 2u + (sw >> 1);
                varying = s.varies[r][word];
                const unsigned n = varying ? count : 1u;
                const uint32_t* p = s.regs[r][word].u;
                if (sw & 1u) for (unsigned i = 0; i < n; ++i) dst[i] = halfToFloat(uint16_t(p[i] >> 16));
                else for (unsigned i = 0; i < n; ++i) dst[i] = halfToFloat(uint16_t(p[i] & 0xffffu));
            } else {
                varying = s.varies[src.reg][sw];
                const unsigned n = varying ? count : 1u;
                const float* p = s.regs[src.reg][sw].f;
                for (unsigned i = 0; i < n; ++i) dst[i] = p[i];
            }
        } else if (src.kind == 1) {
            if (attr != 4) throw std::runtime_error("Unsupported original FFD input attribute");
            varying = (sw == 0);
            if (sw == 0) for (unsigned i = 0; i < count; ++i) dst[i] = uniqueUv_[i];
            else dst[0] = sw == 1 ? 0.5f : sw == 3 ? 1.0f : 0.0f;
        } else {
            dst[0] = constants[literalSlot][sw];
        }
        const unsigned n = varying ? count : 1u;
        if (src.precision == 4) for (unsigned i = 0; i < n; ++i) dst[i] = std::clamp(dst[i], 0.0f, 1.0f);
        if (src.absolute) for (unsigned i = 0; i < n; ++i) dst[i] = std::fabs(dst[i]);
        if (src.precision && src.precision != 4) {
            float lo, hi; clampRange(src.precision, lo, hi);
            for (unsigned i = 0; i < n; ++i) dst[i] = std::clamp(dst[i], lo, hi);
        }
        if (src.negate) for (unsigned i = 0; i < n; ++i) dst[i] = -dst[i];
        return varying;
    }

    inline void evaluateImpl(float time, std::array<Vector, 128>& out) const {
        std::array<Vector, 128> stackConstants;
        std::vector<Vector> heapConstants;
        Vector* constants = stackConstants.data();
        if (constants_.size() <= stackConstants.size()) {
            std::copy(constants_.begin(), constants_.end(), stackConstants.begin());
        } else {
            heapConstants = constants_;
            constants = heapConstants.data();
        }
        for (uint32_t slot : timeSlots_) constants[slot][0] = time;

        State s{};
        const unsigned count = uniqueCount_;
        alignas(16) float a[128], b[128], c[128], res[4][128];
        bool resVar[4];

        for (const auto& ins : instructions_) {
            const uint8_t mask = ins.mask;
            if (!mask || ins.noDst) continue;

            const bool scalarOp = ins.op == Rcp || ins.op == Rsq || ins.op == Ex2 || ins.op == Lg2 ||
                                  ins.op == Cos || ins.op == Sin;
            const bool dotOp = ins.op == Dp2 || ins.op == Dp3 || ins.op == Dp4;
            const bool divOp = ins.op == Div || ins.op == DivSq;

            if (ins.op == Tex) {
                for (unsigned lane = 0; lane < 4; ++lane) {
                    if (!(mask & (1u << lane))) continue;
                    resVar[lane] = true;
                    for (unsigned i = 0; i < count; ++i) res[lane][i] = uniqueUvw_[lane][i];
                }
            } else if (scalarOp) {
                const bool va = loadLane(ins.src[0], 0, s, constants, ins.literalSlot, ins.attr, count, a);
                const unsigned n = va ? count : 1u;
                alignas(16) float tmp[128];
                switch (ins.op) {
                case Rcp: for (unsigned i = 0; i < n; ++i) tmp[i] = 1.0f / a[i]; break;
                case Rsq: for (unsigned i = 0; i < n; ++i) tmp[i] = 1.0f / std::sqrt(std::fabs(a[i])); break;
                case Ex2: for (unsigned i = 0; i < n; ++i) tmp[i] = std::exp2(a[i]); break;
                case Lg2: for (unsigned i = 0; i < n; ++i) tmp[i] = std::log2(a[i]); break;
                case Cos: for (unsigned i = 0; i < n; ++i) tmp[i] = std::cos(a[i]); break;
                case Sin: for (unsigned i = 0; i < n; ++i) tmp[i] = std::sin(a[i]); break;
                default: break;
                }
                for (unsigned lane = 0; lane < 4; ++lane) {
                    if (!(mask & (1u << lane))) continue;
                    resVar[lane] = va;
                    for (unsigned i = 0; i < n; ++i) res[lane][i] = tmp[i];
                }
            } else if (dotOp) {
                const unsigned dims = ins.op == Dp2 ? 2u : ins.op == Dp3 ? 3u : 4u;
                alignas(16) float acc[128];
                bool vAcc = false;
                for (unsigned d = 0; d < dims; ++d) {
                    const bool va = loadLane(ins.src[0], d, s, constants, ins.literalSlot, ins.attr, count, a);
                    const bool vb = loadLane(ins.src[1], d, s, constants, ins.literalSlot, ins.attr, count, b);
                    if (d == 0) {
                        vAcc = va || vb;
                        const unsigned n = vAcc ? count : 1u;
                        for (unsigned i = 0; i < n; ++i) acc[i] = a[va ? i : 0] * b[vb ? i : 0];
                    } else {
                        if (!vAcc && (va || vb)) {
                            const float prev = acc[0];
                            for (unsigned i = 1; i < count; ++i) acc[i] = prev;
                            vAcc = true;
                        }
                        const unsigned n = vAcc ? count : 1u;
                        for (unsigned i = 0; i < n; ++i) acc[i] += a[va ? i : 0] * b[vb ? i : 0];
                    }
                }
                const unsigned n = vAcc ? count : 1u;
                for (unsigned lane = 0; lane < 4; ++lane) {
                    if (!(mask & (1u << lane))) continue;
                    resVar[lane] = vAcc;
                    for (unsigned i = 0; i < n; ++i) res[lane][i] = acc[i];
                }
            } else if (divOp) {
                const bool vb = loadLane(ins.src[1], 0, s, constants, ins.literalSlot, ins.attr, count, b);
                const unsigned nb = vb ? count : 1u;
                if (ins.op == DivSq) for (unsigned i = 0; i < nb; ++i) b[i] = 1.0f / std::sqrt(b[i]);
                for (unsigned lane = 0; lane < 4; ++lane) {
                    if (!(mask & (1u << lane))) continue;
                    const bool va = loadLane(ins.src[0], lane, s, constants, ins.literalSlot, ins.attr, count, a);
                    const bool v = va || vb;
                    resVar[lane] = v;
                    const unsigned n = v ? count : 1u;
                    if (ins.op == Div) for (unsigned i = 0; i < n; ++i) res[lane][i] = a[va ? i : 0] / b[vb ? i : 0];
                    else for (unsigned i = 0; i < n; ++i) res[lane][i] = a[va ? i : 0] * b[vb ? i : 0];
                }
            } else {
                for (unsigned lane = 0; lane < 4; ++lane) {
                    if (!(mask & (1u << lane))) continue;
                    const bool va = loadLane(ins.src[0], lane, s, constants, ins.literalSlot, ins.attr, count, a);
                    const bool vb = ins.operands >= 2 ? loadLane(ins.src[1], lane, s, constants, ins.literalSlot, ins.attr, count, b) : false;
                    const bool vc = ins.operands >= 3 ? loadLane(ins.src[2], lane, s, constants, ins.literalSlot, ins.attr, count, c) : false;
                    const bool v = va || vb || vc;
                    resVar[lane] = v;
                    const unsigned n = v ? count : 1u;
                    float* dst = res[lane];
                    switch (ins.op) {
                    case Mov: for (unsigned i = 0; i < n; ++i) dst[i] = a[i]; break;
                    case Mul:
                        if (va && vb) for (unsigned i = 0; i < n; ++i) dst[i] = a[i] * b[i];
                        else if (va) { const float k = b[0]; for (unsigned i = 0; i < n; ++i) dst[i] = a[i] * k; }
                        else if (vb) { const float k = a[0]; for (unsigned i = 0; i < n; ++i) dst[i] = k * b[i]; }
                        else dst[0] = a[0] * b[0];
                        break;
                    case Add:
                        if (va && vb) for (unsigned i = 0; i < n; ++i) dst[i] = a[i] + b[i];
                        else if (va) { const float k = b[0]; for (unsigned i = 0; i < n; ++i) dst[i] = a[i] + k; }
                        else if (vb) { const float k = a[0]; for (unsigned i = 0; i < n; ++i) dst[i] = k + b[i]; }
                        else dst[0] = a[0] + b[0];
                        break;
                    case Mad:
                        if (va && vb && vc) for (unsigned i = 0; i < n; ++i) dst[i] = std::fma(a[i], b[i], c[i]);
                        else if (!v) dst[0] = std::fma(a[0], b[0], c[0]);
                        else for (unsigned i = 0; i < n; ++i) dst[i] = std::fma(a[va ? i : 0], b[vb ? i : 0], c[vc ? i : 0]);
                        break;
                    case Min: for (unsigned i = 0; i < n; ++i) dst[i] = std::min(a[va ? i : 0], b[vb ? i : 0]); break;
                    case Max: for (unsigned i = 0; i < n; ++i) dst[i] = std::max(a[va ? i : 0], b[vb ? i : 0]); break;
                    case Frc: for (unsigned i = 0; i < n; ++i) dst[i] = a[i] - std::floor(a[i]); break;
                    case Flr: for (unsigned i = 0; i < n; ++i) dst[i] = std::floor(a[i]); break;
                    default: break;
                    }
                }
            }

            // Post-ops and destination write.
            for (unsigned lane = 0; lane < 4; ++lane) {
                if (!(mask & (1u << lane))) continue;
                const unsigned n = resVar[lane] ? count : 1u;
                float* dst = res[lane];
                if (ins.scale != 1.0f) { const float k = ins.scale; for (unsigned i = 0; i < n; ++i) dst[i] *= k; }
                if (ins.halfDst) for (unsigned i = 0; i < n; ++i) dst[i] = std::clamp(dst[i], -65504.0f, 65504.0f);
                if (ins.clampMode) {
                    float lo, hi; clampRange(ins.clampMode, lo, hi);
                    for (unsigned i = 0; i < n; ++i) dst[i] = std::clamp(dst[i], lo, hi);
                }
            }
            if (!ins.halfDst) {
                for (unsigned lane = 0; lane < 4; ++lane) {
                    if (!(mask & (1u << lane))) continue;
                    s.varies[ins.dst][lane] = resVar[lane];
                    const unsigned n = resVar[lane] ? count : 1u;
                    std::memcpy(s.regs[ins.dst][lane].f, res[lane], n * sizeof(float));
                }
            } else {
                const uint8_t r = ins.dst / 2u;
                const unsigned base = (ins.dst & 1u) * 2u;
                for (unsigned pair = 0; pair < 2; ++pair) {
                    const uint8_t loBit = uint8_t(1u << (pair * 2u)), hiBit = uint8_t(1u << (pair * 2u + 1u));
                    if (!(mask & (loBit | hiBit))) continue;
                    const unsigned w = base + pair;
                    const bool prevVar = s.varies[r][w];
                    const bool loVar = (mask & loBit) ? resVar[pair * 2u] : prevVar;
                    const bool hiVar = (mask & hiBit) ? resVar[pair * 2u + 1u] : prevVar;
                    const bool outVar = prevVar || loVar || hiVar;
                    const unsigned n = outVar ? count : 1u;
                    uint32_t* words = s.regs[r][w].u;
                    const uint32_t prev0 = words[0];
                    for (unsigned i = 0; i < n; ++i) {
                        const uint32_t cur = prevVar ? words[i] : prev0;
                        const uint16_t lo = (mask & loBit) ? floatToHalf(res[pair * 2u][loVar ? i : 0]) : uint16_t(cur & 0xffffu);
                        const uint16_t hi = (mask & hiBit) ? floatToHalf(res[pair * 2u + 1u][hiVar ? i : 0]) : uint16_t(cur >> 16);
                        words[i] = uint32_t(lo) | (uint32_t(hi) << 16);
                    }
                    s.varies[r][w] = outVar;
                }
            }
        }

        // Unpack the unique outputs and scatter to all 128 lattice points.
        std::array<Vector, 128> uniqueOut{};
        if (outputFromH0_) {
            const bool v0 = s.varies[0][0], v1 = s.varies[0][1];
            for (unsigned i = 0; i < count; ++i) {
                const uint32_t lo = s.regs[0][0].u[v0 ? i : 0], hi = s.regs[0][1].u[v1 ? i : 0];
                uniqueOut[i] = {halfToFloat(uint16_t(lo & 0xffffu)), halfToFloat(uint16_t(lo >> 16)),
                                halfToFloat(uint16_t(hi & 0xffffu)), halfToFloat(uint16_t(hi >> 16))};
            }
        } else {
            for (unsigned i = 0; i < count; ++i)
                for (unsigned c = 0; c < 4; ++c) uniqueOut[i][c] = s.regs[0][c].f[s.varies[0][c] ? i : 0];
        }
        for (unsigned i = 0; i < 128; ++i) out[i] = uniqueOut[remap_[i]];
    }

    [[gnu::target("avx2,fma,prefer-vector-width=128"), gnu::flatten]]
    void evaluateFused(float time, std::array<Vector, 128>& out) const {
        evaluateImpl(time, out);
    }

    void buildInputs() {
        std::array<Vector, 128> uvw;
        for (unsigned z = 0; z < 4; ++z)
            for (unsigned y = 0; y < 4; ++y)
                for (unsigned x = 0; x < 8; ++x)
                    uvw[(z * 4 + y) * 8 + x] = {float(x) * 0.125f, float(y) * 0.25f, float(z) * 0.25f, 0.0f};
        // Deduplicate lattice points that have identical inputs to the program (e.g. if TEX only writes x and z).
        bool usesRawUv = false;
        uint8_t texMask = 0;
        for (const auto& ins : instructions_) {
            if (ins.op == Tex) texMask |= ins.mask;
            else for (unsigned k = 0; k < ins.operands; ++k)
                if (ins.src[k].kind == 1) usesRawUv = true;
        }
        uniqueCount_ = 0;
        for (unsigned i = 0; i < 128; ++i) {
            unsigned found = uniqueCount_;
            if (!usesRawUv) {
                for (unsigned j = 0; j < uniqueCount_; ++j) {
                    bool same = true;
                    for (unsigned c = 0; c < 4; ++c)
                        if ((texMask & (1u << c)) && uniqueUvw_[c][j] != uvw[i][c]) { same = false; break; }
                    if (same) { found = j; break; }
                }
            }
            if (found == uniqueCount_) {
                for (unsigned c = 0; c < 4; ++c) uniqueUvw_[c][uniqueCount_] = uvw[i][c];
                uniqueUv_[uniqueCount_] = (float(i) + 0.5f) / 128.0f;
                ++uniqueCount_;
            }
            remap_[i] = uint8_t(found);
        }
    }

    void parse(const std::vector<uint8_t>& data) {
        const uint32_t profile = be32(data, 0), revision = be32(data, 4), total = be32(data, 8);
        const uint32_t count = be32(data, 12), params = be32(data, 16), domain = be32(data, 20);
        const uint32_t codeSize = be32(data, 24), codeOffset = be32(data, 28);
        if (profile != 7004 || revision != 6 || total != data.size() || !codeSize || (codeSize & 15) ||
            (codeOffset & 15) || codeOffset + codeSize > data.size() || domain + 24 > data.size())
            throw std::runtime_error("Unsupported original FFD Cg binary");
        outputFromH0_ = data[domain + 19] != 0;
        if (data[domain + 20] != 0 || data[domain + 21] != 0)
            throw std::runtime_error("Unsupported original FFD shader domain flags");
        constants_.assign(codeSize / 16, Vector{});
        for (uint32_t i = 0; i < count; ++i) {
            const size_t base = size_t(params) + size_t(i) * 48;
            const uint32_t nameOff = be32(data, base + 16), patchOff = be32(data, base + 24);
            if (!nameOff || nameOff >= data.size()) continue;
            const char* name = reinterpret_cast<const char*>(data.data() + nameOff);
            if (!std::strcmp(name, "_Time") && patchOff) {
                const uint32_t n = be32(data, patchOff);
                for (uint32_t k = 0; k < n; ++k) {
                    const uint32_t off = be32(data, patchOff + 4 + k * 4);
                    if ((off & 15) || off >= codeSize) throw std::runtime_error("Invalid FFD constant patch");
                    timeSlots_.push_back(off / 16);
                }
            }
        }
        size_t offset = 0;
        bool ended = false;
        while (offset < codeSize) {
            uint32_t w[4];
            for (int k = 0; k < 4; ++k) {
                const uint32_t packed = be32(data, codeOffset + offset + k * 4);
                w[k] = (packed >> 16) | ((packed & 0xffffu) << 16);
            }
            const uint32_t opcode = field(w[0], 24, 6) | (field(w[2], 31) << 6);
            const bool literal = field(w[1], 0, 2) == 2 || field(w[2], 0, 2) == 2 || field(w[3], 0, 2) == 2;
            const uint16_t litSlot = uint16_t(offset / 16 + 1);
            if (literal) {
                if (offset + 32 > codeSize) throw std::runtime_error("Truncated FFD literal");
                for (int k = 0; k < 4; ++k) {
                    const uint32_t packed = be32(data, codeOffset + offset + 16 + k * 4);
                    constants_[litSlot][k] = std::bit_cast<float>((packed >> 16) | ((packed & 0xffffu) << 16));
                }
            }
            offset += literal ? 32 : 16;
            const bool end = (w[0] & 1u) != 0;
            if (opcode == 0 || opcode == 61 || opcode == 62) {
                if (end) { ended = true; break; }
                continue;
            }
            if (field(w[0], 8) || field(w[1], 18, 3) != 7 || field(w[3], 30))
                throw std::runtime_error("Unsupported predicated/indexed FFD instruction");
            Instruction ins;
            switch (opcode) {
            case 1: ins.op = Mov; ins.operands = 1; break;
            case 2: ins.op = Mul; ins.operands = 2; break;
            case 3: ins.op = Add; ins.operands = 2; break;
            case 4: ins.op = Mad; ins.operands = 3; break;
            case 5: ins.op = Dp3; ins.operands = 2; break;
            case 6: ins.op = Dp4; ins.operands = 2; break;
            case 8: ins.op = Min; ins.operands = 2; break;
            case 9: ins.op = Max; ins.operands = 2; break;
            case 16: ins.op = Frc; ins.operands = 1; break;
            case 17: ins.op = Flr; ins.operands = 1; break;
            case 23: ins.op = Tex; ins.operands = 1; break;
            case 26: ins.op = Rcp; ins.operands = 1; break;
            case 27: ins.op = Rsq; ins.operands = 1; break;
            case 28: ins.op = Ex2; ins.operands = 1; break;
            case 29: ins.op = Lg2; ins.operands = 1; break;
            case 34: ins.op = Cos; ins.operands = 1; break;
            case 35: ins.op = Sin; ins.operands = 1; break;
            case 56: ins.op = Dp2; ins.operands = 2; break;
            case 58: ins.op = Div; ins.operands = 2; break;
            case 59: ins.op = DivSq; ins.operands = 2; break;
            default: throw std::runtime_error("Unsupported original FFD opcode: " + std::to_string(opcode));
            }
            ins.dst = uint8_t(field(w[0], 1, 6));
            ins.halfDst = field(w[0], 7) != 0;
            ins.mask = uint8_t(field(w[0], 9, 4));
            ins.attr = uint8_t(field(w[0], 13, 4));
            ins.noDst = field(w[0], 30) != 0;
            if ((ins.halfDst ? ins.dst / 2 : ins.dst) >= 16)
                throw std::runtime_error("FFD register exceeds evaluator bank");
            if (ins.op == Tex && (field(w[0], 17, 4) != 0 || field(w[0], 21)))
                throw std::runtime_error("Unsupported FFD texture unit");
            const uint32_t scaleBits = field(w[2], 28, 3);
            if (scaleBits == 4) throw std::runtime_error("Reserved RSX result scale");
            if (scaleBits) ins.scale = std::ldexp(1.0f, scaleBits < 4 ? int(scaleBits) : 4 - int(scaleBits));
            if (field(w[0], 31)) ins.clampMode = 4;
            else if (field(w[2], 22, 2) > 1) ins.clampMode = uint8_t(field(w[2], 22, 2));
            ins.literalSlot = litSlot;
            for (unsigned k = 0; k < ins.operands; ++k) {
                const uint32_t sw = w[k + 1];
                auto& s = ins.src[k];
                s.kind = uint8_t(field(sw, 0, 2));
                if (s.kind > 2) throw std::runtime_error("Invalid FFD source kind");
                if (s.kind == 0) {
                    s.reg = uint8_t(field(sw, 2, 6));
                    s.half = field(sw, 8) != 0;
                    if ((s.half ? s.reg / 2 : s.reg) >= 16)
                        throw std::runtime_error("FFD source register exceeds evaluator bank");
                }
                s.swizzle[0] = uint8_t(field(sw, 9, 2));
                s.swizzle[1] = uint8_t(field(sw, 11, 2));
                s.swizzle[2] = uint8_t(field(sw, 13, 2));
                s.swizzle[3] = uint8_t(field(sw, 15, 2));
                s.negate = field(sw, 17) != 0;
                s.absolute = field(sw, k == 0 ? 29 : 18) != 0;
                s.precision = uint8_t(field(w[2], 19 + 3 * k, 3));
            }
            instructions_.push_back(ins);
            if (end) { ended = true; break; }
        }
        if (!ended || offset != codeSize) throw std::runtime_error("Incomplete original FFD program");
    }

    bool outputFromH0_ = false;
    std::vector<Vector> constants_;
    std::vector<uint32_t> timeSlots_;
    std::vector<Instruction> instructions_;
    unsigned uniqueCount_ = 128;
    alignas(16) float uniqueUvw_[4][128]{};
    alignas(16) float uniqueUv_[128]{};
    std::array<uint8_t, 128> remap_{};
};
