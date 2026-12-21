// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

// The per-particle loop of the original update (0x0205d7b0) on native values: everything the
// loop reads but never writes is decoded once by the caller. Results are bit-identical to the
// firmware's (MOYOU_VERIFY_NATIVE); a build of the loop with fused multiply-add instructions is
// picked at run time where the CPU has them.
struct ParticleLoop {
    alignas(16) float base[4], drag[4], bias[4], step[4], inverse[4], pivot[4], lower[4], upper[4];
    alignas(16) float toFlow[16], fromFlow[16], swirl[16];   // columns
    float brownian, flowScale, spin;
    // Flow map: signed byte triples; cell coordinates are clamped to [least, most].
    alignas(16) float mapScale[4];
    const int8_t* map;
    int32_t width, least[2], most[2], neighbour[3][2];
    uint8_t* records;       // big-endian position+age, velocity, rotation (48 bytes each)
    uint32_t count;
    uint8_t* output;        // big-endian position+size, half rotation, half previous position (32 bytes)
    uint8_t* freeList;      // big-endian indices
    uint32_t freeCount;     // updated
    uint32_t written;       // records written to output
    bool any;               // a live particle was seen
};
constexpr uint32_t particleMapTexels = 512;
// Expects flush-to-zero and denormals-are-zero (VSCR[NJ]) in MXCSR.
void runParticleLoop(ParticleLoop& loop);
