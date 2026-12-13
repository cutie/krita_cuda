/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OK_SHOP_STROKE_H
#define OK_SHOP_STROKE_H

#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QRect>
#include <QTimer>
#include <QVector>
#include <cstdint>
#include <memory>
#include <vector>

#include <KoColor.h>
#include <kis_image.h>
#include <kis_node.h>
#include <kis_selection.h>

class KisViewManager;
class KisAction;

/**
 * Pure-math premultiplied coverage solver and fast in-place pixel recolourer.
 * Direct C++ port of gumdrops_colorpicker/shopstroke.py (single-colour strokes
 * and two-colour FG -> BG gradients, across U8 / U16 / F16 / F32 layers).
 */
struct OkShopPreviewBuffer {
    enum class Depth { U8, U16, F16, F32 };

    Depth depth = Depth::U8;
    float scale = 255.0f;
    int channels = 4;      // total channels including alpha
    int alphaPos = 3;      // index of alpha channel in native pixel order
    int width = 0;
    int height = 0;

    std::vector<uint8_t> baseBytes; // original pixels over rect before fill
    std::vector<uint8_t> outBytes;  // scratch output buffer (alpha pre-written)
    std::vector<int> coveredIdx;    // flat pixel indices with mask > 0
    std::vector<float> covA;        // coverage a in (0..1] for each coveredIdx
    std::vector<float> keep;        // surviving premultiplied base colour (channels per pixel)
    std::vector<float> invOutA;     // (1 / outA) * scale for each coveredIdx

    bool init(const std::vector<uint8_t> &base,
              const std::vector<uint8_t> &maskU8,
              int w, int h,
              Depth d, int numChannels, int alphaIndex);

    // Recolour covered pixels with `color` (numChannels floats in 0..1, alphaPos ignored).
    const std::vector<uint8_t> &render(const float *color);
};

struct OkStrokeMaskResult {
    bool valid = false;
    QRect localRect;                // offset inside the sampled region
    std::vector<uint8_t> fgMask;    // 8-bit coverage for FG fill
    std::vector<uint8_t> bgMask;    // non-empty if FG -> BG gradient was fitted
    float rms = 0.0f;
};

/**
 * Recover per-pixel brush coverage from (before, after) pixel buffers.
 * If bgColor is non-null, fits a two-colour FG -> BG gradient and returns both
 * bgMask (fill BG first) and fgMask (fill FG on top).
 */
OkStrokeMaskResult okRecoverStrokeMask(const std::vector<uint8_t> &before,
                                       const std::vector<uint8_t> &after,
                                       int width, int height,
                                       OkShopPreviewBuffer::Depth depth,
                                       int channels, int alphaPos,
                                       const float *fgColor,
                                       const float *bgColor = nullptr);

/**
 * One live "Shop Last Stroke" (or "Shop Selection") session.
 * Recolours pixels directly on the active paint layer with zero flicker and
 * zero marching ants while the colour picker is open, then commits ONE clean
 * undoable fill on finish().
 */
class OkShopStrokeSession : public QObject
{
    Q_OBJECT
public:
    explicit OkShopStrokeSession(KisViewManager *vm, QObject *parent = nullptr);
    ~OkShopStrokeSession() override;

    // Start shopping either the active selection or the last stroke on the active layer.
    // Pass `previousFinished` to allow resuming the immediately preceding shopped stroke.
    bool start(std::shared_ptr<OkShopStrokeSession> &previousFinished);

    bool isReady() const { return m_ready && !m_done; }
    bool isDone() const { return m_done; }
    bool canResume() const { return m_ready && m_restoreSel; }
    QRect targetRect() const { return m_rect; }

    // Called whenever the picker updates the live foreground colour.
    void recolor(const KoColor &fgColor);

    // Commit the final colour (single undoable fill), restore selection & marching ants.
    void finish();

private Q_SLOTS:
    void flushRecolor();

private:
    bool tryResumeFrom(const std::shared_ptr<OkShopStrokeSession> &prev);
    bool beginStrokeRecovery();
    bool beginSelectionTarget(KisSelectionSP sel);

    void hideAnts();
    void restoreAnts();
    bool startPreviewBuffer();
    void writePreview(const float *color);
    void commitPreview();
    bool extractNormalizedColor(const KoColor &kc, std::vector<float> &out) const;
    bool queryLayerDepth(OkShopPreviewBuffer::Depth &outDepth, int &outChannels, int &outAlphaPos) const;
    void showFloatingMessage(const QString &msg, int timeoutMs = 3500) const;
    void setGlobalSelection(KisSelectionSP sel) const;

    QPointer<KisViewManager> m_vm;
    KisImageWSP m_image;
    KisNodeWSP m_node;
    KisSelectionSP m_prevSel;

    OkShopPreviewBuffer::Depth m_depth = OkShopPreviewBuffer::Depth::U8;
    int m_channels = 4;
    int m_alphaPos = 3;

    QRect m_rect;
    std::vector<uint8_t> m_mask;
    std::unique_ptr<OkShopPreviewBuffer> m_preview;

    bool m_ready = false;
    bool m_done = false;
    bool m_dirty = false;
    bool m_restoreSel = false;
    bool m_selIsMask = false;
    bool m_antsHidden = false;
    bool m_hasPendingColor = false;
    std::vector<float> m_pendingColor;

    QTimer m_recolorTimer;
};

#endif // OK_SHOP_STROKE_H
