/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "BrushBrowserStore.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QUuid>
#include <algorithm>
#include <functional>

const QString BrushBrowserStore::kRootId = QStringLiteral("root");
const QString BrushBrowserStore::kTrashId = QStringLiteral("trash");
const QString BrushBrowserStore::kAllPresetsId = QStringLiteral("__all__");
const QString BrushBrowserStore::kUnfiledId = QStringLiteral("__unfiled__");
const QString BrushBrowserStore::kHotkeysPlaceId = QStringLiteral("__hotkeys__");

bool BrushBrowserStore::isVirtualPlace(const QString &locId)
{
    return locId == kAllPresetsId || locId == kUnfiledId || locId == kHotkeysPlaceId;
}

int BrushBrowserStore::slotIndex(int row, int modBank, int tap)
{
    if (row < 0 || row >= kHotkeyRows || modBank < 0 || modBank >= kHotkeyModBanks || tap < 1 || tap > kHotkeyTaps) {
        return -1;
    }
    return row * kHotkeyCols + modBank * kHotkeyTaps + (tap - 1);
}

int BrushBrowserStore::slotRow(int slot)
{
    return (slot >= 0 && slot < kHotkeySlots) ? (slot / kHotkeyCols) : -1;
}

int BrushBrowserStore::slotCol(int slot)
{
    return (slot >= 0 && slot < kHotkeySlots) ? (slot % kHotkeyCols) : -1;
}

int BrushBrowserStore::slotModBank(int slot)
{
    return (slot >= 0 && slot < kHotkeySlots) ? ((slot % kHotkeyCols) / kHotkeyTaps) : -1;
}

int BrushBrowserStore::slotTap(int slot)
{
    return (slot >= 0 && slot < kHotkeySlots) ? ((slot % kHotkeyTaps) + 1) : -1;
}

QString BrushBrowserStore::slotCode(int slot)
{
    if (slot < 0 || slot >= kHotkeySlots) {
        return {};
    }
    static constexpr char kMods[3] = {'N', 'C', 'S'};
    const int r = slotRow(slot);
    const int m = slotModBank(slot);
    const int t = slotTap(slot);
    return QStringLiteral("%1%2%3").arg(r).arg(QLatin1Char(kMods[m])).arg(t);
}

QString BrushBrowserStore::rowKeyLabel(int row)
{
    static const QString kLabels[kHotkeyRows] = {
        QStringLiteral("`"),
        QStringLiteral("1"),
        QStringLiteral("2"),
        QStringLiteral("3"),
        QStringLiteral("4"),
        QStringLiteral("5"),
        QStringLiteral("6"),
    };
    if (row < 0 || row >= kHotkeyRows) {
        return {};
    }
    return kLabels[row];
}

QString BrushBrowserStore::modBankName(int modBank)
{
    switch (modBank) {
    case 0: return QStringLiteral("Normal");
    case 1: return QStringLiteral("Ctrl");
    case 2: return QStringLiteral("Shift");
    default: return {};
    }
}

QString BrushBrowserStore::slotHumanTrigger(int slot)
{
    if (slot < 0 || slot >= kHotkeySlots) {
        return {};
    }
    const int r = slotRow(slot);
    const int m = slotModBank(slot);
    const int t = slotTap(slot);
    const QString key = rowKeyLabel(r);
    if (m == 0) {
        return QStringLiteral("Key %1 ×%2").arg(key).arg(t);
    }
    return QStringLiteral("%1+%2 ×%3").arg(modBankName(m), key).arg(t);
}

QString BrushBrowserStore::bankActionName(int row, int modBank)
{
    static constexpr char kMods[3] = {'n', 'c', 's'};
    if (row < 0 || row >= kHotkeyRows || modBank < 0 || modBank >= kHotkeyModBanks) {
        return {};
    }
    return QStringLiteral("hotkey_brush_%1_%2").arg(row).arg(QLatin1Char(kMods[modBank]));
}

bool BrushBrowserStore::naturalLessThan(const QString &a, const QString &b)
{
    int ia = 0;
    int ib = 0;
    const int na = a.size();
    const int nb = b.size();
    while (ia < na && ib < nb) {
        const QChar ca = a[ia];
        const QChar cb = b[ib];
        const bool da = ca.isDigit();
        const bool db = cb.isDigit();
        if (da && db) {
            int ja = ia;
            while (ja < na && a[ja].isDigit()) ++ja;
            int jb = ib;
            while (jb < nb && b[jb].isDigit()) ++jb;

            // Compare unsigned integer values ignoring leading zeros
            int sa = ia;
            while (sa < ja && a[sa] == QLatin1Char('0')) ++sa;
            int sb = ib;
            while (sb < jb && b[sb] == QLatin1Char('0')) ++sb;

            const int lenA = ja - sa;
            const int lenB = jb - sb;
            if (lenA != lenB) {
                return lenA < lenB;
            }
            for (int k = 0; k < lenA; ++k) {
                if (a[sa + k] != b[sb + k]) {
                    return a[sa + k] < b[sb + k];
                }
            }
            ia = ja;
            ib = jb;
        } else if (da != db) {
            return da; // Numbers sort before non-numbers (matching Python _natural_key)
        } else {
            const QChar la = ca.toLower();
            const QChar lb = cb.toLower();
            if (la != lb) {
                return la < lb;
            }
            ++ia;
            ++ib;
        }
    }
    if (ia != na || ib != nb) {
        return ia == na;
    }
    return a < b;
}

BrushBrowserStore::BrushBrowserStore(const QString &filePath, QObject *parent)
    : QObject(parent)
    , m_path(filePath)
{
    initEmpty();
}

void BrushBrowserStore::initEmpty()
{
    m_nodes.clear();
    Node root;
    root.id = kRootId;
    root.isFolder = true;
    root.name = QStringLiteral("Home");
    m_nodes.insert(kRootId, root);

    Node trash;
    trash.id = kTrashId;
    trash.isFolder = true;
    trash.name = QStringLiteral("Trash");
    m_nodes.insert(kTrashId, trash);

    m_presetAliases.clear();
    m_presetIcons.clear();
    m_hotkeySlots.fill(QString());
    m_hotkeySlotNodes.fill(QString());
    m_rowLabels.fill(QString());
    m_presetToSlots.clear();
    m_undoStack.clear();
    m_redoStack.clear();
    m_loadedHotkeysFromJson = false;
}

bool BrushBrowserStore::existsOnDisk() const
{
    return !m_path.isEmpty() && QFileInfo::exists(m_path);
}

