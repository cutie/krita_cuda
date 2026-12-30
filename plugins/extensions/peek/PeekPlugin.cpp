/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "PeekPlugin.h"

#include <QApplication>
#include <QCursor>
#include <QFontMetrics>
#include <QKeyEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <cmath>

#include <KConfigGroup>
#include <KSharedConfig>
#include <kpluginfactory.h>

#include <KoCanvasResourceProvider.h>
#include <KoColor.h>
#include <KoCompositeOpRegistry.h>
#include <KisViewManager.h>
#include <kis_canvas2.h>
#include <kis_canvas_resource_provider.h>
#include <kis_coordinates_converter.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_layer.h>
#include <kis_node.h>
#include <kis_paint_device.h>

K_PLUGIN_FACTORY_WITH_JSON(PeekPluginFactory, "kritapeek.json", registerPlugin<PeekPlugin>();)

namespace {

QString shorthandPath(const QStringList &parts, int maxChars = 52)
{
    if (parts.isEmpty()) return {};
    const QString sep = QStringLiteral(" \u25B8 ");
    QString full = parts.join(sep);
    if (full.length() <= maxChars || parts.size() == 1) {
        return full;
    }
    QStringList keep{parts.last()};
    for (int i = parts.size() - 2; i >= 0; --i) {
        QStringList cand = keep;
        cand.prepend(parts[i]);
        QString s = (i > 0) ? (QStringLiteral("\u2026") + sep + cand.join(sep)) : cand.join(sep);
        if (s.length() > maxChars) break;
        keep = cand;
    }
    if (keep.size() < parts.size()) {
        return QStringLiteral("\u2026") + sep + keep.join(sep);
    }
    return keep.join(sep);
}

KisNodeSP hitTestNode(KisNodeSP parent, int px, int py)
{
    if (!parent) return nullptr;
    for (KisNodeSP child = parent->lastChild(); child; child = child->prevSibling()) {
        if (!child->visible() || child->isFakeNode()) continue;
        if (qobject_cast<KisGroupLayer *>(child.data())) {
            if (KisNodeSP hit = hitTestNode(child, px, py)) {
                return hit;
            }
            continue;
        }
        if (!qobject_cast<KisLayer *>(child.data())) continue;
        KisPaintDeviceSP dev = child->projection();
        if (!dev) dev = child->paintDevice();
        if (!dev) continue;
        if (!dev->extent().contains(px, py)) continue;
        KoColor c;
        if (dev->pixel(px, py, &c) && c.opacityU8() > 0) {
            return child;
        }
    }
    return nullptr;
}

QPoint clampToScreen(const QPoint &pt, const QSize &sz)
{
    QScreen *scr = QApplication::screenAt(pt);
    if (!scr) scr = QApplication::primaryScreen();
    if (!scr) return pt;
    const QRect g = scr->availableGeometry();
    int x = qBound(g.left() + 4, pt.x(), g.right() - sz.width() - 4);
    int y = qBound(g.top() + 4, pt.y(), g.bottom() - sz.height() - 4);
    return QPoint(x, y);
}

} // namespace

// ---------------------------------------------------------------------------
// PeekLabel
// ---------------------------------------------------------------------------

PeekLabel::PeekLabel(QWidget *parent)
    : QWidget(parent)
{
    setWindowFlags(Qt::ToolTip | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                   | Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput);
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);
}

void PeekLabel::showAt(const QPoint &globalPos, const QString &title, const QString &meta)
{
    m_title = title;
    m_meta = meta;

    QFont f = font();
    f.setPointSize(10);
    f.setBold(true);
    QFontMetrics fmTitle(f);

    QFont fMeta = font();
    fMeta.setPointSize(9);
    QFontMetrics fmMeta(fMeta);

    const int padX = 10, padY = 6;
    const int w = fmTitle.horizontalAdvance(m_title)
                  + (m_meta.isEmpty() ? 0 : fmMeta.horizontalAdvance(m_meta))
                  + padX * 2;
    const int h = qMax(fmTitle.height(), fmMeta.height()) + padY * 2;
    resize(w, h);

    move(clampToScreen(globalPos + QPoint(18, 18), size()));
    if (!isVisible()) {
        show();
    }
    update();
}

