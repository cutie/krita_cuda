/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef LEVEL_DOCKER_H
#define LEVEL_DOCKER_H

#include <QDockWidget>
#include <QListWidget>
#include <QPointer>
#include <QTimer>
#include <QTreeWidget>

#include <KoCanvasObserverBase.h>
#include <kis_canvas2.h>
#include <kis_types.h>

class QLabel;
class QPushButton;
class QSplitter;
class QToolButton;
class KisViewManager;

class CastFolderTree : public QTreeWidget
{
    Q_OBJECT
public:
    explicit CastFolderTree(QWidget *parent = nullptr);
Q_SIGNALS:
    void levelDroppedOnFolder(const QString &levelUuid, const QString &folderPath);
protected:
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
};

class CastLevelList : public QListWidget
{
    Q_OBJECT
public:
    explicit CastLevelList(QWidget *parent = nullptr);
    void setImageProvider(std::function<KisImageSP()> fn) { m_imgFn = std::move(fn); }
protected:
    void startDrag(Qt::DropActions supportedActions) override;
private:
    std::function<KisImageSP()> m_imgFn;
};

class LevelStripList : public QListWidget
{
    Q_OBJECT
public:
    explicit LevelStripList(QWidget *parent = nullptr);
    void setContextProviders(std::function<KisImageSP()> imgFn,
                             std::function<KisNodeSP()> levelFn)
    {
        m_imgFn = std::move(imgFn);
        m_levelFn = std::move(levelFn);
    }
protected:
    void startDrag(Qt::DropActions supportedActions) override;
private:
    std::function<KisImageSP()> m_imgFn;
    std::function<KisNodeSP()> m_levelFn;
};

/**
 * Dedicated OpenToonz-style Level Docker (Scene Cast + Level Strip),
 * backed by a single stock-Krita-compatible .kra document via KisLevelCast.
 */
class LevelDock : public QDockWidget, public KoCanvasObserverBase
{
    Q_OBJECT
public:
    LevelDock();
    QString observerName() override { return QStringLiteral("LevelDock"); }
    void setCanvas(KoCanvasBase *canvas) override;
    void unsetCanvas() override;

protected:
    void showEvent(QShowEvent *event) override;

private:
    KisImageSP image() const;
    KisViewManager *viewManager() const;
    KisNodeSP selectedLevel() const;
    QString selectedFolder() const;

    void scheduleRefresh();
    void refreshAll();
    void refreshFolders();
    void refreshCast();
    void refreshStrip();
    void refreshBanner();
    QIcon cachedCardIcon(KisNodeSP lvl, int drawing, bool isSymbol);

    void onNewPaintLevel();
    void onNewSymbolLevel();
    void onCollapseSelectedToSubXsheet();
    void onNewFolder();
    void onRemoveUnused();
    void onToggleCastViewMode();
    void onToggleStripOrientation();
    void onCastContextMenu(const QPoint &pos);
    void onFolderContextMenu(const QPoint &pos);
    void onStripContextMenu(const QPoint &pos);
    void onCastItemClicked(QListWidgetItem *item);
    void onCastItemDoubleClicked(QListWidgetItem *item);
    void onStripItemClicked(QListWidgetItem *item);
    void onStripItemDoubleClicked(QListWidgetItem *item);
    void onAddDrawing(bool duplicate);
    void onExposeSelectedLevel();
    void onBackToScene();

    QPointer<KisCanvas2> m_canvas;
    QString m_selectedLevelUuid;
    QString m_selectedFolder;
    bool m_castIconMode {true};
    bool m_stripVertical {false};
    bool m_updating {false};
    bool m_dirtyWhileHidden {false};
    QTimer m_refreshTimer;
    QHash<QString, QPair<quint64, QIcon>> m_thumbCache;

    QWidget *m_bannerWidget {nullptr};
    QLabel *m_bannerLabel {nullptr};
    QPushButton *m_backToSceneBtn {nullptr};

    QSplitter *m_mainSplitter {nullptr};
    QSplitter *m_castSplitter {nullptr};
    CastFolderTree *m_folderTree {nullptr};
    CastLevelList *m_castList {nullptr};
    LevelStripList *m_stripList {nullptr};
    QLabel *m_stripHeader {nullptr};
    QToolButton *m_castViewBtn {nullptr};
    QToolButton *m_stripOrientBtn {nullptr};
};

#endif // LEVEL_DOCKER_H