bool BrushBrowserStore::load()
{
    if (m_path.isEmpty() || !QFileInfo::exists(m_path)) {
        initEmpty();
        return false;
    }

    QFile file(m_path);
    if (!file.open(QIODevice::ReadOnly)) {
        initEmpty();
        return false;
    }

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        initEmpty();
        return false;
    }

    const QJsonObject rootObj = doc.object();
    const QJsonObject rawNodes = rootObj.value(QStringLiteral("nodes")).toObject();
    if (!rawNodes.contains(kRootId)) {
        initEmpty();
        return false;
    }

    m_nodes.clear();
    for (auto it = rawNodes.constBegin(); it != rawNodes.constEnd(); ++it) {
        if (!it.value().isObject()) {
            continue;
        }
        const QJsonObject obj = it.value().toObject();
        Node n;
        n.id = obj.value(QStringLiteral("id")).toString(it.key());
        n.isFolder = (obj.value(QStringLiteral("type")).toString() == QStringLiteral("folder"));
        if (n.isFolder) {
            n.name = obj.value(QStringLiteral("name")).toString(QStringLiteral("Folder"));
            const QJsonArray ch = obj.value(QStringLiteral("children")).toArray();
            n.children.reserve(ch.size());
            for (const QJsonValue &v : ch) {
                const QString cid = v.toString();
                if (!cid.isEmpty()) {
                    n.children.append(cid);
                }
            }
        } else {
            n.presetName = obj.value(QStringLiteral("preset_name")).toString();
            n.displayName = obj.value(QStringLiteral("display_name")).toString();
            if (obj.contains(QStringLiteral("icon_id"))) {
                n.hasIconOverride = true;
                n.iconId = obj.value(QStringLiteral("icon_id")).toString();
            }
        }
        if (obj.contains(QStringLiteral("trashed_from"))) {
            n.trashedFrom = obj.value(QStringLiteral("trashed_from")).toString();
        }
        m_nodes.insert(n.id, n);
    }

    m_presetAliases.clear();
    const QJsonObject rawAliases = rootObj.value(QStringLiteral("preset_aliases")).toObject();
    for (auto it = rawAliases.constBegin(); it != rawAliases.constEnd(); ++it) {
        const QString val = it.value().toString();
        if (!it.key().isEmpty() && !val.isEmpty()) {
            m_presetAliases.insert(it.key(), val);
        }
    }

    m_presetIcons.clear();
    const QJsonObject rawIcons = rootObj.value(QStringLiteral("preset_icons")).toObject();
    for (auto it = rawIcons.constBegin(); it != rawIcons.constEnd(); ++it) {
        const QString val = it.value().toString();
        if (!it.key().isEmpty() && !val.isEmpty()) {
            m_presetIcons.insert(it.key(), val);
        }
    }

    m_hotkeySlots.fill(QString());
    m_hotkeySlotNodes.fill(QString());
    m_loadedHotkeysFromJson = rootObj.contains(QStringLiteral("hotkey_slots"));
    if (m_loadedHotkeysFromJson) {
        const QJsonArray slotsArr = rootObj.value(QStringLiteral("hotkey_slots")).toArray();
        const int lim = qMin(kHotkeySlots, int(slotsArr.size()));
        for (int i = 0; i < lim; ++i) {
            const QString s = slotsArr[i].toString().trimmed();
            m_hotkeySlots[i] = (s == QStringLiteral("None")) ? QString() : s;
        }
    }
    if (rootObj.contains(QStringLiteral("hotkey_slot_nodes"))) {
        const QJsonArray nodesArr = rootObj.value(QStringLiteral("hotkey_slot_nodes")).toArray();
        const int lim = qMin(kHotkeySlots, int(nodesArr.size()));
        for (int i = 0; i < lim; ++i) {
            const QString nid = nodesArr[i].toString().trimmed();
            if (!nid.isEmpty() && !m_hotkeySlots[i].isEmpty()) {
                m_hotkeySlotNodes[i] = nid;
            }
        }
    }

    m_rowLabels.fill(QString());
    if (rootObj.contains(QStringLiteral("hotkey_row_labels"))) {
        const QJsonArray rowArr = rootObj.value(QStringLiteral("hotkey_row_labels")).toArray();
        const int lim = qMin(kHotkeyRows, int(rowArr.size()));
        for (int i = 0; i < lim; ++i) {
            m_rowLabels[i] = rowArr[i].toString().trimmed();
        }
    }

    healIntegrity();
    rebuildHotkeyIndex();
    m_undoStack.clear();
    m_redoStack.clear();
    return true;
}

bool BrushBrowserStore::save(QString *errorOut) const
{
    if (m_path.isEmpty()) {
        return true;
    }

    const QFileInfo fi(m_path);
    QDir().mkpath(fi.absolutePath());

    QJsonObject nodesObj;
    for (auto it = m_nodes.constBegin(); it != m_nodes.constEnd(); ++it) {
        const Node &n = it.value();
        QJsonObject obj;
        obj.insert(QStringLiteral("id"), n.id);
        if (n.isFolder) {
            obj.insert(QStringLiteral("type"), QStringLiteral("folder"));
            obj.insert(QStringLiteral("name"), n.name);
            QJsonArray ch;
            for (const QString &cid : n.children) {
                ch.append(cid);
            }
            obj.insert(QStringLiteral("children"), ch);
        } else {
            obj.insert(QStringLiteral("type"), QStringLiteral("preset"));
            obj.insert(QStringLiteral("preset_name"), n.presetName);
            obj.insert(QStringLiteral("display_name"), n.displayName);
            if (n.hasIconOverride) {
                obj.insert(QStringLiteral("icon_id"), n.iconId);
            }
        }
        if (!n.trashedFrom.isEmpty()) {
            obj.insert(QStringLiteral("trashed_from"), n.trashedFrom);
        }
        nodesObj.insert(n.id, obj);
    }

    QJsonObject aliasesObj;
    for (auto it = m_presetAliases.constBegin(); it != m_presetAliases.constEnd(); ++it) {
        if (!it.key().isEmpty() && !it.value().isEmpty()) {
            aliasesObj.insert(it.key(), it.value());
        }
    }

    QJsonObject iconsObj;
    for (auto it = m_presetIcons.constBegin(); it != m_presetIcons.constEnd(); ++it) {
        if (!it.key().isEmpty() && !it.value().isEmpty()) {
            iconsObj.insert(it.key(), it.value());
        }
    }

    QJsonArray slotsArr;
    QJsonArray slotNodesArr;
    for (int i = 0; i < kHotkeySlots; ++i) {
        slotsArr.append(m_hotkeySlots[i]);
        slotNodesArr.append(m_hotkeySlotNodes[i]);
    }

    QJsonArray rowLabelsArr;
    for (int i = 0; i < kHotkeyRows; ++i) {
        rowLabelsArr.append(m_rowLabels[i]);
    }

    QJsonObject payload;
    payload.insert(QStringLiteral("version"), kSchemaVersion);
    payload.insert(QStringLiteral("nodes"), nodesObj);
    payload.insert(QStringLiteral("preset_aliases"), aliasesObj);
    payload.insert(QStringLiteral("preset_icons"), iconsObj);
    payload.insert(QStringLiteral("hotkey_slots"), slotsArr);
    payload.insert(QStringLiteral("hotkey_slot_nodes"), slotNodesArr);
    payload.insert(QStringLiteral("hotkey_row_labels"), rowLabelsArr);

    QSaveFile sf(m_path);
    if (!sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (errorOut) {
            *errorOut = sf.errorString();
        }
        return false;
    }
    const QByteArray bytes = QJsonDocument(payload).toJson(QJsonDocument::Indented);
    if (sf.write(bytes) != bytes.size() || !sf.commit()) {
        if (errorOut) {
            *errorOut = sf.errorString();
        }
        return false;
    }
    return true;
}

