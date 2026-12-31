# Mesa mobile

**System-wide OpenGL ES 3.2 and Vulkan 1.4 for the itel RS4** (S666LN, MT6789,
Mali-G57 MC2). [Panfrost](src/gallium/drivers/panfrost) and
[PanVK](src/panfrost/vulkan) run on MediaTek's kbase Job Manager kernel driver.
The compositor, Android UI and apps use Mesa on arm64 and armv7. The vendor Mali
libraries remain available for OpenCL.

**31 December 2026** · Mesa 27.0.0-devel · upstream base `d25ecf283` · fork
snapshot `1885bac1d`. Synkaeon 1.0 Build 3 (Android 17, Linux 6.12.123) ships
`4305b40ad`. The test RS4 runs this newer ThinLTO build via the `rs4-mesa`
KernelSU overlay (`s67a`, Meta-Overlayfsx 1.4.0). All ten live libraries matched
after reboot. Disable the module and reboot to return to the ROM driver.
Earlier targets include AICP on Android 16 and PixelOS 17.

## What works

| RS4 test | Pass | Skip | Other |
|---|---:|---:|---|
| Selected Vulkan CTS, per build (release and assertions) | 37,439 | 59,384 | 0 failures or crashes |
| ↳ Layered rendering and multiview, included above | 7,436 | 12,747 | 192 clip-distance crashes and 65 query cases fixed |
| AOSP GLES mustpass, ES 3.2 | 99,109 | 617 | 9 warnings, 0 failures |
| Earlier ES 3.1 fallback | 92,149 | 7,577 | 0 failures |

Both Vulkan builds matched all 96,823 reference results. The overlap probe,
32-bit smoke tests and all eight 32-bit skinning modes passed. GLES results are
from the preceding compiler build. Only PanVK changed since then.

**Still to test on this revision** — full LTO on both ABIs, dEQP-EGL and extended
play in Zenless Zone Zero (ZZZ), Bleach, PUBG Mobile, Mobile Legends and Monster
Hunter Outlanders. ZZZ and Bleach ran before installation, with Bleach checked
through the start screen. No game had run on the overlay at verification time.
Allow about seven minutes for ZZZ's first shader rebuild.

**Known limits** — GL vertex and geometry stages expose zero SSBOs and images.
Some GL MSRTT formats use sample 0, losing edge smoothing. Resident Evil 2 showed
a blank screen under DXVK 3.1.1. Outside the Vulkan selection, six dynamic
viewport/scissor and four linked-library input-attachment cases failed on earlier
builds, and `ahb_format_properties` timed out. The ROM build had nine EGL
frame-timestamp failures, also seen on Arm's r54p1. These tests cover only part
of the conformance suites.

## Performance on the RS4

**ZZZ, Hollow Zero, 868 MHz.** Folding uniform storage-buffer indices before
divergence analysis cut GPU cycles per frame **3.7–3.8%** and raised FPS
**3.0–3.6%**. All 23 pairs agreed when switching in one running scene. Separate
release launches measured 35.5 → 37.3 FPS and 22.06 → 20.97 million cycles/frame
(`d21d6ad13` → `1885bac1d`). An earlier r54p1 run through a wrapper had
a median of 37.39 FPS in this room. Mesa counts internal copies that the
Arm API trace misses, so extra dispatches alone cannot establish different effects.

| Earlier comparisons | Mesa | Arm r54p1 |
|---|---|---|
| ZZZ street corner, 868 MHz | 30.9 → 32.8 → 38.7 → **41.1 FPS** with job overlap, early coverage, then uniform branches. GPU cycles/frame fell from 24.4M to 19.4M | 35.9 FPS, 20.1M |
| Bleach: Soul Resonance, school roof, 1.1 GHz | 24.3 → 33.3 → 38.2 → 40.1 → **42.6 FPS** with heap sizing, 112 uniform words, varying links and 16-bit pilot work | 45 FPS |
| Bleach, later 868 MHz run | 45 FPS cap, 16.8M → 15.6M cycles/frame | 45 FPS, 14.6M |
| Monster Hunter village | 14.7 → 29.8 FPS, driver CPU 38 → 8.5 ms/frame | 29.8 FPS, 8 ms |
| 181 Unity shaders, 962 MHz and 1.40 GHz | 1.1245× Arm frame time on first link, 1.176× → 1.120× cached | 1.0× |

