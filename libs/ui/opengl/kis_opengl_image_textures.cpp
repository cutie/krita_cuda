/*
 *  SPDX-FileCopyrightText: 2005-2007 Adrian Page <adrian@pagenet.plus.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "opengl/kis_opengl_image_textures.h"

#ifdef QT_OPENGL_ES_2
#include <qopengl.h>
#endif

#ifndef QT_OPENGL_ES_2
#include <QOpenGLFunctions>
#endif
#include <QOpenGLContext>

#include <QMessageBox>
#include <QApplication>
#include <QScreen>

#include <KoColorSpaceRegistry.h>
#include <KoColorProfile.h>
#include <KoColorModelStandardIds.h>

#include "kis_image.h"
#include "kis_config.h"
#include "KisPart.h"
#include "KisOpenGLModeProber.h"
#include "kis_fixed_paint_device.h"
#include "KisOpenGLSync.h"
#include <QVector3D>
#include "kis_painting_tweaks.h"
#include "KisOpenGLBufferCreationGuard.h"
#include <KisPlatformPluginInterfaceFactory.h>

/// we use Angle's EGL on Windows, so we need access to
/// EGL_ANGLE_platform_angle definition
#if defined Q_OS_WIN && (defined QT_OPENGL_DYNAMIC || defined QT_OPENGL_ES_2_ANGLE) && __has_include(<EGL/egl.h>)
#include <EGL/egl.h>
#include <EGL/eglext.h>
#endif

#ifdef HAVE_OPENEXR
#include <half.h>
#endif

#include <kis_paint_device.h>
#include "KisProofingConfiguration.h"

#ifdef HAVE_KRITA_CUDA_CANVAS
#include <KisCudaContext.h>
#include <KisGpuCanvasPresenter.h>
#include <KisGpuTileCache.h>
#endif

#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

#include <QElapsedTimer>
#include <cstdio>

#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif

// GL_EXT_texture_format_BGRA8888
#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT 0x80E1
#endif
#ifndef GL_BGRA8_EXT
#define GL_BGRA8_EXT 0x93A1
#endif

#ifndef GL_RGBA16_EXT
#define GL_RGBA16_EXT 0x805B
#endif

//#define DEBUG_BUFFER_REALLOCATION


KisOpenGLImageTextures::KisOpenGLImageTextures()
    : m_image(0)
    , m_monitorProfile(0)
    , m_internalColorManagementActive(true)
    , m_bufferStorage(QOpenGLBuffer::PixelUnpackBuffer)
    , m_glFuncs(0)
    , m_useOcio(false)
    , m_initialized(false)
{
    KisConfig cfg(true);
    m_renderingIntent = (KoColorConversionTransformation::Intent)cfg.monitorRenderIntent();

    m_conversionFlags = KoColorConversionTransformation::HighQuality;
    if (cfg.useBlackPointCompensation()) m_conversionFlags |= KoColorConversionTransformation::BlackpointCompensation;
    if (!cfg.allowLCMSOptimization()) m_conversionFlags |= KoColorConversionTransformation::NoOptimization;
    m_useOcio = cfg.useOcio();
    m_gpuPresentAllowed = cfg.readEntry<bool>("useCudaGpuCanvas", true);
}

KisOpenGLImageTextures::KisOpenGLImageTextures(KisImageWSP image,
                                               const KoColorProfile *monitorProfile,
                                               KoColorConversionTransformation::Intent renderingIntent,
                                               KoColorConversionTransformation::ConversionFlags conversionFlags)
    : m_image(image)
    , m_monitorProfile(monitorProfile)
    , m_renderingIntent(renderingIntent)
    , m_conversionFlags(conversionFlags)
    , m_internalColorManagementActive(true)
    , m_bufferStorage(QOpenGLBuffer::PixelUnpackBuffer)
    , m_glFuncs(0)
    , m_useOcio(false)
    , m_initialized(false)
{
    Q_ASSERT(renderingIntent < 4);
    KisConfig cfg(true);
    m_gpuPresentAllowed = cfg.readEntry<bool>("useCudaGpuCanvas", true);
}

void KisOpenGLImageTextures::initGL(QOpenGLFunctions *f)
{
    if (f) {
        m_glFuncs = f;
    } else {
        errUI << "Tried to create OpenGLImageTextures with uninitialized QOpenGLFunctions";
    }

    getTextureSize(&m_texturesInfo);

    // we use local static object for creating pools shared among
    // different images
    static KisTextureTileInfoPoolRegistry s_poolRegistry;
    m_updateInfoBuilder.setTextureInfoPool(s_poolRegistry.getPool(m_texturesInfo.width, m_texturesInfo.height));

    m_checkerTexture = GLuint();
    m_glFuncs->glGenTextures(1, &(*m_checkerTexture));
    static const bool s_openProf = !qEnvironmentVariableIsEmpty("KRITA_OPEN_PROFILE");
    QElapsedTimer tGl;
    if (s_openProf) tGl.start();

    recreateImageTextureTiles();
    const qint64 msRecreate = s_openProf ? tGl.restart() : 0;

    KisOpenGLUpdateInfoSP info = updateCache(m_image->bounds(), m_image);
    const qint64 msUpdateCache = s_openProf ? tGl.restart() : 0;
    recalculateCache(info, false);
    if (s_openProf) {
        std::fprintf(stderr, "[KRITA_OPEN_PROFILE] KisOpenGLImageTextures::initGL recreate=%lld ms, updateCache=%lld ms, recalculateCache=%lld ms (%d tiles)\n",
                     (long long)msRecreate, (long long)msUpdateCache, (long long)tGl.elapsed(), info ? int(info->tileList.size()) : 0);
    }
}

KisOpenGLImageTextures::~KisOpenGLImageTextures()
{
    destroyImageTextureTiles();
    if (m_checkerTexture) {
        m_glFuncs->glDeleteTextures(1, &(*m_checkerTexture));
    }
#ifdef HAVE_KRITA_CUDA_CANVAS
    delete m_gpuPresenter;
    m_gpuPresenter = nullptr;
#endif
}

KisImageSP KisOpenGLImageTextures::image() const
{
    return m_image;
}

void KisOpenGLImageTextures::initBufferStorage(bool useBuffer)
{
    if (useBuffer) {
        const int numTextureBuffers = 16;

        const KoColorSpace *tilesDestinationColorSpace =
            m_updateInfoBuilder.destinationColorSpace();
        const int pixelSize = tilesDestinationColorSpace->pixelSize();
        const int tileSize = m_texturesInfo.width * m_texturesInfo.height * pixelSize;

        m_bufferStorage.allocate(numTextureBuffers, tileSize);
    } else {
        m_bufferStorage.reset();
    }
}

KisOpenGLImageTexturesSP KisOpenGLImageTextures::createImageTextures(KisImageWSP image,
                                                                  const KoColorProfile *monitorProfile,
                                                                  KoColorConversionTransformation::Intent renderingIntent,
                                                                  KoColorConversionTransformation::ConversionFlags conversionFlags)
{
    return new KisOpenGLImageTextures(image, monitorProfile, renderingIntent, conversionFlags);
}

void KisOpenGLImageTextures::recreateImageTextureTiles()
{

    destroyImageTextureTiles();
    updateTextureFormat();

    const KoColorSpace *tilesDestinationColorSpace =
        m_updateInfoBuilder.destinationColorSpace();

    if (!tilesDestinationColorSpace) {
        qDebug() << "No destination colorspace!!!!";
        return;
    }


    m_storedImageBounds = m_image->bounds();
    const int lastCol = xToCol(m_image->width());
    const int lastRow = yToRow(m_image->height());

    m_numCols = lastCol + 1;

    // Default color is transparent black
    const int pixelSize = tilesDestinationColorSpace->pixelSize();
    QByteArray emptyTileData((m_texturesInfo.width) * (m_texturesInfo.height) * pixelSize, 0);

    KisConfig config(true);
    KisOpenGL::FilterMode mode = (KisOpenGL::FilterMode)config.openGLFilteringMode();

    initBufferStorage(KisOpenGL::shouldUseTextureBuffers(config.useOpenGLTextureBuffer()));

    QOpenGLContext *ctx = QOpenGLContext::currentContext();
    if (ctx) {
        QOpenGLFunctions *f = ctx->functions();

        m_initialized = true;
        dbgUI  << "OpenGL: creating texture tiles of size" << m_texturesInfo.height << "x" << m_texturesInfo.width;

        m_tileMipmapLevels = config.numMipmapLevels();
        setupGpuPresenter();

        QVector<QRectF> tileImageRect;
        QVector<QRectF> tileTextureRect;

        m_textureTiles.reserve((lastRow+1)*m_numCols);

        tileImageRect.reserve(m_textureTiles.size());
        tileTextureRect.reserve(m_textureTiles.size());

        for (int row = 0; row <= lastRow; row++) {
            for (int col = 0; col <= lastCol; col++) {
                QRect tileRect = m_updateInfoBuilder.calculateEffectiveTileRect(col, row, m_image->bounds());

                KisTextureTile *tile = new KisTextureTile(tileRect,
                                                          &m_texturesInfo,
                                                          emptyTileData,
                                                          mode,
                                                          m_bufferStorage.isValid() ? &m_bufferStorage : 0,
                                                          m_tileMipmapLevels,
                                                          f,
                                                          m_gpuPresentActive);
                m_textureTiles.append(tile);
#ifdef HAVE_KRITA_CUDA_CANVAS
                if (m_gpuPresentActive && m_gpuPresenter && tile->hasImmutableStorage()) {
                    m_gpuPresenter->preRegisterTexture(tile->textureId());
                }
#endif
                tileImageRect.append(tile->tileRectInImagePixels());
                tileTextureRect.append(tile->tileRectInTexturePixels());
            }
        }



        {
            KisOpenGLBufferCreationGuard bufferGuard(&m_tileVertexBuffer,
                                                     tileImageRect.size() * 6 * 3 * sizeof(float),
                                                     QOpenGLBuffer::StaticDraw);

            QVector3D* mappedPtr = reinterpret_cast<QVector3D*>(bufferGuard.data());

            Q_FOREACH (const QRectF &rc, tileImageRect) {
                KisPaintingTweaks::rectToVertices(mappedPtr, rc);
                mappedPtr += 6;
            }
        }

        {
            KisOpenGLBufferCreationGuard bufferGuard(&m_tileTexCoordBuffer,
                                                     tileImageRect.size() * 6 * 2 * sizeof(float),
                                                     QOpenGLBuffer::StaticDraw);

            QVector2D* mappedPtr = reinterpret_cast<QVector2D*>(bufferGuard.data());

            Q_FOREACH (const QRectF &rc, tileTextureRect) {
                KisPaintingTweaks::rectToTexCoords(mappedPtr, rc);
                mappedPtr += 6;
            }
        }
    }
    else {
        dbgUI << "Tried to init texture tiles without a current OpenGL Context.";
    }
}

void KisOpenGLImageTextures::releaseGpuInterop()
{
#ifdef HAVE_KRITA_CUDA_CANVAS
    if (m_gpuPresenter && QOpenGLContext::currentContext()) {
        m_gpuPresenter->releaseAllTextures();
    }
#endif
}

void KisOpenGLImageTextures::destroyImageTextureTiles()
{
    if (m_textureTiles.isEmpty()) return;

#ifdef HAVE_KRITA_CUDA_CANVAS
    // CUDA must let go of the textures before GL deletes them (only when a GL context is current)
    if (m_gpuPresenter && QOpenGLContext::currentContext()) {
        m_gpuPresenter->releaseAllTextures();
    }
#endif

    Q_FOREACH (KisTextureTile *tile, m_textureTiles) {
        delete tile;
    }
    m_textureTiles.clear();
    m_tileVertexBuffer.destroy();
    m_tileTexCoordBuffer.destroy();
    m_storedImageBounds = QRect();
}

KisOpenGLUpdateInfoSP KisOpenGLImageTextures::updateCache(const QRect& rect, KisImageSP srcImage)
{
    return updateCacheImpl(rect, srcImage, true);
}

KisOpenGLUpdateInfoSP KisOpenGLImageTextures::updateCacheNoConversion(const QRect& rect)
{
    return updateCacheImpl(rect, m_image, false);
}

// TODO: add sanity checks about the conformance of the passed srcImage!
KisOpenGLUpdateInfoSP KisOpenGLImageTextures::updateCacheImpl(const QRect& rect, KisImageSP srcImage, bool convertColorSpace)
{
    if (!m_initialized) return new KisOpenGLUpdateInfo();
    return m_updateInfoBuilder.buildUpdateInfo(rect, srcImage, convertColorSpace);
}

void KisOpenGLImageTextures::recalculateCache(KisUpdateInfoSP info, bool blockMipmapRegeneration)
{
    if (!m_initialized) {
        dbgUI << "OpenGL: Tried to edit image texture cache before it was initialized.";
        return;
    }

    KisOpenGLUpdateInfoSP glInfo = dynamic_cast<KisOpenGLUpdateInfo*>(info.data());
    if(!glInfo) return;

    QScopedPointer<KisOpenGLSync> sync;
    int numProcessedTiles = 0;

    KisTextureTileUpdateInfoSP tileInfo;
    Q_FOREACH (tileInfo, glInfo->tileList) {
        KisTextureTile *tile = getTextureTileCR(tileInfo->tileCol(), tileInfo->tileRow());
        KIS_ASSERT_RECOVER_RETURN(tile);

        if (m_bufferStorage.isValid() && numProcessedTiles > m_bufferStorage.size() &&
            sync && !sync->isSignaled()) {

#ifdef DEBUG_BUFFER_REALLOCATION
            qDebug() << "Still unsignalled after processed" << numProcessedTiles << "tiles";
#endif

            m_bufferStorage.allocateMoreBuffers();

#ifdef DEBUG_BUFFER_REALLOCATION
            qDebug() << "    increased number of buffers to" << m_bufferStorage.size();
#endif
        }


        tile->update(*tileInfo, blockMipmapRegeneration);

        if (m_bufferStorage.isValid()) {
            if (!sync) {
                sync.reset(new KisOpenGLSync());
                numProcessedTiles = 0;
            } else if (sync && sync->isSignaled()) {
                sync.reset();
            }
            numProcessedTiles++;
        }
    }
}

void KisOpenGLImageTextures::generateCheckerTexture(const QImage &checkImage)
{
    if (!m_initialized) {
        return;
    }

    QOpenGLContext *ctx = QOpenGLContext::currentContext();
    if (ctx) {
        QOpenGLFunctions *f = ctx->functions();
        dbgUI << "Attaching checker texture" << checkerTexture();
        f->glBindTexture(GL_TEXTURE_2D, checkerTexture());

        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);

        f->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

        QImage img = checkImage;
        if (checkImage.width() != BACKGROUND_TEXTURE_SIZE || checkImage.height() != BACKGROUND_TEXTURE_SIZE) {
            img = checkImage.scaled(BACKGROUND_TEXTURE_SIZE, BACKGROUND_TEXTURE_SIZE);
        }

        // convert from sRGB to display format, potentially HDR
        const KoColorSpace *temporaryColorSpace = KoColorSpaceRegistry::instance()->rgb8();
        const KoColorSpace *finalColorSpace =
               KoColorSpaceRegistry::instance()->colorSpace(RGBAColorModelID.id(),
                                                            m_updateInfoBuilder.destinationColorSpace()->colorDepthId().id(),
                                                            m_monitorProfile);

        KisFixedPaintDevice checkers(temporaryColorSpace);
        checkers.convertFromQImage(img, temporaryColorSpace->profile()->name());
        checkers.convertTo(finalColorSpace);

        KIS_ASSERT(checkers.bounds().width() == BACKGROUND_TEXTURE_SIZE);
        KIS_ASSERT(checkers.bounds().height() == BACKGROUND_TEXTURE_SIZE);

        GLint format = m_texturesInfo.format;
        GLint internalFormat = m_texturesInfo.internalFormat;
        GLint type = m_texturesInfo.type;

        f->glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, BACKGROUND_TEXTURE_SIZE, BACKGROUND_TEXTURE_SIZE,
                        0, format, type, checkers.data());

        // QPainter::drawText relies on this.
        // Ref: https://bugreports.qt.io/browse/QTBUG-65496
        f->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }
    else {
        dbgUI << "OpenGL: Tried to generate checker texture before OpenGL was initialized.";
    }

}

GLuint KisOpenGLImageTextures::checkerTexture()
{
    if (m_glFuncs) {
        if (!m_checkerTexture) {
            m_checkerTexture = GLuint();
            m_glFuncs->glGenTextures(1, &(*m_checkerTexture));
        }
        return *m_checkerTexture;
    }
    else {
        dbgUI << "Tried to access checker texture before OpenGL was initialized";
        return 0;
    }
}

void KisOpenGLImageTextures::updateConfig(bool useBuffer, int NumMipmapLevels)
{
    if(m_textureTiles.isEmpty()) return;

    const bool effectiveUseBuffer = KisOpenGL::shouldUseTextureBuffers(useBuffer);

    if (m_gpuPresentActive && NumMipmapLevels != m_tileMipmapLevels) {
        // Immutable mip chains cannot grow/shrink: rebuild tiles and re-upload
        recreateImageTextureTiles();
        KisOpenGLUpdateInfoSP info = updateCache(m_image->bounds(), m_image);
        recalculateCache(info, false);
        return;
    }

    initBufferStorage(effectiveUseBuffer);

    Q_FOREACH (KisTextureTile *tile, m_textureTiles) {
        tile->setBufferStorage(effectiveUseBuffer ? &m_bufferStorage : 0);
        tile->setNumMipmapLevels(NumMipmapLevels);
    }
}

void KisOpenGLImageTextures::testingForceInitialized()
{
    m_initialized = true;
    m_updateInfoBuilder.setTextureInfoPool(toQShared(new KisTextureTileInfoPool(256, 256)));

    ConversionOptions options;
    options.m_destinationColorSpace = KoColorSpaceRegistry::instance()->rgb8();
    options.m_conversionFlags = KoColorConversionTransformation::internalConversionFlags();
    options.m_renderingIntent = KoColorConversionTransformation::internalRenderingIntent();
    options.m_needsConversion = false;
    m_updateInfoBuilder.setConversionOptions(options);

    m_updateInfoBuilder.setTextureBorder(4);
    m_updateInfoBuilder.setEffectiveTextureSize(QSize(248, 248));
}

void KisOpenGLImageTextures::slotImageSizeChanged(qint32 /*w*/, qint32 /*h*/)
{
    recreateImageTextureTiles();
}

