/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "BrushBrowserController.h"

#include "BrushBrowserWidget.h"

#include <QDialog>
#include <QDir>
#include <QIcon>
#include <QPixmap>
#include <QSettings>
#include <QStandardPaths>
#include <QVBoxLayout>

#include <KConfigGroup>
#include <KSharedConfig>
#include <kactioncollection.h>
#include <klocalizedstring.h>

#include <KisResourceLocator.h>
#include <KisView.h>
#include <KisViewManager.h>
#include <kis_canvas_resource_provider.h>
#include <kis_floating_message.h>
#include <kis_paintop_box.h>

BrushBrowserController *BrushBrowserController::instance()
{
    static BrushBrowserController s_instance;
    return &s_instance;
}

BrushBrowserController::BrushBrowserController(QObject *parent)
    : QObject(parent)
{
    m_store = new BrushBrowserStore(defaultStorePath(), this);
    m_registry = new BrushPresetRegistry(this);
    loadSettings();
}

QString BrushBrowserController::defaultStorePath() const
{
    QString base;
    if (auto *loc = KisResourceLocator::instance()) {
        base = loc->resourceLocationBase();
    }
    if (base.isEmpty()) {
        base = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    }
    return QDir(base).filePath(QStringLiteral("gumdrops_brush_browser.json"));
}

void BrushBrowserController::ensureLoaded()
{
    if (m_loaded) {
        return;
    }
    m_loaded = true;
    m_store->setPath(defaultStorePath());

    const bool loaded = m_store->load();
    bool needsSave = false;

    if (!loaded) {
        const QStringList allNames = m_registry->allPresetNames();
        if (!allNames.isEmpty()) {
            m_store->seedInitial(allNames);
            needsSave = true;
        }
    }

    // One-time import of legacy hotkeybrushes assignments from kritarc if JSON has none yet
    if (!m_store->hasLoadedHotkeysFromJson()) {
        KConfigGroup rootCfg = KSharedConfig::openConfig()->group(QString());
        const QString raw = rootCfg.readEntry(QStringLiteral("hotkeybrushes"), QString());
        if (!raw.isEmpty()) {
            const QStringList parts = raw.split(QLatin1Char(','));
            if (m_store->importLegacyHotkeys(parts) > 0) {
                needsSave = true;
            }
        }
    }

    if (needsSave) {
        saveStore();
    }
}

void BrushBrowserController::saveStore(QString *errorOut)
{
    m_store->save(errorOut);
}

void BrushBrowserController::loadSettings()
{
    KConfigGroup cfg = KSharedConfig::openConfig()->group(QStringLiteral("BrushBrowser"));
    const bool hasNativeCfg = cfg.exists();

    if (!hasNativeCfg) {
        // Migrate legacy gumdrops_brushes QSettings and hotkeybrushes kritarc keys on first run
        QSettings legacyUi(QStringLiteral("gumdrops"), QStringLiteral("brush_browser"));
        m_listMode = legacyUi.value(QStringLiteral("list_mode"), false).toBool();
        m_iconSize = qBound(32, legacyUi.value(QStringLiteral("icon_size"), 72).toInt(), 192);
        m_sidebarVisible = legacyUi.value(QStringLiteral("sidebar_visible"), true).toBool();
        m_followActive = legacyUi.value(QStringLiteral("follow_active"), true).toBool();

        KConfigGroup rootCfg = KSharedConfig::openConfig()->group(QString());
        const QString legacyPrev = rootCfg.readEntry(QStringLiteral("hotkeybrushesActivatePrev2ndPress"), QStringLiteral("False"));
        const QString legacyMsg = rootCfg.readEntry(QStringLiteral("hotkeybrushesShowMessage"), QStringLiteral("False"));
        m_activatePrevOn2nd = (legacyPrev.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0);
        m_showMessage = (legacyMsg.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0);
        return;
    }

    m_tapWindowMs = qBound(150, cfg.readEntry(QStringLiteral("tapWindowMs"), 400), 1000);
    m_wrapOnFourthTap = cfg.readEntry(QStringLiteral("wrapOnFourthTap"), true);
    m_skipEmptySlots = cfg.readEntry(QStringLiteral("skipEmptySlots"), false);
    m_activatePrevOn2nd = cfg.readEntry(QStringLiteral("activatePrevOn2nd"), false);
    m_showMessage = cfg.readEntry(QStringLiteral("showFloatingMessage"), false);
    m_showHotkeyBadges = cfg.readEntry(QStringLiteral("showHotkeyBadges"), true);

    m_listMode = cfg.readEntry(QStringLiteral("listMode"), false);
    m_iconSize = qBound(32, cfg.readEntry(QStringLiteral("iconSize"), 72), 192);
    m_sidebarVisible = cfg.readEntry(QStringLiteral("sidebarVisible"), true);
    m_followActive = cfg.readEntry(QStringLiteral("followActive"), true);
    m_hotkeyPanelVisible = cfg.readEntry(QStringLiteral("hotkeyPanelVisible"), false);
}