int BrushBrowserStore::importLegacyHotkeys(const QStringList &legacyPresets)
{
    int imported = 0;
    const int lim = qMin(kHotkeySlots, int(legacyPresets.size()));
    for (int i = 0; i < lim; ++i) {
        const QString p = legacyPresets[i].trimmed();
        if (!p.isEmpty() && p != QStringLiteral("None")) {
            m_hotkeySlots[i] = p;
            ++imported;
        } else {
            m_hotkeySlots[i].clear();
        }
    }
    m_loadedHotkeysFromJson = true;
    rebuildHotkeyIndex();
    return imported;
}

void BrushBrowserStore::healIntegrity()
{
    if (!m_nodes.contains(kRootId)) {
        Node root;
        root.id = kRootId;
        root.isFolder = true;
        root.name = QStringLiteral("Home");
        m_nodes.insert(kRootId, root);
    }
    if (!m_nodes.contains(kTrashId)) {
        Node trash;
        trash.id = kTrashId;
        trash.isFolder = true;
        trash.name = QStringLiteral("Trash");
        m_nodes.insert(kTrashId, trash);
    }
    m_nodes[kRootId].isFolder = true;
    m_nodes[kTrashId].isFolder = true;

    QSet<QString> visited;
    std::function<void(const QString &)> walk = [&](const QString &fid) {
        visited.insert(fid);
        Node &folder = m_nodes[fid];
        QStringList clean;
        QSet<QString> seenLocal;
        for (const QString &cid : std::as_const(folder.children)) {
            if (m_nodes.contains(cid) && !visited.contains(cid) && !seenLocal.contains(cid)
                && cid != kRootId && cid != kTrashId) {
                seenLocal.insert(cid);
                clean.append(cid);
                if (m_nodes[cid].isFolder) {
                    walk(cid);
                } else {
                    visited.insert(cid);
                }
            }
        }
        folder.children = clean;
    };

    walk(kRootId);
    walk(kTrashId);

    for (auto it = m_nodes.begin(); it != m_nodes.end();) {
        if (!visited.contains(it.key())) {
            it = m_nodes.erase(it);
        } else {
            ++it;
        }
    }

    // Clear dangling hotkey node references (keep the preset name intact)
    for (int i = 0; i < kHotkeySlots; ++i) {
        if (!m_hotkeySlotNodes[i].isEmpty() && !m_nodes.contains(m_hotkeySlotNodes[i])) {
            m_hotkeySlotNodes[i].clear();
        }
    }
}

int BrushBrowserStore::seedInitial(const QStringList &presetNames)
{
    QSet<QString> unique(presetNames.begin(), presetNames.end());
    QStringList ordered = unique.values();
    std::sort(ordered.begin(), ordered.end(), naturalLessThan);

    QStringList &rootChildren = m_nodes[kRootId].children;
    int added = 0;
    for (const QString &name : ordered) {
        if (name.isEmpty()) {
            continue;
        }
        Node n;
        n.id = newId(QStringLiteral("p"));
        n.isFolder = false;
        n.presetName = name;
        m_nodes.insert(n.id, n);
        rootChildren.append(n.id);
        ++added;
    }
    return added;
}

void BrushBrowserStore::pushUndo()
{
    Snapshot snap{m_nodes, m_presetAliases, m_presetIcons, m_hotkeySlots, m_hotkeySlotNodes, m_rowLabels};
    m_undoStack.append(std::move(snap));
    if (m_undoStack.size() > kMaxUndo) {
        m_undoStack.removeFirst();
    }
    m_redoStack.clear();
}

bool BrushBrowserStore::undo()
{
    if (m_undoStack.isEmpty()) {
        return false;
    }
    const auto prevSlots = m_hotkeySlots;
    const auto prevSlotNodes = m_hotkeySlotNodes;
    const auto prevRows = m_rowLabels;

    Snapshot cur{m_nodes, m_presetAliases, m_presetIcons, m_hotkeySlots, m_hotkeySlotNodes, m_rowLabels};
    m_redoStack.append(std::move(cur));

    Snapshot prev = std::move(m_undoStack.last());
    m_undoStack.removeLast();
    m_nodes = std::move(prev.nodes);
    m_presetAliases = std::move(prev.presetAliases);
    m_presetIcons = std::move(prev.presetIcons);
    m_hotkeySlots = std::move(prev.hotkeySlots);
    m_hotkeySlotNodes = std::move(prev.hotkeySlotNodes);
    m_rowLabels = std::move(prev.rowLabels);
    rebuildHotkeyIndex();

    if (m_hotkeySlots != prevSlots || m_hotkeySlotNodes != prevSlotNodes || m_rowLabels != prevRows) {
        Q_EMIT hotkeysChanged();
    }
    Q_EMIT storeChanged();
    return true;
}

bool BrushBrowserStore::redo()
{
    if (m_redoStack.isEmpty()) {
        return false;
    }
    const auto prevSlots = m_hotkeySlots;
    const auto prevSlotNodes = m_hotkeySlotNodes;
    const auto prevRows = m_rowLabels;

    Snapshot cur{m_nodes, m_presetAliases, m_presetIcons, m_hotkeySlots, m_hotkeySlotNodes, m_rowLabels};
    m_undoStack.append(std::move(cur));

    Snapshot next = std::move(m_redoStack.last());
    m_redoStack.removeLast();
    m_nodes = std::move(next.nodes);
    m_presetAliases = std::move(next.presetAliases);
    m_presetIcons = std::move(next.presetIcons);
    m_hotkeySlots = std::move(next.hotkeySlots);
    m_hotkeySlotNodes = std::move(next.hotkeySlotNodes);
    m_rowLabels = std::move(next.rowLabels);
    rebuildHotkeyIndex();

    if (m_hotkeySlots != prevSlots || m_hotkeySlotNodes != prevSlotNodes || m_rowLabels != prevRows) {
        Q_EMIT hotkeysChanged();
    }
    Q_EMIT storeChanged();
    return true;
}