void PeekLabel::paintEvent(QPaintEvent * /*event*/)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    QPainterPath path;
    path.addRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 6.0, 6.0);
    p.fillPath(path, QColor(24, 26, 32, 232));
    p.setPen(QPen(QColor(90, 100, 120, 200), 1.0));
    p.drawPath(path);

    QFont f = font();
    f.setPointSize(10);
    f.setBold(true);
    p.setFont(f);
    QFontMetrics fmTitle(f);

    const int baseline = (height() + fmTitle.ascent() - fmTitle.descent()) / 2;
    int x = 10;
    p.setPen(QColor(240, 242, 248));
    p.drawText(x, baseline, m_title);
    x += fmTitle.horizontalAdvance(m_title);

    if (!m_meta.isEmpty()) {
        QFont fMeta = font();
        fMeta.setPointSize(9);
        p.setFont(fMeta);
        p.setPen(QColor(160, 170, 190));
        p.drawText(x, baseline, m_meta);
    }
}

// ---------------------------------------------------------------------------
// BrushSizePeekLabel
// ---------------------------------------------------------------------------

BrushSizePeekLabel::BrushSizePeekLabel(QWidget *parent)
    : QWidget(parent)
{
    setWindowFlags(Qt::ToolTip | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                   | Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput);
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);
}

void BrushSizePeekLabel::showSizeAt(const QPoint &globalPos, qreal sizePx)
{
    m_text = (sizePx >= 10.0)
                 ? QStringLiteral("%1 px").arg(int(std::round(sizePx)))
                 : QStringLiteral("%1 px").arg(sizePx, 0, 'f', 1);

    QFont f = font();
    f.setPointSize(12);
    f.setBold(true);
    QFontMetrics fm(f);
    resize(fm.horizontalAdvance(m_text) + 10, fm.height() + 8);
    move(clampToScreen(globalPos + QPoint(20, -height() - 10), size()));
    if (!isVisible()) {
        show();
    }
    update();
}

void BrushSizePeekLabel::paintEvent(QPaintEvent * /*event*/)
{
    QPainter p(this);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    QFont f = font();
    f.setPointSize(12);
    f.setBold(true);
    p.setFont(f);
    QFontMetrics fm(f);
    const int x = 5;
    const int y = fm.ascent() + 4;

    p.setPen(QColor(0, 0, 0, 220));
    for (int dx = -2; dx <= 2; ++dx) {
        for (int dy = -2; dy <= 2; ++dy) {
            if (dx == 0 && dy == 0) continue;
            p.drawText(x + dx, y + dy, m_text);
        }
    }
    p.setPen(QColor(255, 255, 255));
    p.drawText(x, y, m_text);
}

// ---------------------------------------------------------------------------
// PeekPlugin
// ---------------------------------------------------------------------------

PeekPlugin::PeekPlugin(QObject *parent, const QVariantList &)
    : KisActionPlugin(parent)
{
    m_layerTimer.setInterval(50);
    connect(&m_layerTimer, &QTimer::timeout, this, &PeekPlugin::slotLayerPeekTick);

    m_brushHideTimer.setSingleShot(true);
    m_brushHideTimer.setInterval(350);
    connect(&m_brushHideTimer, &QTimer::timeout, this, [this]() {
        if (m_brushLabel) m_brushLabel->hide();
    });

    if (viewManager() && viewManager()->canvasResourceProvider()
        && viewManager()->canvasResourceProvider()->resourceManager()) {
        connect(viewManager()->canvasResourceProvider()->resourceManager(),
                &KoCanvasResourceProvider::canvasResourceChanged,
                this, &PeekPlugin::slotCanvasResourceChanged);
    }

    qApp->installEventFilter(this);
}

PeekPlugin::~PeekPlugin()
{
    if (qApp) {
        qApp->removeEventFilter(this);
    }
    delete m_layerLabel;
    delete m_brushLabel;
}

int PeekPlugin::watchedKey() const
{
    KConfigGroup cfg = KSharedConfig::openConfig()->group(QString());
    const QString k = cfg.readEntry(QStringLiteral("gumdrops_peek_key"), QStringLiteral("R")).trimmed().toUpper();
    if (!k.isEmpty()) {
        const QChar c = k.at(0);
        if (c >= QLatin1Char('A') && c <= QLatin1Char('Z')) {
            return Qt::Key_A + (c.unicode() - QLatin1Char('A').unicode());
        }
    }
    return Qt::Key_R;
}

