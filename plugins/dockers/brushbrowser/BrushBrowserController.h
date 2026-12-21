/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BRUSH_BROWSER_CONTROLLER_H
#define BRUSH_BROWSER_CONTROLLER_H

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QString>

#include "BrushBrowserStore.h"
#include "BrushPresetRegistry.h"

class KisViewManager;
class QDialog;
class BrushBrowserWidget;

class BrushBrowserController : public QObject
{
    Q_OBJECT
public:
    static BrushBrowserController *instance();

    BrushBrowserStore *store() const { return m_store; }
    BrushPresetRegistry *registry() const { return m_registry; }

    void ensureLoaded();
    void saveStore(QString *errorOut = nullptr);

    // Hotkey & UI settings
    int tapWindowMs() const { return m_tapWindowMs; }
    void setTapWindowMs(int ms);

    bool wrapOnFourthTap() const { return m_wrapOnFourthTap; }
    void setWrapOnFourthTap(bool wrap);

    bool skipEmptySlots() const { return m_skipEmptySlots; }
    void setSkipEmptySlots(bool skip);

    bool activatePrevOnSecondPress() const { return m_activatePrevOn2nd; }
    void setActivatePrevOnSecondPress(bool on);

    bool showFloatingMessage() const { return m_showMessage; }
    void setShowFloatingMessage(bool on);

    bool showHotkeyBadges() const { return m_showHotkeyBadges; }
    void setShowHotkeyBadges(bool on);

    // UI preferences shared across windows
    bool listMode() const { return m_listMode; }
    void setListMode(bool v);

    int iconSize() const { return m_iconSize; }
    void setIconSize(int v);

    bool sidebarVisible() const { return m_sidebarVisible; }
    void setSidebarVisible(bool v);

    bool followActive() const { return m_followActive; }
    void setFollowActive(bool v);

    bool hotkeyPanelVisible() const { return m_hotkeyPanelVisible; }
    void setHotkeyPanelVisible(bool v);

    // Preset activation helpers
    bool activatePreset(KisViewManager *vm, const QString &presetName, bool showPopup = false, const QString &nodeId = QString());
    bool openBrushEditor(KisViewManager *vm, const QString &presetName);
    QString currentPresetName(KisViewManager *vm) const;

    // Native multi-tap bank trigger (called by the 21 KisActions)
    void handleBankTrigger(KisViewManager *vm, int row, int modBank);

    // Floating pop-out unified browser+hotkeys window (non-modal, live)
    void openPopoutWindow(KisViewManager *vm);

Q_SIGNALS:
    void settingsChanged();
    void activePresetHintChanged(const QString &presetName, const QString &nodeId);

private:
    explicit BrushBrowserController(QObject *parent = nullptr);
    void loadSettings();
    void saveSettings() const;
    QString defaultStorePath() const;

    BrushBrowserStore *m_store = nullptr;
    BrushPresetRegistry *m_registry = nullptr;
    bool m_loaded = false;

    // Multi-tap state machine
    int m_lastRow = -1;
    int m_lastModBank = -1;
    int m_tapCount = 0;
    QElapsedTimer m_sinceLastTap;
    QString m_prevPresetName;

    // Preferences
    int m_tapWindowMs = 400;
    bool m_wrapOnFourthTap = true;
    bool m_skipEmptySlots = false;
    bool m_activatePrevOn2nd = false;
    bool m_showMessage = false;
    bool m_showHotkeyBadges = true;

    bool m_listMode = false;
    int m_iconSize = 72;
    bool m_sidebarVisible = true;
    bool m_followActive = true;
    bool m_hotkeyPanelVisible = false;

    QPointer<QDialog> m_popoutDialog;
    QPointer<BrushBrowserWidget> m_popoutWidget;
};

#endif // BRUSH_BROWSER_CONTROLLER_H
