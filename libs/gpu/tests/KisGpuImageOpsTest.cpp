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
#include <KisGpuMergeHook.h>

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

        // 4. In-place heavy thumbnail downscale (4096x4096 -> 256x256): hits fast sparse CPU path
        // without allocating a 256 MiB float4 cudaArray or blocking s_opsMutex.
        KisPaintDeviceSP thumbDev = new KisPaintDevice(cs);
        thumbDev->fill(0, 0, 4096, 4096, KoColor(QColor(40, 120, 220, 255), cs).data());
        thumbDev->fill(2048, 0, 2048, 4096, KoColor(QColor(220, 60, 80, 255), cs).data());
        QTransform downscale = QTransform::fromScale(256.0 / 4096.0, 256.0 / 4096.0);
        t.restart();
        QVERIFY(KisGpuImageOps::transformDeviceProjective(thumbDev, thumbDev, downscale, QRect(), false));
        const double thumbMs = t.nsecsElapsed() * 1e-6;
        qInfo() << "[Fast Thumbnail Downscale 4096x4096 -> 256x256]" << thumbMs << "ms";
        QVERIFY(thumbMs < 50.0);
        QColor leftPx, rightPx;
        thumbDev->pixel(32, 128, &leftPx);
        thumbDev->pixel(220, 128, &rightPx);
        QVERIFY(std::abs(leftPx.red() - 40) <= 2 && std::abs(leftPx.blue() - 220) <= 2);
        QVERIFY(std::abs(rightPx.red() - 220) <= 2 && std::abs(rightPx.blue() - 80) <= 2);

        // 5. In-place one-shot GPU raw transform (512x512 rotate/scale without cudaArray)
        KisPaintDeviceSP inPlace = new KisPaintDevice(cs);
        inPlace->convertFromQImage(img, nullptr);
        QVERIFY(KisGpuImageOps::transformDeviceProjective(inPlace, inPlace, rotScale, QRect(0, 0, 512, 512), false));
        QImage inPlaceOut = inPlace->convertToQImage(nullptr, 0, 0, 512, 512);
        QImage cachedOut = dst->convertToQImage(nullptr, 0, 0, 512, 512);
        int maxRawDiff = 0;
        for (int y = 0; y < 512; ++y) {
            for (int x = 0; x < 512; ++x) {
                const QRgb a = inPlaceOut.pixel(x, y);
                const QRgb b = cachedOut.pixel(x, y);
                maxRawDiff = std::max({maxRawDiff,
                                       std::abs(qRed(a) - qRed(b)),
                                       std::abs(qGreen(a) - qGreen(b)),
                                       std::abs(qBlue(a) - qBlue(b)),
                                       std::abs(qAlpha(a) - qAlpha(b))});
            }
        }
        QVERIFY2(maxRawDiff <= 2, qPrintable(QStringLiteral("Raw vs Tex transform maxDiff=%1").arg(maxRawDiff)));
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

    /// Levels in Channels mode on the GPU reads stock's layout, [all colours, R, G, B, A,
    /// H, S, L]: the Alpha curve (slot 4) clears low-alpha pixels, the R curve touches
    /// red only, "all colours" touches R, G and B but never alpha. (The GPU path used to
    /// read slots 0-3 as R, G, B, A: the alpha curve did nothing.)
    void testLevelsChannelsModeLayout()
    {
        if (!KisCudaContext::instance()->isAvailable()) QSKIP("no CUDA");
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        const QRect r(0, 0, 64, 64);
        auto fresh = [&]() {
            KisPaintDeviceSP dev = new KisPaintDevice(cs);
            for (int y = 0; y < 64; ++y) {          // alpha ramps 0..252 down the rows
                dev->fill(QRect(0, y, 64, 1), KoColor(QColor(200, 120, 40, y * 4), cs));
            }
            return dev;
        };
        auto levels = [&](int slot, const QString &curve) {
            KisFilterConfigurationSP cfg = new KisFilterConfiguration(QStringLiteral("levels"), 2, nullptr);
            cfg->setProperty("mode", QStringLiteral("channels"));
            cfg->setProperty("number_of_channels", 8);
            for (int i = 0; i < 8; ++i) cfg->setProperty(QStringLiteral("channel_%1").arg(i), QStringLiteral("0;1;1;0;1"));
            cfg->setProperty(QStringLiteral("channel_%1").arg(slot), curve);
            return cfg;
        };
        auto at = [&](KisPaintDeviceSP dev, int y) {
            KoColor c;
            dev->pixel(10, y, &c);
            return c.toQColor();
        };

        // Alpha: input black 0.5, white 0.52 -> under half alpha is cleared, the rest opaque
        KisPaintDeviceSP a = fresh();
        QVERIFY(KisGpuImageOps::applyColorFilter(a, r, QStringLiteral("levels"), levels(4, QStringLiteral("0.5;0.52;1;0;1"))));
        QCOMPARE(at(a, 10).alpha(), 0);             // 40/255
        QCOMPARE(at(a, 31).alpha(), 0);             // 124/255
        QCOMPARE(at(a, 40).alpha(), 255);           // 160/255
        QCOMPARE(at(a, 40).red(), 200);             // colours untouched
        QCOMPARE(at(a, 40).green(), 120);
        QCOMPARE(at(a, 40).blue(), 40);

        // R: output white 0.5 halves red only
        KisPaintDeviceSP red = fresh();
        QVERIFY(KisGpuImageOps::applyColorFilter(red, r, QStringLiteral("levels"), levels(1, QStringLiteral("0;1;1;0;0.5"))));
        QVERIFY(qAbs(at(red, 40).red() - 100) <= 1);
        QCOMPARE(at(red, 40).green(), 120);
        QCOMPARE(at(red, 40).blue(), 40);
        QCOMPARE(at(red, 40).alpha(), 160);

        // all colours: output white 0.5 halves R, G, B; alpha stays
        KisPaintDeviceSP all = fresh();
        QVERIFY(KisGpuImageOps::applyColorFilter(all, r, QStringLiteral("levels"), levels(0, QStringLiteral("0;1;1;0;0.5"))));
        QVERIFY(qAbs(at(all, 40).red() - 100) <= 1);
        QVERIFY(qAbs(at(all, 40).green() - 60) <= 1);
        QVERIFY(qAbs(at(all, 40).blue() - 20) <= 1);
        QCOMPARE(at(all, 40).alpha(), 160);

        // a used Hue curve has no 1D LUT form: the GPU declines, the CPU path takes it
        KisPaintDeviceSP hue = fresh();
        QVERIFY(!KisGpuImageOps::applyColorFilter(hue, r, QStringLiteral("levels"), levels(5, QStringLiteral("0;1;1;0;0.5"))));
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

    void testLiveGpuTransformPreviewAndBenchmark()
    {
        if (!KisCudaContext::instance()->isAvailable()) QSKIP("no CUDA");
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();

        // 1. Accuracy check: 512x512 3-layer image (bg + mid Multiply + top Screen),
        //    live zero-readback GPU transform preview must match committed GPU transform + stack merge!
        auto makeStack = [&](int w, int h, KisPaintLayerSP &outMid) {
            KisImageSP img = new KisImage(nullptr, w, h, cs, "xform_preview_test");
            KisPaintLayerSP l0 = new KisPaintLayer(img, "bg", 255);
            l0->paintDevice()->fill(0, 0, w, h, KoColor(QColor(220, 210, 195, 255), cs).data());
            outMid = new KisPaintLayer(img, "mid", 200);
            outMid->setCompositeOpId(COMPOSITE_MULT);
            outMid->paintDevice()->fill(w / 4, h / 4, w / 2, h / 2, KoColor(QColor(80, 150, 240, 255), cs).data());
            KisPaintLayerSP l2 = new KisPaintLayer(img, "top", 128);
            l2->setCompositeOpId(COMPOSITE_SCREEN);
            l2->paintDevice()->fill(w / 3, h / 3, w / 2, h / 2, KoColor(QColor(240, 100, 60, 255), cs).data());
            img->addNode(l0, img->rootLayer());
            img->addNode(outMid, img->rootLayer());
            img->addNode(l2, img->rootLayer());
            return img;
        };

        KisPaintLayerSP refMid, liveMid;
        KisImageSP refImg = makeStack(512, 512, refMid);
        KisImageSP liveImg = makeStack(512, 512, liveMid);

        QTransform xform;
        xform.translate(256.0, 256.0);
        xform.rotate(23.0);
        xform.scale(1.15, 0.9);
        xform.translate(-236.0, -246.0);

        // Reference: commit transformDeviceProjective directly to refMid + full stack merge
        KisPaintDeviceSP refSrc = new KisPaintDevice(*refMid->paintDevice());
        QVERIFY(KisGpuImageOps::transformDeviceProjective(refSrc, refMid->paintDevice(), xform, QRect(), false));
        refImg->refreshGraphAsync();
        refImg->waitForDone();
        QImage refRes = refImg->convertToQImage(0, 0, 512, 512, nullptr);

        // Live GPU preview: compose initial image (just like a live canvas), clear liveMid
        // (as InplaceTransformStrokeStrategy does), and preview entirely in VRAM!
        liveImg->refreshGraphAsync();
        liveImg->waitForDone();
        KisPaintDeviceSP liveSrc = new KisPaintDevice(*liveMid->paintDevice());
        liveMid->paintDevice()->clear();
        QVERIFY(KisGpuStrokeSession::canAccelerateTransform(liveImg, liveMid));
        auto session = KisGpuStrokeSession::tryBeginTransformPreview(liveImg, liveMid, liveSrc);
        QVERIFY(session != nullptr);

        QRect dirty1, dirty2;
        QTransform dummyStep;
        dummyStep.translate(40.0, -30.0);
        QVERIFY(session->updateTransformProjective(dummyStep, false, &dirty1));
        QVERIFY(session->updateTransformProjective(xform, false, &dirty2));
        QVERIFY(!dirty2.isEmpty());

        // Flush VRAM projection via convertToQImage (barrier flushes dirtyGpuToCpuRegion!)
        KisGpuMergeHook::flushImageBarrier(liveImg.data(), false);
        QImage liveRes = liveImg->convertToQImage(0, 0, 512, 512, nullptr);
        session->endTransformPreview(true);

        int maxDiff = 0;
        for (int y = 0; y < 512; ++y) {
            const QRgb *c = reinterpret_cast<const QRgb *>(refRes.constScanLine(y));
            const QRgb *g = reinterpret_cast<const QRgb *>(liveRes.constScanLine(y));
            for (int x = 0; x < 512; ++x) {
                maxDiff = qMax(maxDiff, std::abs(qRed(c[x]) - qRed(g[x])));
                maxDiff = qMax(maxDiff, std::abs(qGreen(c[x]) - qGreen(g[x])));
                maxDiff = qMax(maxDiff, std::abs(qBlue(c[x]) - qBlue(g[x])));
                maxDiff = qMax(maxDiff, std::abs(qAlpha(c[x]) - qAlpha(g[x])));
            }
        }
        QVERIFY2(maxDiff <= 1, qPrintable(QString("Live GPU transform preview maxDiff=%1").arg(maxDiff)));

        // 2. Benchmark 4000x4000 3-layer live zero-readback drag (10 frames rotate/translate)
        KisPaintLayerSP bigMid;
        KisImageSP bigImg = makeStack(4000, 4000, bigMid);
        KisPaintDeviceSP bigSrc = new KisPaintDevice(*bigMid->paintDevice());
        bigMid->paintDevice()->clear();

        QElapsedTimer tInit;
        tInit.start();
        auto bigSess = KisGpuStrokeSession::tryBeginTransformPreview(bigImg, bigMid, bigSrc);
        QVERIFY(bigSess != nullptr);
        QRect firstDirty;
        QVERIFY(bigSess->updateTransformProjective(QTransform(), true, &firstDirty));
        KisCudaContext::instance()->synchronizeCompute();
        const double initMs = tInit.nsecsElapsed() * 1e-6;

        QElapsedTimer tFrame;
        double sumMs = 0.0;
        const int frames = 10;
        for (int i = 1; i <= frames; ++i) {
            QTransform f;
            f.translate(2000.0 + i * 12.0, 2000.0 + i * 8.0);
            f.rotate(i * 3.5);
            f.scale(1.0 + i * 0.01, 1.0 - i * 0.005);
            f.translate(-2000.0, -2000.0);
            tFrame.restart();
            QRect d;
            QVERIFY(bigSess->updateTransformProjective(f, true, &d));
            KisCudaContext::instance()->synchronizeCompute();
            sumMs += tFrame.nsecsElapsed() * 1e-6;
        }
        bigSess->endTransformPreview(true);
        qInfo() << "[Live GPU Transform Preview 4000x4000 3-layer] init+first=" << initMs
                << "ms, steady avg=" << (sumMs / frames) << "ms (" << (1000.0 / (sumMs / frames)) << "FPS)";
    }
};

KISTEST_MAIN(KisGpuImageOpsTest)
#include "KisGpuImageOpsTest.moc"
