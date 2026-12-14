/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CUTOUT_OVERLAY_PLUGIN_H
#define CUTOUT_OVERLAY_PLUGIN_H

#include "CutoutModel.h"

#include <QHash>
#include <QPointer>
#include <QTimer>

#include <KisActionPlugin.h>
#include <KisView.h>

class CutoutDecoration;
class CutoutPopover;
class CutoutSyncClient;
class KisAction;
class QWidget;

class CutoutOverlayPlugin : public KisActionPlugin
{
    Q_OBJECT
public:
    CutoutOverlayPlugin(QObject *parent, const QVariantList &);
    ~CutoutOverlayPlugin() override;

protected:
    bool eventFilter(QObject *obj, QEvent *event) override;

private Q_SLOTS:
    void slotToggleOverlay(bool checked);
    void slotToggleInteractive(bool checked);
    void slotRefresh();
    void slotZoomNext();
    void slotActiveViewChanged();
    void slotShortIdResolved(const QString &uuid, const QString &shortid);
    void slotCutoutsUpdated();
    void slotAdminActionCompleted(bool ok, const QString &message);
    void slotSyncError(const QString &message);

private:
    CutoutDecoration *ensureDecoration(KisView *view);
    void syncActiveView(bool fetchIfNeeded);
    void attachInputFilter(KisView *view);
    void detachInputFilter();
    void toast(const QString &msg);
    KisView *activeKisView() const;

    void zoomToCutout(const CutoutBox &box);
    void selectCutout(const CutoutBox &box);
    void extractCutoutToNewDoc(const CutoutBox &box);

    KisAction *m_toggleAct = nullptr;
    KisAction *m_interactAct = nullptr;
    CutoutSyncClient *m_client = nullptr;
    CutoutPopover *m_popover = nullptr;

    bool m_overlayVisible = false;
    bool m_interactive = false;
    int m_nextIdx = 0;

    QHash<KisView *, QPointer<CutoutDecoration>> m_decorations;
    QPointer<QWidget> m_filteredCanvasWidget;
};

#endif // CUTOUT_OVERLAY_PLUGIN_H