void BrushBrowserStore::rebuildHotkeyIndex()
{
    m_presetToSlots.clear();
    for (int i = 0; i < kHotkeySlots; ++i) {
        if (!m_hotkeySlots[i].isEmpty()) {
            m_presetToSlots[m_hotkeySlots[i]].append(i);
        }
    }
}

QString BrushBrowserStore::newId(const QString &prefix) const
{
    const QString hex = QUuid::createUuid().toString(QUuid::Id128).left(10);
    return prefix + QLatin1Char('_') + hex;
}

const BrushBrowserStore::Node *BrushBrowserStore::getNode(const QString &nodeId) const
{
    auto it = m_nodes.constFind(nodeId);
    return (it == m_nodes.constEnd()) ? nullptr : &it.value();
}

bool BrushBrowserStore::isFolder(const QString &nodeId) const
{
    const Node *n = getNode(nodeId);
    return n && n->isFolder;
}

bool BrushBrowserStore::isPreset(const QString &nodeId) const
{
    const Node *n = getNode(nodeId);
    return n && !n->isFolder;
}

QString BrushBrowserStore::presetDisplayLabel(const QString &presetName, const QString &nodeId) const
{
    QString effName = presetName;
    if (!nodeId.isEmpty()) {
        const Node *n = getNode(nodeId);
        if (n && !n->isFolder) {
            const QString localAlias = n->displayName.trimmed();
            if (!localAlias.isEmpty()) {
                return localAlias;
            }
            effName = n->presetName;
        }
    }
    const QString globalAlias = m_presetAliases.value(effName).trimmed();
    return globalAlias.isEmpty() ? effName : globalAlias;
}

QString BrushBrowserStore::displayLabel(const QString &nodeId) const
{
    const Node *n = getNode(nodeId);
    if (!n) {
        return {};
    }
    if (n->isFolder) {
        return n->name.isEmpty() ? QStringLiteral("Folder") : n->name;
    }
    return presetDisplayLabel(n->presetName, nodeId);
}

QStringList BrushBrowserStore::childrenOf(const QString &folderId) const
{
    const Node *n = getNode(folderId);
    return (n && n->isFolder) ? n->children : QStringList();
}

QString BrushBrowserStore::parentOf(const QString &nodeId) const
{
    if (nodeId == kRootId || nodeId == kTrashId) {
        return {};
    }
    for (auto it = m_nodes.constBegin(); it != m_nodes.constEnd(); ++it) {
        if (it.value().isFolder && it.value().children.contains(nodeId)) {
            return it.key();
        }
    }
    return {};
}

QStringList BrushBrowserStore::pathTo(const QString &folderId) const
{
    if (isVirtualPlace(folderId)) {
        return {folderId};
    }
    if (!m_nodes.contains(folderId)) {
        return {kRootId};
    }
    QStringList chain{folderId};
    QString cur = folderId;
    QSet<QString> seen{cur};
    while (cur != kRootId && cur != kTrashId) {
        const QString p = parentOf(cur);
        if (p.isEmpty() || seen.contains(p)) {
            break;
        }
        seen.insert(p);
        chain.append(p);
        cur = p;
    }
    std::reverse(chain.begin(), chain.end());
    return chain;
}

bool BrushBrowserStore::isDescendant(const QString &candidateId, const QString &ancestorId) const
{
    if (candidateId == ancestorId) {
        return true;
    }
    const Node *anc = getNode(ancestorId);
    if (!anc || !anc->isFolder) {
        return false;
    }
    QStringList stack = anc->children;
    while (!stack.isEmpty()) {
        const QString cid = stack.takeLast();
        if (cid == candidateId) {
            return true;
        }
        const Node *child = getNode(cid);
        if (child && child->isFolder) {
            stack.append(child->children);
        }
    }
    return false;
}

bool BrushBrowserStore::isInTrash(const QString &nodeId) const
{
    return nodeId != kTrashId && isDescendant(nodeId, kTrashId);
}

int BrushBrowserStore::folderItemCount(const QString &folderId) const
{
    const Node *n = getNode(folderId);
    return (n && n->isFolder) ? n->children.size() : 0;
}

QStringList BrushBrowserStore::iterSubfolders(const QString &folderId) const
{
    const QString fid = folderId.isEmpty() ? kRootId : folderId;
    QStringList out;
    for (const QString &cid : childrenOf(fid)) {
        if (isFolder(cid)) {
            out.append(cid);
        }
    }
    return out;
}

QSet<QString> BrushBrowserStore::referencedPresetNames(bool includeTrash) const
{
    QSet<QString> names;
    QStringList stack{kRootId};
    if (includeTrash) {
        stack.append(kTrashId);
    }
    while (!stack.isEmpty()) {
        const QString fid = stack.takeLast();
        const Node *folder = getNode(fid);
        if (!folder || !folder->isFolder) {
            continue;
        }
        for (const QString &cid : folder->children) {
            const Node *child = getNode(cid);
            if (!child) {
                continue;
            }
            if (child->isFolder) {
                stack.append(cid);
            } else {
                names.insert(child->presetName);
            }
        }
    }
    return names;
}

QStringList BrushBrowserStore::unfiledPresetNames(const QStringList &allKritaPresets) const
{
    const QSet<QString> referenced = referencedPresetNames(true);
    QSet<QString> unique;
    for (const QString &name : allKritaPresets) {
        if (!name.isEmpty() && !referenced.contains(name)) {
            unique.insert(name);
        }
    }
    QStringList out = unique.values();
    std::sort(out.begin(), out.end(), naturalLessThan);
    return out;
}

QStringList BrushBrowserStore::findPresetNodes(const QString &presetName, bool includeTrash) const
{
    QStringList found;
    std::function<void(const QString &)> dfs = [&](const QString &fid) {
        for (const QString &cid : childrenOf(fid)) {
            const Node *n = getNode(cid);
            if (!n) {
                continue;
            }
            if (!n->isFolder && n->presetName == presetName) {
                found.append(cid);
            } else if (n->isFolder) {
                dfs(cid);
            }
        }
    };
    dfs(kRootId);
    if (includeTrash) {
        dfs(kTrashId);
    }
    return found;
}

