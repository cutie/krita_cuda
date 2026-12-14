/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "CutoutDecoration.h"

#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QWidget>
#include <limits>

#include <kis_canvas2.h>
#include <kis_coordinates_converter.h>

namespace {

void drawBadge(QPainter &gc, const QPointF &pos, const QString &text,
               const QColor &bg, const QColor &fg, const QColor &border)
{
    QFont f = gc.font();
    f.setPointSizeF(9.0);
    f.setBold(true);
    gc.setFont(f);

    const QFontMetricsF fm(f);
    const QRectF textRect = fm.boundingRect(text);
    const qreal padX = 6.0;
    const qreal padY = 2.0;
    const QRectF pill(pos.x(), pos.y(), textRect.width() + padX * 2.0, fm.height() + padY * 2.0);

    QPainterPath path;
    path.addRoundedRect(pill, 4.0, 4.0);
    gc.fillPath(path, bg);
    if (border.alpha() > 0) {
        gc.setPen(QPen(border, 1.0));
        gc.drawPath(path);
    }
    gc.setPen(fg);
    gc.drawText(pill, Qt::AlignCenter, text);
}

} // namespace

CutoutDecoration::CutoutDecoration(QPointer<KisView> view)
    : KisCanvasDecoration(QStringLiteral("gumdrops_cutouts"), view)
{
    setPriority(120);
    setVisible(false);
}

void CutoutDecoration::setBoxes(const QVector<CutoutBox> &boxes)
{
    m_boxes = boxes;
    if (view() && view()->canvasBase()) {
        view()->canvasBase()->updateCanvas();
    }
}

void CutoutDecoration::setInteractive(bool interactive)
{
    if (m_interactive == interactive) return;
    m_interactive = interactive;
    if (!interactive) {
        m_hoveredId = -1;
    }
    if (view() && view()->canvasBase()) {
        view()->canvasBase()->updateCanvas();
    }
}

void CutoutDecoration::setHoveredBoxId(qint64 id)
{
    if (m_hoveredId == id) return;
    m_hoveredId = id;
    if (view() && view()->canvasBase()) {
        view()->canvasBase()->updateCanvas();
    }
}

int CutoutDecoration::hitTestWidgetPoint(const QPointF &widgetPos,
                                         const KisCoordinatesConverter *converter,
                                         KisImageSP image) const
{
    if (!converter || !image || m_boxes.isEmpty()) return -1;
    const QRectF frame = resolveCutoutFrame(image);
    if (frame.isEmpty()) return -1;

    const QPointF imgPt = converter->widgetToImage(widgetPos);
    int bestIdx = -1;
    double bestArea = std::numeric_limits<double>::max();
    for (int i = 0; i < m_boxes.size(); ++i) {
        const QRectF r = cutoutImageRect(m_boxes[i], frame);
        if (r.contains(imgPt)) {
            const double area = r.width() * r.height();
            if (area < bestArea) {
                bestArea = area;
                bestIdx = i;
            }
        }
    }
    return bestIdx;
}

void CutoutDecoration::drawDecoration(QPainter &gc,
                                      const QRectF & /*updateArea*/,
                                      const KisCoordinatesConverter *converter,
                                      KisCanvas2 *canvas)
{
    if (!converter || !canvas || !canvas->image()) return;
    const QRectF frame = resolveCutoutFrame(canvas->image());
    if (frame.isEmpty()) return;

    gc.save();
    gc.setRenderHint(QPainter::Antialiasing, true);

    const QTransform imgToWidget = converter->imageToWidgetTransform();

    for (const CutoutBox &b : m_boxes) {
        const QRectF imgRect = cutoutImageRect(b, frame);
        const QPolygonF poly = imgToWidget.map(QPolygonF(imgRect));
        const bool hovered = m_interactive && (b.id == m_hoveredId);

        QColor stroke;
        QColor fill;
        Qt::PenStyle penStyle = Qt::SolidLine;

        if (b.isOpen()) {
            stroke = b.benchRounds > 0 ? QColor(148, 163, 184, 210) : QColor(34, 211, 238, 220);
            fill = hovered ? QColor(34, 211, 238, 42) : QColor(34, 211, 238, 14);
            if (b.benchRounds > 0) penStyle = Qt::DashLine;
        } else {
            stroke = b.isDeveloped() ? QColor(34, 211, 238, 180) : QColor(245, 158, 11, 220);
            fill = hovered ? QColor(245, 158, 11, 44) : QColor(245, 158, 11, 14);
            if (!b.isDeveloped() && !b.done) penStyle = Qt::DashLine;
        }

        // Subtle dark outer halo for contrast on white sketch sheets
        QPen haloPen(QColor(0, 0, 0, 140), hovered ? 5.0 : 4.0, penStyle, Qt::SquareCap, Qt::MiterJoin);
        haloPen.setCosmetic(true);
        gc.setPen(haloPen);
        gc.setBrush(fill);
        gc.drawPolygon(poly);

        QPen pen(stroke, hovered ? 2.5 : 2.0, penStyle, Qt::SquareCap, Qt::MiterJoin);
        pen.setCosmetic(true);
        gc.setPen(pen);
        gc.setBrush(Qt::NoBrush);
        gc.drawPolygon(poly);

        // Screen-space top-left badge (always upright regardless of canvas rotation)
        const QRectF wBounds = poly.boundingRect();
        QString label;
        if (b.isOpen()) {
            label = QStringLiteral("%1w").arg(b.wumpasDisplay());
            if (b.benchRounds > 0) label += QStringLiteral(" zzz");
        } else {
            label = b.done ? QStringLiteral("WON ✓") : QStringLiteral("WON");
        }
        if (!b.shortid.isEmpty()) {
            label += QStringLiteral(" · %1").arg(b.shortid);
        } else {
            label += QStringLiteral(" · #%1").arg(b.id);
        }

        const QColor badgeBg = b.isOpen()
            ? (b.benchRounds > 0 ? QColor(39, 39, 42, 230) : QColor(8, 145, 178, 235))
            : QColor(180, 83, 9, 235);
        const QPointF badgePos(wBounds.left(), qMax(4.0, wBounds.top() - 22.0));
        drawBadge(gc, badgePos, label, badgeBg, Qt::white, QColor(0, 0, 0, 120));

        if (!b.note.isEmpty()) {
            QString noteText = b.note;
            if (noteText.size() > 36) {
                noteText = noteText.left(35) + QStringLiteral("…");
            }
            drawBadge(gc,
                      QPointF(wBounds.left(), wBounds.bottom() + 4.0),
                      noteText,
                      QColor(24, 24, 27, 220),
                      QColor(228, 228, 231),
                      QColor(63, 63, 70, 200));
        }
    }

    // Interactive mode HUD banner at top center
    if (m_interactive) {
        const QString hud = m_boxes.isEmpty()
            ? QStringLiteral("CUTOUT MODE — no cutouts on this document · Esc to exit")
            : QStringLiteral("CUTOUT MODE (%1) — click a box to moderate / extract · Esc to exit").arg(m_boxes.size());
        QFont f = gc.font();
        f.setPointSizeF(9.5);
        f.setBold(true);
        const QFontMetricsF fm(f);
        const qreal w = fm.horizontalAdvance(hud) + 16.0;
        const qreal canvasW = canvas->canvasWidget() ? canvas->canvasWidget()->width() : 800.0;
        drawBadge(gc,
                  QPointF(qMax(12.0, (canvasW - w) * 0.5), 10.0),
                  hud,
                  QColor(24, 24, 27, 235),
                  QColor(103, 232, 249),
                  QColor(34, 211, 238, 180));
    }

    gc.restore();
}