The older ZZZ run held its 30 FPS cap. Compare runs at the same clock and scene.
The 46% saving in a synthetic skinning replay applies only to that shader.

## Build for Android

On Linux, use Meson, Ninja, LLVM/Clang, libclc, an NDK and matching AOSP platform
headers (IMapper 4.0, graphics HIDL/AIDL and libc++). Build the host generators
from this checkout. Keep `panfrost-rust=false` to select the tuned Bifrost/Valhall
backend.

```sh
meson setup host . -Dbuildtype=release -Dplatforms= -Dgallium-drivers= \
  -Dvulkan-drivers= -Dtools=panfrost -Dpanfrost-rust=false -Dllvm=enabled \
  -Dinstall-mesa-clc=true -Dinstall-precomp-compiler=true \
  -Dmesa-clc=enabled -Dmesa-clc-bundle-headers=enabled -Dstatic-libclc=all \
  -Dprecomp-compiler=enabled -Dglx=disabled -Degl=disabled -Dgbm=disabled \
  -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dglvnd=disabled
ninja -C host src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 \
  src/panfrost/clc/panfrost_compile
export PATH="$PWD/host/src/compiler/clc:$PWD/host/src/compiler/spirv:$PWD/host/src/panfrost/clc:$PATH"
```

Supply a Meson cross file per ABI and use separate build and staging directories.
The RS4 build uses Clang, NDK r27's sysroot, `aarch64-linux-android31` or
`armv7a-linux-androideabi31`, platform SDK 34 and ThinLTO. Set the target include
and link flags and `pkg_config_libdir` in the cross file.

- Use static libdrm and zlib. Pull matching vendor/system libraries for each ABI
  with `adb pull` — libc++, libcutils, libhardware, liblog, libnativewindow,
  libsync, libbase, libhidlbase, libutils, libbinder_ndk, libgralloctypes and
  `android.hardware.graphics.mapper@4.0.so`.
- Provide pkg-config entries for cutils, hardware, log, nativewindow, sync,
  android-hwvulkan-headers and **android.hardware.graphics.mapper 4.0**.
  Without the mapper, generic gralloc can misinterpret MediaTek AFBC surfaces.

```sh
meson setup build . --cross-file cross-android.ini -Dbuildtype=release \
  -Db_ndebug=true -Dplatforms=android -Dplatform-sdk-version=34 \
  -Dandroid-stub=false -Dandroid-strict=false -Dandroid-libbacktrace=disabled \
  -Dpanfrost-kmds=kbase,panthor -Dpanfrost-rust=false -Dllvm=disabled \
  -Dmesa-clc=system -Dprecomp-compiler=system -Dvulkan-drivers=panfrost \
  -Dgallium-drivers=panfrost -Degl=enabled -Dgles1=enabled -Dgles2=enabled \
  -Degl-lib-suffix=_mesa -Dgles-lib-suffix=_mesa -Dglx=disabled -Dgbm=disabled \
  -Dopengl=false -Dglvnd=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
  -Dzstd=disabled -Dxmlconfig=disabled -Dvideo-codecs= -Dvulkan-layers= -Dtools=
ninja -C build
meson install -C build --no-rebuild --destdir "$PWD/stage"
```

### Install in the device tree

Strip debug info with `llvm-strip --strip-debug`. Use the staged GL libraries
to remove build paths. Rename `build/src/panfrost/vulkan/libvulkan_panfrost.so`
to `vulkan.panvk.so`.

| Vendor directory (both ABIs) | Files | Property |
|---|---|---|
| `/vendor/{lib64,lib}/egl/` | `libEGL_mesa.so`, `libGLESv1_CM_mesa.so`, `libGLESv2_mesa.so`, `libgallium_dri.so` | `ro.hardware.egl=mesa` |
| `/vendor/{lib64,lib}/hw/` | `vulkan.panvk.so` | `ro.hardware.vulkan=panvk` |

Match the ROM's mapper and gralloc **sonames**. RS4 ROM builds suffix both
with `-hot60` before `.so`. Where required, use `patchelf --replace-needed`
on EGL and PanVK for both ABIs. Retain `egl/mt6789/libGLES_mali.so` and
`hw/vulkan.mali.so` for OpenCL. Match vendor SELinux labels and permissions
for `/dev/mali0`, its context directories and GPU DVFS nodes.