QStringList BrushBrowserStore::searchNodes(const QString &query, const QString &scopeFolderId) const
{
    const QStringList tokens = query.trimmed().toLower().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (tokens.isEmpty()) {
        return {};
    }
    const QString scope = scopeFolderId.isEmpty() ? kRootId : scopeFolderId;
    QStringList results;

    auto matchesAll = [&](const QString &hay) {
        for (const QString &tok : tokens) {
            if (!hay.contains(tok)) {
                return false;
            }
        }
        return true;
    };

    std::function<void(const QString &)> dfs = [&](const QString &fid) {
        for (const QString &cid : childrenOf(fid)) {
            const Node *n = getNode(cid);
            if (!n) {
                continue;
            }
            if (n->isFolder) {
                if (matchesAll(n->name.toLower())) {
                    results.append(cid);
                }
                dfs(cid);
            } else {
                QString hay = (n->displayName + QLatin1Char(' ') + m_presetAliases.value(n->presetName)
                               + QLatin1Char(' ') + n->presetName)
                                  .toLower();
                // Also include assigned hotkey codes / slot numbers for this entry in search haystack!
                const QVector<int> slotsList = slotsForEntry(n->presetName, cid);
                if (!slotsList.isEmpty()) {
                    hay += QStringLiteral(" hotkey bound");
                    for (int s : slotsList) {
                        hay += QLatin1Char(' ') + slotCode(s).toLower()
                               + QStringLiteral(" #%1").arg(s + 1);
                    }
                }
                if (matchesAll(hay)) {
                    results.append(cid);
                }
            }
        }
    };

    dfs(scope);
    return results;
}

QString BrushBrowserStore::presetIcon(const QString &presetName, const QString &nodeId) const
{
    QString effName = presetName;
    if (!nodeId.isEmpty()) {
        const Node *n = getNode(nodeId);
        if (n && !n->isFolder) {
            if (n->hasIconOverride) {
                return n->iconId;
            }
            effName = n->presetName;
        }
    }
    if (effName.isEmpty()) {
        return {};
    }
    return m_presetIcons.value(effName);
}

bool BrushBrowserStore::setEntriesIcon(const QVector<QPair<QString, QString>> &targets, const QString &iconId)
{
    const QString cleanId = iconId.trimmed();
    QVector<QPair<QString, QString>> dedup;
    QSet<QPair<QString, QString>> seen;
    for (const auto &t : targets) {
        if ((t.first.isEmpty() && t.second.isEmpty()) || seen.contains(t)) {
            continue;
        }
        seen.insert(t);
        dedup.append(t);
    }
    if (dedup.isEmpty()) {
        return false;
    }

    bool changed = false;
    for (const auto &t : dedup) {
        if (presetIcon(t.second, t.first) != cleanId) {
            changed = true;
            break;
        }
    }
    if (!changed) {
        return false;
    }

    pushUndo();
    for (const auto &t : dedup) {
        const QString &nid = t.first;
        const QString &pname = t.second;
        if (!nid.isEmpty() && m_nodes.contains(nid) && !m_nodes[nid].isFolder) {
            Node &node = m_nodes[nid];
            const QString effName = node.presetName.isEmpty() ? pname : node.presetName;
            if (!cleanId.isEmpty()) {
                node.hasIconOverride = true;
                node.iconId = cleanId;
            } else if (!m_presetIcons.value(effName).isEmpty()) {
                node.hasIconOverride = true;
                node.iconId.clear();
            } else {
                node.hasIconOverride = false;
                node.iconId.clear();
            }
        } else if (!pname.isEmpty()) {
            if (!cleanId.isEmpty()) {
                m_presetIcons.insert(pname, cleanId);
            } else {
                m_presetIcons.remove(pname);
            }
        }
    }
    Q_EMIT storeChanged();
    return true;
}

QString BrushBrowserStore::uniqueFolderName(const QString &parentId, const QString &baseName, const QString &excludeId) const
{
    const QString base = baseName.trimmed().isEmpty() ? QStringLiteral("New Folder") : baseName.trimmed();
    QSet<QString> existing;
    for (const QString &cid : childrenOf(parentId)) {
        if (cid != excludeId && isFolder(cid)) {
            existing.insert(m_nodes[cid].name.toLower());
        }
    }
    if (!existing.contains(base.toLower())) {
        return base;
    }
    int n = 2;
    while (existing.contains(QStringLiteral("%1 %2").arg(base).arg(n).toLower())) {
        ++n;
    }
    return QStringLiteral("%1 %2").arg(base).arg(n);
}

QString BrushBrowserStore::createFolder(const QString &parentId, const QString &name, int insertIndex)
{
    if (!isFolder(parentId)) {
        return {};
    }
    pushUndo();
    const QString uniq = uniqueFolderName(parentId, name);
    Node f;
    f.id = newId(QStringLiteral("f"));
    f.isFolder = true;
    f.name = uniq;
    m_nodes.insert(f.id, f);

    QStringList &ch = m_nodes[parentId].children;
    if (insertIndex < 0 || insertIndex > ch.size()) {
        ch.append(f.id);
    } else {
        ch.insert(insertIndex, f.id);
    }
    Q_EMIT storeChanged();
    return f.id;
}

QStringList BrushBrowserStore::addPresets(const QStringList &presetNames, const QString &targetFolderId, int insertIndex)
{
    if (!isFolder(targetFolderId)) {
        return {};
    }
    QStringList names;
    for (const QString &n : presetNames) {
        if (!n.isEmpty()) {
            names.append(n);
        }
    }
    if (names.isEmpty()) {
        return {};
    }
    pushUndo();
    QStringList &ch = m_nodes[targetFolderId].children;
    int idx = (insertIndex < 0 || insertIndex > ch.size()) ? ch.size() : insertIndex;
    QStringList created;
    for (int offset = 0; offset < names.size(); ++offset) {
        Node n;
        n.id = newId(QStringLiteral("p"));
        n.isFolder = false;
        n.presetName = names[offset];
        m_nodes.insert(n.id, n);
        ch.insert(idx + offset, n.id);
        created.append(n.id);
    }
    Q_EMIT storeChanged();
    return created;
}

bool BrushBrowserStore::rename(const QString &nodeId, const QString &newName)
{
    if (nodeId == kRootId || nodeId == kTrashId || !m_nodes.contains(nodeId)) {
        return false;
    }
    Node &node = m_nodes[nodeId];
    const QString cleaned = newName.trimmed();
    if (node.isFolder) {
        if (cleaned.isEmpty()) {
            return false;
        }
        const QString pid = parentOf(nodeId);
        const QString finalName = uniqueFolderName(pid.isEmpty() ? kRootId : pid, cleaned, nodeId);
        if (finalName == node.name) {
            return false;
        }
        pushUndo();
        node.name = finalName;
        Q_EMIT storeChanged();
        return true;
    } else {
        const QString pname = node.presetName;
        const QString newAlias = (cleaned.isEmpty() || cleaned == pname) ? QString() : cleaned;
        const QString curDisplay = displayLabel(nodeId);
        const QString targetDisplay = newAlias.isEmpty() ? pname : newAlias;
        if (targetDisplay == curDisplay && node.displayName == newAlias) {
            return false;
        }
        pushUndo();
        node.displayName = newAlias;
        const bool isSoleCopy = (findPresetNodes(pname, true).size() <= 1);
        if (isSoleCopy) {
            if (newAlias.isEmpty()) {
                m_presetAliases.remove(pname);
            } else {
                m_presetAliases.insert(pname, newAlias);
            }
        }
        Q_EMIT storeChanged();
        return true;
    }
}

