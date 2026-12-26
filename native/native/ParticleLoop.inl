// SPDX-License-Identifier: GPL-2.0-or-later
// Included twice by ParticleLoop.cpp: for baseline x86-64, and with PARTICLE_FUSED for FMA/AVX2.
using V = __m128;

inline V load(const uint8_t* p) {
    __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
#ifdef PARTICLE_FUSED
    x = _mm_shuffle_epi8(x, _mm_setr_epi8(3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12));
#else
    x = _mm_or_si128(_mm_slli_epi16(x, 8), _mm_srli_epi16(x, 8));
    x = _mm_shufflehi_epi16(_mm_shufflelo_epi16(x, 0xb1), 0xb1);
#endif
    return _mm_castsi128_ps(x);
}
inline void store(uint8_t* p, V v) {
    __m128i x = _mm_castps_si128(v);
#ifdef PARTICLE_FUSED
    x = _mm_shuffle_epi8(x, _mm_setr_epi8(3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12));
#else
    x = _mm_or_si128(_mm_slli_epi16(x, 8), _mm_srli_epi16(x, 8));
    x = _mm_shufflehi_epi16(_mm_shufflelo_epi16(x, 0xb1), 0xb1);
#endif
    _mm_storeu_si128(reinterpret_cast<__m128i*>(p), x);
}
inline V fused(V a, V b, V c) {   // a*b + c, rounded once
#ifdef PARTICLE_FUSED
    return _mm_fmadd_ps(a, b, c);
#else
    alignas(16) float x[4], y[4], z[4];
    _mm_store_ps(x, a); _mm_store_ps(y, b); _mm_store_ps(z, c);
    for (int i = 0; i < 4; ++i) z[i] = std::fma(x[i], y[i], z[i]);
    return _mm_load_ps(z);
#endif
}
inline float fusedScalar(float a, float b, float c) {
#ifdef PARTICLE_FUSED
    return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(c)));
#else
    return std::fma(a, b, c);
#endif
}
inline V floorLanes(V a) {
#ifdef PARTICLE_FUSED
    return _mm_floor_ps(a);
#else
    alignas(16) float x[4];
    _mm_store_ps(x, a);
    for (float& f : x) f = std::floor(f);
    return _mm_load_ps(x);
#endif
}
inline V all(float x) { return _mm_set1_ps(x); }
template <int lane> inline V splat(V v) { return _mm_shuffle_ps(v, v, lane * 0x55); }
inline V select(V mask, V a, V b) {
#ifdef PARTICLE_FUSED
    return _mm_blendv_ps(b, a, mask);
#else
    return _mm_or_ps(_mm_and_ps(mask, a), _mm_andnot_ps(mask, b));
#endif
}
inline V bits(uint32_t x, uint32_t y, uint32_t z, uint32_t w) { return _mm_castsi128_ps(_mm_setr_epi32(int(x), int(y), int(z), int(w))); }
inline V withW(V v, float w) {
#ifdef PARTICLE_FUSED
    return _mm_blend_ps(v, all(w), 8);
#else
    return select(bits(0, 0, 0, ~0u), all(w), v);
#endif
}
inline float lane3(V v) { return _mm_cvtss_f32(splat<3>(v)); }

// 0x0202b4f4: columns; y*c1, then x*c0, z*c2, w*c3 fused in that order.
inline V transform(const V (&m)[4], V v) {
    V t = _mm_mul_ps(splat<1>(v), m[1]);
    t = fused(splat<0>(v), m[0], t);
    t = fused(splat<2>(v), m[2], t);
    return fused(splat<3>(v), m[3], t);
}

// _FSin (firmwareSinCos) on (sine, cosine, cosine) lanes for 0 < |x| <= 40.7; the fourth is unused.
inline V sinCosCos(V x) {
    const V scaled = _mm_mul_ps(x, all(0.6366197467f));
    const V bias = select(_mm_cmpgt_ps(scaled, _mm_setzero_ps()), all(0.5f), all(-0.5f));
    const __m128i n = _mm_cvttps_epi32(_mm_add_ps(scaled, bias));
    const __m128i quadrant = _mm_add_epi32(_mm_and_si128(n, _mm_set1_epi32(3)), _mm_setr_epi32(0, 1, 1, 1));
    const V k = _mm_cvtepi32_ps(n);
    V r = fused(k, all(-1.570796251f), x);
    r = fused(k, all(-7.549790126e-08f), r);
    const V odd = _mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(quadrant, _mm_set1_epi32(1)), _mm_set1_epi32(1)));
    const V large = _mm_or_ps(_mm_cmpge_ps(all(-0.000244140625f), r), _mm_cmpge_ps(r, all(0.000244140625f)));
    const V r2 = _mm_mul_ps(r, r), r3 = _mm_mul_ps(r, r2);
    V c = fused(r2, all(-0.001360224909f), all(0.04165669531f));
    c = fused(r2, c, all(-0.4999990165f));
    c = fused(r2, c, all(1.0f));
    V s = fused(r2, all(-0.0001950727019f), all(0.008332075551f));
    s = fused(r2, s, all(-0.1666665226f));
    s = fused(r3, s, r);
    const V value = select(odd, select(large, c, all(1.0f)), select(large, s, r));
    const __m128i sign = _mm_slli_epi32(_mm_and_si128(quadrant, _mm_set1_epi32(2)), 30);
    return _mm_xor_ps(value, _mm_castsi128_ps(sign));
}