KisOpenGLUpdateInfoBuilder &KisOpenGLImageTextures::updateInfoBuilder()
{
    return m_updateInfoBuilder;
}

const KoColorProfile *KisOpenGLImageTextures::monitorProfile()
{
    return m_monitorProfile;
}

void KisOpenGLImageTextures::setMonitorProfile(const KoColorProfile *monitorProfile, KoColorConversionTransformation::Intent renderingIntent, KoColorConversionTransformation::ConversionFlags conversionFlags)
{
    //dbgUI << "Setting monitor profile to" << monitorProfile->name() << renderingIntent << conversionFlags;
    m_monitorProfile = monitorProfile;
    m_renderingIntent = renderingIntent;
    m_conversionFlags = conversionFlags;

    recreateImageTextureTiles();
}

bool KisOpenGLImageTextures::setImageColorSpace(const KoColorSpace *cs)
{
    Q_UNUSED(cs);
    // TODO: implement lazy update: do not re-upload textures when not needed

    recreateImageTextureTiles();
    return true;
}

void KisOpenGLImageTextures::setChannelFlags(const QBitArray &channelFlags)
{
    QBitArray targetChannelFlags = channelFlags;
    int selectedChannels = 0;
    const KoColorSpace *projectionCs = m_image->projection()->colorSpace();
    const QList<KoChannelInfo*> channelInfo = projectionCs->channels();

    if (targetChannelFlags.size() != channelInfo.size()) {
        targetChannelFlags = QBitArray();
    }

    int selectedChannelIndex = -1;

    for (int i = 0; i < targetChannelFlags.size(); ++i) {
        if (targetChannelFlags.testBit(i) && channelInfo[i]->channelType() == KoChannelInfo::COLOR) {
            selectedChannels++;
            selectedChannelIndex = i;
        }
    }
    const bool allChannelsSelected = (selectedChannels == targetChannelFlags.size());
    const bool onlyOneChannelSelected = (selectedChannels == 1);

    // OCIO has its own channel swizzling
    if (allChannelsSelected || m_useOcio) {
        m_updateInfoBuilder.setChannelFlags(QBitArray(), false, -1);
        m_channelFlagsActive = false;
    } else {
        m_updateInfoBuilder.setChannelFlags(targetChannelFlags, onlyOneChannelSelected, selectedChannelIndex);
        m_channelFlagsActive = !targetChannelFlags.isEmpty();
    }
}

