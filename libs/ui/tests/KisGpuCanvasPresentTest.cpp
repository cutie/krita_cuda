/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  Equivalence test for the CUDA zero-copy display seam: the GL texture tiles
 *  produced by KisOpenGLImageTextures::presentFromGpuProjection() must match the
 *  stock CPU path (KisOpenGLUpdateInfoBuilder -> glTexSubImage2D -> glGenerateMipmap).
 */
#include <QtTest>
#include <KoColorProfile.h>
#include <QFile>
#include <KisProofingConfiguration.h>
#include <kistest.h>
#include <QElapsedTimer>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QtGui/qopengl.h>

#include <KoColor.h>
#include <KoColorSpaceRegistry.h>
#include <KoColorModelStandardIds.h>
#include <kis_image.h>
#include <kis_group_layer.h>
#include <kis_paint_device.h>
#include <kis_paint_layer.h>
#include <kis_config.h>

#include <opengl/kis_opengl.h>
#include <opengl/kis_opengl_image_textures.h>
#include <opengl/kis_texture_tile.h>

#include <KisCudaContext.h>
#include <KisGpuTileCache.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

#ifndef GL_RGBA16F
#define GL_RGBA16F 0x881A
#endif
#ifndef GL_HALF_FLOAT
#define GL_HALF_FLOAT 0x140B
#endif

class KisGpuCanvasPresentTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    void testFullPresentMatchesCpu_data();
    void testFullPresentMatchesCpu();
    void testPartialDabPresentMatchesCpu_data();
    void testPartialDabPresentMatchesCpu();
    void benchmark4000pxDirtyPresent();
    void testSoftProofingMatchesCpu();
    void benchmarkSoftProofingRefresh();

private:
    QOpenGLContext *m_ctx = nullptr;
    QOffscreenSurface *m_surface = nullptr;
};

namespace {

struct Diff {
    double level0 = 0.0;
    double mips = 0.0;
};

void fillPattern(KisPaintDeviceSP dev, const QRect &rc, quint32 seed)
{
    const KoColorSpace *cs = dev->colorSpace();
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> d(0, 255);
    std::vector<quint8> buf(size_t(rc.width()) * rc.height() * cs->pixelSize());
    const int ps = int(cs->pixelSize());
    for (int y = 0; y < rc.height(); ++y) {
        for (int x = 0; x < rc.width(); ++x) {
            // smooth gradients + noise + semi-transparent blocks: exercises every channel
            const int r = (x * 255 / std::max(1, rc.width() - 1) + d(rng) / 8) & 0xFF;
            const int g = (y * 255 / std::max(1, rc.height() - 1) + d(rng) / 8) & 0xFF;
            const int b = ((x ^ y) & 0xFF);
            const int a = ((x / 37 + y / 53) % 3 == 0) ? 128 + d(rng) / 2 : 255;
            KoColor c(QColor(r, g, b, a), cs);
            memcpy(&buf[(size_t(y) * rc.width() + x) * ps], c.data(), ps);
        }
    }
    dev->writeBytes(buf.data(), rc);
}

int numRows(KisOpenGLImageTexturesSP tex, KisImageSP image) { return tex->yToRow(image->height()) + 1; }
int numCols(KisOpenGLImageTexturesSP tex, KisImageSP image) { return tex->xToCol(image->width()) + 1; }

GLenum readType(GLint internalFormat)
{
    switch (internalFormat) {
    case GL_RGBA8: return GL_UNSIGNED_BYTE;
    case GL_RGBA16: return GL_UNSIGNED_SHORT;
    default: return GL_FLOAT;
    }
}

double scaleFor(GLint internalFormat)
{
    switch (internalFormat) {
    case GL_RGBA8: return 1.0;      // diff in 8-bit LSB
    case GL_RGBA16: return 1.0;     // diff in 16-bit LSB
    default: return 1.0;            // raw float diff
    }
}

void readLevel(KisTextureTile *tile, int level, int w, int h, GLint internalFormat, std::vector<double> &out)
{
    tile->bindToActiveTexture(false); // forces glGenerateMipmap on the CPU-path tiles
    const GLenum type = readType(internalFormat);
    const size_t n = size_t(w) * h * 4;
    out.resize(n);
    if (type == GL_UNSIGNED_BYTE) {
        std::vector<quint8> b(n);
        glGetTexImage(GL_TEXTURE_2D, level, GL_RGBA, type, b.data());
        for (size_t i = 0; i < n; ++i) out[i] = b[i];
    } else if (type == GL_UNSIGNED_SHORT) {
        std::vector<quint16> b(n);
        glGetTexImage(GL_TEXTURE_2D, level, GL_RGBA, type, b.data());
        for (size_t i = 0; i < n; ++i) out[i] = b[i];
    } else {
        std::vector<float> b(n);
        glGetTexImage(GL_TEXTURE_2D, level, GL_RGBA, GL_FLOAT, b.data());
        for (size_t i = 0; i < n; ++i) out[i] = b[i];
    }
}

GLint internalFormatOfTile(KisTextureTile *tile)
{
    tile->bindToActiveTexture(true);
    GLint fmt = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &fmt);
    return fmt;
}