// 0x0203ff4c: a ⊗ b (vectormath), terms added in the original order. Its multiply-adds by ±1
// are plain additions of the product with that sign.
inline V quatMultiply(V a, V b) {
    const auto term = [](V r, V product, V sign) { return _mm_add_ps(_mm_xor_ps(product, sign), r); };
    constexpr uint32_t minus = 0x80000000u;
    V r = _mm_mul_ps(b, splat<3>(a));
    r = term(r, _mm_mul_ps(_mm_shuffle_ps(b, b, _MM_SHUFFLE(0,1,2,3)), splat<0>(a)), bits(0, minus, 0, minus));
    r = term(r, _mm_mul_ps(_mm_shuffle_ps(b, b, _MM_SHUFFLE(1,0,3,2)), splat<1>(a)), bits(0, 0, minus, minus));
    return term(r, _mm_mul_ps(_mm_shuffle_ps(b, b, _MM_SHUFFLE(2,3,0,1)), splat<2>(a)), bits(minus, 0, 0, minus));
}

// 0x02045aa8: q * rsqrt(dot) with one Newton step on the (exact) estimate.
// Fast path lives inside this target block so GCC inlines it into the AVX2/FMA particle loop.
inline uint32_t rsqrtEstimate(uint32_t x) {
    if ((x - 0x00800000u) < 0x7f000000u) [[likely]] {
        const int32_t exponent = static_cast<int32_t>(x >> 23);
        const auto mantissa = x & 0x7fffffu;
        const auto& segment = cellRsqrtSegments[((exponent & 1) << 4) | (mantissa >> 19)];
        const auto key = (mantissa >> 9) & 0x3ff;
        return (((380 - exponent) >> 1) << 23) |
            (segment[0] - ((segment[1] * key) >> 2) - ((segment[2] >> (key & 7)) & 1));
    }
    return cellRsqrtEstimate(x, true);
}

inline V quatNormalize(V q) {
    const V q2 = _mm_mul_ps(q, q);
    const V pairs = _mm_add_ps(q2, _mm_shuffle_ps(q2, q2, _MM_SHUFFLE(3, 3, 1, 1)));
    const float dot = _mm_cvtss_f32(_mm_add_ss(pairs, _mm_movehl_ps(pairs, pairs)));
    const float estimate = std::bit_cast<float>(rsqrtEstimate(std::bit_cast<uint32_t>(dot)));
    const float error = -fusedScalar(estimate, estimate * dot, -1.0f);
    const float refined = fusedScalar(error, estimate * 0.5f, estimate);
    return _mm_mul_ps(q, all(refined == refined ? refined : estimate));
}

// 0x0205d674: truncating float -> half, flushed below 2^-14 and to infinity above 2^15,
// followed by 8 zero bytes for the unused previous-position attribute.
inline void storeHalvesAndZero(uint8_t* p, V value) {
    const __m128i x = _mm_castps_si128(value), e = _mm_and_si128(_mm_srli_epi32(x, 23), _mm_set1_epi32(0xff));
    const __m128i bias = _mm_set1_epi32(0x70);
    __m128i h = _mm_or_si128(_mm_slli_epi32(_mm_sub_epi32(e, bias), 10), _mm_and_si128(_mm_srli_epi32(x, 13), _mm_set1_epi32(0x3ff)));
    h = _mm_and_si128(h, _mm_cmpgt_epi32(e, bias));
    const __m128i huge = _mm_cmpgt_epi32(e, _mm_set1_epi32(0x8e));
    h = _mm_or_si128(_mm_and_si128(huge, _mm_set1_epi32(0x7c00)), _mm_andnot_si128(huge, h));
    h = _mm_or_si128(_mm_and_si128(h, _mm_set1_epi32(0x7fff)), _mm_and_si128(_mm_srli_epi32(x, 16), _mm_set1_epi32(0x8000)));
#ifdef PARTICLE_FUSED
    // Packs the 4 big-endian halfs into bytes 0..7 and zeroes bytes 8..15 in one shuffle.
    const __m128i packed = _mm_shuffle_epi8(h, _mm_setr_epi8(1,0, 5,4, 9,8, 13,12, -1,-1,-1,-1,-1,-1,-1,-1));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(p), packed);