void KisOpenGLImageTextures::setProofingConfig(KisProofingConfigurationSP proofingConfig)
{
    m_updateInfoBuilder.setProofingConfig(proofingConfig);
#ifdef HAVE_KRITA_CUDA_CANVAS
    // the GPU presenter's LUT carries the proofing transform: rebuild it
    // (milliseconds) instead of falling back to the per-tile CPU path
    if (m_initialized && m_gpuPresenter) {
        const bool swapped = m_gpuPresentActive &&
            m_gpuPresenter->updateProofing(m_image->projection()->colorSpace(),
                                           m_updateInfoBuilder.destinationColorSpace(),
                                           m_renderingIntent, m_conversionFlags,
                                           m_updateInfoBuilder.proofingConfig().data());
        if (!swapped) setupGpuPresenter();
    }
#endif
}

bool KisOpenGLImageTextures::softProofingActive() const
{
    KisProofingConfigurationSP proofing = m_updateInfoBuilder.proofingConfig();
    return proofing && proofing->displayFlags.testFlag(KoColorConversionTransformation::SoftProofing);
}

void KisOpenGLImageTextures::getTextureSize(KisGLTexturesInfo *texturesInfo)
{
    KisConfig cfg(true);

    const GLint preferredTextureSize = cfg.openGLTextureSize();

    GLint maxTextureSize;
    if (m_glFuncs) {
        m_glFuncs->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTextureSize);
    }
    else {
        dbgUI << "OpenGL: Tried to read texture size before OpenGL was initialized.";
        maxTextureSize = GL_MAX_TEXTURE_SIZE;
    }

    texturesInfo->width = qMin(preferredTextureSize, maxTextureSize);
    texturesInfo->height = qMin(preferredTextureSize, maxTextureSize);

    texturesInfo->border = cfg.textureOverlapBorder();

    texturesInfo->effectiveWidth = texturesInfo->width - 2 * texturesInfo->border;
    texturesInfo->effectiveHeight = texturesInfo->height - 2 * texturesInfo->border;

    m_updateInfoBuilder.setTextureBorder(texturesInfo->border);
    m_updateInfoBuilder.setEffectiveTextureSize(
        QSize(texturesInfo->effectiveWidth, texturesInfo->effectiveHeight));
}

