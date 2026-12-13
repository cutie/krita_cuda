/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <QtTest>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions>

#include <KoColor.h>
#include <KoColorSpaceRegistry.h>
#include <kis_paint_device.h>

#include "KisCudaContext.h"
#include "KisCudaKernels.h"
#include "KisGpuTileCache.h"

class KisGpuTileCacheTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void testContextAndNvLink();
    void testTileCoherencyRoundTripU8AndU16();
    void testZeroCopyOpenGLTextureInterop();
    void testSlabPoolReclamation();
};

void KisGpuTileCacheTest::testContextAndNvLink()
{
    KisCudaContext *ctx = KisCudaContext::instance();
    QVERIFY(ctx->isAvailable());
    QVERIFY(ctx->deviceCount() >= 1);
    if (ctx->deviceCount() >= 2) {
        QVERIFY(ctx->hasNvLinkPeerAccess());
        QVERIFY(ctx->totalPooledVramBytes() > 80ull * 1024 * 1024 * 1024);
    }
}

void KisGpuTileCacheTest::testTileCoherencyRoundTripU8AndU16()
{
    for (const KoColorSpace *cs : {KoColorSpaceRegistry::instance()->rgb8(),
                                   KoColorSpaceRegistry::instance()->rgb16()}) {
        KisPaintDeviceSP dev = new KisPaintDevice(cs);
        const QRect bounds(0, 0, 1024, 1024);
        KoColor baseCol(QColor(30, 110, 200, 220), cs);
        dev->fill(0, 0, bounds.width(), bounds.height(), baseCol.data());

        KisGpuLayerMirror mirror(cs);
        QVERIFY(mirror.isSupported());
        QVERIFY(mirror.ensureGpuValid(dev, bounds));
        QCOMPARE(mirror.residentTileCount(), 16); // 4x4 of 256x256 macro-tiles
        QCOMPARE(mirror.tileState(1, 1), KisGpuTileState::Synced);

        // Stamp a 500px dab at (512, 512) purely on GPU
        KoColor dabCol(QColor(250, 60, 40, 255), cs);
        QVERIFY(KisGpuStrokeDispatcher::stampCircleDabAndComposite(
            mirror, nullptr, nullptr, nullptr,
            QPointF(512.0, 512.0), 500.0, 1.0, 0.0, 0.8, 1.0, 1.0,
            dabCol, bounds));
        KisCudaContext::instance()->synchronizeCompute();

        QCOMPARE(mirror.tileState(2, 2), KisGpuTileState::GpuValid);

        // Flush dirty GPU macro-tiles back to KisPaintDevice
        QVERIFY(mirror.flushToCpu(dev, bounds));
        QCOMPARE(mirror.tileState(2, 2), KisGpuTileState::Synced);

        // Verify center pixel was painted to dabCol and corner pixel stayed baseCol
        KoColor centerRead(cs);
        dev->pixel(512, 512, &centerRead);
        QColor cq = centerRead.toQColor();
        QVERIFY(std::abs(cq.red() - 250) <= 2);
        QVERIFY(std::abs(cq.green() - 60) <= 2);
        QVERIFY(std::abs(cq.blue() - 40) <= 2);
        QVERIFY(cq.alpha() >= 253);

        KoColor cornerRead(cs);
        dev->pixel(10, 10, &cornerRead);
        QColor bq = cornerRead.toQColor();
        QVERIFY(std::abs(bq.red() - 30) <= 1);
        QVERIFY(std::abs(bq.green() - 110) <= 1);
        QVERIFY(std::abs(bq.blue() - 200) <= 1);
    }
}