bool BrushBrowserStore::renamePresetAlias(const QString &presetName, const QString &newName)
{
    if (presetName.isEmpty()) {
        return false;
    }
    const QString cleaned = newName.trimmed();
    const QString newAlias = (cleaned.isEmpty() || cleaned == presetName) ? QString() : cleaned;
    const QString curAlias = m_presetAliases.value(presetName);
    const QStringList matching = findPresetNodes(presetName, true);
    bool allMatch = (newAlias == curAlias);
    if (allMatch) {
        for (const QString &nid : matching) {
            const QString dn = m_nodes[nid].displayName;
            if (!dn.isEmpty() && dn != newAlias) {
                allMatch = false;
                break;
            }
        }
    }
    if (allMatch) {
        return false;
    }
    pushUndo();
    if (!newAlias.isEmpty()) {
        m_presetAliases.insert(presetName, newAlias);
    } else {
        m_presetAliases.remove(presetName);
    }
    for (const QString &nid : matching) {
        m_nodes[nid].displayName = newAlias;
    }
    Q_EMIT storeChanged();
    return true;
}

QStringList BrushBrowserStore::move(const QStringList &nodeIds, const QString &targetFolderId, int insertIndex)
{
    if (!isFolder(targetFolderId)) {
        return {};
    }

    QStringList valid;
    QSet<QString> seen;
    for (const QString &nid : nodeIds) {
        if (seen.contains(nid) || nid == kRootId || nid == kTrashId || !m_nodes.contains(nid)) {
            continue;
        }
        if (isFolder(nid) && isDescendant(targetFolderId, nid)) {
            continue;
        }
        seen.insert(nid);
        valid.append(nid);
    }

    QSet<QString> validSet(valid.begin(), valid.end());
    QStringList topLevel;
    for (const QString &nid : valid) {
        QString p = parentOf(nid);
        bool covered = false;
        while (!p.isEmpty()) {
            if (validSet.contains(p)) {
                covered = true;
                break;
            }
            p = parentOf(p);
        }
        if (!covered) {
            topLevel.append(nid);
        }
    }
    if (topLevel.isEmpty()) {
        return {};
    }

    const QStringList &targetChildrenConst = m_nodes[targetFolderId].children;
    int adjIndex = (insertIndex < 0 || insertIndex > targetChildrenConst.size())
                       ? targetChildrenConst.size()
                       : insertIndex;
    int removedBefore = 0;
    for (int i = 0; i < targetChildrenConst.size(); ++i) {
        if (topLevel.contains(targetChildrenConst[i]) && i < adjIndex) {
            ++removedBefore;
        }
    }
    adjIndex -= removedBefore;

    bool sameFolder = true;
    for (const QString &nid : topLevel) {
        if (parentOf(nid) != targetFolderId) {
            sameFolder = false;
            break;
        }
    }
    if (sameFolder) {
        QStringList remaining;
        for (const QString &cid : targetChildrenConst) {
            if (!topLevel.contains(cid)) {
                remaining.append(cid);
            }
        }
        QStringList proposed = remaining.mid(0, adjIndex) + topLevel + remaining.mid(adjIndex);
        if (proposed == targetChildrenConst) {
            return {};
        }
    }

    pushUndo();

    const bool destIsTrash = (targetFolderId == kTrashId || isDescendant(targetFolderId, kTrashId));
    for (const QString &nid : topLevel) {
        const QString oldParent = parentOf(nid);
        if (!oldParent.isEmpty()) {
            m_nodes[oldParent].children.removeAll(nid);
        }
        if (!destIsTrash) {
            m_nodes[nid].trashedFrom.clear();
        }
    }

    QStringList &targetChildren = m_nodes[targetFolderId].children;
    adjIndex = qBound(0, adjIndex, targetChildren.size());
    for (int offset = 0; offset < topLevel.size(); ++offset) {
        const QString &nid = topLevel[offset];
        if (isFolder(nid)) {
            m_nodes[nid].name = uniqueFolderName(targetFolderId, m_nodes[nid].name, nid);
        }
        targetChildren.insert(adjIndex + offset, nid);
    }

    Q_EMIT storeChanged();
    return topLevel;
}

QString BrushBrowserStore::cloneSubtree(const QString &nodeId)
{
    const Node src = m_nodes.value(nodeId);
    if (!src.isFolder) {
        Node n;
        n.id = newId(QStringLiteral("p"));
        n.isFolder = false;
        n.presetName = src.presetName;
        n.displayName = src.displayName;
        n.hasIconOverride = src.hasIconOverride;
        n.iconId = src.iconId;
        m_nodes.insert(n.id, n);
        return n.id;
    }
    QStringList clonedChildren;
    for (const QString &cid : src.children) {
        clonedChildren.append(cloneSubtree(cid));
    }
    Node f;
    f.id = newId(QStringLiteral("f"));
    f.isFolder = true;
    f.name = src.name;
    f.children = clonedChildren;
    m_nodes.insert(f.id, f);
    return f.id;
}

QStringList BrushBrowserStore::copy(const QStringList &nodeIds, const QString &targetFolderId, int insertIndex)
{
    if (!isFolder(targetFolderId)) {
        return {};
    }
    QStringList valid;
    QSet<QString> seen;
    for (const QString &nid : nodeIds) {
        if (!seen.contains(nid) && nid != kRootId && nid != kTrashId && m_nodes.contains(nid)) {
            seen.insert(nid);
            valid.append(nid);
        }
    }
    if (valid.isEmpty()) {
        return {};
    }

    pushUndo();
    QStringList &targetChildren = m_nodes[targetFolderId].children;
    int idx = (insertIndex < 0 || insertIndex > targetChildren.size()) ? targetChildren.size() : insertIndex;
    QStringList newIds;
    for (int offset = 0; offset < valid.size(); ++offset) {
        const QString cloneId = cloneSubtree(valid[offset]);
        if (isFolder(cloneId)) {
            m_nodes[cloneId].name = uniqueFolderName(targetFolderId, m_nodes[cloneId].name);
        }
        targetChildren.insert(idx + offset, cloneId);
        newIds.append(cloneId);
    }
    Q_EMIT storeChanged();
    return newIds;
}

