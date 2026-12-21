# Particles port — working notes

Status: simulated and drawn with the original programs; every constant of the particle passes
matches captured console frames, and so does the picture (dev/compare_console.py).

Drawing (0x02060660 → 0x0205c254, lifted): the original draw setup runs against unbound
uniform objects and their values are read back (vertex object offsets: MVP 0x30,
Modelview 0x90, Camera 0xf0, ParticleSize 0x150, LightPack 0x180, Transparency 0x1e0,
Focus 0x210, FocusCurves 0x240, FrontFacingQuaternion 0x270, NearControl 0x2a0,
LifeBoundsMin/Max 0x2d0/0x300, Darkness 0x330, Glare 0x360; fragment: LightPack 0x50,
Color 0xb0, Gamma 0xe0 (inferred), NearControl/Glare 0x100, IridescentExp 0x190).
qgl context at the unrelocated global 0x34 holds an identity modelview stack entry.
Records are float4 position+size, half4 rotation (attr 11), half4 old position (attr 10);
corners (0,0),(1,0),(1,1),(0,1) on attr 8; instanced quads, additive ONE/ONE into rgba16f
passes over the composition, before glare. Draw mask (sys+0x1484 + 1): bit0 quads,
bit1 second. Matrix uniforms go up as rows (transpose of vectormath memory) — the
untransposed LightPack renders nothing, MVP rows put particles on the ribbon.

Camera: the original camera (constructor 0x02024a68) has FOV 0.925 rad (53°), near 0.1,
far 1000, eye (0,0,2), target (0,0,-7), up (0,1,0) (constants at 0x02093730). The lines layer
also renders under the camera (methods 0x02027d64/0x02027dcc apply it around update
0x02056f1c and render 0x02057cf8, whose sheet MVP comes from the qgl stack), so the
ribbon is P·V·M. Measured over the 22 s capture at 960x540, the ribbon's vertical span
has median 67 px (console), 65 px (with view), 78 px (without). Particles use MVP P·V,
Modelview V; the emission grid inv(P·V) maps the clip-space mesh to world M·node.
Particle camera distances: 7.3-14.4, 82% in focus, 17% beyond the far focus (faded by
far darkness). qgl 0xc2c9c741 is
Matrix4::lookAt on the camera vectors.

Layer: the original ParticlesLayer constructor (0x020322b8, camera handle) builds the
layer, and each frame follows 0x02031f44: live block copy, SPE deltas × clamped layer
factors (+0x140, +0x160; 0 at idle) with the original clamps, grid, then the lifted frame
logic 0x02031494 (writes the simulation inputs sys+0x800/0x840 matrices, 0x900-0x9b0,
LifeBounds, spot; calls the emitter) and the PPU update. Before this the update ran on
constructor defaults. The layer's animated colour (+0xd0/+0xf0) and intensity
(+0x120/+0x128) start at 0 and are faded in by the XMB boot animations
(anim_coldboot_*), not traced; they start at 1 here (the system's neutral values).
Particle passes render into rgba8 like the composition.

Glint halos (fixed): the particle layer is drawn after the lines layer's glare and tone
stage, onto the display output. Evidence: the console capture shows sharp sparkles and
small glints; the layer has its own glare program (particles_second), redundant if its
output went through the scene glare chain; drawn before glare, every glint core bloomed
into a large disc. Render state from 0x02060660/0x0205c254 (names via qglbase capability
map 0x21114 and libgcm NID hashes): cellGcmSetAlphaTestEnable + GREATER 0,
cellGcmSetBlendEnable ONE/ONE FUNC_ADD, depth test/cull/stencil off, depth mask off. The
alpha test is implemented (no visible effect: drawn glint fragments have alpha > 0).
The exact qgl layer order was not traced (qgl scene graph, not in the renderer image).

Layer drivers found in the renderer: 0x0202b6a8 (factor +0x140; boot states 11/12 set
0 or 1 over 2 s; idle 0), 0x0202b6dc (factor +0x160 by output height: ≥1080 → 0,
≥720 → 0.5, else 1; called from resize 0x0201acb4), 0x0202b618 (intensity +0x120, from
scene method 0x0201b128 driven by the XMB), 0x0202b658 (colour +0xd0, from 0x0201afdc;
boot passes (c,c,c,0)). Not yet wired: the resolution rule for +0x160.

qgl_base (dev_flash/vsh/module/qglbase.sprx, decrypted with sce.application_elf;
module info at file offset 0x67f2c, TOC 0x76820) answers several former guesses:
- random 0x2e67e2d8 (0x5f578): shared bss counter, Perlin-style hash, [-1, 1]. Now exact
  (start offset unknowable: other VSH users advance it). Glints unchanged with it.
- tick 0xd15d6a2c (0x4dfa0): per-frame counter.
- matrix uniform set 0xab37ac81/0x91d4236f (0x1a424/0x1a1d8): store as given; uploads
  0x193e8 (vertex) / 0x19348 (fragment) transpose with vmrghw/vmrglw — rows, as used.
- also exported: inverse 0x5f7fc, matrix→quaternion 0x61690, lookAt 0x60e20 (not yet
  lifted; native equivalents in RopeSolver).
Remaining suspect: the layer's animated state normally driven by the XMB (colour,
intensity, SPE factors; anim_coldboot_* in the renderer) and whatever else the boot
sequence sets.

