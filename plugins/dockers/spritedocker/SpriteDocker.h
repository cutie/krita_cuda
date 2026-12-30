/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SPRITE_DOCKER_H
#define SPRITE_DOCKER_H

#include <QDockWidget>
#include <QPointer>
#include <QTimer>

#include <KoCanvasObserverBase.h>
#include <kis_canvas2.h>
#include <KisSpriteLayer.h>

class QButtonGroup;
class QComboBox;
class QDoubleSpinBox;
class QGroupBox;
class QStackedWidget;
class QLabel;
class QListWidget;
class QListWidgetItem;
class QPushButton;
class QToolButton;

/**
 * Sprites docker (see docs/sprite-docker-design.md in the user's dotfiles):
 * the active sprite layer's drawing set / skin, Animate vs Edit Drawing
 * mode, crisp / smooth sampling, the drawing strip (OpenToonz level strip)
 * and the pose at the current frame (OpenToonz Animate tool values).
 */
class SpriteDock : public QDockWidget, public KoCanvasObserverBase
{
    Q_OBJECT
public:
    SpriteDock();
    QString observerName() override { return "SpriteDock"; }
    void setCanvas(KoCanvasBase *canvas) override;
    void unsetCanvas() override;

private:
    KisSpriteLayerSP sprite() const;
    KisImageSP image() const;
    int currentTime() const;
    /// Run `edit(parent)` as one undoable stroke.
    void undoable(const KUndo2MagicString &text, std::function<void(KUndo2Command *)> edit);

    void scheduleRefresh(bool strip);
    void refresh();
    void refreshStrip();
    void refreshPose();
    void refreshInstances();
    void refreshMode();
    /// Every sprite layer showing the same drawing set as the active one.
    QList<KisSpriteLayerSP> instances() const;
    void addInstance();
    void removeInstance();
    void activate(KisNodeSP node);

    void onNodeActivated();
    void onSetChosen(int index);
    void onModeChosen(int id);
    void onDrawingClicked(QListWidgetItem *item);
    void onDrawingDoubleClicked(QListWidgetItem *item);
    void newDrawing(bool duplicate);
    void poseEdited(const QString &channelId, qreal value);
    void flip(bool horizontal);
    void setInterpolation(int mode);
    void setCurveStep(int index);
    void setPivot(const QPointF &pivot);
    void onParentChanged();

    QPointer<KisCanvas2> m_canvas;
    KisSpriteLayerSP m_sprite;
    QTimer m_refreshTimer;
    bool m_stripDirty {true};
    bool m_updating {false};

    QLabel *m_title;
    QComboBox *m_set;
    QButtonGroup *m_mode;
    QComboBox *m_sampling;
    QListWidget *m_strip;
    QListWidget *m_instances;
    QPushButton *m_addInstance, *m_removeInstance;
    QPushButton *m_new, *m_dup, *m_rename;
    QGroupBox *m_poseBox;
    QLabel *m_banner, *m_stripTitle, *m_editInfo;
    QStackedWidget *m_pages;
    QDoubleSpinBox *m_x, *m_y, *m_rotation, *m_scale, *m_pivotX, *m_pivotY;
    QToolButton *m_flipH, *m_flipV, *m_pivotCentre;
    QComboBox *m_interp;
    QComboBox *m_step;
    QComboBox *m_parentPeg;
    QComboBox *m_parentHook;
    QPushButton *m_key, *m_reset;
    QWidget *m_body;
};

#endif
