/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_SPRITE_LAYER_H
#define KIS_SPRITE_LAYER_H

#include <QHash>
#include <QMap>
#include <QPointer>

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

    friend class KisSpriteLayerTest;
};

typedef KisSharedPtr<KisSpriteLayer> KisSpriteLayerSP;

#endif