For another G57, verify the kbase job API and vendor layout tables in
`u_gralloc`. GL needs no RS4 kernel patch. GED is optional for DVFS. Keep OPP,
thermal and panel settings in the device tree and match headers to Android.

## Driver changes and measurements

The [previous snapshot](https://github.com/riza220201/mesa-mobile/blob/ab95d3465583ddf67b09a66b14c4985371e5cba4/README.md#what-is-patched)
preserves the original implementation notes and benchmark breakdowns.

<details>
<summary>Valhall compiler, cached shaders and memory</summary>

- [GL](src/gallium/drivers/panfrost) evaluates uniform-only expressions on the
  CPU when any relevant UBO changes, including Unity blocks above slot 0.
  [PanVK](src/panfrost/vulkan/panvk_vX_shader.c) links vertex and fragment
  varyings, keeps up to 112 uniform words in registers (formerly 32) and runs
  uniform math, conditions and packed conversions once per draw in a one-thread
  pilot. The driver can exclude operations from `nir_opt_preamble`.
- [Valhall](src/panfrost/compiler/bifrost) aligns FAU push ranges and 64-bit
  texture descriptors, pairs frequent half constants and coalesces COLLECT.
  RelaxedPrecision temporaries, math, comparisons, selects, phis, linked
  varyings, samples and BLEND colours can use 16 bits. Samples follow image
  precision, coordinates stay 32-bit. Narrow texture destinations before
  widening results. Fuse mixed-width products and sums, read halves directly
  where supported and avoid SFU MUX. Single-lane math can stay wide.
- `LD_VAR_BUF` reads packed slots once per 16/8-byte window. `TEX_DUAL` pairs
  same-coordinate samples. `VAR_TEX_BUF_SINGLE` fuses coordinate and texture
  loads. Chain `.sample.store` and `.center.retrieve` after scheduling and
  allocation to preserve hidden position dependencies. Move a safe centre load
  before the first fused fetch and wait on conflicting writes. This fixes random
  half-quads. Separate fixes restore non-red channels, flat-varying coordinates
  and half-pixel offsets with `interpolateAt*`. Both bugs affected Builds 15–19
  and escaped mustpass. The `texmask` and `fetchpos` probes caught them.
- The scheduler counts live-out values and rounded register widths, limits
  hoisting at 32 registers (occupancy) and 64 (spills), then tries alternate
  orders within a window. Allocation uses copy hints, retries near 32, writes
  both halves in place and reloads varyings instead of spilling. Both SSA and
  allocator spills split eight-register texture results into vec4 transfers,
  skipping unused halves on fill. This fixed black characters and NaNs in
  Bleach, a compiler stack overflow and 350 crashes in 7,536 Monster Hunter
  programs. Other fixes cover stale NIR metadata, mixed widths after geometry
  and tessellation evaluation variants.
- Cached and `glProgramBinary` paths call `link_shader` too, recovering buffer
  loads and fusion. Eight shaders went from 1.5–1.8× Arm time to ~1×. The GL
  version includes the build ID so Monster Hunter invalidates incompatible
  binaries. Serializing NIR after default compilation and between links, plus
  smaller initial slabs, cut 1.7 MB/program to 133 KB with shader objects
  deleted or 182 KB retained (Arm 118/122 KB), at similar link time. Where Winds
  Meet went from ~2 GB and 221,000 mappings with a raised limit to 19,400 after
  5½ minutes, below the stock 65,530 limit.

**Earlier shader measurements** (Mesa vs Arm unless marked with an arrow)

| Workload | Result |
|---|---|
| 1,211 ZZZ fragment shaders | Half packing, load order and image precision cut spills/fills 1,441 → 841. Scene replay took 2.2% less GPU time |
| 265 Bleach shaders, earlier pilot build | 86,504 → 66,566 instructions. Relative FMA 1.45 → 1.13, CVT 2.35 → 1.76, SFU 1.98 → 1.27. Mean pixel error 0.00969. Paired roof test 40.4 → 42.6 FPS |
| Unity varying loads | #49 3.63 → 2.755 ms vs 2.756, #147 1.353 vs 1.339, #82 1.373 vs 1.347. #113/150/152 took 0.90/0.80/0.85× |
| Unity texture width | 32-bit destinations cost ~1.1 ms extra per draw. #69/165/166 fell from 2.89/2.78/2.77 to 1.64/2.00/2.05 ms (0.90/1.18/1.21×). Corpus −1.1%, 12 faster, two ALU-bound shadow cases slower. Uniform chains 1.6 → 1.3× |
| Scheduler | #26 93.5 → 67.5 ms vs 55.5. Corpus spills 56 → 21, fills 83 → 31, worst slowdown 1.6% |

Seven shaders with 19–26 fetches accounted for 45% of that Unity gap. The worst
had similar shadow and cube fetches but 1,581 vs 1,213 instructions, 577/225 vs
531/190 wide/packed FMAs, 28 vs 5 widenings, 23 vs 2 repacks and 63/36 vs 4/4
TLS loads/stores. Folded half reads were close (239 vs 237). Peak demand reached
102 registers with ~155 live values. Removing spills and ~95 instructions alone
left timing flat through the ~240-instruction lighting sequence.

</details>

<details>
<summary>Geometry, tessellation, layers and transform feedback</summary>

GLES 3.2 / GLSL ES 3.20 exposes OES geometry, tessellation and cube-map arrays.
`PAN_GL_EMULATED_STAGES=0` (Android `debug.mesa.pan.gl.emulated.stages=0`)
selects ES 3.1. Monster Hunter requires 3.2. Minecraft, Uma Musume and Bully
also ran with emulation enabled.

- [libpoly](src/poly) lowers both stages to compute. Geometry runs once per
  primitive and instance between a software vertex stage (explicit fetch indices
  and divisors) and a vertex RAST program linked to the fragment shader.
  GPU count and prefix passes use geometry resources. A CPU-visible ring returns
  primitive counts and overflow. A missing stream mask defaults to stream 0.
- Tessellation uses one group per patch, one invocation per output vertex and
  barriers beyond 16 lanes. A one-vertex patch retains `gl_InvocationID` in
  program inputs. Count, scan and emit kernels put domain points and 32-bit
  indices in a bump heap. A helper patches a parked indirect vertex job for
  evaluation, accounting for scratch, padding, winding and point size. Feedback
  uses a separate compute job. Following geometry uses software evaluation,
  indirect setup and rasterization.
- Valhall bins one draw into per-layer lists. Each frame descriptor selects a
  list and supplies fragment `gl_Layer` to its chained job. Removing dead I/O
  before stage conversion fixes clip/cull arrays. PanVK implements
  `vkCmdEndRendering2KHR` (15 earlier crashes), supplies vertex `gl_ViewIndex`
  and clears and completes every multiview query slot, accumulating into the
  first. This resolved the last 39 failures and 26 device losses.
- Feedback uses explicit vertex lists and a compute copy of RAST to avoid
  double capture under IDVS. Bound every stream by remaining bytes and stride,
  truncate to whole primitives across instances and advance counters and
  offsets accordingly. Blits preserve targets. Discard and empty scissors
  suppress rasterization only. Restart decomposition preserves primitive IDs,
  closes line loops and handles strips, fans, indexed and indirect draws.
  Adjacency without geometry uses lists.
- Earlier dEQP pass/skip totals were 1,040/4 for tessellation (Arm 832 passes,
  212 failures) and 206/1 for geometry. All 243 feedback/query scenarios
  matched Arm, including pause/resume and repeated captures. Vulkan geometry,
  tessellation and feedback scored 8,564/14,831 with zero failures.

</details>

<details>
<summary>Jobs, synchronization, rendering and regression tests</summary>

- **kbase/JM** pipelines passes, chains draws, releases busy buffers early and
  recycles the lowest free BO handle via `util_idalloc`. This stops Gallium's
  two per-batch scans growing with lifetime allocations. Monster Hunter stayed
  stable through a 17-minute hunt session. Reading counter frequency on armv7
  enables Vulkan timestamps.
- **PanVK** sizes compute tasks for warps and both cores (earlier probes
  1.2–70× faster, ZZZ 31.4 → 30.7M cycles/frame). On arm64, eligible vertex and
  fragment chains overlap using alternating heaps and scratch, respecting image,
  buffer, heap and submission dependencies. Early `ATEST` after discard and
  [uniform branches](src/panfrost/compiler/pan_nir_opt_uniform_ifs.c) skip
  unnecessary shading in both APIs. Eligible v9 compute folds SSBO indices before
  non-uniform lowering without relaxing robustness. ZZZ skinning went from
  67 loads/5 stores to 22/2, 20 → 31 registers, no spills. Both 14-dispatch
  replay patterns matched the CPU.
- **Synchronization** returns a duplicate of a signalled `sync_file` for
  completed work. Returning −1 left Unity waiting on a reset fence at the Bleach
  title screen. Device destruction waits for export `WRITE_VALUE` and
  `FENCE_TRIGGER` jobs outside submissions (8 faults/322 runs → 0/1,463,
  Arm 0/119). Releasing EGL's display lock during buffer-age queries broke a
  four-second screen-sharing deadlock. Concurrent sync creation fell from
  3,005 to 16 ms. The subsequent full-LTO ROM build matched 491,582 of
  491,583 earlier results, with one timing warning improving to a pass.
- **Multisampling** creates optimal-tiled MSRTSS shadow images during deferred
  import. Query optimal sample counts, drop the external chain and allocate
  per-shadow memory at bind time because imported AHB/dma-bufs cannot grow.
  All 128 AHB colour cases passed including 16× (Arm 64). Earlier passes/total
  with zero failures were MSRTSS 2,200/4,288, ASTC 392/444, depth/stencil
  copies 352/1,028 and multisample storage 2,706/7,858.
- **GL MSRTT** avoids invalid hardware averaging of R11G11B10F before v11.
  PanVK resolves in a shader. GL uses sample 0 as for RGBA16F, avoiding HDR
  outlines and NaNs. Re-enabling the extension fixed opaque foliage in PUBG
  (~60 FPS, 4× AA setting, full match without reset). Skip unwritten depth
  loads and redundant stores after five consecutive clears. Only Android's
  RenderThread and RenderEngine see `ARM` as GL vendor to enable Skia's tile
  path. Games see `Mesa`. DevCheck fell from 23.5M to 3.7M cycles/frame,
  Settings stayed at 0.68M.
- **YUV** on v9+ supports linear NV12/NV21 EGLImages via `GL_EXT_YUV_target`,
  `GL_TEXTURE_EXTERNAL_OES`, `layout(yuv)` and `__samplerExternal2DY2YEXT`.
  Two-plane imports keep YUV in RGBA8 tiles and select chroma order on
  writeback. AFBC/tiled targets are refused. Readback converts to RGB. Clears,
  draws, copies and partial redraws matched Arm through 1080p. Stabilized video
  recorded at 29.9 FPS.
- **Robustness** covers narrow ASTC decoding, mirrored offsets wider than a
  mip (129 cases), vertex atomic results (two), geometry atomics and dense
  output numbering. The 13,519-case set now has 7,497 passes and 6,022 skips.
  Zero-padding both sides of client arrays protects four-wide IDVS fetches.
  Taking invariant, side-effect-free loop exits avoids five-second watchdog
  resets on padding vertices.

</details>

<details>
<summary>Diagnostic switches</summary>

Use `PAN_MESA_DEBUG` and Android's `debug.mesa.*` properties. To isolate a
regression, change one feature at a time.

| Feature | Control |
|---|---|
| Skinning / buffer indices | `PANVK_V9_NO_FOLD_BUF_IDX=1` |
| Image precision, half packing, load order | `PANVK_V9_NO_MEDIUMP_IMAGE=1`, `PAN_NO_MERGE_HALVES=1`, `PAN_NO_POSITION_FIRST=1` |
| Narrow selects and pilot shaders | `PAN_NO_NARROW_SELECT=1`, `PANVK_V9_NO_PILOT=1` |
| Job overlap | `PANVK_JM_OVERLAP=0` |
| Early coverage | `PANVK_V9_NO_EARLY_ATEST=1` or `PAN_GL_V9_EARLY_ATEST=0` |
| Uniform branches | `PAN_UNIFORM_BRANCH_COST=0` together with `PAN_UNIFORM_IF_LIMIT=64` |
| MSRTT stores and Skia vendor | `PAN_KEEP_MSRTT_ZS=1`, `PAN_ANDROID_NO_ARM_VENDOR=1` |

</details>

## Licence

Mesa is primarily MIT-licensed. See [licence and copyright](docs/license.rst),
[licence texts](licenses) and individual source notices.