Diff compareAll(KisOpenGLImageTexturesSP cpu, KisOpenGLImageTexturesSP gpu, KisImageSP image, int texSize, int levels)
{
    Diff diff;
    std::vector<double> a, b;
    const GLint fmt = internalFormatOfTile(cpu->getTextureTileCR(0, 0));
    for (int row = 0; row < numRows(cpu, image); ++row) {
        for (int col = 0; col < numCols(cpu, image); ++col) {
            KisTextureTile *ta = cpu->getTextureTileCR(col, row);
            KisTextureTile *tb = gpu->getTextureTileCR(col, row);
            for (int l = 0; l <= levels; ++l) {
                const int w = std::max(1, texSize >> l);
                readLevel(ta, l, w, w, fmt, a);
                readLevel(tb, l, w, w, fmt, b);
                double m = 0.0;
                for (size_t i = 0; i < a.size(); ++i) {
                    m = std::max(m, std::abs(a[i] - b[i]) * scaleFor(fmt));
                }
                if (l == 0) diff.level0 = std::max(diff.level0, m);
                else diff.mips = std::max(diff.mips, m);
            }
        }
    }
    return diff;
}

void scribbleTiles(KisOpenGLImageTexturesSP tex, KisImageSP image, int texSize, int levels)
{
    // Poison every valid texel of the GPU-path tiles so only presentFromGpuProjection() can make the test pass
    std::vector<float> garbage(size_t(texSize) * texSize * 4, 0.73f);
    for (size_t i = 1; i < garbage.size(); i += 4) garbage[i] = 0.11f;
    for (int row = 0; row < numRows(tex, image); ++row) {
        for (int col = 0; col < numCols(tex, image); ++col) {
            KisTextureTile *t = tex->getTextureTileCR(col, row);
            const QSize valid = t->textureRectInImagePixels().size();
            t->bindToActiveTexture(true);
            for (int l = 0; l <= levels; ++l) {
                const int w = std::clamp((valid.width() + (1 << l) - 1) >> l, 1, std::max(1, texSize >> l));
                const int h = std::clamp((valid.height() + (1 << l) - 1) >> l, 1, std::max(1, texSize >> l));
                glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, w, h, GL_RGBA, GL_FLOAT, garbage.data());
            }
        }
    }
}

const KoColorSpace *csFor(const QString &depth, const KoColorProfile *profile = nullptr)
{
    KoColorSpaceRegistry *reg = KoColorSpaceRegistry::instance();
    const KoColorSpace *cs = reg->colorSpace(RGBAColorModelID.id(), depth, profile);
    if (!cs && !profile) {
        const KoColorProfile *fallback =
            (depth == Float16BitsColorDepthID.id() || depth == Float32BitsColorDepthID.id())
                ? reg->p709G10Profile()
                : reg->p709SRGBProfile();
        cs = reg->colorSpace(RGBAColorModelID.id(), depth, fallback);
    }
    return cs;
}

} // namespace

