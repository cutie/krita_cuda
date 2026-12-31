/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_SPRITE_LAYER_H
#define KIS_SPRITE_LAYER_H

#include <QAtomicInt>
#include <QHash>
#include <QMap>
#include <QMutex>
#include <QPointer>
#include <QRecursiveMutex>
#include <QTransform>

#include "kis_paint_layer.h"

class QDomElement;
class KUndo2Command;
class KisGroupLayer;

/**
 * OpenToonz-aligned reusable Sprite / Multi-Layer Symbol layer for Krita:
 *
 * - Drawing Set (OpenToonz TXshSimpleLevel OR TXshChildLevel Sub-Xsheet):
 *   Points to either an ordinary animated KisPaintLayer (single-layer cel level)
 *   or an animated KisGroupLayer (multi-layer symbol: lineart + color + shadow).
 *   For KisPaintLayer sets, drawings are tracked by stable physical frameID so
 *   re-timing/moving keyframes in the drawing set never breaks sprite exposures.
 *   For KisGroupLayer sets, exposures map parent frame -> child timeline frame.
 *
 * - Zero-copy runtime + 100% stock .kra compatibility:
 *   At runtime, KisSpriteLayer's own KisPaintDevice holds lightweight empty
 *   exposure stubs (preserving stock Krita timeline holds & clone indicators
 *   with zero duplicate pixel tiles). original() resolves directly from the
 *   drawing set (and applies pose/peg transforms in a single pass, CUDA-accelerated
 *   in Smooth mode). Painting on a single-layer sprite writes directly into the
 *   drawing set with atomic native Undo/Redo.
 *   At .kra save time, materializeForSave() populates stock Krita cloned frames
 *   so vanilla Krita opens the file with full rendered animation intact.
 *
 * - Pegbars & Per-Drawing Attachment Hooks (OpenToonz TStageObjectTree + HookSet):
 *   A sprite can optionally parent to another KisSpriteLayer (Pegbar chain) or
 *   attach to a per-drawing hook H1..H8 on a parent layer (including hand-drawn
 *   frame-by-frame layers). Ancestor transforms compose into one QTransform so
 *   pixels are resampled only once (zero double-blurring).
 */
class KRITAIMAGE_EXPORT KisSpriteLayer : public KisPaintLayer
{
    Q_OBJECT
public:
    KisSpriteLayer(KisImageWSP image, const QString &name, quint8 opacity, const KoColorSpace *cs);
    KisSpriteLayer(const KisSpriteLayer &rhs);
    ~KisSpriteLayer() override;

    /// A keyframe that shows nothing until the next keyframe.
    static constexpr int NoDrawing = -2;
    static constexpr int MaxHookIndex = 8;

    enum Mode { Animate = 0, EditDrawing = 1 };
    enum Sampling { Crisp = 0, Smooth = 1 };

    /// Where the drawing sits at a frame (identity: 0, 0, 0, 100, 100).
    struct Pose {
        qreal x {0}, y {0}, rotation {0}, scaleX {100}, scaleY {100};
        bool isIdentity() const;
        bool operator==(const Pose &o) const;
    };
    static QList<QString> poseChannelIds();
    /// The pose as an image-space transform of a drawing with these bounds
    /// (pivot: the bounds centre on the pixel grid).
    static QTransform poseTransform(const Pose &pose, const QRect &drawingBounds);
    /// The pose as an image-space transform around `pivot`.
    static QTransform poseTransform(const Pose &pose, const QPointF &pivot);
    /// The centre of `bounds` on the pixel grid (the pivot a sprite starts with).
    static QPointF boundsPivot(const QRect &bounds);
    /// The pose whose transform is `t` (position, rotation, scale, flip;
    /// shear and perspective are dropped).
    static Pose poseFromTransform(const QTransform &t, const QRect &drawingBounds);
    static Pose poseFromTransform(const QTransform &t, const QPointF &pivot);
    /// What the pose turns, flips and scales around: fixed once the sprite is
    /// first posed (so growing the drawing never moves it), else the shown
    /// drawing's bounds centre.
    QPointF pivot() const;
    /// Move the pivot (undoable through `parent`). Every pose key now turns,
    /// flips and scales around the new point.
    void setPivot(const QPointF &pivot, KUndo2Command *parent);