bool KisOpenGLImageTextures::internalColorManagementActive() const
{
    return m_internalColorManagementActive;
}

bool KisOpenGLImageTextures::setInternalColorManagementActive(bool value, bool initializing)
{
    bool needsFinalRegeneration = m_internalColorManagementActive != value;

    if (needsFinalRegeneration) {
        m_internalColorManagementActive = value;

        if (!initializing) {
            // During initialization process the textures might be not ready yet,
            // so we shouldn't try to recreate them. They will be created during
            // the initGL() call later.
            recreateImageTextureTiles();
        }

        // at this point the value of m_internalColorManagementActive might
        // have been forcefully reverted to 'false' in case of some problems
    }

    return needsFinalRegeneration;
}

namespace {
void initializeRGBA16FTextures(QOpenGLContext *ctx, KisGLTexturesInfo &texturesInfo, KoID &destinationColorDepthId)
{
    bool haveBuiltInOpenExr = false;
#ifdef HAVE_OPENEXR
    haveBuiltInOpenExr = true;
#endif

    if (haveBuiltInOpenExr && (KisOpenGL::hasOpenGLES() || KisOpenGL::hasOpenGL3())) {
#ifndef QT_OPENGL_ES_2
        texturesInfo.internalFormat = GL_RGBA16F;
        dbgUI << "Using half (GLES or GL3)";
        texturesInfo.type = GL_HALF_FLOAT;
        destinationColorDepthId = Float16BitsColorDepthID;
        dbgUI << "Pixel type half (GLES or GL3)";
        texturesInfo.format = GL_RGBA;
    } else if (haveBuiltInOpenExr && ctx->hasExtension("GL_ARB_half_float_pixel")) {
        texturesInfo.internalFormat = GL_RGBA16F_ARB;
        dbgUI << "Using ARB half";
        texturesInfo.type = GL_HALF_FLOAT_ARB;
        destinationColorDepthId = Float16BitsColorDepthID;
        texturesInfo.format = GL_RGBA;
        dbgUI << "Pixel type half";
    } else if (haveBuiltInOpenExr && ctx->hasExtension("GL_ATI_texture_float")) {
        texturesInfo.internalFormat = GL_RGBA_FLOAT16_ATI;
        dbgUI << "Using ATI half";
        texturesInfo.type = GL_HALF_FLOAT;
        destinationColorDepthId = Float16BitsColorDepthID;
        dbgUI << "Using half (GLES or GL3)";
        texturesInfo.format = GL_RGBA;
    } else {
        texturesInfo.internalFormat = GL_RGBA32F;
        texturesInfo.type = GL_FLOAT;
        destinationColorDepthId = Float32BitsColorDepthID;
        dbgUI << "Pixel type float";
        texturesInfo.format = GL_RGBA;
#else
        if (ctx->format().majorVersion() >= 3) {
            texturesInfo.internalFormat = GL_RGBA16F;
            dbgUI << "Using half (GLES 3 non-Angle)";
            texturesInfo.type = GL_HALF_FLOAT;
            destinationColorDepthId = Float16BitsColorDepthID;
            dbgUI << "Pixel type half (GLES 3 non-Angle)";
            texturesInfo.format = GL_RGBA;
        } else if (ctx->hasExtension("GL_OES_texture_half_float") && ctx->hasExtension("GL_EXT_color_buffer_half_float")
            && ctx->hasExtension("GL_OES_texture_half_float_linear")) {
            texturesInfo.internalFormat = GL_RGBA16F_EXT;
            dbgUI << "Using half (GLES v2)";
            texturesInfo.type = GL_HALF_FLOAT_OES;
            destinationColorDepthId = Float16BitsColorDepthID;
            dbgUI << "Pixel type half (GLES v2)";
            texturesInfo.format = GL_RGBA;
        } else if (ctx->hasExtension("GL_OES_texture_float") && (ctx->hasExtension("GL_EXT_texture_storage") || ctx->hasExtension("EXT_color_buffer_float"))
                   && ctx->hasExtension("GL_OES_texture_float_linear")) {
            texturesInfo.internalFormat = GL_RGBA32F_EXT;
            dbgUI << "Using float (GLES v2)";
            texturesInfo.type = GL_FLOAT;
            destinationColorDepthId = Float32BitsColorDepthID;
            dbgUI << "Pixel type float (GLES v2)";
            texturesInfo.format = GL_RGBA;
        }
    } else if (ctx->format().majorVersion() >= 3) {
        texturesInfo.internalFormat = GL_RGBA32F;
        dbgUI << "Using float (GLES 3 non-Angle)";
        texturesInfo.type = GL_FLOAT;
        destinationColorDepthId = Float32BitsColorDepthID;
        dbgUI << "Pixel type float (GLES 3 non-Angle)";
        texturesInfo.format = GL_RGBA;
    } else if (ctx->hasExtension("GL_OES_texture_float") && (ctx->hasExtension("GL_EXT_texture_storage") || ctx->hasExtension("EXT_color_buffer_float"))
            && ctx->hasExtension("GL_OES_texture_float_linear")) {
        texturesInfo.internalFormat = GL_RGBA32F_EXT;
        dbgUI << "Using float (GLES v2)";
        texturesInfo.type = GL_FLOAT;
        destinationColorDepthId = Float32BitsColorDepthID;
        dbgUI << "Pixel type float (GLES v2)";
        texturesInfo.format = GL_RGBA;
#endif
    }
}
}

