/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OK_COLOR_WHEEL_H
#define OK_COLOR_WHEEL_H

#include "OkColorSpace.h"

#include <QImage>
#include <QWidget>

class OkColorWheel : public QWidget
{
    Q_OBJECT
public:
    explicit OkColorWheel(QWidget *parent = nullptr);

    void setColorSpace(OkColorSpace space);
    OkColorSpace colorSpace() const { return m_space; }

    void setPickerStyle(OkPickerStyle style);
    OkPickerStyle pickerStyle() const { return m_style; }

    void setRingMode(OkRingMode mode);
    OkRingMode ringMode() const { return m_ringMode; }
    void toggleRingMode();

    void setRingWidthPercent(int pct);
    int ringWidthPercent() const { return m_ringWidthPct; }

    void setColor(double v1, double v2, double v3);

Q_SIGNALS:
    void colorChanged(double v1, double v2, double v3);
    void valueDragging();
    void dragEnded();

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;

private:
    enum class DragTarget { None, Ring, Inner };

    struct Geometry {
        double cx = 0.0;
        double cy = 0.0;
        double outerR = 0.0;
        double innerR = 0.0;
        double sqLeft = 0.0;
        double sqTop = 0.0;
        double sqSize = 0.0;
    };

    Geometry computeGeometry() const;
    void rebuildRingImage();
    void rebuildInnerImage();
    void updateFromPos(const QPointF &pos, DragTarget target);

    OkColorSpace m_space = OkColorSpace::OkHSL;
    OkPickerStyle m_style = OkPickerStyle::RingSquare;
    OkRingMode m_ringMode = OkRingMode::Hue;
    int m_ringWidthPct = 12;

    double m_v1 = 0.0;   // H (0..360) or Lab L (0..100)
    double m_v2 = 50.0;  // S (0..100) or Lab a (-128..128)
    double m_v3 = 50.0;  // L/V (0..100) or Lab b (-128..128)

    QImage m_ringImage;
    QImage m_innerImage;
    bool m_ringDirty = true;
    bool m_innerDirty = true;
    DragTarget m_drag = DragTarget::None;
};

#endif // OK_COLOR_WHEEL_H
