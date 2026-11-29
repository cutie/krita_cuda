/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <QtTest>
#include <kistest.h>
#include <QElapsedTimer>
#include <QImage>
#include <QPainter>
#include <QTransform>
#include <cmath>

#include <KoColorSpaceRegistry.h>
#include <KoCompositeOpRegistry.h>
#include <filter/kis_filter_configuration.h>
#include <kis_convolution_kernel.h>
#include <kis_gaussian_kernel.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_paint_device.h>
#include <kis_paint_layer.h>

#include "KisGpuImageOps.h"
#include "KisGpuStrokeSession.h"
#include "KisCudaContext.h"

class KisGpuImageOpsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testProjectiveTransformAccuracyAndSpeed()
    {
        QVERIFY(KisCudaContext::instance()->isAvailable());

        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        KisPaintDeviceSP src = new KisPaintDevice(cs);
        KisPaintDeviceSP dst = new KisPaintDevice(cs);

        // Paint a colorful geometric pattern on 512x512
        QImage img(512, 512, QImage::Format_ARGB32);
        img.fill(Qt::transparent);
        {
            QPainter p(&img);
            p.setRenderHint(QPainter::Antialiasing, true);
            p.fillRect(64, 64, 384, 384, QColor(40, 120, 220, 255));
            p.fillRect(160, 160, 192, 192, QColor(240, 180, 30, 200));
            p.setPen(QPen(QColor(255, 40, 80, 255), 8));
            p.drawEllipse(128, 128, 256, 256);
        }
        src->convertFromQImage(img, nullptr);

        // 1. Identity transform should reproduce exact pixels
        QTransform identity;
        QVERIFY(KisGpuImageOps::transformDeviceProjective(src, dst, identity, QRect(0, 0, 512, 512), false));

        QImage dstImg = dst->convertToQImage(nullptr, 0, 0, 512, 512);
        int maxDiff = 0;
        for (int y = 0; y < 512; ++y) {
            const QRgb *s = reinterpret_cast<const QRgb *>(img.constScanLine(y));
            const QRgb *d = reinterpret_cast<const QRgb *>(dstImg.constScanLine(y));
            for (int x = 0; x < 512; ++x) {
                maxDiff = qMax(maxDiff, std::abs(qRed(s[x]) - qRed(d[x])));
                maxDiff = qMax(maxDiff, std::abs(qGreen(s[x]) - qGreen(d[x])));
                maxDiff = qMax(maxDiff, std::abs(qBlue(s[x]) - qBlue(d[x])));
                maxDiff = qMax(maxDiff, std::abs(qAlpha(s[x]) - qAlpha(d[x])));
            }
        }
        QVERIFY2(maxDiff <= 1, qPrintable(QString("Identity transform maxDiff=%1").arg(maxDiff)));

        // 2. Rotation + Scale + Translation
        QTransform rotScale;
        rotScale.translate(256, 256);
        rotScale.rotate(23.5);
        rotScale.scale(1.15, 0.9);
        rotScale.translate(-256, -256);
        QVERIFY(KisGpuImageOps::transformDeviceProjective(src, dst, rotScale, QRect(0, 0, 512, 512), false));
        QVERIFY(!dst->exactBounds().isEmpty());

        // 3. 5000x5000 interactive transform benchmark (first call uploads, subsequent calls reuse VRAM cache!)
        KisPaintDeviceSP bigSrc = new KisPaintDevice(cs);
        KisPaintDeviceSP bigDst = new KisPaintDevice(cs);
        const QRect bigRect(0, 0, 5000, 5000);
        {
            QVector<quint8> row(5000 * 4);
            for (int x = 0; x < 5000; ++x) {
                row[x * 4 + 0] = quint8(x & 255);
                row[x * 4 + 1] = quint8((x >> 3) & 255);
                row[x * 4 + 2] = 180;
                row[x * 4 + 3] = 255;
            }
            for (int y = 0; y < 5000; y += 50) {
                bigSrc->writeBytes(row.constData(), 0, y, 5000, 1);
            }
            bigSrc->fill(0, 0, 5000, 5000, KoColor(QColor(80, 140, 200, 255), cs).data());
        }

        QElapsedTimer t;
        t.start();
        QVERIFY(KisGpuImageOps::transformDeviceProjective(bigSrc, bigDst, rotScale, bigRect, false));
        const double firstMs = t.nsecsElapsed() * 1e-6;

        // Interactive drag frames (same srcDevice, changing angle)
        double sumMs = 0.0;
        const int iters = 5;
        for (int i = 0; i < iters; ++i) {
            QTransform drag;
            drag.translate(2500, 2500);
            drag.rotate(10.0 + i * 3.0);
            drag.scale(1.05, 1.05);
            drag.translate(-2500, -2500);
            t.restart();
            QVERIFY(KisGpuImageOps::transformDeviceProjective(bigSrc, bigDst, drag, bigRect, false));
            sumMs += t.nsecsElapsed() * 1e-6;
        }
        qInfo() << "[GPU Transform 5000x5000]"
                << "firstCall(incl upload)=" << firstMs << "ms"
                << "cachedInteractiveAvg=" << (sumMs / iters) << "ms";
    }

    void testGaussianBlurAccuracyAndSpeed()
    {
        QVERIFY(KisCudaContext::instance()->isAvailable());

        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        KisPaintDeviceSP gpuDev = new KisPaintDevice(cs);
        KisPaintDeviceSP refDev = new KisPaintDevice(cs);

        // 512x512 test image with sharp edges + alpha
        QImage img(512, 512, QImage::Format_ARGB32);
        img.fill(QColor(20, 40, 60, 255));
        {
            QPainter p(&img);
            p.fillRect(128, 128, 256, 256, QColor(240, 120, 40, 255));
            p.fillRect(200, 200, 112, 112, QColor(30, 220, 180, 255));
        }
        gpuDev->convertFromQImage(img, nullptr);
        refDev->convertFromQImage(img, nullptr);

        // Run GPU blur directly
        QVERIFY(KisGpuImageOps::applyGaussianBlur(gpuDev, QRect(0, 0, 512, 512), 10.0, 10.0, QBitArray()));

        // Run via KisGaussianKernel::applyGaussian (hits KisGpuMergeHook!)
        KisGaussianKernel::applyGaussian(refDev, QRect(0, 0, 512, 512), 10.0, 10.0, QBitArray(), nullptr, false);

        QImage gpuImg = gpuDev->convertToQImage(nullptr, 0, 0, 512, 512);
        QImage refImg = refDev->convertToQImage(nullptr, 0, 0, 512, 512);

        // Verify hooked KisGaussianKernel::applyGaussian matches direct GPU call identically
        int maxHookDiff = 0;
        for (int y = 0; y < 512; ++y) {
            const QRgb *g = reinterpret_cast<const QRgb *>(gpuImg.constScanLine(y));
            const QRgb *r = reinterpret_cast<const QRgb *>(refImg.constScanLine(y));
            for (int x = 0; x < 512; ++x) {
                maxHookDiff = qMax(maxHookDiff, std::abs(qRed(g[x]) - qRed(r[x])));
                maxHookDiff = qMax(maxHookDiff, std::abs(qGreen(g[x]) - qGreen(r[x])));
                maxHookDiff = qMax(maxHookDiff, std::abs(qBlue(g[x]) - qBlue(r[x])));
                maxHookDiff = qMax(maxHookDiff, std::abs(qAlpha(g[x]) - qAlpha(r[x])));
            }
        }
        QCOMPARE(maxHookDiff, 0);

        // Verify blur actually smoothed the sharp step at x=128 (pixel at 128 should be ~midpoint between 20 and 240)
        const QRgb edgePx = gpuImg.pixel(128, 256);
        QVERIFY2(qRed(edgePx) > 80 && qRed(edgePx) < 180,
                 qPrintable(QString("Expected blurred edge red ~130, got %1").arg(qRed(edgePx))));

        // Benchmark 5000x5000 Gaussian blur (radius 30 px — huge kernel!)
        KisPaintDeviceSP bigDev = new KisPaintDevice(cs);
        bigDev->fill(0, 0, 5000, 5000, KoColor(QColor(120, 180, 220, 255), cs).data());
        bigDev->fill(1000, 1000, 3000, 3000, KoColor(QColor(250, 60, 40, 255), cs).data());

        QElapsedTimer t;
        t.start();
        QVERIFY(KisGpuImageOps::applyGaussianBlur(bigDev, QRect(0, 0, 5000, 5000), 30.0, 30.0, QBitArray()));
        const double blurMs = t.nsecsElapsed() * 1e-6;
        qInfo() << "[GPU Gaussian Blur 5000x5000 radius=30px]" << blurMs << "ms";
    }

    void testAlpha8BlurAndColorFilters()
    {
        QVERIFY(KisCudaContext::instance()->isAvailable());

        // 1. Alpha8 mask blur (Selection Feather / Drop Shadow / Transparency Mask)
        const KoColorSpace *alphaCs = KoColorSpaceRegistry::instance()->alpha8();
        KisPaintDeviceSP mask = new KisPaintDevice(alphaCs);
        const quint8 opaque = 255;
        const quint8 zero = 0;
        mask->fill(0, 0, 512, 512, &zero);
        mask->fill(128, 128, 256, 256, &opaque);
        QVERIFY(KisGpuImageOps::applyGaussianBlur(mask, QRect(0, 0, 512, 512), 10.0, 10.0, QBitArray()));
        quint8 edgeVal = 0;
        mask->readBytes(&edgeVal, 128, 256, 1, 1);
        QVERIFY2(edgeVal > 80 && edgeVal < 180, qPrintable(QString("Alpha8 edgeVal=%1").arg(edgeVal)));

        // 2. Color filters: Invert, Desaturate, HSV/HSL on 512x512 accuracy + 5000x5000 speed
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        KisPaintDeviceSP dev = new KisPaintDevice(cs);
        dev->fill(0, 0, 512, 512, KoColor(QColor(200, 100, 50, 255), cs).data());

        // Invert
        QVERIFY(KisGpuImageOps::applyColorFilter(dev, QRect(0, 0, 512, 512), QStringLiteral("invert"), nullptr));
        QColor invC;
        dev->pixel(256, 256, &invC);
        QCOMPARE(invC.red(), 55);
        QCOMPARE(invC.green(), 155);
        QCOMPARE(invC.blue(), 205);

        // Desaturate (BT.601, type=2)
        KisFilterConfigurationSP desatCfg = new KisFilterConfiguration(QStringLiteral("desaturate"), 1, nullptr);
        desatCfg->setProperty("type", 2);
        QVERIFY(KisGpuImageOps::applyColorFilter(dev, QRect(0, 0, 512, 512), QStringLiteral("desaturate"), desatCfg));
        QColor grayC;
        dev->pixel(256, 256, &grayC);
        QCOMPARE(grayC.red(), grayC.green());
        QCOMPARE(grayC.green(), grayC.blue());

        // Benchmark 5000x5000 HSV Adjustment
        KisPaintDeviceSP bigDev = new KisPaintDevice(cs);
        bigDev->fill(0, 0, 5000, 5000, KoColor(QColor(200, 120, 60, 255), cs).data());
        KisFilterConfigurationSP hsvCfg = new KisFilterConfiguration(QStringLiteral("hsvadjustment"), 1, nullptr);
        hsvCfg->setProperty("type", 1); // HSL
        hsvCfg->setProperty("h", 45);
        hsvCfg->setProperty("s", 25);
        hsvCfg->setProperty("v", -10);
        hsvCfg->setProperty("colorize", false);
        hsvCfg->setProperty("compatibilityMode", false);

        QElapsedTimer t;
        t.start();
        QVERIFY(KisGpuImageOps::applyColorFilter(bigDev, QRect(0, 0, 5000, 5000), QStringLiteral("hsvadjustment"), hsvCfg));
        const double hsvMs = t.nsecsElapsed() * 1e-6;
        qInfo() << "[GPU HSL Adjustment 5000x5000]" << hsvMs << "ms";

        // Benchmark 5000x5000 Color Balance
        KisFilterConfigurationSP cbCfg = new KisFilterConfiguration(QStringLiteral("colorbalance"), 1, nullptr);
        cbCfg->setProperty("cyan_red_midtones", 35);
        cbCfg->setProperty("yellow_blue_shadows", -25);
        cbCfg->setProperty("preserve_luminosity", true);
        t.restart();
        QVERIFY(KisGpuImageOps::applyColorFilter(bigDev, QRect(0, 0, 5000, 5000), QStringLiteral("colorbalance"), cbCfg));
        qInfo() << "[GPU Color Balance 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        // Benchmark 5000x5000 Motion Blur (length=60px, angle=35 deg)
        t.restart();
        QVERIFY(KisGpuImageOps::applyMotionBlur(bigDev, QRect(0, 0, 5000, 5000), 35.0, 60.0, QBitArray()));
        qInfo() << "[GPU Motion Blur 5000x5000 len=60px]" << (t.nsecsElapsed() * 1e-6) << "ms";

        // Benchmark 5000x5000 Color Adjustment Curves (perchannel LUT)
        KisFilterConfigurationSP curveCfg = new KisFilterConfiguration(QStringLiteral("perchannel"), 1, nullptr);
        curveCfg->setProperty("nTransfers", 8);
        curveCfg->setProperty("curve0", QStringLiteral("0,0;0.3,0.45;0.7,0.85;1,1;"));
        t.restart();
        QVERIFY(KisGpuImageOps::applyColorFilter(bigDev, QRect(0, 0, 5000, 5000), QStringLiteral("perchannel"), curveCfg));
        qInfo() << "[GPU Curves LUT 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        // Benchmark 5000x5000 MLS Warp Transform (9-point Rigid Warp)
        KisPaintDeviceSP warpDst = new KisPaintDevice(cs);
        QVector<QPointF> origPts, dstPts;
        for (int gy = 0; gy < 3; ++gy) {
            for (int gx = 0; gx < 3; ++gx) {
                const QPointF p(gx * 2500.0, gy * 2500.0);
                origPts.append(p);
                dstPts.append(p + QPointF((gx == 1 && gy == 1) ? 180.0 : 0.0, (gx == 1 && gy == 1) ? -120.0 : 0.0));
            }
        }
        t.restart();
        QVERIFY(KisGpuImageOps::transformDeviceWarp(bigDev, warpDst, 1, origPts, dstPts, 1.0, QRect(0, 0, 5000, 5000)));
        const double warpFirstMs = t.nsecsElapsed() * 1e-6;
        t.restart();
        QVERIFY(KisGpuImageOps::transformDeviceWarp(bigDev, warpDst, 1, origPts, dstPts, 1.0, QRect(0, 0, 5000, 5000)));
        qInfo() << "[GPU MLS Warp 5000x5000]" << "first=" << warpFirstMs << "ms cachedInteractive=" << (t.nsecsElapsed() * 1e-6) << "ms";

        // Benchmark 5000x5000 3x3 Sharpen Convolution
        Eigen::Matrix<qreal, Eigen::Dynamic, Eigen::Dynamic> sharpenMat(3, 3);
        sharpenMat << 0, -1, 0,
                     -1,  5, -1,
                      0, -1, 0;
        KisConvolutionKernelSP sharpK = KisConvolutionKernel::fromMatrix(sharpenMat, 0.0, 1.0);
        t.restart();
        QVERIFY(KisGpuImageOps::applyConvolution2D(bigDev, bigDev, QPoint(0, 0), QPoint(0, 0), QSize(5000, 5000), sharpK.data(), QBitArray()));
        qInfo() << "[GPU 2D Conv Sharpen 3x3 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        // Benchmark 5000x5000 Pixelize (16x16)
        t.restart();
        QVERIFY(KisGpuImageOps::applyPixelize(bigDev, QRect(0, 0, 5000, 5000), 16, 16));
        qInfo() << "[GPU Pixelize 16x16 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        // Benchmark 5000x5000 Color to Alpha + Posterize + Levels Lightness
        KisFilterConfigurationSP c2aCfg = new KisFilterConfiguration(QStringLiteral("colortoalpha"), 1, nullptr);
        c2aCfg->setProperty("targetcolor", QVariant::fromValue(KoColor(Qt::white, cs)));
        c2aCfg->setProperty("threshold", 100);
        t.restart();
        QVERIFY(KisGpuImageOps::applyColorFilter(bigDev, QRect(0, 0, 5000, 5000), QStringLiteral("colortoalpha"), c2aCfg));
        qInfo() << "[GPU Color to Alpha 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        KisFilterConfigurationSP postCfg = new KisFilterConfiguration(QStringLiteral("posterize"), 1, nullptr);
        postCfg->setProperty("steps", 8);
        t.restart();
        QVERIFY(KisGpuImageOps::applyColorFilter(bigDev, QRect(0, 0, 5000, 5000), QStringLiteral("posterize"), postCfg));
        qInfo() << "[GPU Posterize 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        KisFilterConfigurationSP lvlCfg = new KisFilterConfiguration(QStringLiteral("levels"), 2, nullptr);
        lvlCfg->setProperty("mode", QStringLiteral("lightness"));
        lvlCfg->setProperty("lightness", QStringLiteral("0.1;0.9;1.2;0.0;1.0"));
        t.restart();
        QVERIFY(KisGpuImageOps::applyColorFilter(bigDev, QRect(0, 0, 5000, 5000), QStringLiteral("levels"), lvlCfg));
        qInfo() << "[GPU Levels Lightness 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        // Benchmark 5000x5000 Gradient Fill (Radial, Copy)
        std::vector<float> gradLut(1024 * 4);
        for (int i = 0; i < 1024; ++i) {
            const float f = float(i) / 1023.0f;
            gradLut[size_t(i) * 4 + 0] = f;
            gradLut[size_t(i) * 4 + 1] = 1.0f - f;
            gradLut[size_t(i) * 4 + 2] = 0.5f;
            gradLut[size_t(i) * 4 + 3] = 1.0f;
        }
        t.restart();
        QVERIFY(KisGpuImageOps::applyGradientFill(bigDev, QRect(0, 0, 5000, 5000),
                                                  QPointF(2500, 2500), QPointF(5000, 2500),
                                                  2, 0, false, true, 1.0f, gradLut.data()));
        qInfo() << "[GPU Gradient Fill 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        // Benchmark 5000x5000 Random Noise, Wave, and Oil Paint
        t.restart();
        QVERIFY(KisGpuImageOps::applyRandomNoise(bigDev, QRect(0, 0, 5000, 5000), 50, 80, false, 11, 22, 33, 44));
        qInfo() << "[GPU Random Noise 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        t.restart();
        QVERIFY(KisGpuImageOps::applyWave(bigDev, QRect(0, 0, 5000, 5000), 50, 25, 12, 0, 50, 25, 12, 1));
        qInfo() << "[GPU Wave 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        t.restart();
        QVERIFY(KisGpuImageOps::applyOilPaint(bigDev, QRect(0, 0, 5000, 5000), 5, 30));
        qInfo() << "[GPU Oil Paint r=5 smooth=30 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        // Benchmark 5000x5000 GPU Histogram (Native RGBA + Generic CIE Lab)
        uint32_t hBins[4 * 256];
        uint32_t hOutL[4], hOutR[4];
        int32_t hCount = 0;
        t.restart();
        QVERIFY(KisGpuImageOps::computeHistogram(bigDev, QRect(0, 0, 5000, 5000), 0, false, 0.0f, 1.0f,
                                                 hBins, hOutL, hOutR, &hCount));
        QCOMPARE(hCount, 5000 * 5000);
        qInfo() << "[GPU Histogram RGBA 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        t.restart();
        QVERIFY(KisGpuImageOps::computeHistogram(bigDev, QRect(0, 0, 5000, 5000), 2, true, 0.0f, 1.0f,
                                                 hBins, hOutL, hOutR, &hCount));
        QVERIFY(hCount > 24000000 && hCount <= 5000 * 5000);
        qInfo() << "[GPU Histogram CIE Lab 5000x5000]" << (t.nsecsElapsed() * 1e-6) << "ms";

        // Benchmark 5000x5000 GPU Flood Fill (open canvas with border frame)
        KisPaintDeviceSP ffDev = new KisPaintDevice(cs);
        ffDev->fill(0, 0, 5000, 5000, KoColor(QColor(255, 255, 255, 255), cs).data());
        ffDev->fill(1000, 1000, 3000, 30, KoColor(QColor(0, 0, 0, 255), cs).data());
        ffDev->fill(1000, 3970, 3000, 30, KoColor(QColor(0, 0, 0, 255), cs).data());
        ffDev->fill(1000, 1000, 30, 3000, KoColor(QColor(0, 0, 0, 255), cs).data());
        ffDev->fill(3970, 1000, 30, 3000, KoColor(QColor(0, 0, 0, 255), cs).data());
        const float ffRef[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        const float ffFill[4] = { 0.2f, 0.6f, 0.9f, 1.0f };
        QRect ffExt;
        t.restart();
        QVERIFY(KisGpuImageOps::floodFill(ffDev, nullptr, ffDev, QPoint(2500, 2500),
                                          QRect(0, 0, 5000, 5000), 15, 0, false,
                                          ffRef, ffFill, 1.0f, false, &ffExt, 0x0F,
                                          KoColor(QColor(255, 255, 255, 255), cs).data()));
        QCOMPARE(ffExt, QRect(1030, 1030, 2940, 2940));
        QColor ffInside, ffOutside;
        ffDev->pixel(2500, 2500, &ffInside);
        ffDev->pixel(500, 500, &ffOutside);
        QVERIFY(qAbs(ffInside.red() - 51) <= 1 && qAbs(ffInside.blue() - 230) <= 1);
        QCOMPARE(ffOutside.red(), 255);
        qInfo() << "[GPU Flood Fill 5000x5000 direct composite]" << (t.nsecsElapsed() * 1e-6) << "ms";
    }

    void testGeneralLayerStackGpuMerge()
    {
        QVERIFY(KisCudaContext::instance()->isAvailable());
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();

        // 1. Pixel-equivalence check on 512x512 4-layer stack (Normal + Multiply + Screen + Opacity)
        auto buildImage = [&](int w, int h) -> KisImageSP {
            KisImageSP img = new KisImage(nullptr, w, h, cs, "stack_test");
            KisPaintLayerSP l0 = new KisPaintLayer(img, "bg", OPACITY_OPAQUE_U8);
            l0->paintDevice()->fill(0, 0, w, h, KoColor(QColor(220, 200, 180, 255), cs).data());
            KisPaintLayerSP l1 = new KisPaintLayer(img, "mid", 180);
            l1->setCompositeOpId(COMPOSITE_MULT);
            l1->paintDevice()->fill(w / 6, h / 6, w / 2, h / 2, KoColor(QColor(100, 160, 240, 255), cs).data());
            KisPaintLayerSP l2 = new KisPaintLayer(img, "top", 140);
            l2->setCompositeOpId(COMPOSITE_SCREEN);
            l2->paintDevice()->fill(w / 3, h / 3, w / 2, h / 2, KoColor(QColor(240, 90, 60, 255), cs).data());
            img->addNode(l0, img->rootLayer());
            img->addNode(l1, img->rootLayer());
            img->addNode(l2, img->rootLayer());
            return img;
        };

        KisGpuStrokeSession::setForceDisabledForTesting(true);
        KisImageSP cpuImg = buildImage(1024, 1024);
        cpuImg->refreshGraphAsync();
        cpuImg->waitForDone();
        QImage cpuRes = cpuImg->convertToQImage(0, 0, 1024, 1024, nullptr);

        KisGpuStrokeSession::setForceDisabledForTesting(false);
        KisImageSP gpuImg = buildImage(1024, 1024);
        gpuImg->refreshGraphAsync();
        gpuImg->waitForDone();
        QImage gpuRes = gpuImg->convertToQImage(0, 0, 1024, 1024, nullptr);

        int maxDiff = 0;
        for (int y = 0; y < 1024; ++y) {
            const QRgb *c = reinterpret_cast<const QRgb *>(cpuRes.constScanLine(y));
            const QRgb *g = reinterpret_cast<const QRgb *>(gpuRes.constScanLine(y));
            for (int x = 0; x < 1024; ++x) {
                maxDiff = qMax(maxDiff, std::abs(qRed(c[x]) - qRed(g[x])));
                maxDiff = qMax(maxDiff, std::abs(qGreen(c[x]) - qGreen(g[x])));
                maxDiff = qMax(maxDiff, std::abs(qBlue(c[x]) - qBlue(g[x])));
                maxDiff = qMax(maxDiff, std::abs(qAlpha(c[x]) - qAlpha(g[x])));
            }
        }
        QVERIFY2(maxDiff <= 1, qPrintable(QString("General GPU stack merge maxDiff=%1").arg(maxDiff)));

        // 2. Benchmark 5000x5000 3-layer hot-VRAM opacity toggle recomposite
        KisImageSP bigImg = buildImage(5000, 5000);
        bigImg->refreshGraphAsync(); // warms VRAM mirrors
        bigImg->waitForDone();

        KisNodeSP topLayer = bigImg->rootLayer()->lastChild();
        QElapsedTimer t;
        double sumMs = 0.0;
        for (int i = 0; i < 5; ++i) {
            topLayer->setOpacity(quint8(100 + i * 30));
            t.restart();
            bigImg->requestProjectionUpdate(topLayer.data(), QVector<QRect>{QRect(0, 0, 5000, 5000)}, KisProjectionUpdateFlag::None);
            sumMs += t.nsecsElapsed() * 1e-6;
        }
        bigImg->waitForDone();
        qInfo() << "[GPU Stack Merge 5000x5000 3-layer opacity drag avg]" << (sumMs / 5.0) << "ms";
    }
};

KISTEST_MAIN(KisGpuImageOpsTest)
#include "KisGpuImageOpsTest.moc"
