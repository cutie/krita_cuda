/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CUTOUT_DECORATION_H
#define CUTOUT_DECORATION_H

#include "CutoutModel.h"

#include <QVector>
#include <kis_canvas_decoration.h>

class CutoutDecoration : public KisCanvasDecoration
{
    Q_OBJECT
public:
    explicit CutoutDecoration(QPointer<KisView> view);
    ~CutoutDecoration() override = default;

    void setBoxes(const QVector<CutoutBox> &boxes);
    const QVector<CutoutBox> &boxes() const { return m_boxes; }

    void setInteractive(bool interactive);
    bool isInteractive() const { return m_interactive; }

    void setHoveredBoxId(qint64 id);
    qint64 hoveredBoxId() const { return m_hoveredId; }

    /**
     * Hit-test a canvas widget point against the currently displayed cutouts.
     * Returns index in boxes() (smallest containing box wins), or -1 if none.
     */
    int hitTestWidgetPoint(const QPointF &widgetPos,
                           const KisCoordinatesConverter *converter,
                           KisImageSP image) const;

protected:
    void drawDecoration(QPainter &gc,
                        const QRectF &updateArea,
                        const KisCoordinatesConverter *converter,
                        KisCanvas2 *canvas) override;

private:
    QVector<CutoutBox> m_boxes;
    bool m_interactive = false;
    qint64 m_hoveredId = -1;
};

#endif // CUTOUT_DECORATION_H
