/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_LINKED_PALETTE_H
#define KIS_LINKED_PALETTE_H

#include <QColor>
#include <QHash>
#include <QMap>
#include <QObject>
#include <QRecursiveMutex>
#include <QString>
#include <QVector>

#include "kritaimage_export.h"
#include "kis_types.h"

class KUndo2Command;

struct KRITAIMAGE_EXPORT KisLinkedStyle {
    int id {1};               ///< 1-based OpenToonz Style ID (0 = transparent / unindexed)
    QString name;
    QColor color {Qt::black};
};

struct KRITAIMAGE_EXPORT KisLinkedPalette {
    QString id;               ///< Stable UUID string
    QString name;
    QVector<KisLinkedStyle> styles;
    /// Named palette variants (e.g. "Night", "Sunset"): variantName -> (styleId -> overrideColor)
    QMap<QString, QMap<int, QColor>> variants;
    QString activeVariant;    ///< Empty = Base palette

    QColor effectiveColor(int styleId) const;
    void setEffectiveColor(int styleId, const QColor &color);
    int nextStyleId() const;
    int indexOfStyle(int styleId) const;
};

/**
 * OpenToonz-aligned Linked Indexed Palette Manager (Option B: true Style-ID indexing):
 *
 * - Palettes & Level/Sub-Xsheet bindings live in the document annotation
 *   "krita-cuda/linked-palettes" (100% stock .kra backwards compatible).
 * - Studio Palettes (shared across .kra files) are stored as JSON in
 *   ~/.local/share/krita/opentoonz_palettes/.
 * - Each indexed paint layer has a sparse per-frame 16-bit Style-ID buffer
 *   (stored in memory as sparse Alpha16 KisPaintDevice per frameID, and
 *   persisted as compressed annotations "krita-cuda/style-index/<layerUuid>").
 * - Painting or filling while a swatch is active stamps its Style ID onto
 *   modified pixels; editing any swatch live-recolors every frame of the bound
 *   Level/Sub-Xsheet with zero color collisions while preserving anti-aliased alpha.
 */
class KRITAIMAGE_EXPORT KisLinkedPaletteManager : public QObject
{
    Q_OBJECT
public:
    static constexpr const char *PALETTES_ANNOTATION = "krita-cuda/linked-palettes";
    static constexpr const char *INDEX_ANNOTATION_PREFIX = "krita-cuda/style-index/";

    static KisLinkedPaletteManager *instance();

    // ---- Document palette CRUD ------------------------------------------
    QVector<KisLinkedPalette> palettes(KisImageSP image) const;
    KisLinkedPalette paletteById(KisImageSP image, const QString &paletteId, bool *found = nullptr) const;
    KisLinkedPalette createDefaultPalette(KisImageSP image, const QString &name);
    void savePalette(KisImageSP image, const KisLinkedPalette &palette);
    void removePalette(KisImageSP image, const QString &paletteId);

    // ---- Level / Sub-Xsheet binding -------------------------------------
    QString boundPaletteId(KisImageSP image, const QString &levelUuid) const;
    void bindPaletteToLevel(KisImageSP image, const QString &levelUuid, const QString &paletteId);
    /// Finds the bound palette for a node (checks node itself, its parent Sub-Xsheet, or its drawingSet).
    QString resolvePaletteIdForNode(KisImageSP image, const KisNode *node) const;

    // ---- Active swatch state (drives auto-stamping on paint & fill) -----
    void setActiveSwatch(const QString &paletteId, int styleId);
    QString activePaletteId() const;
    int activeStyleId() const;