void BrushBrowserController::saveSettings() const
{
    KConfigGroup cfg = KSharedConfig::openConfig()->group(QStringLiteral("BrushBrowser"));
    cfg.writeEntry(QStringLiteral("tapWindowMs"), m_tapWindowMs);
    cfg.writeEntry(QStringLiteral("wrapOnFourthTap"), m_wrapOnFourthTap);
    cfg.writeEntry(QStringLiteral("skipEmptySlots"), m_skipEmptySlots);
    cfg.writeEntry(QStringLiteral("activatePrevOn2nd"), m_activatePrevOn2nd);
    cfg.writeEntry(QStringLiteral("showFloatingMessage"), m_showMessage);
    cfg.writeEntry(QStringLiteral("showHotkeyBadges"), m_showHotkeyBadges);

    cfg.writeEntry(QStringLiteral("listMode"), m_listMode);
    cfg.writeEntry(QStringLiteral("iconSize"), m_iconSize);
    cfg.writeEntry(QStringLiteral("sidebarVisible"), m_sidebarVisible);
    cfg.writeEntry(QStringLiteral("followActive"), m_followActive);
    cfg.writeEntry(QStringLiteral("hotkeyPanelVisible"), m_hotkeyPanelVisible);
}

void BrushBrowserController::setTapWindowMs(int ms)
{
    const int c = qBound(150, ms, 1000);
    if (m_tapWindowMs == c) return;
    m_tapWindowMs = c;
    saveSettings();
    Q_EMIT settingsChanged();
}

void BrushBrowserController::setWrapOnFourthTap(bool wrap)
{
    if (m_wrapOnFourthTap == wrap) return;
    m_wrapOnFourthTap = wrap;
    saveSettings();
    Q_EMIT settingsChanged();
}

void BrushBrowserController::setSkipEmptySlots(bool skip)
{
    if (m_skipEmptySlots == skip) return;
    m_skipEmptySlots = skip;
    saveSettings();
    Q_EMIT settingsChanged();
}

void BrushBrowserController::setActivatePrevOnSecondPress(bool on)
{
    if (m_activatePrevOn2nd == on) return;
    m_activatePrevOn2nd = on;
    saveSettings();
    Q_EMIT settingsChanged();
}

void BrushBrowserController::setShowFloatingMessage(bool on)
{
    if (m_showMessage == on) return;
    m_showMessage = on;
    saveSettings();
    Q_EMIT settingsChanged();
}

void BrushBrowserController::setShowHotkeyBadges(bool on)
{
    if (m_showHotkeyBadges == on) return;
    m_showHotkeyBadges = on;
    saveSettings();
    Q_EMIT settingsChanged();
}

void BrushBrowserController::setListMode(bool v)
{
    if (m_listMode == v) return;
    m_listMode = v;
    saveSettings();
    Q_EMIT settingsChanged();
}

void BrushBrowserController::setIconSize(int v)
{
    const int c = qBound(32, v, 192);
    if (m_iconSize == c) return;
    m_iconSize = c;
    saveSettings();
    Q_EMIT settingsChanged();
}

void BrushBrowserController::setSidebarVisible(bool v)
{
    if (m_sidebarVisible == v) return;
    m_sidebarVisible = v;
    saveSettings();
    Q_EMIT settingsChanged();
}

void BrushBrowserController::setFollowActive(bool v)
{
    if (m_followActive == v) return;
    m_followActive = v;
    saveSettings();
    Q_EMIT settingsChanged();
}

void BrushBrowserController::setHotkeyPanelVisible(bool v)
{
    if (m_hotkeyPanelVisible == v) return;
    m_hotkeyPanelVisible = v;
    saveSettings();
    Q_EMIT settingsChanged();
}

QString BrushBrowserController::currentPresetName(KisViewManager *vm) const
{
    if (!vm || !vm->canvasResourceProvider()) {
        return {};
    }
    KisPaintOpPresetSP preset = vm->canvasResourceProvider()->currentPreset();
    return preset ? preset->name() : QString();
}