#else
    alignas(16) uint32_t words[4];
    _mm_store_si128(reinterpret_cast<__m128i*>(words), h);
    for (int i = 0; i < 4; ++i) { const uint16_t half = __builtin_bswap16(uint16_t(words[i])); std::memcpy(p + i * 2, &half, 2); }
    std::memset(p + 8, 0, 8);
#endif
}

// 0x020586f8: Park-Miller step, mantissa into [2,4), minus 3.
inline float lcg(uint32_t& state) {
    state *= 16807u;
    return std::bit_cast<float>(((state >> 9) & 0x7fffffu) | 0x40000000u) - 3.0f;
}

template <bool MapZero, bool IdentitySwirl>
void runLoop(ParticleLoop& loop, const float (*map)[4]) {
    V toFlow[4], fromFlow[4], swirl[4];
    for (int i = 0; i < 4; ++i) {
        toFlow[i] = _mm_load_ps(loop.toFlow + i * 4); fromFlow[i] = _mm_load_ps(loop.fromFlow + i * 4); swirl[i] = _mm_load_ps(loop.swirl + i * 4);
    }
    const V base = _mm_load_ps(loop.base), drag = _mm_load_ps(loop.drag), bias = _mm_load_ps(loop.bias), step = _mm_load_ps(loop.step);
    const V inverse = _mm_load_ps(loop.inverse), pivot = _mm_load_ps(loop.pivot), lower = _mm_load_ps(loop.lower), upper = _mm_load_ps(loop.upper);
    const V mapScale = _mm_load_ps(loop.mapScale), brownian = all(loop.brownian), flowScale = all(loop.flowScale), spin = all(loop.spin);
    const V zeroFlowScaled = _mm_mul_ps(transform(fromFlow, _mm_setzero_ps()), flowScale);
    const V rates = _mm_setr_ps(0.3700000047683716f, 0.17000000178813934f, 0.3100000023841858f, 0.3100000023841858f);
#ifdef PARTICLE_FUSED
    __m128i vseeds = _mm_setr_epi32(int(0x98756161u), int(0x21324889u), int(0x82181158u), 0);
    const __m128i mulLcg = _mm_set1_epi32(16807);
    const __m128i mantMask = _mm_set1_epi32(0x7fffff);
    const __m128i expTwo = _mm_set1_epi32(0x40000000);
    const V xyzMask = bits(~0u, ~0u, ~0u, 0);
#else
    uint32_t seeds[3] = {0x98756161u, 0x21324889u, 0x82181158u};
#endif
    const uint32_t deadBits = __builtin_bswap32(std::bit_cast<uint32_t>(-666.0f));
    const uint32_t count = loop.count;
    uint8_t* const records = loop.records;
    uint8_t* const freeList = loop.freeList;
    uint32_t freeCount = loop.freeCount, written = loop.written;
    bool any = loop.any;
    uint8_t* out = loop.output;
    const auto texel = [&](int32_t x, int32_t y) {
        x = std::max(std::min(x, loop.most[0]), loop.least[0]);
        y = std::max(std::min(y, loop.most[1]), loop.least[1]);
        return _mm_load_ps(map[y * loop.width + x]);
    };
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t* record = records + size_t(i) * 0x30;
        uint32_t ageBits;
        std::memcpy(&ageBits, record + 12, 4);
        if (ageBits == deadBits) continue;
        const V stored = load(record);
        any = true;
        const V position = withW(stored, 1.0f);
        V flowTerm;
        if constexpr (MapZero) {
            flowTerm = zeroFlowScaled;
        } else {
            // 0x0205cf30: bilinear flow-map texel around the scaled position.
            const V at = _mm_sub_ps(_mm_mul_ps(mapScale, transform(toFlow, position)), all(0.5f));
            const V cell = floorLanes(at), fraction = _mm_sub_ps(at, cell);
            const __m128i cells = _mm_cvttps_epi32(cell);
            const int32_t x = _mm_cvtsi128_si32(cells), y = _mm_cvtsi128_si32(_mm_shuffle_epi32(cells, 0x55));
            const auto around = [&](int k) { return texel(int32_t(uint32_t(x) + uint32_t(loop.neighbour[k][0])), int32_t(uint32_t(y) + uint32_t(loop.neighbour[k][1]))); };
            const V s0 = texel(x, y), s1 = around(0), s2 = around(1), s3 = around(2);
            const V fx = splat<0>(fraction), fy = splat<1>(fraction);
            const V a = _mm_add_ps(s0, _mm_mul_ps(_mm_sub_ps(s1, s0), fx)), b = _mm_add_ps(s2, _mm_mul_ps(_mm_sub_ps(s3, s2), fx));
            const V flow = transform(fromFlow, withW(_mm_add_ps(a, _mm_mul_ps(_mm_sub_ps(b, a), fy)), 0.0f));
            flowTerm = _mm_mul_ps(flow, flowScale);
        }

#ifdef PARTICLE_FUSED
        vseeds = _mm_mullo_epi32(vseeds, mulLcg);
        const __m128i mant = _mm_or_si128(_mm_and_si128(_mm_srli_epi32(vseeds, 9), mantMask), expTwo);
        const V random = _mm_and_ps(_mm_sub_ps(_mm_castsi128_ps(mant), all(3.0f)), xyzMask);
#else
        const float r0 = lcg(seeds[0]), r1 = lcg(seeds[1]), r2 = lcg(seeds[2]);
        const V random = _mm_setr_ps(r0, r1, r2, 0.0f);
#endif
        const V acceleration = withW(_mm_add_ps(_mm_add_ps(_mm_mul_ps(random, brownian), bias), flowTerm), 0.0f);
        const V force = _mm_add_ps(base, acceleration);
        const V relative = _mm_sub_ps(position, pivot);
        V rotated;
        if constexpr (IdentitySwirl) rotated = _mm_add_ps(relative, _mm_setzero_ps());
        else rotated = transform(swirl, relative);
        const V turn = _mm_sub_ps(_mm_add_ps(pivot, rotated), position);
        V v = _mm_add_ps(_mm_mul_ps(turn, inverse), load(record + 0x10));
        v = _mm_add_ps(_mm_mul_ps(_mm_sub_ps(force, _mm_mul_ps(drag, v)), step), v);
        store(record + 0x10, v);
        const V moved = _mm_add_ps(_mm_mul_ps(v, step), stored);
        store(record, moved);

        const float age = lane3(moved), phase = age * 6.2831854820251465f;
        const V angles = _mm_mul_ps(all(phase), rates);
        const V magnitude = _mm_andnot_ps(all(-0.0f), angles);
        V omega;
        if (_mm_movemask_ps(_mm_and_ps(_mm_cmpgt_ps(magnitude, _mm_setzero_ps()), _mm_cmple_ps(magnitude, all(40.7f)))) == 15)
            omega = withW(sinCosCos(angles), 0.0f);
        else
            omega = _mm_setr_ps(particleSinCos(phase * 0.3700000047683716f, 0), particleSinCos(phase * 0.17000000178813934f, 1),
                                particleSinCos(phase * 0.3100000023841858f, 1), 0.0f);
        V q = load(record + 0x20);
        q = _mm_add_ps(q, _mm_mul_ps(_mm_mul_ps(quatMultiply(omega, q), all(0.5f)), spin));
        q = quatNormalize(q);
        store(record + 0x20, q);

        const int within = _mm_movemask_ps(_mm_and_ps(_mm_cmpge_ps(moved, lower), _mm_cmple_ps(moved, upper)));
        if (!(0.9999899864196777f > age) || (within & 7) != 7) {
            // 0x0205bb54: free-list push (sys+0x1310), then mark dead.
            if (age != -666.0f) {
                const uint32_t index = __builtin_bswap32(i);
                std::memcpy(freeList + size_t(freeCount++) * 4, &index, 4);
                std::memcpy(record + 12, &deadBits, 4);
            }
            continue;
        }
        const float early = age < 0.019999999552965164f ? age : 0.019999999552965164f;
        float late = age - 0.9399999976158142f;
        if (!(late >= 0.0f)) late = 0.0f;
        const float grow = early * 50.0f;
        const float size = fusedScalar(late * -16.66666603088379f, grow, grow);
        store(out, withW(moved, size));
        storeHalvesAndZero(out + 0x10, q);
        out += 0x20;
        ++written;
    }
    loop.freeCount = freeCount;
    loop.written = written;
    loop.any = any;
}

void run(ParticleLoop& loop) {
    const int32_t used = std::min<int32_t>(particleMapTexels, loop.most[1] * loop.width + loop.most[0] + 1);
    uint8_t mapAny = 0;
    for (int32_t i = 0; i < used * 3; ++i) mapAny |= uint8_t(loop.map[i]);
    // Exact bitwise identity matrix (1 on diagonal, +0 elsewhere).
    static constexpr float id[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    const bool identitySwirl = std::memcmp(loop.swirl, id, sizeof id) == 0;
    if (!mapAny) {
        if (identitySwirl) runLoop<true, true>(loop, nullptr);
        else runLoop<true, false>(loop, nullptr);
        return;
    }
    alignas(16) float map[particleMapTexels][4];
    for (int32_t i = 0; i < used; ++i) {
        for (int c = 0; c < 3; ++c) map[i][c] = float(loop.map[i * 3 + c]) * 0.007874015718698502f;
        map[i][3] = 0.0f;
    }
    if (identitySwirl) runLoop<false, true>(loop, map);
    else runLoop<false, false>(loop, map);
}