void KisGpuCanvasPresentTest::initTestCase()
{
    // Point KoJsonTrader directly at build/bin (KRITA_PLUGIN_PATH takes a single directory)
    if (!QFileInfo(QString::fromLocal8Bit(KRITA_PLUGINS_DIR_FOR_TESTS)).isDir()) {
        qputenv("KRITA_PLUGIN_PATH", QCoreApplication::applicationDirPath().toLocal8Bit());
    }

    if (!KisCudaContext::instance()->isAvailable()) {
        QSKIP("CUDA not available");
    }
    QSurfaceFormat fmt;
    fmt.setMajorVersion(4);
    fmt.setMinorVersion(5);
    fmt.setProfile(QSurfaceFormat::CompatibilityProfile);
    QSurfaceFormat::setDefaultFormat(fmt);

    KisOpenGL::RendererConfig glCfg;
    glCfg.format = fmt;
    KisOpenGL::setDefaultSurfaceConfig(glCfg);
    KisOpenGL::initialize();

    m_ctx = new QOpenGLContext();
    m_ctx->setFormat(fmt);
    if (!m_ctx->create()) {
        QSKIP("No OpenGL context");
    }
    m_surface = new QOffscreenSurface();
    m_surface->setFormat(m_ctx->format());
    m_surface->create();
    QVERIFY(m_ctx->makeCurrent(m_surface));
}

void KisGpuCanvasPresentTest::cleanupTestCase()
{
    if (m_ctx) m_ctx->doneCurrent();
    delete m_surface;
    delete m_ctx;
}

void KisGpuCanvasPresentTest::testFullPresentMatchesCpu_data()
{
    QTest::addColumn<QString>("depth");
    QTest::addColumn<bool>("monitorDiffers");
    QTest::addColumn<double>("tol0");
    QTest::addColumn<double>("tolMip");

    QTest::newRow("RGBA8 identity") << Integer8BitsColorDepthID.id() << false << 0.0 << 3.0;
    QTest::newRow("RGBA16 identity") << Integer16BitsColorDepthID.id() << false << 0.0 << 3.0;
    QTest::newRow("RGBA16F identity") << Float16BitsColorDepthID.id() << false << 0.0 << 2e-3;
    QTest::newRow("RGBA32F identity") << Float32BitsColorDepthID.id() << false << 0.0 << 1e-5;
    QTest::newRow("RGBA8 sRGB->linear709 LUT") << Integer8BitsColorDepthID.id() << true << 2.0 << 4.0;
    QTest::newRow("RGBA16 sRGB->linear709 LUT") << Integer16BitsColorDepthID.id() << true << 160.0 << 165.0;
}

void KisGpuCanvasPresentTest::testFullPresentMatchesCpu()
{
    QFETCH(QString, depth);
    QFETCH(bool, monitorDiffers);
    QFETCH(double, tol0);
    QFETCH(double, tolMip);

    const KoColorSpace *cs = csFor(depth);
    QVERIFY(cs);
    const QRect bounds(0, 0, 1000, 700); // deliberately not a multiple of the texture tile size
    KisImageSP image = new KisImage(nullptr, bounds.width(), bounds.height(), cs, "gpu-present");
    KisPaintLayerSP layer = new KisPaintLayer(image, "L1", OPACITY_OPAQUE_U8);
    fillPattern(layer->paintDevice(), bounds, 1234);
    image->addNode(layer, image->rootLayer());
    image->initialRefreshGraph();

    const KoColorProfile *monitor = monitorDiffers
        ? KoColorSpaceRegistry::instance()->p709G10Profile()
        : cs->profile();

    auto intent = KoColorConversionTransformation::IntentPerceptual;
    auto flags = KoColorConversionTransformation::HighQuality;

    KisOpenGLImageTexturesSP cpu = KisOpenGLImageTextures::createImageTextures(image, monitor, intent, flags);
    cpu->setGpuPresentAllowed(false);
    cpu->initGL(m_ctx->functions());

    KisOpenGLImageTexturesSP gpu = KisOpenGLImageTextures::createImageTextures(image, monitor, intent, flags);
    gpu->setGpuPresentAllowed(true);
    gpu->initGL(m_ctx->functions());
    QVERIFY2(gpu->isGpuPresentActive(), "GPU present path did not activate");
    QVERIFY(!cpu->isGpuPresentActive());

    KisConfig cfg(true);
    const int texSize = cfg.openGLTextureSize();
    const int levels = cfg.numMipmapLevels();

    scribbleTiles(gpu, image, texSize, levels);

    KisGpuLayerMirror mirror(cs);
    QVERIFY(mirror.ensureGpuValid(image->projection(), bounds));
    QVERIFY(gpu->presentFromGpuProjection(mirror, bounds, image->projection()->defaultPixel().data()));
    KisCudaContext::instance()->synchronizeCompute();
    glFinish();

    const Diff d = compareAll(cpu, gpu, image, texSize, levels);
    std::printf("    [%s] max |CPU - GPU|: level0 = %g, mips = %g\n", qPrintable(QTest::currentDataTag()), d.level0, d.mips);
    QVERIFY2(d.level0 <= tol0, qPrintable(QString("level0 diff %1 > %2").arg(d.level0).arg(tol0)));
    QVERIFY2(d.mips <= tolMip, qPrintable(QString("mip diff %1 > %2").arg(d.mips).arg(tolMip)));
}