    // ---- Per-frame Style-ID index buffers -------------------------------
    /// Fast O(1) check: true only when an active swatch is selected AND `node` belongs to a bound palette.
    bool shouldTrackNode(KisNode *node) const;
    /// Stamps activeStyleId (or 0 where alpha==0) into the layer's current-frame index buffer for rect.
    void stampLayerPixels(KisNode *node, KisPaintDeviceSP srcOrResult, const QRect &rect, bool isEraser = false);
    /// Stamps activeStyleId on pixels whose RGBA changed from `beforeBytes` to `afterDev` in `rect` (0 if erased).
    void stampChangedPixels(KisNode *node, const QVector<quint8> &beforeBytes, KisPaintDeviceSP afterDev, const QRect &rect);
    /// Stamps styleId wherever mask pixels have alpha > 0 (used by flood fill).
    void stampMaskPixels(KisNode *node, KisPaintDeviceSP mask, const QRect &rect);
    /// Scans an existing RGBA level/Sub-Xsheet, optionally extracts missing dominant flat colors into `palette`,
    /// and assigns each non-transparent pixel its closest palette Style ID.
    int indexExistingLevelFromPalette(KisImageSP image,
                                      KisNodeSP levelNode,
                                      KisLinkedPalette &palette,
                                      int tolerance = 64,
                                      bool extractMissingColors = true,
                                      int *outAddedStyles = nullptr);

    // ---- Live & undoable recolor across all frames of a Level/Sub-Xsheet -
    /// Recolors all frames of every layer bound to `palette.id` (or `specificLevel` if non-null).
    /// When `styleIdFilter > 0`, only pixels with that Style ID are updated; when <= 0, all styles update (variant swap).
    /// When `currentFrameOnly` is true (live drag preview), skips allocating before/after undo copies,
    /// skips off-screen frames, and only dirties the touched bounding rect.
    void applyPaletteRecolor(KisImageSP image,
                             const KisLinkedPalette &palette,
                             int styleIdFilter = -1,
                             KisNodeSP specificLevel = KisNodeSP(),
                             KUndo2Command *undoParent = nullptr,
                             bool currentFrameOnly = false);

    /// Samples the Style ID under `imagePos` across visible layers under `rootNode` (top-to-bottom).
    /// Returns 0 if no indexed pixel is found at `imagePos`.
    int styleIdAtPoint(KisImageSP image, KisNodeSP rootNode, const QPoint &imagePos) const;
    /// Emits `sigRequestEditStyle` so OkColorPickerPopup (if loaded) opens live-recolor mode for this swatch.
    /// Returns true if a receiver (e.g. OkColorPickerPopup) handled the request.
    bool requestEditStyle(KisImageSP image, const QString &paletteId, int styleId);

    // ---- Studio Palettes (cross-document JSON files) --------------------
    static QString studioPalettesDir();
    static QVector<KisLinkedPalette> loadStudioPalettes();
    static bool saveStudioPalette(const KisLinkedPalette &palette);

Q_SIGNALS:
    void sigPalettesChanged(KisImage *image);
    void sigActiveSwatchChanged(const QString &paletteId, int styleId);
    void sigRequestEditStyle(KisImage *image, const QString &paletteId, int styleId);

private:
    explicit KisLinkedPaletteManager(QObject *parent = nullptr);

    KisPaintDeviceSP ensureIndexDevice(KisImageSP image, KisNode *layer, int frameId);
    KisPaintDeviceSP loadIndexDeviceIfPresent(KisImageSP image, KisNode *layer, int frameId);
    void persistIndexDevice(KisImageSP image, KisNode *layer, int frameId, KisPaintDeviceSP idxDev);
    QRect recolorPaintLayer(KisImageSP image,
                            KisPaintLayer *layer,
                            const KisLinkedPalette &palette,
                            int styleIdFilter,
                            KUndo2Command *undoParent,
                            bool currentFrameOnly);

    mutable QRecursiveMutex m_mutex;
    QString m_activePaletteId;
    int m_activeStyleId {0};
    /// (layerUuid -> (frameId -> sparse Alpha16 KisPaintDevice holding quint16 styleId))
    QHash<QString, QHash<int, KisPaintDeviceSP>> m_indexBuffers;
};

#endif // KIS_LINKED_PALETTE_H