QStringList BrushBrowserStore::duplicate(const QStringList &nodeIds)
{
    QStringList valid;
    QSet<QString> seen;
    for (const QString &nid : nodeIds) {
        if (!seen.contains(nid) && nid != kRootId && nid != kTrashId && m_nodes.contains(nid)) {
            seen.insert(nid);
            valid.append(nid);
        }
    }
    if (valid.isEmpty()) {
        return {};
    }
    const QString pid = parentOf(valid.first());
    if (pid.isEmpty()) {
        return {};
    }
    const QStringList siblings = m_nodes[pid].children;
    QStringList sameParent;
    int lastIdx = -1;
    for (const QString &nid : valid) {
        const int idx = siblings.indexOf(nid);
        if (idx >= 0) {
            sameParent.append(nid);
            lastIdx = qMax(lastIdx, idx);
        }
    }
    if (sameParent.isEmpty()) {
        return {};
    }
    return copy(sameParent, pid, lastIdx + 1);
}

QStringList BrushBrowserStore::trash(const QStringList &nodeIds)
{
    QStringList valid;
    QSet<QString> seen;
    for (const QString &nid : nodeIds) {
        if (!seen.contains(nid) && nid != kRootId && nid != kTrashId
            && m_nodes.contains(nid) && !isInTrash(nid)) {
            seen.insert(nid);
            valid.append(nid);
        }
    }
    if (valid.isEmpty()) {
        return {};
    }
    QHash<QString, QString> parents;
    for (const QString &nid : valid) {
        parents.insert(nid, parentOf(nid));
    }
    const QStringList moved = move(valid, kTrashId);
    for (const QString &nid : moved) {
        const QString p = parents.value(nid);
        if (!p.isEmpty()) {
            m_nodes[nid].trashedFrom = p;
        }
    }
    return moved;
}

QStringList BrushBrowserStore::trashPresets(const QStringList &presetNames)
{
    return addPresets(presetNames, kTrashId);
}

QStringList BrushBrowserStore::restoreFromTrash(const QStringList &nodeIds)
{
    QStringList valid;
    QSet<QString> seen;
    for (const QString &nid : nodeIds) {
        if (!seen.contains(nid) && m_nodes.contains(nid) && isInTrash(nid)) {
            seen.insert(nid);
            valid.append(nid);
        }
    }
    if (valid.isEmpty()) {
        return {};
    }
    pushUndo();
    QStringList restored;
    for (const QString &nid : valid) {
        const QString curParent = parentOf(nid);
        const QString origin = m_nodes[nid].trashedFrom;
        m_nodes[nid].trashedFrom.clear();
        const QString dest = (!origin.isEmpty() && isFolder(origin) && !isDescendant(origin, kTrashId))
                                 ? origin
                                 : kRootId;
        if (!curParent.isEmpty()) {
            m_nodes[curParent].children.removeAll(nid);
        }
        if (isFolder(nid)) {
            m_nodes[nid].name = uniqueFolderName(dest, m_nodes[nid].name, nid);
        }
        m_nodes[dest].children.append(nid);
        restored.append(nid);
    }
    Q_EMIT storeChanged();
    return restored;
}

void BrushBrowserStore::deleteSubtree(const QString &nodeId)
{
    auto it = m_nodes.find(nodeId);
    if (it == m_nodes.end()) {
        return;
    }
    const QStringList children = it->isFolder ? it->children : QStringList();
    m_nodes.erase(it);
    for (const QString &cid : children) {
        deleteSubtree(cid);
    }
}

QStringList BrushBrowserStore::deletePermanently(const QStringList &nodeIds)
{
    QStringList valid;
    QSet<QString> seen;
    for (const QString &nid : nodeIds) {
        if (!seen.contains(nid) && nid != kRootId && nid != kTrashId && m_nodes.contains(nid)) {
            seen.insert(nid);
            valid.append(nid);
        }
    }
    if (valid.isEmpty()) {
        return {};
    }
    pushUndo();
    QStringList deleted;
    for (const QString &nid : valid) {
        if (!m_nodes.contains(nid)) {
            continue;
        }
        const QString pid = parentOf(nid);
        if (!pid.isEmpty()) {
            m_nodes[pid].children.removeAll(nid);
        }
        deleteSubtree(nid);
        deleted.append(nid);
    }
    // Detach deleted node IDs from hotkey slots (keep presetName intact)
    for (int i = 0; i < kHotkeySlots; ++i) {
        if (!m_hotkeySlotNodes[i].isEmpty() && !m_nodes.contains(m_hotkeySlotNodes[i])) {
            m_hotkeySlotNodes[i].clear();
        }
    }
    Q_EMIT storeChanged();
    return deleted;
}

int BrushBrowserStore::emptyTrash()
{
    const QStringList trashChildren = m_nodes[kTrashId].children;
    if (trashChildren.isEmpty()) {
        return 0;
    }
    deletePermanently(trashChildren);
    return trashChildren.size();
}

bool BrushBrowserStore::sortFolder(const QString &folderId, bool foldersFirst)
{
    if (!isFolder(folderId)) {
        return false;
    }
    QStringList sorted = m_nodes[folderId].children;
    std::sort(sorted.begin(), sorted.end(), [&](const QString &a, const QString &b) {
        const int ga = (foldersFirst && isFolder(a)) ? 0 : 1;
        const int gb = (foldersFirst && isFolder(b)) ? 0 : 1;
        if (ga != gb) {
            return ga < gb;
        }
        return naturalLessThan(displayLabel(a), displayLabel(b));
    });
    if (sorted == m_nodes[folderId].children) {
        return false;
    }
    pushUndo();
    m_nodes[folderId].children = sorted;
    Q_EMIT storeChanged();
    return true;
}

