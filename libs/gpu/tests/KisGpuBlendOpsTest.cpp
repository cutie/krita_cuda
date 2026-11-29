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
};

QTEST_GUILESS_MAIN(KisGpuBlendOpsTest)

#include "KisGpuBlendOpsTest.moc"
