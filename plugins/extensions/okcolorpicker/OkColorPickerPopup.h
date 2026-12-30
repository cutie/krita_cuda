/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OK_COLOR_PICKER_POPUP_H
#define OK_COLOR_PICKER_POPUP_H

#include "OkColorSpace.h"

#include <KisLinkedPalette.h>
#include <kis_image.h>
#include <kis_types.h>
#include <QColor>
#include <QElapsedTimer>
#include <QKeySequence>
#include <QList>
#include <QPointer>
#include <QRect>
#include <QTimer>
#include <QWidget>
#include <memory>

class QLabel;
class KisViewManager;
class OkColorWheel;
class OkColorSliders;
class OkValuesTooltip;
class OkShopStrokeSession;

class OkCanvasColorOverlay : public QWidget
{
    Q_OBJECT
public:
    explicit OkCanvasColorOverlay(QWidget *parent = nullptr);
    void setColor(const QColor &c);
    void toggleOverlay(KisViewManager *vm);
    bool isOverlayVisible() const { return isVisible(); }

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QColor m_color{128, 128, 128};
};

class OkColorValueOverlay : public QObject
{
    Q_OBJECT
public:
    explicit OkColorValueOverlay(KisViewManager *vm, QObject *parent = nullptr);
    ~OkColorValueOverlay() override;

protected:
    bool eventFilter(QObject *obj, QEvent *ev) override;

private Q_SLOTS:
    void slotTick();

private:
    void updateAtCursor();
    QStringList formatColor(const QColor &c) const;

    QPointer<KisViewManager> m_vm;
    OkValuesTooltip *m_tooltip = nullptr;
    QTimer m_pollTimer;
    bool m_ctrlHeld = false;
    bool m_suppressed = false;
    OkColorSpace m_cachedSpace = OkColorSpace::OkHSL;
};

class OkColorPickerPopup : public QWidget
{
    Q_OBJECT
public:
    explicit OkColorPickerPopup(KisViewManager *vm, QWidget *parent = nullptr);
    ~OkColorPickerPopup() override;

    void showAtCursor(const QRect &avoidScreenRect = QRect(), int gap = 64);
    void toggleRingMode();
    void toggleCanvasOverlay();
    void shopLastStroke();
    void shopPaletteStyle(const QString &paletteId, int styleId, const QRect &avoidScreenRect = QRect());

protected:
    void keyPressEvent(QKeyEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private Q_SLOTS:
    void onWheelChanged(double v1, double v2, double v3);
    void onSlidersChanged(double v1, double v2, double v3);
    void onAlternateValueChanged(double v4);
    void onValueDragging();
    void onDragEnded();
    void flushApply();
    void checkFocus();

private:
    struct CycleEntry {
        OkColorSpace space;
        OkPickerStyle style;
        OkRingMode ring;
    };

    void loadSettings();
    void loadKritaColor();
    void updateAllWidgets();
    void applyToKrita();
    void applyNow();
    void cycleColorSpace(bool reverse);
    void showModeToast(const QString &text);
    void fillSelection();
    QRect docRectToGlobal(const QRect &docRect) const;
    bool matchesSpawnShortcut(QKeyEvent *event) const;
    QVector<CycleEntry> parseCycleOrder() const;
    QStringList currentReadoutLines() const;

    QPointer<KisViewManager> m_vm;
    OkColorWheel *m_wheel = nullptr;
    OkColorSliders *m_sliders = nullptr;
    OkValuesTooltip *m_tooltip = nullptr;
    OkCanvasColorOverlay *m_canvasOverlay = nullptr;
    QLabel *m_toast = nullptr;
    QTimer m_toastTimer;
    QTimer m_applyTimer;
    QTimer m_tooltipTimer;

    OkColorSpace m_space = OkColorSpace::OkHSL;
    OkPickerStyle m_style = OkPickerStyle::RingSquare;
    OkRingMode m_ringMode = OkRingMode::Hue;
    bool m_showValuesOnDrag = false;

    double m_v1 = 0.0;
    double m_v2 = 50.0;
    double m_v3 = 50.0;
    double m_v4 = 50.0;

    bool m_updating = false;
    bool m_dragging = false;
    bool m_applyPending = false;
    std::shared_ptr<OkShopStrokeSession> m_shopSession;
    std::shared_ptr<OkShopStrokeSession> m_lastShopSession;

    struct PaletteShopState {
        bool active {false};
        KisImageSP image;
        KisLinkedPalette origPalette;
        KisLinkedPalette livePalette;
        int styleId {0};
        QColor origColor;
        QColor pendingColor;
        bool cancelled {false};
    };
    PaletteShopState m_paletteShop;
    void finishPaletteShop();

    QElapsedTimer m_lastSTap;
    QElapsedTimer m_lastFill;
    int m_fillDebounceMs = 180;
    QList<QKeySequence> m_spawnShortcuts;
};

#endif // OK_COLOR_PICKER_POPUP_H
