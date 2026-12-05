/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PEEK_PLUGIN_H
#define PEEK_PLUGIN_H

#include <QTimer>
#include <QWidget>
#include <KisActionPlugin.h>

class PeekLabel : public QWidget
{
    Q_OBJECT
public:
    explicit PeekLabel(QWidget *parent = nullptr);
    void showAt(const QPoint &globalPos, const QString &title, const QString &meta);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QString m_title;
    QString m_meta;
};

class BrushSizePeekLabel : public QWidget
{
    Q_OBJECT
public:
    explicit BrushSizePeekLabel(QWidget *parent = nullptr);
    void showSizeAt(const QPoint &globalPos, qreal sizePx);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QString m_text;
};

class PeekPlugin : public KisActionPlugin
{
    Q_OBJECT
public:
    PeekPlugin(QObject *parent, const QVariantList &);
    ~PeekPlugin() override;

protected:
    bool eventFilter(QObject *obj, QEvent *event) override;

private Q_SLOTS:
    void slotLayerPeekTick();
    void slotCanvasResourceChanged(int key, const QVariant &value);

private:
    int watchedKey() const;
    void stopLayerPeek();

    bool m_held = false;
    QTimer m_layerTimer;
    QTimer m_brushHideTimer;
    PeekLabel *m_layerLabel = nullptr;
    BrushSizePeekLabel *m_brushLabel = nullptr;
};

#endif // PEEK_PLUGIN_H
