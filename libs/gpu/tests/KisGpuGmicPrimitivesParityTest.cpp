/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  CPU-vs-CUDA 1:1 parity & benchmark test for intrinsic CImg<float> primitives.
 */
#define cimg_display 0
#define HAVE_KRITA_CUDA_GMIC 1
#include "CImg.h"
#include "KisGpuGmicPrimitives.h"
#include "KisCudaContext.h"

#include <QElapsedTimer>
#include <QTest>
#include <cmath>
#include <iostream>

using namespace cimg_library;

namespace {

CImg<float> makeTestImage(int w, int h, int s)
{
    CImg<float> img(w, h, 1, s);
    for (int c = 0; c < s; ++c) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const float fx = float(x) / float(w);
                const float fy = float(y) / float(h);
                float v = 127.5f
                          + 80.0f * std::sin(fx * 19.0f + float(c) * 1.1f)
                          + 40.0f * std::cos(fy * 23.0f - fx * 7.0f);
                if (((x / 32) + (y / 32)) % 2 == 0) {
                    v += 25.0f;
                }
                img(x, y, 0, c) = std::max(0.0f, std::min(255.0f, v));
            }
        }
    }
    return img;
}

template<typename Fn>
void checkParity(const char *label, const CImg<float> &src, Fn &&fn, float tol = 1e-3f)
{
    CImg<float> cpu = src;
    kritaGmicCudaSetPrimitivesEnabled(false);
    QElapsedTimer tCpu;
    tCpu.start();
    fn(cpu);
    const double cpuMs = double(tCpu.nsecsElapsed()) * 1e-6;

    CImg<float> gpu = src;
    kritaGmicCudaSetPrimitivesEnabled(true);
    QElapsedTimer tGpu;
    tGpu.start();
    fn(gpu);
    const double gpuMs = double(tGpu.nsecsElapsed()) * 1e-6;

    QCOMPARE(gpu.width(), cpu.width());
    QCOMPARE(gpu.height(), cpu.height());
    QCOMPARE(gpu.depth(), cpu.depth());
    QCOMPARE(gpu.spectrum(), cpu.spectrum());

    float maxDiff = 0.0f;
    size_t maxIdx = 0;
    const size_t n = cpu.size();
    for (size_t i = 0; i < n; ++i) {
        const float d = std::fabs(cpu[i] - gpu[i]);
        if (d > maxDiff) {
            maxDiff = d;
            maxIdx = i;
        }
    }
    qInfo().nospace() << "[Parity] " << label
                      << " | maxDiff=" << maxDiff
                      << " | CPU=" << QString::number(cpuMs, 'f', 2) << "ms"
                      << " | CUDA=" << QString::number(gpuMs, 'f', 2) << "ms";
    if (maxDiff > tol) {
        qWarning() << "Mismatch at index" << maxIdx
                   << "cpu=" << cpu[maxIdx] << "gpu=" << gpu[maxIdx];
    }
    QVERIFY2(maxDiff <= tol, label);
}

} // namespace

class KisGpuGmicPrimitivesParityTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testAllPrimitivesParity()
    {
        if (!KisCudaContext::instance()->isAvailable()) {
            QSKIP("CUDA not available on this machine");
        }

        const CImg<float> src = makeTestImage(512, 384, 4);

        // Warmup CUDA pool
        {
            CImg<float> warm = src;
            kritaGmicCudaSetPrimitivesEnabled(true);
            warm.blur(2.0f, 2.0f, 0.0f, 1, true);
        }

        checkParity("blur_vanvliet_neumann", src,
                    [](CImg<float> &img) { img.blur(5.0f, 5.0f, 0.0f, 1, true); });
        checkParity("blur_vanvliet_dirichlet", src,
                    [](CImg<float> &img) { img.blur(12.5f, 3.2f, 0.0f, 0, true); });
        checkParity("blur_deriche_neumann", src,
                    [](CImg<float> &img) { img.blur(4.0f, 4.0f, 0.0f, 1, false); });
        checkParity("vanvliet_order1_x", src,
                    [](CImg<float> &img) { img.vanvliet(3.5f, 1, 'x', 1); });
        checkParity("vanvliet_order2_y", src,
                    [](CImg<float> &img) { img.vanvliet(3.5f, 2, 'y', 1); });
        checkParity("deriche_order1_x", src,
                    [](CImg<float> &img) { img.deriche(2.5f, 1, 'x', 1); });
        checkParity("deriche_order2_y", src,
                    [](CImg<float> &img) { img.deriche(2.5f, 2, 'y', 0); });
        checkParity("erode_rect_5x5", src,
                    [](CImg<float> &img) { img.erode(5, 5); }, 0.0f);
        checkParity("erode_rect_4x6", src,
                    [](CImg<float> &img) { img.erode(4, 6); }, 0.0f);
        checkParity("dilate_rect_5x5", src,
                    [](CImg<float> &img) { img.dilate(5, 5); }, 0.0f);
        checkParity("dilate_rect_4x6", src,
                    [](CImg<float> &img) { img.dilate(4, 6); }, 0.0f);

        CImg<float> ker(5, 5, 1, 1);
        const float w1d[5] = {1.f, 4.f, 6.f, 4.f, 1.f};
        for (int y = 0; y < 5; ++y) {
            for (int x = 0; x < 5; ++x) {
                ker(x, y) = (w1d[x] * w1d[y]) / 256.0f;
            }
        }
        for (unsigned int bc = 0; bc <= 3; ++bc) {
            const QByteArray name = QByteArray("convolve_5x5_bc") + QByteArray::number(bc);
            checkParity(name.constData(), src,
                        [&](CImg<float> &img) { img.convolve(ker, bc); });
        }
        checkParity("correlate_5x5_norm", src,
                    [&](CImg<float> &img) { img.correlate(ker, 1, true); });

        // Phase 2 primitives: blur_box, blur_guided, blur_median, color spaces
        checkParity("blur_box_7x5_bc1", src,
                    [](CImg<float> &img) { img.blur_box(7.0f, 5.0f, 0.0f, 1, 1); });
        checkParity("blur_box_6.5_subpixel_iter2_bc0", src,
                    [](CImg<float> &img) { img.blur_box(6.5f, 6.5f, 0.0f, 0, 2); });
        checkParity("blur_box_6.5_subpixel_iter2_bc1", src,
                    [](CImg<float> &img) { img.blur_box(6.5f, 6.5f, 0.0f, 1, 2); });
        checkParity("blur_guided_r5_reg30", src,
                    [](CImg<float> &img) { img.blur_guided(img, 5.0f, 30.0f); });
        checkParity("blur_median_3x3", src,
                    [](CImg<float> &img) { img.blur_median(3, 0.0f); }, 0.0f);
        checkParity("blur_median_5x5", src,
                    [](CImg<float> &img) { img.blur_median(5, 0.0f); }, 0.0f);
        checkParity("blur_median_5x5_thresh25", src,
                    [](CImg<float> &img) { img.blur_median(5, 25.0f); }, 0.0f);
        checkParity("blur_median_7x7", src,
                    [](CImg<float> &img) { img.blur_median(7, 0.0f); }, 0.0f);

        const CImg<float> srcRgb = makeTestImage(512, 384, 3);
        checkParity("sRGBtoRGB", srcRgb,
                    [](CImg<float> &img) { img.sRGBtoRGB(); });
        checkParity("RGBtosRGB", srcRgb,
                    [](CImg<float> &img) { img.RGBtosRGB(); });
        checkParity("RGBtoHSV", srcRgb,
                    [](CImg<float> &img) { img.RGBtoHSV(); });
        CImg<float> srcHsv = srcRgb;
        kritaGmicCudaSetPrimitivesEnabled(false);
        srcHsv.RGBtoHSV();
        checkParity("HSVtoRGB", srcHsv,
                    [](CImg<float> &img) { img.HSVtoRGB(); });
        checkParity("RGBtoLab_D65", srcRgb,
                    [](CImg<float> &img) { img.RGBtoLab(true); });
        CImg<float> srcLab = srcRgb;
        kritaGmicCudaSetPrimitivesEnabled(false);
        srcLab.RGBtoLab(true);
        checkParity("LabtoRGB_D65", srcLab,
                    [](CImg<float> &img) { img.LabtoRGB(true); });

        // Phase 3 primitives: YCbCr, blur_bilateral, distance (all 4 metrics), warp 2D
        checkParity("RGBtoYCbCr", srcRgb,
                    [](CImg<float> &img) { img.RGBtoYCbCr(); });
        CImg<float> srcYcc = srcRgb;
        kritaGmicCudaSetPrimitivesEnabled(false);
        srcYcc.RGBtoYCbCr();
        checkParity("YCbCrtoRGB", srcYcc,
                    [](CImg<float> &img) { img.YCbCrtoRGB(); });

        checkParity("blur_bilateral_2d", src,
                    [](CImg<float> &img) { img.blur_bilateral(img, 10.0f, 30.0f); });

        // Binary mask for exact distance transform parity (all 4 metrics)
        CImg<float> mask(512, 384, 1, 1, 0.0f);
        for (int y = 0; y < 384; ++y) {
            for (int x = 0; x < 512; ++x) {
                if (((x - 160) * (x - 160) + (y - 140) * (y - 140) < 900) ||
                    (x > 340 && x < 390 && y > 220 && y < 290)) {
                    mask(x, y) = 1.0f;
                }
            }
        }
        checkParity("distance_chebyshev", mask,
                    [](CImg<float> &img) { img.distance(1.0f, 0); }, 0.0f);
        checkParity("distance_manhattan", mask,
                    [](CImg<float> &img) { img.distance(1.0f, 1); }, 0.0f);
        checkParity("distance_euclidean", mask,
                    [](CImg<float> &img) { img.distance(1.0f, 2); }, 1e-4f);
        checkParity("distance_sq_euclidean", mask,
                    [](CImg<float> &img) { img.distance(1.0f, 3); }, 0.0f);

        // 2D warp field (relative linear & nearest across boundary conditions)
        CImg<float> warpField(512, 384, 1, 2);
        for (int y = 0; y < 384; ++y) {
            for (int x = 0; x < 512; ++x) {
                warpField(x, y, 0, 0) = 12.5f * std::sin(float(y) * 0.05f);
                warpField(x, y, 0, 1) = 10.25f * std::cos(float(x) * 0.04f);
            }
        }
        for (unsigned int bc = 0; bc <= 3; ++bc) {
            const QByteArray name = QByteArray("warp2d_rel_lin_bc") + QByteArray::number(bc);
            checkParity(name.constData(), src,
                        [&](CImg<float> &img) { img.warp(warpField, 1, 1, bc); });
        }
        checkParity("warp2d_rel_nearest_bc1", src,
                    [&](CImg<float> &img) { img.warp(warpField, 1, 0, 1); }, 0.0f);

        // Phase 4: 2D resize (nearest, moving-average downscale, linear upscale & downscale)
        checkParity("resize2d_nearest_up", src,
                    [](CImg<float> &img) { img.resize(800, 600, 1, -100, 1); }, 0.0f);
        checkParity("resize2d_mavg_down", src,
                    [](CImg<float> &img) { img.resize(256, 192, 1, -100, 2); });
        checkParity("resize2d_linear_up_bc0", src,
                    [](CImg<float> &img) { img.resize(800, 600, 1, -100, 3, 0); });
        checkParity("resize2d_linear_up_bc1", src,
                    [](CImg<float> &img) { img.resize(800, 600, 1, -100, 3, 1); });
        checkParity("resize2d_linear_down", src,
                    [](CImg<float> &img) { img.resize(300, 225, 1, -100, 3, 0); });

        // Optional 4K (2048x1536x4 = 12.6M floats / 50MB) real-canvas benchmark
        if (qEnvironmentVariableIsSet("KRITA_GMIC_BENCH_HD")) {
            qInfo() << "--- 2048x1536x4 (50 MB) Benchmark ---";
            const CImg<float> hd = makeTestImage(2048, 1536, 4);
            const CImg<float> hdRgb = makeTestImage(2048, 1536, 3);
            checkParity("HD_blur_vanvliet", hd,
                        [](CImg<float> &img) { img.blur(8.0f, 8.0f, 0.0f, 1, true); });
            checkParity("HD_blur_box_9x9", hd,
                        [](CImg<float> &img) { img.blur_box(9.0f, 9.0f, 0.0f, 1, 1); });
            checkParity("HD_blur_guided_r5", hd,
                        [](CImg<float> &img) { img.blur_guided(img, 5.0f, 30.0f); });
            checkParity("HD_blur_bilateral", hd,
                        [](CImg<float> &img) { img.blur_bilateral(img, 10.0f, 30.0f); });
            checkParity("HD_blur_median_3x3", hd,
                        [](CImg<float> &img) { img.blur_median(3, 0.0f); }, 0.0f);
            checkParity("HD_blur_median_5x5", hd,
                        [](CImg<float> &img) { img.blur_median(5, 0.0f); }, 0.0f);
            checkParity("HD_convolve_5x5_bc1", hd,
                        [&](CImg<float> &img) { img.convolve(ker, 1); });
            checkParity("HD_erode_rect_9x9", hd,
                        [](CImg<float> &img) { img.erode(9, 9); }, 0.0f);
            CImg<float> hdMask(2048, 1536, 1, 1, 0.0f);
            for (int y = 500; y < 700; ++y)
                for (int x = 600; x < 800; ++x)
                    hdMask(x, y) = 1.0f;
            checkParity("HD_distance_euclidean", hdMask,
                        [](CImg<float> &img) { img.distance(1.0f, 2); }, 1e-4f);
            checkParity("HD_RGBtoLab_D65", hdRgb,
                        [](CImg<float> &img) { img.RGBtoLab(true); });
            checkParity("HD_resize_linear_down", hd,
                        [](CImg<float> &img) { img.resize(1024, 768, 1, -100, 3, 0); });
            checkParity("HD_resize_nearest_up", hd,
                        [](CImg<float> &img) { img.resize(2560, 1920, 1, -100, 1); }, 0.0f);
        }
    }
};

QTEST_MAIN(KisGpuGmicPrimitivesParityTest)
#include "KisGpuGmicPrimitivesParityTest.moc"