## RPCS3 ground truth (2026-10-31)

Guest memory read live from RPCS3 (`build/work/reference-runtime/memserver.py`: launches
RPCS3 as a child, serves /proc/<pid>/mem reads; guest base 0x300000000, plugin relocated by
-0x145c010, i.e. guest = image - 0x145c010). `compare.py` diffs system/layer/particles against
`MOYOU_PARTICLE_DUMP`. RPCS3's GDB stub dies on a second connection and freezes emulation.

- Particle positions/velocities/count match the console's distribution.
- PARTICLES_UI (14 words at live/menu 0x3a-0x47) and PARTICLES_SPE (delta block 0x15c0)
  were missing; now loaded.
- sys+0x1358 is the camera FOV (0x0205de2c(system, camera+0x20)), read by the uniform setup
  0x0205c254; it was being overwritten with dt.
- Layer colour runs at (1,1,1,0), intensity 1.
- Time-of-day presets blend continuously (0x02011600, table 0x0209c990, weight eased
  3w²-2w³): 01-05 night→yoake, 05-07 yoake, 07-11 yoake→day, 11-13 day, 13-17 day→higure,
  17-19 higure, 19-23 higure→night. Preset "clock" implements it.

## Console frames, pass by pass (2026-12-21)

RenderDoc captures of the XMB in RPCS3 (21 Dec 21:30, 15 Jun 11:00) replayed through the native
renderer: console sheet, particles and dither noise, native constants, textures and blending.
Finished picture: mean difference 0.03 and 0.08 of an 8-bit step, 99.9% within 2. Found and fixed:

- Month blend: (month-1) + (day-1)/days (0x02010900; 29 Feb counts as the 28th) goes to
  0x02052ad8, which binds the textures of the whole month and the next and sets
  _MonthTime = fraction * 30.
- Texture v = 0 is at the bottom of the screen for the background pass and the composition; both
  the gradient and the vertical colour ramp were upside down. Window positions (WPOS) count from
  the bottom too, and _ScreenOffset is (0.25, 0.25).
- The sheet draws with ONE/ONE blending into a two-channel 8-bit target: folds add up.
- Background target 64x32. Bloom: composition -> 128 x height/2 -> 128x64 with 16x anisotropic
  filtering (an exact area average here, drivers' filters vary), six levels 128x64 ... 4x2.
- Glare and particles blend into the 8-bit framebuffer: a dither value above the glare clamps to 0.
- Samplers: iridescence mirrors, the Fresnel table repeats in u.

RPCS3 shows bloom levels 2-5 one to four frames late (it copies the mip atlas before drawing it);
the native chain uses the current frame. _Alpha fades the background in after boot and on changes;
the native renderer draws the settled state.

Time and number (4.93, `OriginalSimulation::step`): the layer frame ignores its time argument and
moves the particles by the menu's fixed delta time, one 60 Hz frame per call. `step` therefore calls
it once per 1/60 s that passed, with the emission grid interpolated for the calls in between (a
particle is thrown off by the grid's motion since the previous call, so a repeated grid emits
none). The 2048-slot pool is what limits the number of particles: every scene set keeps it about
99% full after ten seconds. `particleAmount` (not in the firmware) opens or withholds slots and scales
"emit per frame"; at 1 the free list is the original's. The glint pass adds up to 36/255 around
the brightest particles, in the console captures as in the port.
