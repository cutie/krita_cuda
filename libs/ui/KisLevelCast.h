/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KIS_LEVEL_CAST_H
#define KIS_LEVEL_CAST_H

#include <QImage>
#include <QList>
#include <QMimeData>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>

#include "kis_types.h"
#include "kritaui_export.h"

class KisViewManager;
class KisSpriteLayer;

/**
 * OpenToonz-compatible Scene Cast & Level View manager backed by a single
 * stock-Krita-compatible .kra document:
 *
 * - Levels live inside a hidden, collapsed, non-pass-through KisGroupLayer
 *   named "__Levels__" under image->rootLayer().
 * - Child Levels (KisPaintLayer for single-layer cel levels, KisGroupLayer
 *   for multi-layer symbols) stay individually visible=true so CUDA GPU
 *   painting works natively in Level View (Isolation Mode) and multi-layer
 *   symbols composite cleanly.
 * - Virtual Cast folders are stored in the "krita-cuda/level-cast" JSON
 *   document annotation (preserved verbatim by vanilla Krita).
 * - TFrameId drawing labels ("1", "2a", "2b", ...) reuse "krita-cuda/drawing-names".
 */
class KRITAUI_EXPORT KisLevelCast
{
public:
    static constexpr const char *MIME_LEVEL = "application/x-krita-level";
    static constexpr const char *MIME_DRAWINGS = "application/x-krita-level-drawing";
    static constexpr const char *LEVELS_GROUP_NAME = "__Levels__";
    static constexpr const char *CAST_ANNOTATION = "krita-cuda/level-cast";

    /// Backing __Levels__ group lookup / creation
    static KisGroupLayerSP findLevelsRoot(KisImageSP image);
    static KisGroupLayerSP ensureLevelsRoot(KisImageSP image);
    static bool isLevelsRoot(const KisNode *node);
    static bool isInsideLevelsRoot(const KisNode *node);

    /// Virtual Cast folder tree (root folder is "")
    static QStringList folders(KisImageSP image);
    static void createFolder(KisImageSP image, const QString &folderPath);
    static void renameFolder(KisImageSP image, const QString &oldPath, const QString &newPath);
    static void removeFolder(KisImageSP image, const QString &folderPath);
    static QString levelFolder(KisImageSP image, const QString &levelUuid);
    static void moveLevelToFolder(KisImageSP image, const QString &levelUuid, const QString &folderPath);

    /// Level discovery & metadata
    static QList<KisNodeSP> allLevels(KisImageSP image);
    static QList<KisNodeSP> levelsInFolder(KisImageSP image, const QString &folderPath, bool recursive = false);
    static QList<int> levelDrawings(KisNodeSP levelNode);
    static QString drawingLabel(KisImageSP image, KisNodeSP levelNode, int drawing, int ordinalZeroBased = -1);
    static QImage drawingThumbnail(KisNodeSP levelNode, int drawing, int size = 64);
    static int levelUsageCount(KisImageSP image, const QString &levelUuid);
    static bool isSymbolLevel(const KisNode *levelNode);

    /// Level creation & cleanup
    static KisPaintLayerSP createPaintLevel(KisImageSP image,
                                            const QString &name,
                                            const QString &folderPath = QString());
    static KisGroupLayerSP createSymbolLevel(KisImageSP image,
                                             const QString &name,
                                             const QString &folderPath = QString(),
                                             const QList<KisNodeSP> &sourceNodes = {});
    /// OpenToonz Collapse: bundle selected scene layers into a reusable Sub-Xsheet inside __Levels__,
    /// expose it as a single column in-place, and remove the original collapsed scene layers (undoable).
    static KisNodeSP collapseToSubXsheet(KisImageSP image,
                                         const QList<KisNodeSP> &sourceNodes,
                                         const QString &name,
                                         const QString &folderPath = QString());
    static int addDrawingToLevel(KisImageSP image, KisNodeSP levelNode, bool duplicateFromTime = false, int sourceTime = -1);
    static int removeUnusedLevels(KisImageSP image);

    /// Exposure onto Scene / Xsheet / Timeline (or directly inside an open Sub-Xsheet when targetContainer is set).
    /// If targetSprite is non-null and bound to levelNode, exposes drawings at startFrame on it.
    /// Otherwise creates a new KisSpriteLayer bound to levelNode and exposes drawings at startFrame.
    static KisNodeSP exposeLevel(KisImageSP image,
                                 KisNodeSP levelNode,
                                 int startFrame,
                                 KisSpriteLayer *targetSprite = nullptr,
                                 const QList<int> &drawings = {},
                                 KisNodeSP insertAbove = nullptr,
                                 KisNodeSP targetContainer = nullptr);

    /// Drag-and-drop MIME payload helpers
    struct DragPayload {
        QString rootUuid;
        QString levelUuid;
        QList<int> drawings; // empty for MIME_LEVEL (expose all drawings)
        bool valid = false;
    };
    static QMimeData *createLevelMime(KisImageSP image, KisNodeSP levelNode);
    static QMimeData *createDrawingsMime(KisImageSP image, KisNodeSP levelNode, const QList<int> &drawings);
    static bool hasLevelMime(const QMimeData *mime);
    static DragPayload decodeMime(const QMimeData *mime);
};

/**
 * Dual-cursor Scene View <-> Level View state machine (emulating OpenToonz TFrameHandle).
 * Entering Level View saves the Scene playhead, isolates the Level node (full CUDA painting!),
 * and seeks to the requested drawing frame. Exiting restores the Scene playhead & active layer.
 */
class KRITAUI_EXPORT KisLevelViewController : public QObject
{
    Q_OBJECT
public:
    static KisLevelViewController *instance();

    bool isInLevelView(KisImageSP image) const;
    KisNodeSP activeLevel(KisImageSP image) const;
    int savedSceneTime(KisImageSP image) const;
    QImage parentSnapshot(KisImageSP image) const;
    bool isRefBgEnabled() const { return m_refBgEnabled; }
    void setRefBgEnabled(bool enabled) { m_refBgEnabled = enabled; }

    void enterLevelView(KisViewManager *vm, KisNodeSP levelNode, int drawingTime);
    void switchLevelDrawing(KisViewManager *vm, KisNodeSP levelNode, int drawingTime);
    void exitLevelView(KisViewManager *vm, bool restoreSceneTime = true);

Q_SIGNALS:
    void sigLevelViewChanged(bool inLevelView, KisNodeSP levelNode, int drawingTime);

private:
    explicit KisLevelViewController(QObject *parent = nullptr);
    ~KisLevelViewController() override = default;

    struct Frame {
        KisNodeWSP levelNode;
        int savedTime = 0;
        KisNodeWSP savedNode;
        QImage parentSnapshot;
    };
    struct State {
        bool active = false;
        int savedSceneTime = 0;
        KisNodeWSP savedSceneNode;
        KisNodeWSP levelNode;
        int currentDrawing = 0;
        QImage parentSnapshot;
        QVector<Frame> parentStack;
    };
    QHash<const KisImage *, State> m_states;
    bool m_refBgEnabled = false;
};

#endif // KIS_LEVEL_CAST_H
