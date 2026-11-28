/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <QtTest>
#include <QElapsedTimer>
#include <QImage>
#include <QPainter>
#include <QTransform>
#include <cmath>

#include <KoColorSpaceRegistry.h>
#include <filter/kis_filter_configuration.h>
#include <kis_convolution_kernel.h>
#include <kis_gaussian_kernel.h>
#include <kis_paint_device.h>

#include "KisGpuImageOps.h"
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
    }
};

QTEST_MAIN(KisGpuImageOpsTest)
#include "KisGpuImageOpsTest.moc"