void KisGpuCanvasPresentTest::testPartialDabPresentMatchesCpu_data()
{
    QTest::addColumn<QString>("depth");
    QTest::addColumn<QPointF>("center");
    QTest::newRow("RGBA8 interior") << Integer8BitsColorDepthID.id() << QPointF(480, 330);
    QTest::newRow("RGBA8 top-left edge") << Integer8BitsColorDepthID.id() << QPointF(40, 30);
    QTest::newRow("RGBA16 bottom-right edge") << Integer16BitsColorDepthID.id() << QPointF(980, 690);
}

void KisGpuCanvasPresentTest::testPartialDabPresentMatchesCpu()
{
    QFETCH(QString, depth);
    QFETCH(QPointF, center);

    const KoColorSpace *cs = csFor(depth);
    const QRect bounds(0, 0, 1000, 700);
    KisImageSP image = new KisImage(nullptr, bounds.width(), bounds.height(), cs, "gpu-present-dab");
    KisPaintLayerSP layer = new KisPaintLayer(image, "L1", OPACITY_OPAQUE_U8);
    fillPattern(layer->paintDevice(), bounds, 99);
    image->addNode(layer, image->rootLayer());
    image->initialRefreshGraph();

    auto intent = KoColorConversionTransformation::IntentPerceptual;
    auto flags = KoColorConversionTransformation::HighQuality;

    KisOpenGLImageTexturesSP cpu = KisOpenGLImageTextures::createImageTextures(image, cs->profile(), intent, flags);
    cpu->setGpuPresentAllowed(false);
    cpu->initGL(m_ctx->functions());
    KisOpenGLImageTexturesSP gpu = KisOpenGLImageTextures::createImageTextures(image, cs->profile(), intent, flags);
    gpu->initGL(m_ctx->functions());
    QVERIFY(gpu->isGpuPresentActive());

    KisConfig cfg(true);
    const int texSize = cfg.openGLTextureSize();
    const int levels = cfg.numMipmapLevels();

    // GPU stroke paints into the VRAM projection
    KisGpuLayerMirror mirror(cs);
    QVERIFY(mirror.ensureGpuValid(image->projection(), bounds));
    const double diameter = 300.0;
    QVERIFY(KisGpuStrokeDispatcher::stampCircleDabAndComposite(
        mirror, nullptr, nullptr, nullptr, center, diameter, 1.0, 0.0, 0.6, 0.9, 1.0,
        KoColor(QColor(250, 30, 90, 255), cs), bounds));
    const QRect dirty = QRectF(center.x() - diameter / 2 - 2, center.y() - diameter / 2 - 2,
                               diameter + 4, diameter + 4).toAlignedRect() & bounds;

    // Same pixels reach the CPU projection for the reference path
    QVERIFY(mirror.flushToCpu(image->projection(), dirty));
    KisCudaContext::instance()->synchronizeAll();
    cpu->recalculateCache(cpu->updateCache(dirty, image), false);

    QVERIFY(gpu->presentFromGpuProjection(mirror, dirty, image->projection()->defaultPixel().data()));
    KisCudaContext::instance()->synchronizeCompute();
    glFinish();

    const Diff d = compareAll(cpu, gpu, image, texSize, levels);
    std::printf("    [%s] dirty=%dx%d@%d,%d  max |CPU - GPU|: level0 = %g, mips = %g\n",
                qPrintable(QTest::currentDataTag()), dirty.width(), dirty.height(), dirty.x(), dirty.y(), d.level0, d.mips);
    QCOMPARE(d.level0, 0.0);
    // NVIDIA glGenerateMipmap rounds each integer mip pass in 8/16-bit fixed-point (<=3 LSB cumulative over 4 levels)
    QVERIFY(d.mips <= 3.0);
}