void KisOpenGLImageTextures::updateTextureFormat()
{
    QOpenGLContext *ctx = QOpenGLContext::currentContext();
    if (!(m_image && ctx)) return;

    if (!KisOpenGL::hasOpenGLES()) {
#ifndef QT_OPENGL_ES_2
        m_texturesInfo.internalFormat = GL_RGBA8;
        m_texturesInfo.type = GL_UNSIGNED_BYTE;
        m_texturesInfo.format = GL_BGRA;
#else
        KIS_ASSERT_X(false, "KisOpenGLImageTextures::updateTextureFormat",
                "Unexpected KisOpenGL::hasOpenGLES returned false");
#endif
    } else {
#ifdef QT_OPENGL_ES_2
        m_texturesInfo.internalFormat = GL_RGBA8;
        m_texturesInfo.type = GL_UNSIGNED_BYTE;
        m_texturesInfo.format = GL_RGBA;
#else
        m_texturesInfo.internalFormat = GL_BGRA8_EXT;
        m_texturesInfo.type = GL_UNSIGNED_BYTE;
        m_texturesInfo.format = GL_BGRA_EXT;
        if(!ctx->hasExtension(QByteArrayLiteral("GL_EXT_texture_format_BGRA8888"))) {
            // The red and blue channels are swapped, but it will be re-swapped
            // by texture swizzle mask set in KisTextureTile::setTextureParameters
            m_texturesInfo.internalFormat = GL_RGBA8;
            m_texturesInfo.type = GL_UNSIGNED_BYTE;
            m_texturesInfo.format = GL_RGBA;
        }
#endif
    }

    const bool useHDRMode = KisOpenGLModeProber::instance()->useHDRMode();
    const KoID colorModelId = m_image->colorSpace()->colorModelId();
    const KoID colorDepthId = useHDRMode ? Float16BitsColorDepthID : m_image->colorSpace()->colorDepthId();

    KoID destinationColorModelId = RGBAColorModelID;
    KoID destinationColorDepthId = Integer8BitsColorDepthID;

    dbgUI << "Choosing texture format:";

    if (colorModelId == RGBAColorModelID) {
        if (colorDepthId == Float16BitsColorDepthID) {
            initializeRGBA16FTextures(ctx, m_texturesInfo, destinationColorDepthId);
        }
        else if (colorDepthId == Float32BitsColorDepthID) {
            if (KisOpenGL::hasOpenGLES() || KisOpenGL::hasOpenGL3()) {
#ifndef QT_OPENGL_ES_2
                m_texturesInfo.internalFormat = GL_RGBA32F;
                dbgUI << "Using float (GLES or GL3)";
                m_texturesInfo.type = GL_FLOAT;
                m_texturesInfo.format = GL_RGBA;
                destinationColorDepthId = Float32BitsColorDepthID;
            } else if (ctx->hasExtension("GL_ARB_texture_float")) {
                m_texturesInfo.internalFormat = GL_RGBA32F_ARB;
                dbgUI << "Using ARB float";
                m_texturesInfo.type = GL_FLOAT;
                m_texturesInfo.format = GL_RGBA;
                destinationColorDepthId = Float32BitsColorDepthID;
            } else if (ctx->hasExtension("GL_ATI_texture_float")) {
                m_texturesInfo.internalFormat = GL_RGBA_FLOAT32_ATI;
                dbgUI << "Using ATI float";
                m_texturesInfo.type = GL_FLOAT;
                m_texturesInfo.format = GL_RGBA;
                destinationColorDepthId = Float32BitsColorDepthID;
#else
                if (ctx->format().majorVersion() >= 3) {
                    m_texturesInfo.internalFormat = GL_RGBA32F;
                    dbgUI << "Using float (GLES 3 non-Angle)";
                    m_texturesInfo.type = GL_FLOAT;
                    m_texturesInfo.format = GL_RGBA;
                    destinationColorDepthId = Float32BitsColorDepthID;
                    /* GL_EXT_texture_storage is GLES 2*/
                    /* GL_EXT_color_buffer_float is GLES 3*/
                } else if (ctx->hasExtension("GL_OES_texture_float")
                           && (ctx->hasExtension("GL_EXT_texture_storage") || ctx->hasExtension("EXT_color_buffer_float"))
                           && ctx->hasExtension("GL_OES_texture_float_linear")) {
                    m_texturesInfo.internalFormat = GL_RGBA32F_EXT;
                    dbgUI << "Using float (GLES v2)";
                    m_texturesInfo.type = GL_FLOAT;
                    m_texturesInfo.format = GL_RGBA;
                    destinationColorDepthId = Float32BitsColorDepthID;
                }
#endif
            }
        }
        else if (colorDepthId == Integer16BitsColorDepthID) {
            if (!KisOpenGL::hasOpenGLES()) {
#ifndef QT_OPENGL_ES_2
                m_texturesInfo.internalFormat = GL_RGBA16;
                m_texturesInfo.type = GL_UNSIGNED_SHORT;

                // On arm M1, GL_BGRA format is not aligned properly at the driver
                // changing the pixel format fixes the rendering problem when using
                // texture buffers
                // BUG: 445561
#ifdef Q_OS_MACOS
                m_texturesInfo.format = GL_RGBA;
#else
                m_texturesInfo.format = GL_BGRA;
#endif
                destinationColorDepthId = Integer16BitsColorDepthID;
                dbgUI << "Using 16 bits rgba";
#else
                KIS_ASSERT_X(false,
                             "KisOpenGLCanvas2::updateTextureFormat",
                             "Unexpected KisOpenGL::hasOpenGLES returned false");
#endif
            } else {
#ifdef EGL_ANGLE_platform_angle
                // If OpenGL ES, fall back to 16-bit float -- supports HDR
                // Angle does ship GL_EXT_texture_norm16 but it doesn't seem
                // to be renderable by DXGI - it returns a pixel size of 0
                initializeRGBA16FTextures(ctx, m_texturesInfo, destinationColorDepthId);
#else
                if (ctx->hasExtension("GL_EXT_texture_norm16")) {
                    m_texturesInfo.internalFormat = GL_RGBA16_EXT;
                    m_texturesInfo.type = GL_UNSIGNED_SHORT;
                    m_texturesInfo.format = GL_RGBA;
                    destinationColorDepthId = Integer16BitsColorDepthID;
                    dbgUI << "Using 16 bits rgba (GLES v2)";
                }
#endif
            }
        }
    }
    else {
        // We will convert the colorspace to 16 bits rgba, instead of 8 bits
        if (colorDepthId == Integer16BitsColorDepthID) {
            if (!KisOpenGL::hasOpenGLES()) {
#ifndef QT_OPENGL_ES_2
                m_texturesInfo.internalFormat = GL_RGBA16;
                m_texturesInfo.type = GL_UNSIGNED_SHORT;
                // On arm M1, GL_BGRA format is not aligned properly at the driver
                // changing the pixel format fixes the rendering problem when using
                // texture buffers
                // BUG: 445561
#ifdef Q_OS_MACOS
                m_texturesInfo.format = GL_RGBA;
#else
                m_texturesInfo.format = GL_BGRA;
#endif
                destinationColorDepthId = Integer16BitsColorDepthID;
                dbgUI << "Using conversion to 16 bits rgba";
#else
                KIS_ASSERT_X(false, "KisOpenGLCanvas2::updateTextureFormat",
                    "Unexpected KisOpenGL::hasOpenGLES returned false");
#endif
            } else {
#ifdef EGL_ANGLE_platform_angle
                // If OpenGL ES, fall back to 16-bit float -- supports HDR
                // Angle does ship GL_EXT_texture_norm16 but it doesn't seem
                // to be renderable by DXGI - it returns a pixel size of 0
                initializeRGBA16FTextures(ctx, m_texturesInfo, destinationColorDepthId);
#else
                if (ctx->hasExtension("GL_EXT_texture_norm16")) {
                    m_texturesInfo.internalFormat = GL_RGBA16_EXT;
                    m_texturesInfo.type = GL_UNSIGNED_SHORT;
                    m_texturesInfo.format = GL_RGBA;
                    destinationColorDepthId = Integer16BitsColorDepthID;
                    dbgUI << "Using conversion to 16 bits rgba (GLES v2)";
                }
#endif
            }
        } else if (colorDepthId == Float16BitsColorDepthID) {
            initializeRGBA16FTextures(ctx, m_texturesInfo, destinationColorDepthId);
        }
    }

    if (!m_internalColorManagementActive &&
            colorModelId != destinationColorModelId) {

        KisConfig cfg(false);
        KisConfig::OcioColorManagementMode cm = cfg.ocioColorManagementMode();

        if (cm != KisConfig::INTERNAL) {
            Q_EMIT sigShowFloatingMessage(
                i18n("OpenColorIO is disabled: image color space is not supported"), 5000, true);
        }

        warnUI << "WARNING: Internal color management was forcibly enabled";
        warnUI << "Color Management Mode: " << cm;
        warnUI << ppVar(m_image->colorSpace());
        warnUI << ppVar(destinationColorModelId);
        warnUI << ppVar(destinationColorDepthId);

        cfg.setOcioColorManagementMode(KisConfig::INTERNAL);
        m_internalColorManagementActive = true;
    }

    const KoColorProfile *profile =
            m_internalColorManagementActive ||
            colorModelId != destinationColorModelId ?
                m_monitorProfile : m_image->colorSpace()->profile();

    /**
     * TODO: add an optimization so that the tile->convertTo() method
     *       would not be called when not needed (DK)
     */

    const KoColorSpace *tilesDestinationColorSpace =
            KoColorSpaceRegistry::instance()->colorSpace(destinationColorModelId.id(),
                                                         destinationColorDepthId.id(),
                                                         profile);

    m_updateInfoBuilder.setConversionOptions(
        ConversionOptions(tilesDestinationColorSpace,
                          m_renderingIntent,
                          m_conversionFlags));
}


