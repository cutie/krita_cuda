/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "CutoutOverlayPlugin.h"
#include "CutoutDecoration.h"
#include "CutoutPopover.h"
#include "CutoutSyncClient.h"

#include <QCursor>
#include <QEvent>
#include <QIcon>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QWidget>

#include <kpluginfactory.h>
#include <kundo2magicstring.h>

#include <KoCanvasController.h>
#include <KisDocument.h>
#include <KisMainWindow.h>
#include <KisPart.h>
#include <KisView.h>
#include <KisViewManager.h>
#include <commands/kis_set_global_selection_command.h>
#include <kis_action.h>
#include <kis_canvas2.h>
#include <kis_coordinates_converter.h>
#include <kis_default_bounds.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <KisImageResolutionProxy.h>
#include <kis_paint_device.h>
#include <kis_paint_layer.h>
#include <kis_painter.h>
#include <kis_pixel_selection.h>
#include <kis_selection.h>
#include <kis_undo_adapter.h>

K_PLUGIN_FACTORY_WITH_JSON(CutoutOverlayPluginFactory,
                           "kritacutoutoverlay.json",
                           registerPlugin<CutoutOverlayPlugin>();)

CutoutOverlayPlugin::CutoutOverlayPlugin(QObject *parent, const QVariantList &)
    : KisActionPlugin(parent)
    , m_client(new CutoutSyncClient(this))
    , m_popover(new CutoutPopover())
{
    m_toggleAct = createAction(QStringLiteral("gumdrops_cutouts_toggle"));
    m_toggleAct->setCheckable(true);
    connect(m_toggleAct, &KisAction::toggled, this, &CutoutOverlayPlugin::slotToggleOverlay);

    m_interactAct = createAction(QStringLiteral("gumdrops_cutouts_interact"));
    m_interactAct->setCheckable(true);
    connect(m_interactAct, &KisAction::toggled, this, &CutoutOverlayPlugin::slotToggleInteractive);

    KisAction *refreshAct = createAction(QStringLiteral("gumdrops_cutouts_refresh"));
    connect(refreshAct, &KisAction::triggered, this, &CutoutOverlayPlugin::slotRefresh);

    KisAction *nextAct = createAction(QStringLiteral("gumdrops_cutouts_next"));
    connect(nextAct, &KisAction::triggered, this, &CutoutOverlayPlugin::slotZoomNext);

    connect(m_client, &CutoutSyncClient::shortIdResolved, this, &CutoutOverlayPlugin::slotShortIdResolved);
    connect(m_client, &CutoutSyncClient::cutoutsUpdated, this, &CutoutOverlayPlugin::slotCutoutsUpdated);
    connect(m_client, &CutoutSyncClient::adminActionCompleted, this, &CutoutOverlayPlugin::slotAdminActionCompleted);
    connect(m_client, &CutoutSyncClient::errorOccurred, this, &CutoutOverlayPlugin::slotSyncError);

    connect(m_popover, &CutoutPopover::zoomRequested, this, &CutoutOverlayPlugin::zoomToCutout);
    connect(m_popover, &CutoutPopover::selectRequested, this, &CutoutOverlayPlugin::selectCutout);
    connect(m_popover, &CutoutPopover::extractRequested, this, &CutoutOverlayPlugin::extractCutoutToNewDoc);
    connect(m_popover, &CutoutPopover::adminActionRequested, m_client, &CutoutSyncClient::callAdminAction);
    connect(m_popover, &CutoutPopover::linkCopied, this, [this](const QString &) {
        toast(QStringLiteral("Copied cutout link to clipboard"));
    });

    if (viewManager() && viewManager()->mainWindow()) {
        connect(viewManager()->mainWindow(), &KisMainWindow::activeViewChanged,
                this, &CutoutOverlayPlugin::slotActiveViewChanged);
    }
}

CutoutOverlayPlugin::~CutoutOverlayPlugin()
{
    detachInputFilter();
    delete m_popover;
    m_popover = nullptr;
}

void CutoutOverlayPlugin::toast(const QString &msg)
{
    if (viewManager()) {
        viewManager()->showFloatingMessage(msg, QIcon(), 2500);
    }
}

KisView *CutoutOverlayPlugin::activeKisView() const
{
    if (!viewManager() || !viewManager()->mainWindow()) return nullptr;
    return viewManager()->mainWindow()->activeView();
}

CutoutDecoration *CutoutOverlayPlugin::ensureDecoration(KisView *view)
{
    if (!view || !view->canvasBase()) return nullptr;
    auto it = m_decorations.find(view);
    if (it != m_decorations.end() && it.value()) {
        return it.value().data();
    }
    KisCanvasDecorationSP deco(new CutoutDecoration(view));
    view->canvasBase()->addDecoration(deco);
    auto *raw = static_cast<CutoutDecoration *>(deco.data());
    m_decorations.insert(view, raw);
    connect(view, &QObject::destroyed, this, [this, view]() {
        m_decorations.remove(view);
    });
    return raw;
}

