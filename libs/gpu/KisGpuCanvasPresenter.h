/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_GPU_CANVAS_PRESENTER_H
#define KIS_GPU_CANVAS_PRESENTER_H

#include "kritagpu_export.h"

#include <QRect>
#include <QVector>
#include <KoColorConversionTransformation.h>

class KisProofingConfiguration;
class KoColorSpace;
class KisGpuLayerMirror;

/**
 * One Krita OpenGL texture tile (KisTextureTile) that should be refreshed
 * straight from a VRAM-resident projection.
 */
struct KisGpuGLTileTarget {
    unsigned int textureId = 0;
    QRect textureRectInImagePixels; // full texture extent in image coordinates (includes border)
    QRect texelRect;                // texture-space rect of level 0 to rewrite
};

/**
 * Zero-copy display seam: writes VRAM projection macro-tiles directly into the
 * canvas' GL texture tiles (CUDA <-> GL interop), applies the monitor colour
 * transform as a baked 3D LUT and regenerates the mip pyramid on the GPU.
 *
 * Replaces, for GPU-resident projections, the CPU path:
 *   KisOpenGLUpdateInfoBuilder (readback + lcms2) -> glTexSubImage2D -> glGenerateMipmap
 *
 * All calls must happen on the thread owning the current GL context.
 */
class KRITAGPU_EXPORT KisGpuCanvasPresenter
{
public:
    KisGpuCanvasPresenter();
    ~KisGpuCanvasPresenter();

    KisGpuCanvasPresenter(const KisGpuCanvasPresenter &) = delete;
    KisGpuCanvasPresenter &operator=(const KisGpuCanvasPresenter &) = delete;

    /// CUDA is up and the current GL context lives on a CUDA-visible device.
    static bool isAvailableForCurrentGLContext();

    /// Returns true when (projectionCs -> textureCs, glInternalFormat) can be presented on the GPU.
    bool configure(const KoColorSpace *projectionCs,
                   const KoColorSpace *textureCs,
                   KoColorConversionTransformation::Intent renderingIntent,
                   KoColorConversionTransformation::ConversionFlags conversionFlags,
                   int glInternalFormat,
                   int textureWidth,
                   int textureHeight,
                   int numMipmapLevels,
                   const KisProofingConfiguration *proofing = nullptr);   // soft proofing baked into the LUT
    /// Whether the current configuration includes soft proofing.
    bool isProofing() const;
    /// Swap only the colour LUT for a new proofing state, keeping the GL
    /// texture registrations (configure() would drop and re-register them).
    bool updateProofing(const KoColorSpace *projectionCs,
                        const KoColorSpace *textureCs,
                        KoColorConversionTransformation::Intent renderingIntent,
                        KoColorConversionTransformation::ConversionFlags conversionFlags,
                        const KisProofingConfiguration *proofing);

    bool isConfigured() const;
    bool usesColorLut() const;

    /**
     * Rewrites the given texture tiles from @p projection (asynchronous on the CUDA
     * compute stream, ordered before subsequent GL commands through unmap).
     * @param defaultPixel projection default pixel bytes (nullptr = transparent)
     */
    bool present(const KisGpuLayerMirror &projection,
                 const QRect &imageBounds,
                 const QVector<KisGpuGLTileTarget> &targets,
                 const quint8 *defaultPixel = nullptr,
                 bool generateMips = true);

    /// Pre-register a GL texture at tile-creation time to avoid first-stroke registration latency.
    bool preRegisterTexture(unsigned int textureId);

    /// Must be called before the GL texture is deleted or re-specified.
    void releaseTexture(unsigned int textureId);
    void releaseAllTextures();

private:
    struct Private;
    Private *const m_d;
};

#endif // KIS_GPU_CANVAS_PRESENTER_H