void KisOpenGLImageTextures::setGpuPresentAllowed(bool value)
{
    m_gpuPresentAllowed = value;
}

bool KisOpenGLImageTextures::isGpuPresentActive() const
{
    return m_gpuPresentActive;
}

#ifdef HAVE_KRITA_CUDA_CANVAS
#include "KisGpuProfiler.h"
#endif

void KisOpenGLImageTextures::setupGpuPresenter()
{
    m_gpuPresentActive = false;
#ifdef HAVE_KRITA_CUDA_CANVAS
    if (!m_gpuPresentAllowed || !m_image || KisOpenGL::hasOpenGLES()) {
        if (KisGpuProfiler::enabled()) {
            KisGpuProfiler::log("GL_SETUP inactive allowed=%d img=%d hasGLES=%d",
                                m_gpuPresentAllowed ? 1 : 0, m_image ? 1 : 0, KisOpenGL::hasOpenGLES() ? 1 : 0);
        }
        return;
    }
    if (m_texturesInfo.width != m_texturesInfo.height) {
        if (KisGpuProfiler::enabled()) {
            KisGpuProfiler::log("GL_SETUP inactive non_square_tex %dx%d", m_texturesInfo.width, m_texturesInfo.height);
        }
        return;
    }
    if (!KisGpuCanvasPresenter::isAvailableForCurrentGLContext()) {
        if (KisGpuProfiler::enabled()) {
            KisGpuProfiler::log("GL_SETUP inactive cudaGLGetDevices_mismatch");
        }
        return;
    }

    if (!m_gpuPresenter) {
        m_gpuPresenter = new KisGpuCanvasPresenter();
    }
    m_gpuPresentActive = m_gpuPresenter->configure(m_image->projection()->colorSpace(),
                                                   m_updateInfoBuilder.destinationColorSpace(),
                                                   m_renderingIntent,
                                                   m_conversionFlags,
                                                   m_texturesInfo.internalFormat,
                                                   m_texturesInfo.width,
                                                   m_texturesInfo.height,
                                                   m_tileMipmapLevels,
                                                   m_updateInfoBuilder.proofingConfig().data());
    if (KisGpuProfiler::enabled()) {
        KisGpuProfiler::log("GL_SETUP active=%d lut=%d tex=%dx%d mips=%d fmt=0x%x imgCs=%s dstCs=%s",
                            m_gpuPresentActive ? 1 : 0,
                            (m_gpuPresentActive && m_gpuPresenter->usesColorLut()) ? 1 : 0,
                            m_texturesInfo.width, m_texturesInfo.height, m_tileMipmapLevels,
                            m_texturesInfo.internalFormat,
                            qPrintable(m_image->projection()->colorSpace()->id()),
                            qPrintable(m_updateInfoBuilder.destinationColorSpace()->id()));
    }
    dbgUI << "CUDA GPU canvas present path:" << (m_gpuPresentActive ? "active" : "unavailable")
          << (m_gpuPresentActive && m_gpuPresenter->usesColorLut() ? "(3D LUT colour transform)" : "");
#endif
}