void PeekPlugin::stopLayerPeek()
{
    m_held = false;
    m_layerTimer.stop();
    if (m_layerLabel) {
        m_layerLabel->hide();
    }
}

bool PeekPlugin::eventFilter(QObject * /*obj*/, QEvent *event)
{
    const QEvent::Type t = event->type();
    if (t != QEvent::KeyPress && t != QEvent::KeyRelease && t != QEvent::WindowDeactivate) {
        return false;
    }
    if (t == QEvent::WindowDeactivate) {
        if (m_held) stopLayerPeek();
        return false;
    }

    auto *ke = static_cast<QKeyEvent *>(event);
    if (ke->isAutoRepeat() || ke->key() != watchedKey()) {
        return false;
    }

    if (t == QEvent::KeyPress) {
        if (ke->modifiers() == Qt::NoModifier) {
            m_held = true;
            slotLayerPeekTick();
            m_layerTimer.start();
        }
    } else if (t == QEvent::KeyRelease) {
        stopLayerPeek();
    }
    return false; // never consume: Krita's Select Layer still needs R
}

void PeekPlugin::slotLayerPeekTick()
{
    if (!m_held || !viewManager() || !viewManager()->canvasBase()) {
        stopLayerPeek();
        return;
    }
    KisCanvas2 *canvas = viewManager()->canvasBase();
    KisImageSP image = canvas->image();
    QWidget *cw = canvas->canvasWidget();
    if (!image || !cw || !cw->underMouse()) {
        if (m_layerLabel) m_layerLabel->hide();
        return;
    }

    const QPoint gpos = QCursor::pos();
    const QPointF localPos = cw->mapFromGlobal(gpos);
    const QPointF imgPos = canvas->coordinatesConverter()->widgetToImage(localPos);
    const int px = int(std::floor(imgPos.x()));
    const int py = int(std::floor(imgPos.y()));

    KisNodeSP isoRoot = image->isolationRootNode();
    KisNodeSP hit;
    if (isoRoot) {
        if (qobject_cast<KisGroupLayer *>(isoRoot.data())) {
            hit = hitTestNode(isoRoot, px, py);
        } else if (qobject_cast<KisLayer *>(isoRoot.data())) {
            KisPaintDeviceSP dev = isoRoot->projection();
            if (!dev) dev = isoRoot->paintDevice();
            if (dev && dev->extent().contains(px, py)) {
                KoColor c;
                if (dev->pixel(px, py, &c) && c.opacityU8() > 0) {
                    hit = isoRoot;
                }
            }
        }
    } else {
        hit = hitTestNode(image->root(), px, py);
    }
    if (!hit) {
        if (!m_layerLabel) m_layerLabel = new PeekLabel();
        m_layerLabel->showAt(gpos, QStringLiteral("(empty)"), {});
        return;
    }

    QStringList path;
    KisNodeSP stopAt = isoRoot ? isoRoot->parent() : KisNodeSP();
    for (KisNodeSP cur = hit; cur && cur->parent() && cur != stopAt; cur = cur->parent()) {
        path.prepend(cur->name());
    }
    QString meta;
    const QString op = hit->compositeOpId();
    const int pct = int(std::round(hit->opacity() * 100.0 / 255.0));
    if (op != COMPOSITE_OVER || pct != 100) {
        meta = QStringLiteral(" \u00B7 %1 %2%").arg(op).arg(pct);
    }

    if (!m_layerLabel) m_layerLabel = new PeekLabel();
    m_layerLabel->showAt(gpos, shorthandPath(path), meta);
}

void PeekPlugin::slotCanvasResourceChanged(int key, const QVariant &value)
{
    if (key != KoCanvasResource::Size) {
        return;
    }
    const qreal size = value.toReal();
    const Qt::MouseButtons btns = QApplication::mouseButtons();
    const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
    const bool resizingDrag = ((btns & Qt::LeftButton) && (mods & Qt::ShiftModifier))
                              || (btns & Qt::RightButton);
    if (!resizingDrag) {
        return;
    }
    if (!m_brushLabel) {
        m_brushLabel = new BrushSizePeekLabel();
    }
    m_brushLabel->showSizeAt(QCursor::pos(), size);
    m_brushHideTimer.start();
}

#include "PeekPlugin.moc"