    Mode mode() const { return m_mode; }
    void setMode(Mode mode);
    Sampling sampling() const { return m_sampling; }
    void setSampling(Sampling sampling);

    Pose poseAt(int time) const;
    /// Key one pose value (a pose channel id) at `time`. Undoable via `parent`.
    void setPoseValue(const QString &channelId, int time, qreal value, KUndo2Command *parent);
    /// Key the whole pose at `time`.
    void setPose(int time, const Pose &pose, KUndo2Command *parent);
    void beginPoseBatch();
    void endPoseBatch(int time);
    /// Remove the pose keys at `time`.
    void clearPoseKeys(int time, KUndo2Command *parent);
    bool hasPoseKeyAt(int time) const;

    /**
     * Skins: draw from another drawing set. Each keyframe keeps "the same
     * drawing", matched by name, else by position in the set.
     */
    void switchDrawingSet(KisNodeSP set);

    /// True when drawingSet() is a KisGroupLayer (OpenToonz TXshChildLevel multi-layer symbol).
    bool isSymbolGroup() const;

    /// Phase 3B: Pegbar parenting & per-drawing attachment hooks (H1..H8).
    /// parentHookIndex == 0 means pure Pegbar parenting; 1..8 attaches pivot to parent's hook H_k.
    void setParentPeg(KisNodeSP parent, int parentHookIndex = 0);
    KisNodeSP parentPeg() const;
    QString parentPegUuid() const { return m_parentUuid; }
    int parentHookIndex() const { return m_parentHook; }

    /// Full composed world transform at `time` (local pose * ancestor pegbars + parent hook).
    QTransform worldTransformAt(int time, const QRect &localBounds, int depth = 0) const;

    /// Per-drawing attachment hooks (H1..H8) stored in document annotation "krita-cuda/drawing-hooks".
    static QPointF drawingHook(KisImageSP image, const QString &setUuid, int drawing, int hookIndex, bool *found = nullptr);
    static void setDrawingHook(KisImageSP image, const QString &setUuid, int drawing, int hookIndex, const QPointF &pos);
    static void clearDrawingHook(KisImageSP image, const QString &setUuid, int drawing, int hookIndex);
    static QMap<int, QPointF> drawingHooks(KisImageSP image, const QString &setUuid, int drawing);

    // rendering and the Move tool see the posed drawing (Animate mode)
    KisPaintDeviceSP original() const override;
    KisPaintDeviceSP cachedOnionSkinProjection() const override;

    /// Posed in Animate mode at the current frame (or inherited from a parent peg/hook).
    bool isPosed() const;
    /// Strokes go through the temporary target so they write directly into the drawing set
    /// (and inverse-map through pose/peg transform when posed).
    bool supportsNonIndirectPainting() const override;
    void mergeToLayerThreaded(KisNodeSP layer, KUndo2Command *parentCommand, const KUndo2MagicString &transactionText,
                              int timedID, QVector<KisRunnableStrokeJobData *> *jobs) override;

protected:
    /// Posed: carry each drawing pixel back from where the pose shows it.
    void writeMergeData(KisPainter *painter, KisPaintDeviceSP src, const QRect &rc) override;

public:
    /// The posed bounds without rendering the pose (the update walker asks on the GUI thread).
    QRect amortizedProjectionRectForCleanupInChangePass() const override;
    QRect amortizedProjectionBoundsAtTime(int time, int depth = 0) const;
    qint32 x() const override;
    qint32 y() const override;
    void setX(qint32 x) override;
    void setY(qint32 y) override;
    KisKeyframeChannel *requestKeyframeChannel(const QString &id) override;
    bool supportsKeyframeChannel(const QString &id) override;