void CutoutOverlayPlugin::attachInputFilter(KisView *view)
{
    detachInputFilter();
    if (!view || !view->canvasBase()) return;
    QWidget *w = view->canvasBase()->canvasWidget();
    if (!w) return;
    w->setMouseTracking(true);
    w->installEventFilter(this);
    m_filteredCanvasWidget = w;
}

void CutoutOverlayPlugin::detachInputFilter()
{
    if (m_filteredCanvasWidget) {
        m_filteredCanvasWidget->removeEventFilter(this);
        m_filteredCanvasWidget->unsetCursor();
        m_filteredCanvasWidget = nullptr;
    }
}

void CutoutOverlayPlugin::slotToggleOverlay(bool checked)
{
    m_overlayVisible = checked;
    if (!checked && m_interactive) {
        m_interactAct->setChecked(false);
    }
    for (auto it = m_decorations.begin(); it != m_decorations.end(); ++it) {
        if (it.value()) {
            it.value()->setVisible(checked);
        }
    }
    if (checked) {
        syncActiveView(true);
    } else {
        m_popover->hide();
    }
}

void CutoutOverlayPlugin::slotToggleInteractive(bool checked)
{
    m_interactive = checked;
    if (checked && !m_overlayVisible) {
        m_toggleAct->setChecked(true);
    }
    for (auto it = m_decorations.begin(); it != m_decorations.end(); ++it) {
        if (it.value()) {
            it.value()->setInteractive(checked);
        }
    }
    KisView *v = activeKisView();
    if (checked) {
        attachInputFilter(v);
        syncActiveView(true);
    } else {
        detachInputFilter();
        m_popover->hide();
    }
}

void CutoutOverlayPlugin::slotRefresh()
{
    m_client->fetchCutouts();
    syncActiveView(false);
    toast(QStringLiteral("Refreshing Gumdrops cutouts…"));
}

void CutoutOverlayPlugin::slotActiveViewChanged()
{
    m_nextIdx = 0;
    m_popover->hide();
    KisView *v = activeKisView();
    if (m_interactive) {
        attachInputFilter(v);
    }
    if (m_overlayVisible) {
        syncActiveView(!m_client->hasFetchedCutouts());
    }
}

void CutoutOverlayPlugin::syncActiveView(bool fetchIfNeeded)
{
    KisView *v = activeKisView();
    if (!v || !v->document()) return;

    CutoutDecoration *deco = ensureDecoration(v);
    if (!deco) return;
    deco->setVisible(m_overlayVisible);
    deco->setInteractive(m_interactive);

    const QString docPath = v->document()->path();
    const QString uuid = resolveDocumentSyncUuid(docPath);
    if (uuid.isEmpty()) {
        deco->setBoxes({});
        return;
    }

    const QString shortid = m_client->cachedShortIdForUuid(uuid);
    if (shortid.isEmpty()) {
        m_client->resolveUuid(uuid);
    }
    if (fetchIfNeeded || !m_client->hasFetchedCutouts()) {
        m_client->fetchCutouts();
    }
    if (!shortid.isEmpty() && m_client->hasFetchedCutouts()) {
        deco->setBoxes(m_client->cutoutsForShortId(shortid));
    }
}

void CutoutOverlayPlugin::slotShortIdResolved(const QString & /*uuid*/, const QString & /*shortid*/)
{
    if (m_overlayVisible) {
        syncActiveView(false);
    }
}

void CutoutOverlayPlugin::slotCutoutsUpdated()
{
    if (!m_overlayVisible) return;
    syncActiveView(false);
}

void CutoutOverlayPlugin::slotAdminActionCompleted(bool ok, const QString &message)
{
    if (ok) {
        toast(QStringLiteral("Cutout updated (%1)").arg(message));
    } else {
        toast(QStringLiteral("Cutout action failed: %1").arg(message));
    }
}

void CutoutOverlayPlugin::slotSyncError(const QString &message)
{
    toast(message);
}

void CutoutOverlayPlugin::slotZoomNext()
{
    KisView *v = activeKisView();
    if (!v) return;
    if (!m_overlayVisible) {
        m_toggleAct->setChecked(true);
    }
    CutoutDecoration *deco = ensureDecoration(v);
    if (!deco || deco->boxes().isEmpty()) {
        toast(QStringLiteral("No cutouts on this document"));
        return;
    }
    const QVector<CutoutBox> &boxes = deco->boxes();
    const CutoutBox &box = boxes[m_nextIdx % boxes.size()];
    m_nextIdx = (m_nextIdx + 1) % boxes.size();
    zoomToCutout(box);
}

void CutoutOverlayPlugin::zoomToCutout(const CutoutBox &box)
{
    KisView *v = activeKisView();
    if (!v || !v->canvasBase() || !v->image()) return;
    KisCanvas2 *canvas = v->canvasBase();
    const KisCoordinatesConverter *conv = canvas->coordinatesConverter();
    if (!conv || !canvas->canvasController()) return;

    const QRectF frame = resolveCutoutFrame(v->image());
    const QRectF imgRect = cutoutImageRect(box, frame);
    // Add 15% breathing room around the cutout
    const qreal padX = imgRect.width() * 0.15;
    const qreal padY = imgRect.height() * 0.15;
    const QRectF padded = imgRect.adjusted(-padX, -padY, padX, padY);
    const QRect widgetRect = conv->imageToWidget(padded).toAlignedRect();
    if (!widgetRect.isEmpty()) {
        canvas->canvasController()->zoomTo(widgetRect);
    }
}