void KisGpuTileCacheTest::testZeroCopyOpenGLTextureInterop()
{
    QSurfaceFormat fmt;
    fmt.setMajorVersion(4);
    fmt.setMinorVersion(5);
    QOpenGLContext glCtx;
    glCtx.setFormat(fmt);
    if (!glCtx.create()) {
        QSKIP("No OpenGL context available on current QPA platform");
    }
    QOffscreenSurface surface;
    surface.setFormat(glCtx.format());
    surface.create();
    QVERIFY(glCtx.makeCurrent(&surface));

    QOpenGLFunctions *f = glCtx.functions();
    GLuint tex = 0;
    f->glGenTextures(1, &tex);
    f->glBindTexture(GL_TEXTURE_2D, tex);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    f->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    f->glBindTexture(GL_TEXTURE_2D, 0);
    f->glFinish();

    KisCudaGLTextureInterop interop;
    if (!interop.registerGLTexture2D(tex, true)) {
        f->glDeleteTextures(1, &tex);
        QSKIP("OpenGL context is not backed by NVIDIA hardware driver (e.g. offscreen software mesa)");
    }

    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
    KisGpuLayerMirror proj(cs);
    const uint8_t bgraPixel[4] = {42, 128, 240, 255}; // B=42, G=128, R=240, A=255
    QVERIFY(proj.ensureAllocated(QRect(0, 0, 256, 256), bgraPixel));

    cudaStream_t st = KisCudaContext::instance()->computeStream();
    cudaSurfaceObject_t surf = interop.mapSurface(st);
    QVERIFY(surf != 0);
    KisCuda::launchBlitMacroTileBgra8ToGLSurfaceRgba8(
        proj.tileDevicePtr(0, 0), surf, 0, 0, 256, 256, st);
    interop.unmapSurface(st);
    cudaStreamSynchronize(st);

    // Read back texture via OpenGL to prove CUDA wrote directly into GL VRAM
    QVector<uint8_t> readback(256 * 256 * 4, 0);
    f->glBindTexture(GL_TEXTURE_2D, tex);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, readback.data());
    f->glBindTexture(GL_TEXTURE_2D, 0);

    QCOMPARE(readback[0], uint8_t(240)); // R
    QCOMPARE(readback[1], uint8_t(128)); // G
    QCOMPARE(readback[2], uint8_t(42));  // B
    QCOMPARE(readback[3], uint8_t(255)); // A

    interop.unregister();
    f->glDeleteTextures(1, &tex);
}

void KisGpuTileCacheTest::testSlabPoolReclamation()
{
    KisGpuSlabPool *pool = KisGpuSlabPool::instance();
    pool->trimUnusedSlabs();
    const size_t baseAlloc = pool->allocatedBytes();
    const size_t baseUsed = pool->usedBytes();

    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
    {
        // Allocate ~192 MiB across 3+ slabs (64 MiB each; 256x256x4 = 256 KiB per tile -> 256 tiles/slab)
        KisGpuLayerMirror bigMirror(cs);
        QVERIFY(bigMirror.ensureAllocated(QRect(0, 0, 8192, 6144))); // 32x24 = 768 tiles = 192 MiB
        QVERIFY(pool->usedBytes() >= baseUsed + 192ull * 1024 * 1024);
        QVERIFY(pool->allocatedBytes() >= baseAlloc + 192ull * 1024 * 1024);

        // releaseCleanTiles() frees all Synced tiles and automatically reclaims excess empty slabs
        // (keeping at most 1 warm 64 MiB slab)
        const size_t freed = bigMirror.releaseCleanTiles();
        QCOMPARE(freed, 192ull * 1024 * 1024);
        QCOMPARE(bigMirror.residentTileCount(), 0);
        QCOMPARE(pool->usedBytes(), baseUsed);
        QVERIFY(pool->allocatedBytes() <= baseAlloc + 64ull * 1024 * 1024);
    }

    // Explicit trim releases even the warm slab
    pool->trimUnusedSlabs();
    QCOMPARE(pool->usedBytes(), baseUsed);
    QCOMPARE(pool->allocatedBytes(), baseAlloc);
}

QTEST_MAIN(KisGpuTileCacheTest)
#include "KisGpuTileCacheTest.moc"