    KisNodeSP clone() const override { return KisNodeSP(new KisSpriteLayer(*this)); }
    QIcon icon() const override;
    void setImage(KisImageWSP image) override;

    /// The drawing set (an animated KisPaintLayer OR KisGroupLayer symbol of the same image).
    void setDrawingSet(KisNodeSP set);
    KisNodeSP drawingSet() const;
    QString drawingSetUuid() const { return m_setUuid; }
    /// Default paint target inside a Sub-Xsheet when painting directly on its column:
    /// prefers a visible paint layer named "Line" (case-insensitive), else top-most visible paint layer.
    KisNodeSP masterPaintLayer() const;

    /// Set-frame times of the set's drawings (its keyframe times), sorted.
    QList<int> drawings() const;
    /// The drawing shown at `time`: a set frame, NoDrawing, or -1 (no
    /// keyframe yet / detached).
    int drawingAt(int time) const;

    /**
     * Show drawing `drawing` (a set keyframe time, or NoDrawing for an empty
     * keyframe) from `time` on: makes or replaces the keyframe at `time`.
     * Undoable through `parent`.
     */
    void showDrawing(int time, int drawing, KUndo2Command *parent);

    /// The drawing's pixels, fitted into size x size (keeps aspect).
    QImage drawingThumbnail(int drawing, int size) const;

    /**
     * Drawing names live in the document (annotation "krita-cuda/drawing-names",
     * JSON {set uuid: {set frame: name}}), so every sprite of a set shares
     * them and stock Krita keeps them. Empty name = unnamed.
     */
    static QString drawingName(KisImageSP image, const QString &setUuid, int drawing);
    static void setDrawingName(KisImageSP image, const QString &setUuid, int drawing, const QString &name);

    /// Invalidate cached references for `drawing` and mark showing frames dirty.
    void refreshDrawing(int drawing);

    /// Invalidate cached references and mark all frames dirty.
    void resyncAll();

    /// Materialize a stock-Krita-compatible KisPaintDevice with cloned frames
    /// populated from the drawing set (used at .kra save time so vanilla Krita
    /// opens sprites/symbols as normal animated paint layers while runtime stays zero-copy).
    KisPaintDeviceSP materializeForSave() const;

    /// .kra: write / read the link attributes on the layer element.
    void saveSpriteAttributes(QDomElement &element) const;
    void loadSpriteAttributes(const QDomElement &element);
    static bool isSpriteElement(const QDomElement &element);

    /// Resolve the sprite's rendered device at an arbitrary `time` (used by nested symbols & onion skins).
    KisPaintDeviceSP resolveDeviceAtTime(int time, int depth = 0) const;

private:
    void resolvePending() const;
    KisPaintDeviceSP drawingPixels(int drawing, int depth = 0) const;
    KisPaintDeviceSP drawingPixelsBySetFrameId(int setFrameId) const;
    KisPaintDeviceSP compositeGroupAtTime(KisGroupLayer *group, int childTime, int depth = 0) const;
    quint64 groupSequenceHash(KisGroupLayer *group, int depth = 0) const;
    QRect unposedDrawingBounds(int time, int depth = 0) const;
    KisPaintDeviceSP resolveUnposedDevice(int time, int depth = 0) const;
    int setFrameIdAt(int time) const;
    int drawingTimeOfSetFrame(int setFrameId) const;
    void syncChanged();
    int setFrameIdOf(int drawing) const;
    void invalidateTimes(const QList<int> &times);
    void invalidateSetFrame(int setFrameId);
    void notifyDependentSprites(int time, int depth = 0);
    void slotImageModified();
    void watchPoseChannel(KisKeyframeChannel *channel);
    void poseChanged(int time = -1, int depth = 0);
    mutable QRect m_lastPosedBounds;
    QAtomicInt m_poseBatchDepth {0};
    QAtomicInt m_poseUpdatePending {0};
    KisPaintDeviceSP renderTransform(KisPaintDeviceSP src, const QTransform &fwd, bool exactGrid) const;
    KisPaintDeviceSP renderPosed(KisPaintDeviceSP src, const Pose &pose) const;
    bool hasAnyLocalPoseKey() const;
    bool isExactGridTransform(const QTransform &t) const;
    quint64 parentTransformHash(int time, int depth = 0) const;
    /// Animate mode with pose keys or parent peg/hook: true if non-identity world transform.
    bool posedAt(int time, Pose *pose) const;
    bool m_mergePosed {false};
    int m_mergeSetFrameId {-1};
    QPointF pivotFor(const QRect &bounds) const;
    QPointF m_pivot;
    bool m_hasPivot {false};
    QTransform m_mergeFwd;               ///< drawing -> canvas, fixed for one merge
    /// The pose as rendered: Crisp flips / quarter turns move by whole pixels.
    Pose gridPose(const Pose &pose, bool *quarter = nullptr) const;