QString BrushBrowserStore::importTagFolders(const QMap<QString, QStringList> &tagMap,
                                            const QString &parentId,
                                            const QString &containerName)
{
    const QString pid = parentId.isEmpty() ? kRootId : parentId;
    if (!isFolder(pid)) {
        return {};
    }
    QMap<QString, QStringList> nonEmpty;
    for (auto it = tagMap.constBegin(); it != tagMap.constEnd(); ++it) {
        QSet<QString> unique(it.value().begin(), it.value().end());
        unique.remove(QString());
        if (!unique.isEmpty()) {
            QStringList sorted = unique.values();
            std::sort(sorted.begin(), sorted.end(), naturalLessThan);
            nonEmpty.insert(it.key(), sorted);
        }
    }
    if (nonEmpty.isEmpty()) {
        return {};
    }

    pushUndo();
    Node container;
    container.id = newId(QStringLiteral("f"));
    container.isFolder = true;
    container.name = uniqueFolderName(pid, containerName);

    QStringList tagKeys = nonEmpty.keys();
    std::sort(tagKeys.begin(), tagKeys.end(), naturalLessThan);

    for (const QString &tagName : tagKeys) {
        Node tagFolder;
        tagFolder.id = newId(QStringLiteral("f"));
        tagFolder.isFolder = true;
        tagFolder.name = tagName;
        for (const QString &pname : nonEmpty.value(tagName)) {
            Node p;
            p.id = newId(QStringLiteral("p"));
            p.isFolder = false;
            p.presetName = pname;
            m_nodes.insert(p.id, p);
            tagFolder.children.append(p.id);
        }
        m_nodes.insert(tagFolder.id, tagFolder);
        container.children.append(tagFolder.id);
    }

    m_nodes.insert(container.id, container);
    m_nodes[pid].children.insert(0, container.id);
    Q_EMIT storeChanged();
    return container.id;
}

// ------------------------------------------------------------------
// Hotkey slots
// ------------------------------------------------------------------

QString BrushBrowserStore::hotkeySlot(int slot) const
{
    if (slot < 0 || slot >= kHotkeySlots) {
        return {};
    }
    return m_hotkeySlots[slot];
}

QString BrushBrowserStore::hotkeySlotNodeId(int slot) const
{
    if (slot < 0 || slot >= kHotkeySlots) {
        return {};
    }
    const QString &nid = m_hotkeySlotNodes[slot];
    if (!nid.isEmpty() && m_nodes.contains(nid)) {
        return nid;
    }
    return {};
}

QVector<int> BrushBrowserStore::slotsForPreset(const QString &presetName) const
{
    if (presetName.isEmpty()) {
        return {};
    }
    return m_presetToSlots.value(presetName);
}

QVector<int> BrushBrowserStore::slotsForEntry(const QString &presetName, const QString &nodeId) const
{
    const QVector<int> all = slotsForPreset(presetName);
    if (nodeId.isEmpty() || all.isEmpty()) {
        return all;
    }
    QVector<int> filtered;
    for (int s : all) {
        const QString boundNid = hotkeySlotNodeId(s);
        // If the slot is bound to a specific virtual copy, only badge that exact copy!
        if (boundNid.isEmpty() || boundNid == nodeId) {
            filtered.append(s);
        }
    }
    return filtered;
}

int BrushBrowserStore::assignedHotkeyCount() const
{
    int count = 0;
    for (int i = 0; i < kHotkeySlots; ++i) {
        if (!m_hotkeySlots[i].isEmpty()) {
            ++count;
        }
    }
    return count;
}

bool BrushBrowserStore::setHotkeySlot(int slot, const QString &presetName, const QString &nodeId)
{
    return setHotkeySlotsBatch({{slot, presetName, nodeId}});
}

bool BrushBrowserStore::setHotkeySlotsBatch(const QVector<HotkeyAssignment> &changes)
{
    QVector<HotkeyAssignment> valid;
    for (const auto &c : changes) {
        if (c.slot < 0 || c.slot >= kHotkeySlots) {
            continue;
        }
        const QString cleanPreset = (c.presetName.trimmed() == QStringLiteral("None")) ? QString() : c.presetName.trimmed();
        const QString cleanNode = (!cleanPreset.isEmpty() && !c.nodeId.isEmpty() && m_nodes.contains(c.nodeId))
                                      ? c.nodeId
                                      : QString();
        if (m_hotkeySlots[c.slot] != cleanPreset || m_hotkeySlotNodes[c.slot] != cleanNode) {
            valid.append({c.slot, cleanPreset, cleanNode});
        }
    }
    if (valid.isEmpty()) {
        return false;
    }
    pushUndo();
    for (const auto &c : valid) {
        m_hotkeySlots[c.slot] = c.presetName;
        m_hotkeySlotNodes[c.slot] = c.nodeId;
    }
    rebuildHotkeyIndex();
    Q_EMIT hotkeysChanged();
    Q_EMIT storeChanged();
    return true;
}

bool BrushBrowserStore::swapHotkeySlots(int srcSlot, int dstSlot)
{
    if (srcSlot < 0 || srcSlot >= kHotkeySlots || dstSlot < 0 || dstSlot >= kHotkeySlots || srcSlot == dstSlot) {
        return false;
    }
    if (m_hotkeySlots[srcSlot] == m_hotkeySlots[dstSlot] && m_hotkeySlotNodes[srcSlot] == m_hotkeySlotNodes[dstSlot]) {
        return false;
    }
    pushUndo();
    std::swap(m_hotkeySlots[srcSlot], m_hotkeySlots[dstSlot]);
    std::swap(m_hotkeySlotNodes[srcSlot], m_hotkeySlotNodes[dstSlot]);
    rebuildHotkeyIndex();
    Q_EMIT hotkeysChanged();
    Q_EMIT storeChanged();
    return true;
}

bool BrushBrowserStore::clearHotkeySlot(int slot)
{
    return setHotkeySlot(slot, QString(), QString());
}

bool BrushBrowserStore::unassignPresetFromAllHotkeys(const QString &presetName)
{
    const QVector<int> slotsList = slotsForPreset(presetName);
    if (slotsList.isEmpty()) {
        return false;
    }
    QVector<HotkeyAssignment> changes;
    changes.reserve(slotsList.size());
    for (int s : slotsList) {
        changes.append({s, QString(), QString()});
    }
    return setHotkeySlotsBatch(changes);
}

bool BrushBrowserStore::unassignEntryHotkeys(const QString &presetName, const QString &nodeId)
{
    const QVector<int> slotsList = slotsForEntry(presetName, nodeId);
    if (slotsList.isEmpty()) {
        return false;
    }
    QVector<HotkeyAssignment> changes;
    changes.reserve(slotsList.size());
    for (int s : slotsList) {
        changes.append({s, QString(), QString()});
    }
    return setHotkeySlotsBatch(changes);
}

QString BrushBrowserStore::rowLabel(int row) const
{
    if (row < 0 || row >= kHotkeyRows) {
        return {};
    }
    return m_rowLabels[row];
}

bool BrushBrowserStore::setRowLabel(int row, const QString &label)
{
    if (row < 0 || row >= kHotkeyRows) {
        return false;
    }
    const QString cleaned = label.trimmed();
    if (m_rowLabels[row] == cleaned) {
        return false;
    }
    pushUndo();
    m_rowLabels[row] = cleaned;
    Q_EMIT hotkeysChanged();
    Q_EMIT storeChanged();
    return true;
}
