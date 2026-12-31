# AGENTS.md — krita-gpu-canvas (Krita CUDA)

Repository-level notes and roadmap for agents working in `/home/user/Projects/Krita/krita-gpu-canvas`.

## Build & Install

- Build directory: `build/` (Ninja generator)
- Install prefix: `_install/` (`cmake --install build --prefix _install`)
- Pure CUDA `.cu` files live in `libs/gpu/` and are compiled into the `kritagpu_kernels` static library (no Qt6/KF6 headers in `.cu` files so MSVC + nvcc on Windows stays clean). Host C++ wrappers live in `libkritagpu.so` (`KRITAGPU_EXPORT`).
- Branch: `feat/gpu-canvas`, GitHub remote: `github` (`https://github.com/cutie/krita_cuda.git`).

## G'MIC Acceleration Architecture & Roadmap

G'MIC in Krita is an intrinsic module (`libs/gmic/`, zero system `libgmic` dependency) integrated with `libs/gpu/`:
1. **Intrinsic G'MIC + G'MIC-Qt** (`libs/gmic/` — based on `vanyossi/gmic` v3.7.2.2):
   - Built directly inside Krita's CMake (`plugins/extensions/qmic/CMakeLists.txt`) with `GMIC_QT_HOST=krita-plugin`, `ENABLE_SYSTEM_GMIC=OFF`, `BUILD_WITH_QT6=ON`, `HAVE_KRITA_CUDA_GMIC=1`.
   - `libs/gmic/src/CImg.h` hooks hot `CImg<float>` primitives (`vanvliet`, `deriche`, `convolve`, `correlate`, `erode`, `dilate`, etc.) via thin `extern "C"` calls into `libs/gpu/KisGpuGmicPrimitives.cpp` + `libs/gpu/KisGpuGmicPrimitivesKernels.cu` (100% 1:1 CPU-parity verified).
   - `libs/gmic/src/gmic.cpp` (`gmic::run<float>`) also calls `kritaGmicCudaTryRun` (`libs/gpu/KisGpuGmicShim.cpp`) for verified 1:1 fused command fast-paths.
2. **Krita ↔ G'MIC host bridge** (`plugins/extensions/qmic/`):
   - `KisQmicSimpleConvertor::convertToGmicImageFast` and `convertFromGmicFast` use `KisGpuGmicOps` (`libs/gpu/KisGpuGmicOps.h`) to pack/unpack interleaved Krita tiles (`BGRA8`, `BGRA16`, `RGBAF16`, `RGBAF32`) to/from G'MIC's planar `float` (`0..255`) format on CUDA.
3. **Native CUDA G'MIC Favorites** (`plugins/extensions/gmiccuda/` + `libs/gpu/KisGpuGmicKernels.cu`):
   - Reads the user's saved favorites from `~/.config/gmic/gmic_qt_faves.json`.

### Future Plan: CUDA-Accelerated `CImg` Primitives in Bundled `3rdparty_vendor/gmic/`
Now that `gmic` + `CImg.h` are vendored directly in `3rdparty_vendor/gmic/src/`, we can hook CUDA directly into `CImg<float>`'s hottest primitives so arbitrary G'MIC scripts automatically run on the GPU:
- Fork/vendor `gmic` (or build via `3rdparty_plugins/ext_gmic`) with a CUDA backend hooked into `CImg<float>`'s hottest primitives:
  - Separable Gaussian / Deriche / Van Vliet blurs (`CImg::blur`, `CImg::vanvliet`, `CImg::deriche`)
  - 2D/3D convolutions and correlation (`CImg::convolve`, `CImg::correlate`)
  - FFT / IFFT via `cuFFT` (`CImg::FFT`)
  - Edge-preserving filters (`CImg::blur_bilateral`, `CImg::blur_guided`, `CImg::blur_anisotropic`)
  - Geometric resampling / warps (`CImg::resize`, `CImg::warp`)
  - Morphological ops (`erode`, `dilate`, `distance`)
- Keep `CImg` host/device residency lazy (sync to CPU only when a non-ported script instruction or math-parser expression reads host memory).
- Expose a zero-copy GPU buffer handoff between `libkritagpu` (`KisGpuStrokeSession` / `KisGpuLayerMirror`) and custom `libgmic` so layers already in VRAM never bounce through system RAM.

## Future Plan: GPU-Authoritative Compositor

Goal: make VRAM the primary source of truth so painting, transforms, onion skins, layer styles, and OpenToonz animation tools run end-to-end in a CUDA/GL context without CPU↔GPU ping-pong or implicit sequential state glitches (`projection()`, `sequenceNumber()`, `exactBounds()`, `setDirty()`).

1. **Coalesce CPU dirty blast radius (near-term, low risk):**
   - Tight `oldBounds | newBounds` dirty rects and batched multi-channel updates (e.g. `KisSpriteLayer::setPose()` / `poseChanged()`).
2. **Viewport-only GL overlays/underlays (near-term, low risk):**
   - Render reference/onion-skin/guide aids directly in `KisOpenGLCanvasRenderer` from cached VRAM textures (already done for `drawRefBg()` and `drawOnionSkins()`).
3. **Async GPU→CPU readback (mid-term, medium risk):**
   - Flush `dirtyGpuToCpuRegion` on a background stream/fence instead of blocking `STROKE_END` / `flushImageBarrier()`.
4. **Long-term GPU-native compositor:**
   - Expand `libkritagpu` to progressively replace `KisAsyncMerger` for layer styles, transforms, masks, and sprite poses; keep CPU `KisPaintDevice` tiles strictly as lazy `.kra` save/export targets behind explicit barriers.
   - Do **not** rewrite `KisUpdateScheduler` into a fully lock-free async CPU scene graph (high blast radius / regression risk for undo and plugins).