bool KisOpenGLImageTextures::presentFromCpuProjection(const QRect &rect, bool generateMips)
{
#ifdef HAVE_KRITA_CUDA_CANVAS
    if (!m_image || !m_gpuPresentActive || !m_gpuPresenter) return false;
    KisPaintDeviceSP projection = m_image->projection();
    const QRect rc = rect & m_image->bounds();
    if (!projection || rc.isEmpty()) return false;
    // A scratch upload, never marked as the GPU-valid projection: the CPU
    // projection stays the source of truth (no flush-back later).
    if (!m_cpuProjectionUpload || m_cpuProjectionUpload->format() != kisGpuFormatFromColorSpace(projection->colorSpace())) {
        m_cpuProjectionUpload.reset(new KisGpuLayerMirror(projection->colorSpace()));
    }
    m_cpuProjectionUpload->invalidateFromCpu(rc);       // always re-read: the CPU projection may have changed
    if (!m_cpuProjectionUpload->ensureGpuValid(projection, rc, KisCudaContext::instance()->computeStream())) return false;
    return presentFromGpuProjection(*m_cpuProjectionUpload, rc, projection->defaultPixel().data(), generateMips);
#else
    Q_UNUSED(rect);
    Q_UNUSED(generateMips);
    return false;
#endif
}

