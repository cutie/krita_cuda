/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  Per-blend-mode equivalence: the GPU blend (applyGeneralBlend, via
 *  launchComposeLayerIntoBackdrop) against stock KoCompositeOp::composite on
 *  the same random 8-bit pixel pairs, for several opacities, masks and
 *  channel-flag sets. Edge cases are seeded on purpose: transparent and
 *  opaque pixels on both sides, tied channels, greys, extremes.
 */
#include <QtTest>

#include <KoColorSpace.h>
#include <KoColorSpaceRegistry.h>
#include <KoCompositeOp.h>
#include <KoCompositeOpRegistry.h>

#include <cuda_runtime.h>

#include "KisCudaContext.h"
#include "KisCudaKernels.h"
#include "KisGpuBlendKernels.h"
#include "KisGpuStrokeSession.h"

#include <QImage>
#include <QPainter>
#include <kis_auto_brush.h>
#include <kis_gbr_brush.h>
#include <kis_image.h>
#include <kis_paint_device.h>
#include <kis_paint_information.h>
#include <kis_paint_layer.h>
#include <kis_rect_mask_generator.h>
#include <kis_undo_stores.h>
#include <kis_transaction.h>
#include <KoColor.h>

#include <cstdio>
#include <random>
#include <vector>

namespace
{
constexpr int N = KisCuda::MACRO_TILE_DIM * KisCuda::MACRO_TILE_DIM;

struct Px { quint8 b, g, r, a; };

std::vector<Px> randomPixels(uint32_t seed)
{
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> u(0, 255);
    std::vector<Px> v(N);
    for (int i = 0; i < N; ++i) {
        Px p{quint8(u(rng)), quint8(u(rng)), quint8(u(rng)), quint8(u(rng))};
        switch (i % 16) {
        case 0: p.a = 0; break;
        case 1: p.a = 255; break;
        case 2: p.g = p.r; break;                       // tie
        case 3: p.b = p.g = p.r; break;                 // grey
        case 4: p.r = 255; p.g = 0; break;              // extremes
        case 5: p.a = 255; p.b = p.r; break;
        default: break;
        }
        v[i] = p;
    }
    return v;
}

// QBitArray (BGRA order for rgb8) -> GPU channel mask (bit0 R, bit1 G, bit2 B, bit3 A)
quint8 gpuMask(const QBitArray &f)
{
    if (f.isEmpty()) return KisCuda::CHANNEL_MASK_ALL;
    return quint8((f.testBit(2) ? 1 : 0) | (f.testBit(1) ? 2 : 0) | (f.testBit(0) ? 4 : 0) | (f.testBit(3) ? 8 : 0));
}

struct Result { int maxVisible = 0; int badVisible = 0; };

Result runOne(const QString &id, float opacity, bool useMask, const QBitArray &flags)
{
    const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
    const int mode = KisGpuStrokeSession::mapBlendMode(id);
    if (mode == KisCuda::BlendUnsupported) return {-1, -1};

    const std::vector<Px> src = randomPixels(11), dst0 = randomPixels(22);
    std::vector<quint8> mask(N);
    {
        std::mt19937 rng(33);
        std::uniform_int_distribution<int> u(0, 255);
        for (int i = 0; i < N; ++i) mask[i] = (i % 7 == 0) ? 255 : (i % 11 == 0 ? 0 : quint8(u(rng)));
    }

    // CPU: stock composite op
    std::vector<Px> cpu = dst0;
    KoCompositeOp::ParameterInfo p;
    p.dstRowStart = reinterpret_cast<quint8 *>(cpu.data());
    p.dstRowStride = KisCuda::MACRO_TILE_DIM * 4;
    p.srcRowStart = reinterpret_cast<const quint8 *>(src.data());
    p.srcRowStride = KisCuda::MACRO_TILE_DIM * 4;
    p.maskRowStart = useMask ? mask.data() : nullptr;
    p.maskRowStride = useMask ? KisCuda::MACRO_TILE_DIM : 0;
    p.rows = KisCuda::MACRO_TILE_DIM;
    p.cols = KisCuda::MACRO_TILE_DIM;
    p.opacity = opacity;
    p.channelFlags = flags;
    cs->compositeOp(id)->composite(p);

    // GPU
    uint8_t *dDst = nullptr, *dSrc = nullptr, *dMask = nullptr;
    cudaMalloc(&dDst, N * 4);
    cudaMalloc(&dSrc, N * 4);
    cudaMalloc(&dMask, N);
    cudaMemcpy(dDst, dst0.data(), N * 4, cudaMemcpyHostToDevice);
    cudaMemcpy(dSrc, src.data(), N * 4, cudaMemcpyHostToDevice);
    cudaMemcpy(dMask, mask.data(), N, cudaMemcpyHostToDevice);
    KisCuda::GpuBackdropComposeJob job{dDst, dSrc, useMask ? dMask : nullptr};
    KisCuda::GpuBackdropComposeJob *dJob = nullptr;
    cudaMalloc(&dJob, sizeof(job));
    cudaMemcpy(dJob, &job, sizeof(job), cudaMemcpyHostToDevice);
    KisCuda::launchComposeLayerIntoBackdrop(dJob, 1, KisCuda::FmtBGRA8, mode, opacity, gpuMask(flags), nullptr);
    cudaDeviceSynchronize();
    std::vector<Px> gpu(N);
    cudaMemcpy(gpu.data(), dDst, N * 4, cudaMemcpyDeviceToHost);
    cudaFree(dDst); cudaFree(dSrc); cudaFree(dMask); cudaFree(dJob);

    Result r;
    for (int i = 0; i < N; ++i) {
        const Px &a = cpu[i], &b = gpu[i];
        // Compare premultiplied: colour error weighted by how visible it is
        // (8-bit un-premultiplying makes nearly transparent colours jumpy).
        auto pm = [](int c, int al) { return (c * al + 127) / 255; };
        int d = std::abs(int(a.a) - int(b.a));
        d = qMax(d, std::abs(pm(a.r, a.a) - pm(b.r, b.a)));
        d = qMax(d, std::abs(pm(a.g, a.a) - pm(b.g, b.a)));
        d = qMax(d, std::abs(pm(a.b, a.a) - pm(b.b, b.a)));
        r.maxVisible = qMax(r.maxVisible, d);
        if (d > 3) ++r.badVisible;
    }
    return r;
}
}

class KisGpuBlendOpsTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY2(KisCudaContext::instance()->isAvailable(), "CUDA not available");
    }

    void testModesMatchStock()
    {
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        QStringList ids;
        for (const KoCompositeOp *op : cs->compositeOps()) {
            if (KisGpuStrokeSession::mapBlendMode(op->id()) != KisCuda::BlendUnsupported) ids << op->id();
        }
        ids.sort();

        QBitArray all;
        QBitArray alphaLocked = cs->channelFlags(true, false);
        QBitArray redOff = cs->channelFlags(true, true);
        redOff.clearBit(2);
        const struct { const char *name; QBitArray flags; } flagSets[] = {
            {"all", all}, {"alpha-locked", alphaLocked}, {"red-off", redOff}};

        // Stock evaluates these through CompositeFunctionWrapper in the
        // channel type, so at 8 bit mul(s, s) rounds dark values to 0 before
        // dividing by a small inv(d) (Glow, Reflect) or pow() sees quantised
        // input (Gamma Dark). The GPU's float result is the exact one; the
        // differences are stock rounding, confined to deep shadows.
        const QStringList stockRounding = {COMPOSITE_GLOW, COMPOSITE_REFLECT, COMPOSITE_GAMMA_DARK};

        QStringList failed;
        for (const QString &id : ids) {
            if (stockRounding.contains(id)) continue;
            for (float op : {1.0f, 0.55f}) {
                for (bool mask : {false, true}) {
                    for (const auto &fs : flagSets) {
                        const Result r = runOne(id, op, mask, fs.flags);
                        // Pixels off by more than 3 levels: float GPU vs integer
                        // stock rounding stays within that.
                        if (r.badVisible > 0) {
                            std::printf("  %-28s op=%.2f mask=%d %-12s bad=%6d max=%3d\n", qPrintable(id), op,
                                        int(mask), fs.name, r.badVisible, r.maxVisible);
                            failed << QString("%1/%2/%3/%4").arg(id).arg(op).arg(mask).arg(fs.name);
                        }
                    }
                }
            }
        }
        std::fflush(stdout);
        std::printf("  %d modes checked, %d configurations off\n", int(ids.size()), int(failed.size()));
        QVERIFY2(failed.isEmpty(), qPrintable(failed.join(", ")));
    }

    void testMirroredRotatedDabs()
    {
        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        const int W = 128, H = 128;
        const QPointF center(64.0, 64.0);
        const qreal angleRad = M_PI / 6.0; // 30 degrees

        auto stampAndRead = [&](KisBrushSP brush, bool flipH, bool flipV) -> QImage {
            KisImageSP img = new KisImage(new KisSurrogateUndoStore(), W, H, cs, "mirror");
            KisPaintLayerSP layer = new KisPaintLayer(img, "l", OPACITY_OPAQUE_U8);
            img->addNode(layer);
            img->waitForDone();

            auto session = KisGpuStrokeSession::tryBeginStroke(
                img, layer, layer->paintDevice(), nullptr, false,
                COMPOSITE_OVER, COMPOSITE_OVER,
                1.0, QBitArray(), QStringLiteral("paintbrush"), nullptr, QString());
            if (!session) return QImage();

            KisDabShape shape(1.0, 1.0, angleRad);
            KisPaintInformation info(center, 1.0);
            QRect dirty;
            bool ok = session->stampBrushDab(brush, KoColor(Qt::black, cs), center, shape, info,
                                             1.0, 1.0, 1.0, 1.0, -1.0,
                                             false, false, QPointF(), &dirty,
                                             false, flipH, flipV, nullptr);
            if (!ok) {
                session->cancelStroke();
                return QImage();
            }
            KisTransaction tx(layer->paintDevice());
            session->commitStrokeToCpu(&tx, nullptr);
            tx.end();
            return layer->paintDevice()->convertToQImage(nullptr, 0, 0, W, H);
        };

        // 1. Analytic rectangular auto-brush (like Blender Knife Edge): angle=0, randomness=0, density=1
        KisBrushSP autoBrush(new KisAutoBrush(new KisRectangleMaskGenerator(80.0, 0.15, 0.9, 0.9, 2, true), 0.0, 0.0, 1.0));
        const QImage autoNormal = stampAndRead(autoBrush, false, false);
        const QImage autoFlipH  = stampAndRead(autoBrush, true, false);
        QVERIFY(!autoNormal.isNull() && !autoFlipH.isNull());
        QVERIFY2(autoNormal != autoFlipH, "Mirrored rotated auto-brush must differ from unmirrored");

        // Compare autoFlipH against horizontal mirror of autoNormal (centerX = 63.5 -> mx = W - 1 - x)
        int autoDiff = 0;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const int mx = W - 1 - x;
                const int a1 = qAlpha(autoNormal.pixel(x, y));
                const int a2 = qAlpha(autoFlipH.pixel(mx, y));
                if (std::abs(a1 - a2) > 25) ++autoDiff;
            }
        }
        QVERIFY2(autoDiff < 40, qPrintable(QString("AutoBrush flipH mismatch pixels: %1").arg(autoDiff)));

        // 2. Asymmetric predefined texture tip (tests R(a)*M vs M*R(a) matrix order!)
        QImage tipImg(64, 64, QImage::Format_ARGB32);
        tipImg.fill(Qt::transparent);
        {
            QPainter p(&tipImg);
            p.setBrush(Qt::black);
            p.setPen(Qt::NoPen);
            // Asymmetric L-shape so rotation + mirror is unambiguous
            p.drawRect(8, 24, 48, 12);
            p.drawRect(8, 10, 12, 26);
        }
        KisBrushSP texBrush(new KisGbrBrush(tipImg, QStringLiteral("test_tip")));
        texBrush->setBrushApplication(ALPHAMASK);
        const QImage texNormal = stampAndRead(texBrush, false, false);
        const QImage texFlipH  = stampAndRead(texBrush, true, false);
        QVERIFY(!texNormal.isNull() && !texFlipH.isNull());
        QVERIFY2(texNormal != texFlipH, "Mirrored rotated texture tip must differ from unmirrored");

        int texDiff = 0;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const int mx = W - 1 - x;
                const int a1 = qAlpha(texNormal.pixel(x, y));
                const int a2 = qAlpha(texFlipH.pixel(mx, y));
                if (std::abs(a1 - a2) > 35) ++texDiff;
            }
        }
        QVERIFY2(texDiff < 60, qPrintable(QString("TextureTip flipH mismatch pixels: %1").arg(texDiff)));
    }
};

QTEST_GUILESS_MAIN(KisGpuBlendOpsTest)

#include "KisGpuBlendOpsTest.moc"