void CutoutOverlayPlugin::selectCutout(const CutoutBox &box)
{
    KisView *v = activeKisView();
    if (!v || !v->image()) return;
    KisImageSP img = v->image();

    const QRectF frame = resolveCutoutFrame(img);
    const QRect rect = cutoutImageRect(box, frame).toAlignedRect().intersected(img->bounds());
    if (rect.isEmpty()) return;

    KisSelectionSP sel = new KisSelection(new KisDefaultBounds(img),
                                          toQShared(new KisImageResolutionProxy(img)));
    sel->pixelSelection()->select(rect, MAX_SELECTED);
    sel->updateProjection(rect);

    img->undoAdapter()->addCommand(new KisSetGlobalSelectionCommand(img, sel));
    toast(QStringLiteral("Selected cutout #%1 (%2×%3)").arg(box.id).arg(rect.width()).arg(rect.height()));
}

void CutoutOverlayPlugin::extractCutoutToNewDoc(const CutoutBox &box)
{
    KisView *v = activeKisView();
    if (!v || !v->image() || !viewManager()->mainWindow()) return;
    KisImageSP srcImg = v->image();

    const QRectF frame = resolveCutoutFrame(srcImg);
    const QRect rect = cutoutImageRect(box, frame).toAlignedRect().intersected(srcImg->bounds());
    if (rect.isEmpty()) {
        toast(QStringLiteral("Cutout rect is empty"));
        return;
    }

    KisPaintDeviceSP srcProj = srcImg->projection();
    if (!srcProj) return;

    KisDocument *newDoc = KisPart::instance()->createDocument();
    const QString title = box.shortid.isEmpty()
        ? QStringLiteral("cutout_%1").arg(box.id)
        : QStringLiteral("cutout_%1").arg(box.shortid);
    newDoc->newImage(title,
                     rect.width(),
                     rect.height(),
                     srcImg->colorSpace(),
                     KoColor(Qt::transparent, srcImg->colorSpace()),
                     KisConfig::RASTER_LAYER,
                     1,
                     QString(),
                     srcImg->xRes());

    KisImageSP dstImg = newDoc->image();
    if (dstImg) {
        KisPaintLayerSP layer = new KisPaintLayer(dstImg, title, OPACITY_OPAQUE_U8);
        KisPainter gc(layer->paintDevice());
        gc.bitBlt(0, 0, srcProj, rect.x(), rect.y(), rect.width(), rect.height());
        gc.end();
        dstImg->addNode(layer, dstImg->rootLayer());
        dstImg->initialRefreshGraph();
    }

    viewManager()->mainWindow()->addViewAndNotifyLoadingCompleted(newDoc);
    toast(QStringLiteral("Extracted cutout #%1 to new document (%2×%3)")
              .arg(box.id).arg(rect.width()).arg(rect.height()));
}

bool CutoutOverlayPlugin::eventFilter(QObject *obj, QEvent *event)
{
    if (!m_interactive || obj != m_filteredCanvasWidget) {
        return KisActionPlugin::eventFilter(obj, event);
    }

    KisView *v = activeKisView();
    if (!v || !v->canvasBase() || !v->image()) {
        return KisActionPlugin::eventFilter(obj, event);
    }
    CutoutDecoration *deco = ensureDecoration(v);
    if (!deco) {
        return KisActionPlugin::eventFilter(obj, event);
    }

    if (event->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (ke->key() == Qt::Key_Escape) {
            m_interactAct->setChecked(false);
            return true;
        }
        return false;
    }

    if (event->type() == QEvent::MouseMove) {
        auto *me = static_cast<QMouseEvent *>(event);
        const int idx = deco->hitTestWidgetPoint(me->position(), v->canvasBase()->coordinatesConverter(), v->image());
        deco->setHoveredBoxId(idx >= 0 ? deco->boxes()[idx].id : -1);
        if (m_filteredCanvasWidget) {
            m_filteredCanvasWidget->setCursor(idx >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
        }
        return false;
    }

    if (event->type() == QEvent::MouseButtonPress) {
        auto *me = static_cast<QMouseEvent *>(event);
        if (me->button() == Qt::LeftButton) {
            const int idx = deco->hitTestWidgetPoint(me->position(), v->canvasBase()->coordinatesConverter(), v->image());
            if (idx >= 0) {
                const CutoutBox &box = deco->boxes()[idx];
                m_popover->showForBox(box, m_client->serverBaseUrl(), me->globalPosition().toPoint());
                return true;
            }
        }
        return false;
    }

    return KisActionPlugin::eventFilter(obj, event);
}

#include "CutoutOverlayPlugin.moc"
