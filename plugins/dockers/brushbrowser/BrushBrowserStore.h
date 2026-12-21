/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BRUSH_BROWSER_STORE_H
#define BRUSH_BROWSER_STORE_H

#include <QHash>
#include <QMap>
#include <QObject>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>
#include <array>

class BrushBrowserStore : public QObject
{
    Q_OBJECT
public:
    static constexpr int kHotkeyRows = 7;
    static constexpr int kHotkeyModBanks = 3; // N, C, S
    static constexpr int kHotkeyTaps = 3;     // 1, 2, 3
    static constexpr int kHotkeyCols = kHotkeyModBanks * kHotkeyTaps; // 9
    static constexpr int kHotkeySlots = kHotkeyRows * kHotkeyCols;    // 63
    static constexpr int kSchemaVersion = 1;
    static constexpr int kMaxUndo = 100;

    static const QString kRootId;
    static const QString kTrashId;
    static const QString kAllPresetsId;
    static const QString kUnfiledId;
    static const QString kHotkeysPlaceId;

    static bool isVirtualPlace(const QString &locId);

    // Slot addressing helpers
    static int slotIndex(int row, int modBank, int tap); // row 0..6, modBank 0..2, tap 1..3
    static int slotRow(int slot);
    static int slotCol(int slot);
    static int slotModBank(int slot); // 0=N, 1=C, 2=S
    static int slotTap(int slot);     // 1..3
    static QString slotCode(int slot);        // e.g. "0N1", "3C2", "6S3"
    static QString rowKeyLabel(int row);      // "`", "1", ..., "6"
    static QString modBankName(int modBank);  // "Normal", "Ctrl", "Shift"
    static QString slotHumanTrigger(int slot);// e.g. "Key 3 · Ctrl ×2"
    static QString bankActionName(int row, int modBank); // "hotkey_brush_0_n" .. "hotkey_brush_6_s"

    static bool naturalLessThan(const QString &a, const QString &b);

    struct Node {
        QString id;
        bool isFolder = false;
        // Folder fields
        QString name;
        QStringList children;
        // Preset fields
        QString presetName;
        QString displayName;
        bool hasIconOverride = false;
        QString iconId;
        // Common metadata
        QString trashedFrom;
    };

    explicit BrushBrowserStore(const QString &filePath = QString(), QObject *parent = nullptr);

    QString path() const { return m_path; }
    void setPath(const QString &path) { m_path = path; }
    bool existsOnDisk() const;

    bool load();
    bool save(QString *errorOut = nullptr) const;
    int importLegacyHotkeys(const QStringList &legacyPresets);
    bool hasLoadedHotkeysFromJson() const { return m_loadedHotkeysFromJson; }

    int seedInitial(const QStringList &presetNames);

    // Undo / Redo (unified across virtual tree + hotkey slots)
    bool canUndo() const { return !m_undoStack.isEmpty(); }
    bool canRedo() const { return !m_redoStack.isEmpty(); }
    bool undo();
    bool redo();

    // Node queries
    const Node *getNode(const QString &nodeId) const;
    bool isFolder(const QString &nodeId) const;
    bool isPreset(const QString &nodeId) const;
    QString presetDisplayLabel(const QString &presetName, const QString &nodeId = QString()) const;
    QString displayLabel(const QString &nodeId) const;
    QStringList childrenOf(const QString &folderId) const;
    QString parentOf(const QString &nodeId) const;
    QStringList pathTo(const QString &folderId) const;
    bool isDescendant(const QString &candidateId, const QString &ancestorId) const;
    bool isInTrash(const QString &nodeId) const;
    int folderItemCount(const QString &folderId) const;
    QStringList iterSubfolders(const QString &folderId = QString()) const;
    QSet<QString> referencedPresetNames(bool includeTrash = true) const;
    QStringList unfiledPresetNames(const QStringList &allKritaPresets) const;
    QStringList findPresetNodes(const QString &presetName, bool includeTrash = false) const;
    QStringList searchNodes(const QString &query, const QString &scopeFolderId = QString()) const;