    mutable QRecursiveMutex m_mapMutex;
    QString m_setUuid;
    mutable KisNodeWSP m_set;
    /// For KisPaintLayer sets: own sprite frameID -> drawing set's stable physical frameID (or NoDrawing).
    /// For KisGroupLayer sets: own sprite frameID -> child timeline frame d >= 0 (or NoDrawing).
    mutable QHash<int, int> m_frameToSetFrameId;
    /// time -> drawing (set keyframe time), from .kra load or copy, until both channels are ready
    mutable QMap<int, int> m_pending;
    /// last observed sequenceNumber / group hash of drawingSet for zero-copy dirty notification
    quint64 m_lastSetSeq {0};

    /// Phase 3B: optional parent Pegbar / parent layer + attachment hook (0 = pegbar only, 1..8 = H1..H8)
    QString m_parentUuid;
    mutable KisNodeWSP m_parentPeg;
    int m_parentHook {0};

    QMetaObject::Connection m_imageConnection;
    QMetaObject::Connection m_timeConnection;

    Mode m_mode {Animate};
    Sampling m_sampling {Crisp};
    bool m_detaching {false};
    QAtomicInt m_poseRevision {0};
    struct PosedKey {
        int time {-1}, ownFrameId {-1}, setFrameId {-1}, revision {-1}, sampling {-1}, mode {-1};
        quint64 seq {0};
        quint64 parentHash {0};
        bool operator==(const PosedKey &o) const {
            return time == o.time && ownFrameId == o.ownFrameId && setFrameId == o.setFrameId
                && seq == o.seq && parentHash == o.parentHash && revision == o.revision
                && sampling == o.sampling && mode == o.mode;
        }
    };
    mutable QMutex m_posedMutex;
    mutable PosedKey m_posedKey;
    mutable KisPaintDeviceSP m_posed;      ///< cached resolved (and optionally posed) device

    /// Cached exactBounds per setFrameId (keyed by setFrameId, validated by set sequenceNumber/hash)
    mutable QMutex m_boundsMutex;
    mutable QHash<int, QPair<quint64, QRect>> m_unposedBoundsCache;

    /// Cached onion skin projection for zero-copy sprite layers
    struct OnionKey {
        int time {-1}, configSeq {-1}, poseRev {-1};
        quint64 setSeq {0};
        bool operator==(const OnionKey &o) const {
            return time == o.time && configSeq == o.configSeq && poseRev == o.poseRev && setSeq == o.setSeq;
        }
    };
    mutable QMutex m_onionMutex;
    mutable OnionKey m_onionKey;
    mutable KisPaintDeviceSP m_onionProj;

    friend class KisSpriteLayerTest;
};

typedef KisSharedPtr<KisSpriteLayer> KisSpriteLayerSP;

#endif