void KisGpuCanvasPresentTest::benchmark4000pxDirtyPresent()
{
    for (const KoColorSpace *cs : {KoColorSpaceRegistry::instance()->rgb8(), KoColorSpaceRegistry::instance()->rgb16()}) {
        const QRect bounds(0, 0, 8192, 8192);
        KisImageSP image = new KisImage(nullptr, bounds.width(), bounds.height(), cs, "gpu-present-bench");
        KisPaintLayerSP layer = new KisPaintLayer(image, "L1", OPACITY_OPAQUE_U8);
        layer->paintDevice()->fill(bounds, KoColor(QColor(40, 90, 160, 255), cs));
        image->addNode(layer, image->rootLayer());
        image->initialRefreshGraph();

        auto intent = KoColorConversionTransformation::IntentPerceptual;
        auto flags = KoColorConversionTransformation::HighQuality;

        KisOpenGLImageTexturesSP cpu = KisOpenGLImageTextures::createImageTextures(image, cs->profile(), intent, flags);
        cpu->setGpuPresentAllowed(false);
        cpu->initGL(m_ctx->functions());
        KisOpenGLImageTexturesSP gpu = KisOpenGLImageTextures::createImageTextures(image, cs->profile(), intent, flags);
        gpu->initGL(m_ctx->functions());
        QVERIFY(gpu->isGpuPresentActive());

        KisGpuLayerMirror mirror(cs);
        QVERIFY(mirror.ensureGpuValid(image->projection(), bounds));
        KisCudaContext::instance()->synchronizeAll();

        const QRect dirty(2096, 2096, 4000, 4000);
        const int iters = 5;
        std::vector<double> cpuMs, gpuMs;

        for (int i = 0; i < iters; ++i) {
            QElapsedTimer t;
            t.start();
            cpu->recalculateCache(cpu->updateCache(dirty, image), false);
            // mip regeneration happens at paint time on the CPU path; include it
            for (int r = cpu->yToRow(dirty.top()); r <= cpu->yToRow(dirty.bottom()); ++r)
                for (int c = cpu->xToCol(dirty.left()); c <= cpu->xToCol(dirty.right()); ++c)
                    cpu->getTextureTileCR(c, r)->bindToActiveTexture(false);
            glFinish();
            cpuMs.push_back(t.nsecsElapsed() / 1e6);
        }
        for (int i = 0; i < iters; ++i) {
            QElapsedTimer t;
            t.start();
            QVERIFY(gpu->presentFromGpuProjection(mirror, dirty));
            KisCudaContext::instance()->synchronizeCompute();
            glFinish();
            gpuMs.push_back(t.nsecsElapsed() / 1e6);
        }
        auto median = [](std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
        // first GPU iteration includes one-time CUDA registration of the textures
        const double gpuFirst = gpuMs.front();
        gpuMs.erase(gpuMs.begin());
        std::printf("\n=== [Display seam %s] 4000x4000 dirty rect -> GL texture tiles (incl. mipmaps) ===\n"
                    "  CPU path (readback + convert + glTexSubImage2D + glGenerateMipmap): p50 = %8.3f ms\n"
                    "  CUDA zero-copy present (surface write + GPU mip pyramid)          : p50 = %8.3f ms  (first call incl. registration: %.2f ms)\n"
                    "  Speedup: %.1fx\n\n",
                    qPrintable(cs->name()), median(cpuMs), median(gpuMs), gpuFirst, median(cpuMs) / std::max(1e-6, median(gpuMs)));
        std::fflush(stdout);
    }
}

namespace {
KisProofingConfigurationSP fograProofing(bool gamutCheck)
{
    static const KoColorProfile *fogra = nullptr;
    if (!fogra) {
        QFile f("/usr/share/color/icc/colord/FOGRA39L_coated.icc");
        if (!f.open(QIODevice::ReadOnly)) return {};
        fogra = KoColorSpaceRegistry::instance()->createColorProfile(CMYKAColorModelID.id(),
                                                                     Integer8BitsColorDepthID.id(), f.readAll());
        if (!fogra) return {};
        KoColorSpaceRegistry::instance()->addProfile(const_cast<KoColorProfile *>(fogra));
    }
    KisProofingConfigurationSP cfg(new KisProofingConfiguration);
    cfg->proofingModel = CMYKAColorModelID.id();
    cfg->proofingDepth = Integer8BitsColorDepthID.id();
    cfg->proofingProfile = fogra->name();
    cfg->conversionIntent = KoColorConversionTransformation::IntentPerceptual;
    cfg->useBlackPointCompensationFirstTransform = true;
    cfg->displayFlags = KoColorConversionTransformation::SoftProofing | KoColorConversionTransformation::BlackpointCompensation;
    if (gamutCheck) cfg->displayFlags |= KoColorConversionTransformation::GamutCheck;
    cfg->warningColor = KoColor(QColor(0, 255, 0), KoColorSpaceRegistry::instance()->rgb8());
    return cfg;
}
}

void KisGpuCanvasPresentTest::testSoftProofingMatchesCpu()
{
    for (bool gamutCheck : {false, true}) {
        KisProofingConfigurationSP cfg = fograProofing(gamutCheck);
        QVERIFY2(cfg, "FOGRA39 profile not available");
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        const QRect bounds(0, 0, 1000, 700);
        KisImageSP image = new KisImage(nullptr, bounds.width(), bounds.height(), cs, "proof");
        KisPaintLayerSP layer = new KisPaintLayer(image, "L1", OPACITY_OPAQUE_U8);
        fillPattern(layer->paintDevice(), bounds, 77);
        image->addNode(layer, image->rootLayer());
        image->initialRefreshGraph();
        auto intent = KoColorConversionTransformation::IntentPerceptual;
        auto flags = KoColorConversionTransformation::HighQuality;

        KisOpenGLImageTexturesSP cpu = KisOpenGLImageTextures::createImageTextures(image, cs->profile(), intent, flags);
        cpu->setGpuPresentAllowed(false);
        cpu->initGL(m_ctx->functions());
        cpu->setProofingConfig(cfg);
        cpu->recalculateCache(cpu->updateCache(bounds, image), false);

        KisOpenGLImageTexturesSP gpu = KisOpenGLImageTextures::createImageTextures(image, cs->profile(), intent, flags);
        gpu->setGpuPresentAllowed(true);
        gpu->initGL(m_ctx->functions());
        gpu->setProofingConfig(cfg);
        QVERIFY(gpu->isGpuPresentActive());
        KisConfig kcfg(true);
        const int texSize = kcfg.openGLTextureSize();
        const int levels = kcfg.numMipmapLevels();
        scribbleTiles(gpu, image, texSize, levels);
        QVERIFY(gpu->presentFromCpuProjection(bounds, true));
        KisCudaContext::instance()->synchronizeCompute();
        glFinish();

        const Diff d = compareAll(cpu, gpu, image, texSize, levels);
        std::printf("    soft proofing FOGRA39%s: max |CPU - GPU| level0 = %g, mips = %g\n",
                    gamutCheck ? " + gamut warning" : "", d.level0, d.mips);
        // The CPU path runs LCMS's 8-bit proofing transform, which LCMS
        // itself approximates with precalculated tables; the LUT samples the
        // exact 16-bit transform. ±6 levels covers that difference. With the
        // gamut warning, only pixels straddling the gamut edge may flip.
        if (!gamutCheck) {
            QVERIFY2(d.level0 <= 6.0, "proofing LUT too far from LCMS");
        } else {
            // count texels off by more than 6 levels (level 0)
            std::vector<double> a, b;
            const GLint fmt = internalFormatOfTile(cpu->getTextureTileCR(0, 0));
            long bad = 0, total = 0, warnCpu = 0, warnGpu = 0;
            for (int row = 0; row < numRows(cpu, image); ++row) {
                for (int col = 0; col < numCols(cpu, image); ++col) {
                    readLevel(cpu->getTextureTileCR(col, row), 0, texSize, texSize, fmt, a);
                    readLevel(gpu->getTextureTileCR(col, row), 0, texSize, texSize, fmt, b);
                    for (size_t i = 0; i + 3 < a.size(); i += 4) {
                        auto isWarn = [&](const std::vector<double> &v) {
                            const double sc = scaleFor(fmt);
                            return std::abs(v[i + 1] * sc - 255) < 3 && v[i] * sc < 3 && v[i + 2] * sc < 3;
                        };
                        warnCpu += isWarn(a);
                        warnGpu += isWarn(b);
                        double m = 0;
                        for (int k = 0; k < 3; ++k) m = std::max(m, std::abs(a[i + k] - b[i + k]) * scaleFor(fmt));
                        bad += m > 6.0;
                        ++total;
                    }
                }
            }
            std::printf("    gamut warning: %ld of %ld texels off by more than 6 levels (%.3f%%); warning-coloured cpu=%ld gpu=%ld\n",
                        bad, total, 100.0 * bad / total, warnCpu, warnGpu);
            QVERIFY2(bad * 100 < total, "gamut warning differs on more than 1% of texels");
        }
    }
}

void KisGpuCanvasPresentTest::benchmarkSoftProofingRefresh()
{
    KisProofingConfigurationSP cfg = fograProofing(false);
    QVERIFY(cfg);
    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
    const QRect bounds(0, 0, 4000, 4000);
    KisImageSP image = new KisImage(nullptr, bounds.width(), bounds.height(), cs, "proof-bench");
    KisPaintLayerSP layer = new KisPaintLayer(image, "L1", OPACITY_OPAQUE_U8);
    fillPattern(layer->paintDevice(), bounds, 5);
    image->addNode(layer, image->rootLayer());
    image->initialRefreshGraph();
    auto intent = KoColorConversionTransformation::IntentPerceptual;
    auto flags = KoColorConversionTransformation::HighQuality;

    KisOpenGLImageTexturesSP cpu = KisOpenGLImageTextures::createImageTextures(image, cs->profile(), intent, flags);
    cpu->setGpuPresentAllowed(false);
    cpu->initGL(m_ctx->functions());
    QElapsedTimer t;
    t.start();
    cpu->setProofingConfig(cfg);
    cpu->recalculateCache(cpu->updateCache(bounds, image), false);
    glFinish();
    const double cpuMs = t.nsecsElapsed() * 1e-6;

    KisOpenGLImageTexturesSP gpu = KisOpenGLImageTextures::createImageTextures(image, cs->profile(), intent, flags);
    gpu->setGpuPresentAllowed(true);
    gpu->initGL(m_ctx->functions());
    t.restart();
    gpu->setProofingConfig(cfg);
    const double lutMs = t.nsecsElapsed() * 1e-6;
    QVERIFY(gpu->presentFromCpuProjection(bounds, true));
    KisCudaContext::instance()->synchronizeCompute();
    glFinish();
    const double gpuMs = t.nsecsElapsed() * 1e-6;
    t.restart();
    QVERIFY(gpu->presentFromCpuProjection(bounds, true));       // a later full repaint
    KisCudaContext::instance()->synchronizeCompute();
    glFinish();
    const double againMs = t.nsecsElapsed() * 1e-6;
    // toggling soft proofing off and on again
    KisProofingConfigurationSP off(new KisProofingConfiguration(*cfg));
    off->displayFlags.setFlag(KoColorConversionTransformation::SoftProofing, false);
    gpu->setProofingConfig(off);
    t.restart();
    gpu->setProofingConfig(cfg);
    std::printf("    re-enable: setProofingConfig %.1f ms\n", t.nsecsElapsed() * 1e-6);
    QVERIFY(gpu->presentFromCpuProjection(bounds, true));
    KisCudaContext::instance()->synchronizeCompute();
    glFinish();
    std::printf("    re-enable soft proofing (cached LUT) + full refresh: %.1f ms\n", t.nsecsElapsed() * 1e-6);
    // ...and off again: the stock refresh (per-tile CPU conversion) vs the presenter's
    t.restart();
    gpu->setProofingConfig(off);
    gpu->recalculateCache(gpu->updateCache(bounds, image), false);
    glFinish();
    std::printf("    disable soft proofing, stock full refresh: %.1f ms\n", t.nsecsElapsed() * 1e-6);
    gpu->setProofingConfig(cfg);
    t.restart();
    gpu->setProofingConfig(off);
    QVERIFY(gpu->presentFromCpuProjection(bounds, true));
    KisCudaContext::instance()->synchronizeCompute();
    glFinish();
    std::printf("    disable soft proofing, presenter full refresh: %.1f ms\n", t.nsecsElapsed() * 1e-6);
    std::printf("    4000x4000 soft proofing on (full refresh): cpu=%.1f ms  gpu=%.1f ms (LUT build %.1f ms)  repaint=%.1f ms\n",
                cpuMs, gpuMs, lutMs, againMs);
}

KISTEST_MAIN(KisGpuCanvasPresentTest)
#include "KisGpuCanvasPresentTest.moc"