    // Preset emblems
    QString presetIcon(const QString &presetName, const QString &nodeId = QString()) const;
    bool setEntriesIcon(const QVector<QPair<QString, QString>> &targets, const QString &iconId);

    // Tree mutations (all undoable)
    QString createFolder(const QString &parentId, const QString &name = QStringLiteral("New Folder"), int insertIndex = -1);
    QStringList addPresets(const QStringList &presetNames, const QString &targetFolderId, int insertIndex = -1);
    bool rename(const QString &nodeId, const QString &newName);
    bool renamePresetAlias(const QString &presetName, const QString &newName);
    QStringList move(const QStringList &nodeIds, const QString &targetFolderId, int insertIndex = -1);
    QStringList copy(const QStringList &nodeIds, const QString &targetFolderId, int insertIndex = -1);
    QStringList duplicate(const QStringList &nodeIds);
    QStringList trash(const QStringList &nodeIds);
    QStringList trashPresets(const QStringList &presetNames);
    QStringList restoreFromTrash(const QStringList &nodeIds);
    QStringList deletePermanently(const QStringList &nodeIds);
    int emptyTrash();
    bool sortFolder(const QString &folderId, bool foldersFirst = true);
    QString importTagFolders(const QMap<QString, QStringList> &tagMap,
                             const QString &parentId = QString(),
                             const QString &containerName = QStringLiteral("Krita Tags"));

    struct HotkeyAssignment {
        int slot = -1;
        QString presetName;
        QString nodeId; // optional: binds slot to a specific virtual copy in the browser
    };

    // Hotkey slot queries & mutations (all undoable)
    QString hotkeySlot(int slot) const;
    QString hotkeySlotNodeId(int slot) const;
    const std::array<QString, kHotkeySlots> &hotkeySlots() const { return m_hotkeySlots; }
    QVector<int> slotsForPreset(const QString &presetName) const;
    QVector<int> slotsForEntry(const QString &presetName, const QString &nodeId = QString()) const;
    int assignedHotkeyCount() const;

    bool setHotkeySlot(int slot, const QString &presetName, const QString &nodeId = QString());
    bool setHotkeySlotsBatch(const QVector<HotkeyAssignment> &changes);
    bool swapHotkeySlots(int srcSlot, int dstSlot);
    bool clearHotkeySlot(int slot);
    bool unassignPresetFromAllHotkeys(const QString &presetName);
    bool unassignEntryHotkeys(const QString &presetName, const QString &nodeId);

    QString rowLabel(int row) const;
    bool setRowLabel(int row, const QString &label);

Q_SIGNALS:
    void storeChanged();
    void hotkeysChanged();

private:
    struct Snapshot {
        QHash<QString, Node> nodes;
        QHash<QString, QString> presetAliases;
        QHash<QString, QString> presetIcons;
        std::array<QString, kHotkeySlots> hotkeySlots;
        std::array<QString, kHotkeySlots> hotkeySlotNodes;
        std::array<QString, kHotkeyRows> rowLabels;
    };

    void initEmpty();
    void healIntegrity();
    void pushUndo();
    void rebuildHotkeyIndex();
    QString newId(const QString &prefix) const;
    QString uniqueFolderName(const QString &parentId, const QString &baseName, const QString &excludeId = QString()) const;
    QString cloneSubtree(const QString &nodeId);
    void deleteSubtree(const QString &nodeId);

    QString m_path;
    QHash<QString, Node> m_nodes;
    QHash<QString, QString> m_presetAliases;
    QHash<QString, QString> m_presetIcons;
    std::array<QString, kHotkeySlots> m_hotkeySlots;
    std::array<QString, kHotkeySlots> m_hotkeySlotNodes;
    std::array<QString, kHotkeyRows> m_rowLabels;
    QHash<QString, QVector<int>> m_presetToSlots;

    QVector<Snapshot> m_undoStack;
    QVector<Snapshot> m_redoStack;
    bool m_loadedHotkeysFromJson = false;
};

#endif // BRUSH_BROWSER_STORE_H