bool KisOpenGLImageTextures::presentFromGpuProjection(const KisGpuLayerMirror &projection,
                                                      const QRect &dirtyImageRect,
                                                      const quint8 *defaultPixel,
                                                      bool generateMips)
{
#ifdef HAVE_KRITA_CUDA_CANVAS
    if (!m_initialized || !m_gpuPresentActive || !m_gpuPresenter || m_textureTiles.isEmpty()) return false;
    if (m_channelFlagsActive) return false;

    // the presenter's LUT must carry the current proofing state
    if (softProofingActive() != m_gpuPresenter->isProofing()) return false;
    if (m_image && m_image->currentLevelOfDetail() > 0) return false;

    const QRect bounds = m_storedImageBounds;
    const QRect dirty = dirtyImageRect & bounds;
    if (dirty.isEmpty()) return true;

    const int border = m_texturesInfo.border;

    // Texels whose (edge-clamped) source pixel lies inside the dirty rect:
    // extend across the border strip when touching an image edge.
    QRect affected = dirty;
    if (dirty.left() == bounds.left()) affected.setLeft(bounds.left() - border);
    if (dirty.top() == bounds.top()) affected.setTop(bounds.top() - border);
    if (dirty.right() == bounds.right()) affected.setRight(bounds.right() + border);
    if (dirty.bottom() == bounds.bottom()) affected.setBottom(bounds.bottom() + border);

    const int numRows = m_textureTiles.size() / qMax(1, m_numCols);
    const int col0 = qBound(0, xToCol(qMax(bounds.left(), dirty.left() - border)), m_numCols - 1);
    const int col1 = qBound(0, xToCol(qMin(bounds.right(), dirty.right() + border)), m_numCols - 1);
    const int row0 = qBound(0, yToRow(qMax(bounds.top(), dirty.top() - border)), numRows - 1);
    const int row1 = qBound(0, yToRow(qMin(bounds.bottom(), dirty.bottom() + border)), numRows - 1);

    QVector<KisGpuGLTileTarget> targets;
    QVector<KisTextureTile *> touched;
    targets.reserve((col1 - col0 + 1) * (row1 - row0 + 1));
    touched.reserve(targets.capacity());

    for (int row = row0; row <= row1; ++row) {
        for (int col = col0; col <= col1; ++col) {
            KisTextureTile *tile = getTextureTileCR(col, row);
            if (!tile || !tile->hasImmutableStorage()) return false;

            // Match KisTextureTile::update() physical tile rect (edge tiles only fill tileRect + border)
            const QRect texRect = tile->textureRectInImagePixels();
            const QRect hit = texRect & affected;
            if (hit.isEmpty()) continue;

            if (generateMips && hit != texRect) {
                // If an earlier CPU update left mipmaps dirty, flush them before a partial GPU mip update
                tile->bindToActiveTexture(false);
            }

            KisGpuGLTileTarget t;
            t.textureId = tile->textureId();
            t.textureRectInImagePixels = texRect;
            t.texelRect = hit.translated(-texRect.topLeft());
            targets.append(t);
            touched.append(tile);
        }
    }

    if (!m_gpuPresenter->present(projection, bounds, targets, defaultPixel, generateMips)) {
        return false;
    }
    Q_FOREACH (KisTextureTile *tile, touched) {
        tile->markUpdatedExternally(generateMips);
    }
    return true;
#else
    Q_UNUSED(projection);
    Q_UNUSED(dirtyImageRect);
    Q_UNUSED(defaultPixel);
    Q_UNUSED(generateMips);
    return false;
#endif
}
