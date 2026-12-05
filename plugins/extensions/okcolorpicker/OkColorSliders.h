/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OK_COLOR_SLIDERS_H
#define OK_COLOR_SLIDERS_H

#include "OkColorSpace.h"

#include <QColor>
#include <QHash>
#include <QStringList>
#include <QVector>
#include <QWidget>

class OkValuesTooltip : public QWidget
{
    Q_OBJECT
public:
    explicit OkValuesTooltip(QWidget *parent = nullptr);
    void showValues(const QStringList &lines, const QPoint &globalPos);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QFont valueFont() const;
    QStringList m_lines;
};

class OkGradientSlider : public QWidget
{
    Q_OBJECT
public:
    explicit OkGradientSlider(const QString &channelId, const QString &label,
                              double minVal, double maxVal, QWidget *parent = nullptr);

    QString channelId() const { return m_channelId; }
    double value() const { return m_value; }
    void setValue(double v);
    void setRange(double minVal, double maxVal);
    void setLabel(const QString &label);
    void setGradientColors(const QVector<QColor> &colors);

Q_SIGNALS:
    void valueChanged(double v);
    void valueDragging();
    void dragEnded();

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;

private:
    void updateFromX(double x);

    QString m_channelId;
    QString m_label;
    double m_min = 0.0;
    double m_max = 100.0;
    double m_value = 0.0;
    QVector<QColor> m_colors;
    bool m_dragging = false;
};

class OkColorSliders : public QWidget
{
    Q_OBJECT
public:
    explicit OkColorSliders(QWidget *parent = nullptr);

    void setColorSpace(OkColorSpace space);
    void setColor(double v1, double v2, double v3, double v4);

Q_SIGNALS:
    void colorChanged(double v1, double v2, double v3);
    void alternateValueChanged(double v4);
    void valueDragging();
    void dragEnded();

private:
    void rebuildLayout();
    void updateGradients();
    void onSliderMoved(const QString &ch, double val);

    OkColorSpace m_space = OkColorSpace::OkHSL;
    double m_v1 = 0.0;
    double m_v2 = 50.0;
    double m_v3 = 50.0;
    double m_v4 = 50.0;
    bool m_updating = false;

    QHash<QString, OkGradientSlider *> m_sliders;
};

#endif // OK_COLOR_SLIDERS_H
