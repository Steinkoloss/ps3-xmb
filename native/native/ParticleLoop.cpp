// SPDX-License-Identifier: GPL-2.0-or-later
#include "ParticleLoop.h"
#include "CellEstimate.h"
#include <immintrin.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>

float particleSinCos(float x, int which);   // RopeSolver.cpp: the math module's _FSin

namespace {
namespace baseline {
#include "ParticleLoop.inl"
}
// 128-bit vectors only: Windows does not align the stack for wider spills.
#pragma GCC push_options
#pragma GCC target("avx2,fma,prefer-vector-width=128")
#define PARTICLE_FUSED
namespace fusedMath {
#include "ParticleLoop.inl"
}
#undef PARTICLE_FUSED
#pragma GCC pop_options
}

void runParticleLoop(ParticleLoop& loop) {
    // MOYOU_BASELINE_CPU=1: development, run the loop for CPUs without FMA.
    static const bool fast = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && !std::getenv("MOYOU_BASELINE_CPU");
    if (fast) fusedMath::run(loop); else baseline::run(loop);
}