bool BrushBrowserController::activatePreset(KisViewManager *vm, const QString &presetName, bool showPopup, const QString &nodeId)
{
    if (!vm || !vm->paintOpBox() || presetName.isEmpty()) {
        return false;
    }
    KisPaintOpPresetSP preset = m_registry->resolvePreset(presetName);
    if (!preset) {
        return false;
    }
    const QString canonical = preset->name();
    // Emit hint BEFORE resourceSelected() so the synchronous canvasResourceChanged
    // signal sees activePresetName == canonical and preserves activeNodeId.
    Q_EMIT activePresetHintChanged(canonical, nodeId);
    vm->paintOpBox()->resourceSelected(preset);

    if (showPopup) {
        const QString display = m_store->presetDisplayLabel(canonical, nodeId);
        const QIcon icon(m_registry->thumbnailPixmap(canonical, 64));
        vm->showFloatingMessage(
            QStringLiteral("%1").arg(display),
            icon,
            300,
            KisFloatingMessage::Medium);
    }
    return true;
}

bool BrushBrowserController::openBrushEditor(KisViewManager *vm, const QString &presetName)
{
    if (!activatePreset(vm, presetName, false)) {
        return false;
    }
    if (!vm || !vm->actionCollection()) {
        return false;
    }
    if (QAction *act = vm->actionCollection()->action(QStringLiteral("show_brush_editor"))) {
        act->trigger();
        return true;
    }
    return false;
}

void BrushBrowserController::handleBankTrigger(KisViewManager *vm, int row, int modBank)
{
    if (!vm || row < 0 || row >= BrushBrowserStore::kHotkeyRows
        || modBank < 0 || modBank >= BrushBrowserStore::kHotkeyModBanks) {
        return;
    }
    ensureLoaded();

    const bool withinWindow = (m_lastRow == row
                               && m_lastModBank == modBank
                               && m_sinceLastTap.isValid()
                               && m_sinceLastTap.elapsed() <= m_tapWindowMs);

    if (withinWindow) {
        if (m_tapCount < BrushBrowserStore::kHotkeyTaps) {
            ++m_tapCount;
        } else if (m_wrapOnFourthTap) {
            m_tapCount = 1;
        }
    } else {
        m_tapCount = 1;
    }

    m_lastRow = row;
    m_lastModBank = modBank;
    m_sinceLastTap.restart();

    // Optionally skip empty slots within the 3-tap triplet
    int targetSlot = BrushBrowserStore::slotIndex(row, modBank, m_tapCount);
    QString targetName = m_store->hotkeySlot(targetSlot);
    if (targetName.isEmpty() && m_skipEmptySlots) {
        for (int offset = 1; offset < BrushBrowserStore::kHotkeyTaps; ++offset) {
            const int altTap = ((m_tapCount - 1 + offset) % BrushBrowserStore::kHotkeyTaps) + 1;
            const int altSlot = BrushBrowserStore::slotIndex(row, modBank, altTap);
            const QString altName = m_store->hotkeySlot(altSlot);
            if (!altName.isEmpty()) {
                m_tapCount = altTap;
                targetSlot = altSlot;
                targetName = altName;
                break;
            }
        }
    }

    if (targetName.isEmpty()) {
        return;
    }

    const QString curName = currentPresetName(vm);

    // Optional legacy 2nd-press toggle (only applies on single-tap when already on that brush)
    if (m_activatePrevOn2nd && !withinWindow && !curName.isEmpty()) {
        const QString resolvedCanonical = m_registry->canonicalPresetName(targetName);
        if (!resolvedCanonical.isEmpty() && resolvedCanonical == curName && !m_prevPresetName.isEmpty()) {
            if (activatePreset(vm, m_prevPresetName, m_showMessage)) {
                m_prevPresetName = curName;
            }
            return;
        }
    }

    if (!curName.isEmpty() && curName != targetName) {
        m_prevPresetName = curName;
    }

    activatePreset(vm, targetName, m_showMessage, m_store->hotkeySlotNodeId(targetSlot));
}

void BrushBrowserController::openPopoutWindow(KisViewManager *vm)
{
    ensureLoaded();
    if (!m_popoutDialog) {
        QWidget *parentWin = vm ? vm->mainWindowAsQWidget() : nullptr;
        m_popoutDialog = new QDialog(parentWin, Qt::Window);
        m_popoutDialog->setWindowTitle(i18n("Brush Browser & Hotkeys"));
        m_popoutDialog->resize(920, 740);
        auto *lay = new QVBoxLayout(m_popoutDialog);
        lay->setContentsMargins(4, 4, 4, 4);
        m_popoutWidget = new BrushBrowserWidget(this, /*isPopout=*/true, m_popoutDialog);
        lay->addWidget(m_popoutWidget);
    }
    if (m_popoutWidget) {
        m_popoutWidget->setViewManager(vm);
        m_popoutWidget->setHotkeyPanelVisible(true, /*persist=*/false);
        m_popoutWidget->ensureInitialized();
    }
    m_popoutDialog->show();
    m_popoutDialog->raise();
    m_popoutDialog->activateWindow();
}
