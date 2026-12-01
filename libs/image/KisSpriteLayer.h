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
#include <QTransform>

#include "kis_paint_layer.h"

class QDomElement;
class KUndo2Command;

/**
 * A layer whose keyframes show drawings of a "drawing set": an ordinary
 * animated paint layer elsewhere in the document (often in a hidden
 * library group), where each keyframe is one drawing. Keyframe k of the
 * sprite layer says "from here on, show the set's drawing at set frame d".
 *
 * It IS a paint layer: each keyframe holds a copy of its drawing, and two
 * keyframes showing the same drawing are cloned frames (one copy). So
 * rendering, timeline, onion skins, playback and saving all work as for a
 * paint layer, and stock Krita opens the file as a plain animated layer.
 * The link (set uuid + which drawing each keyframe shows) is saved as extra
 * attributes that stock Krita ignores.
 *
 * Live link, both ways, after every stroke / undo (image modified):
 * - a drawing edited in the set is copied again into the keyframes that show it;
 * - a sprite keyframe painted on directly is written back into its drawing in
 *   the set, and from there to every keyframe / sprite layer showing it.
 * Which side changed is told by per-frame sequence numbers, remembered after
 * every sync and every frame switch (so the first stroke after scrubbing counts).
 *
 * Pose (OpenToonz Animate tool / Harmony pegs): the layer's own scalar
 * channels PositionX/Y, RotationZ (degrees), ScaleX/Y (percent, negative =
 * flipped) place the drawing without changing it. In Animate mode,
 * original() is the current frame's drawing rendered through the pose (from
 * the untouched drawing every time, crisp or smooth), and the Move tool keys
 * the position. In Edit Drawing mode the pose is not shown and moves / paint
 * change the drawing itself. Pivot: the drawing's bounds centre, on the pixel
 * grid, so moves, flips and 90 degree turns are exact.
 * ponytail: the paint device keeps the unposed drawings, so stock Krita shows
 * sprites unposed (and warns about the unknown channels).
 *
 * Drawings are identified by their keyframe time in the set.
 * ponytail: moving a set's keyframes re-points the sprites at whatever now
 * sits at the old time; give drawings ids if that bites.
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
    /// Remove the pose keys at `time`.
    void clearPoseKeys(int time, KUndo2Command *parent);
    bool hasPoseKeyAt(int time) const;

    /**
     * Skins: draw from another drawing set. Each keyframe keeps "the same
     * drawing", matched by name, else by position in the set.
     */
    void switchDrawingSet(KisNodeSP set);

    // rendering and the Move tool see the posed drawing (Animate mode)
    KisPaintDeviceSP original() const override;

    /// Posed in Animate mode at the current frame (what you see is moved,
    /// turned or flipped away from the drawing's own pixels).
    bool isPosed() const;
    /// Posed: strokes must go through the temporary target (wash mode), so
    /// they can be mapped back through the pose when merged.
    bool supportsNonIndirectPainting() const override;
    void mergeToLayerThreaded(KisNodeSP layer, KUndo2Command *parentCommand, const KUndo2MagicString &transactionText,
                              int timedID, QVector<KisRunnableStrokeJobData *> *jobs) override;

protected:
    /// Posed: carry each drawing pixel back from where the pose shows it.
    void writeMergeData(KisPainter *painter, KisPaintDeviceSP src, const QRect &rc) override;

public:
    /// The posed bounds without rendering the pose (the update walker asks on the GUI thread).
    QRect amortizedProjectionRectForCleanupInChangePass() const override;
    qint32 x() const override;
    qint32 y() const override;
    void setX(qint32 x) override;
    void setY(qint32 y) override;
    KisKeyframeChannel *requestKeyframeChannel(const QString &id) override;
    bool supportsKeyframeChannel(const QString &id) override;

    KisNodeSP clone() const override { return KisNodeSP(new KisSpriteLayer(*this)); }
    QIcon icon() const override;
    void setImage(KisImageWSP image) override;

    /// The drawing set (a paint layer of the same image).
    void setDrawingSet(KisNodeSP set);
    KisNodeSP drawingSet() const;
    QString drawingSetUuid() const { return m_setUuid; }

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

    /// Copy `drawing` from the set into every keyframe of this layer showing it.
    void refreshDrawing(int drawing);

    /// Copy every drawing again (also those that look unchanged).
    void resyncAll();

    /// .kra: write / read the link attributes on the layer element.
    void saveSpriteAttributes(QDomElement &element) const;
    void loadSpriteAttributes(const QDomElement &element);
    static bool isSpriteElement(const QDomElement &element);

private:
    void resolvePending() const;
    KisPaintDeviceSP drawingPixels(int drawing) const;
    void syncChanged();
    bool pushBackEdit();
    void rememberCurrent();
    int setFrameIdOf(int drawing) const;
    void invalidateTimes(const QList<int> &times);
    void slotImageModified();
    void watchPoseChannel(KisKeyframeChannel *channel);
    void poseChanged();
    KisPaintDeviceSP renderPosed(KisPaintDeviceSP src, const Pose &pose) const;
    /// Animate mode with pose keys: the pose at `time` (identity: not posed).
    bool posedAt(int time, Pose *pose) const;
    bool m_mergePosed {false};
    QPointF pivotFor(const QRect &bounds) const;
    QPointF m_pivot;
    bool m_hasPivot {false};
    QTransform m_mergeFwd;               ///< drawing -> canvas, fixed for one merge
    /// The pose as rendered: Crisp flips / quarter turns move by whole pixels.
    Pose gridPose(const Pose &pose, bool *quarter = nullptr) const;

    QString m_setUuid;
    mutable KisNodeWSP m_set;
    /// frameID of a sprite keyframe -> drawing it shows (append-only: frame
    /// ids are never reused, so undo/redo of keyframes keeps it valid)
    mutable QHash<int, int> m_frameDrawing;
    /// time -> drawing, from a file or a copy, until keyframes exist to map
    mutable QMap<int, int> m_pending;
    /// set frameID -> set device sequence number when last copied
    QHash<int, int> m_seenSeq;
    /// own frameID -> own device sequence number after our last write / look
    QHash<int, int> m_ownSeq;
    QMetaObject::Connection m_imageConnection;
    QMetaObject::Connection m_timeConnection;
    bool m_syncQueued {false};

    Mode m_mode {Animate};
    Sampling m_sampling {Crisp};
    QAtomicInt m_poseRevision {0};
    struct PosedKey {
        int time {-1}, frameId {-1}, seq {-1}, revision {-1}, sampling {-1};
        bool operator==(const PosedKey &o) const {
            return time == o.time && frameId == o.frameId && seq == o.seq
                && revision == o.revision && sampling == o.sampling;
        }
    };
    mutable QMutex m_posedMutex;
    mutable PosedKey m_posedKey;
    mutable KisPaintDeviceSP m_posed;      ///< null: the pose is identity

    friend class KisSpriteLayerTest;
};

typedef KisSharedPtr<KisSpriteLayer> KisSpriteLayerSP;

#endif
