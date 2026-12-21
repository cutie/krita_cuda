/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "BrushPresetRegistry.h"

#include <QColor>
#include <QDomDocument>
#include <QPainter>
#include <QSet>

#include <KisResourceLocator.h>
#include <KisResourceModel.h>
#include <KisResourceServerProvider.h>

BrushPresetRegistry::BrushPresetRegistry(QObject *parent)
    : QObject(parent)
{
    m_rebuildTimer.setSingleShot(true);
    m_rebuildTimer.setInterval(0);
    connect(&m_rebuildTimer, &QTimer::timeout, this, &BrushPresetRegistry::rebuildIndex);
}

KisResourceModel *BrushPresetRegistry::ensureModel()
{
    if (m_model) {
        return m_model;
    }
    auto *provider = KisResourceServerProvider::instance();
    if (!provider) {
        return nullptr;
    }
    auto *server = provider->paintOpPresetServer();
    if (!server) {
        return nullptr;
    }
    m_model = server->resourceModel();
    if (m_model) {
        connect(m_model, &QAbstractItemModel::rowsInserted, this, &BrushPresetRegistry::scheduleRebuild);
        connect(m_model, &QAbstractItemModel::rowsRemoved, this, &BrushPresetRegistry::scheduleRebuild);
        connect(m_model, &QAbstractItemModel::modelReset, this, &BrushPresetRegistry::scheduleRebuild);
        connect(m_model, &QAbstractItemModel::layoutChanged, this, &BrushPresetRegistry::scheduleRebuild);
        connect(m_model, &QAbstractItemModel::dataChanged, this, &BrushPresetRegistry::scheduleRebuild);
    }
    return m_model;
}

void BrushPresetRegistry::scheduleRebuild()
{
    m_indexBuilt = false;
    if (!m_rebuildTimer.isActive()) {
        m_rebuildTimer.start();
    }
}

void BrushPresetRegistry::rebuildIndex()
{
    m_indexBuilt = false;
    m_baseImages.clear();
    m_scaledPixmaps.clear();
    ensureIndex();
    Q_EMIT presetsChanged();
}

void BrushPresetRegistry::invalidateCache()
{
    m_indexBuilt = false;
    m_baseImages.clear();
    m_scaledPixmaps.clear();
    ensureIndex();
    Q_EMIT presetsChanged();
}

QString BrushPresetRegistry::normalizeKey(const QString &name)
{
    QString s = name.trimmed().toLower();
    s.replace(QLatin1Char('_'), QLatin1Char(' '));
    return s;
}

void BrushPresetRegistry::ensureIndex()
{
    if (m_indexBuilt) {
        return;
    }
    m_indexBuilt = true;
    m_allNames.clear();
    m_exactRow.clear();
    m_normRow.clear();

    KisResourceModel *model = ensureModel();
    if (!model) {
        return;
    }
    const int rows = model->rowCount();
    m_allNames.reserve(rows);
    m_exactRow.reserve(rows);
    m_normRow.reserve(rows);

    for (int r = 0; r < rows; ++r) {
        const QModelIndex idx = model->index(r, KisAbstractResourceModel::Name);
        const QString name = model->data(idx, Qt::DisplayRole).toString();
        if (name.isEmpty()) {
            continue;
        }
        if (!m_exactRow.contains(name)) {
            m_allNames.append(name);
        }
        // KisAllResourcesModel orders rows by resources.id ASC (oldest default/bundle first).
        // Overwrite duplicates so we resolve to the last (highest id / newest edited or bundle)
        // resource, matching legacy Krita::resources("preset") behavior.
        m_exactRow.insert(name, r);
        m_normRow.insert(normalizeKey(name), r);
    }
}

int BrushPresetRegistry::resolveRow(const QString &name)
{
    if (name.isEmpty() || name == QStringLiteral("None")) {
        return -1;
    }
    ensureIndex();

    auto findInMaps = [&]() -> int {
        auto it = m_exactRow.constFind(name);
        if (it != m_exactRow.constEnd()) {
            return it.value();
        }
        const QString stripped = name.trimmed();
        it = m_exactRow.constFind(stripped);
        if (it != m_exactRow.constEnd()) {
            return it.value();
        }
        QString altSpace = stripped;
        altSpace.replace(QLatin1Char('_'), QLatin1Char(' '));
        it = m_exactRow.constFind(altSpace);
        if (it != m_exactRow.constEnd()) {
            return it.value();
        }
        QString altUnder = stripped;
        altUnder.replace(QLatin1Char(' '), QLatin1Char('_'));
        it = m_exactRow.constFind(altUnder);
        if (it != m_exactRow.constEnd()) {
            return it.value();
        }
        auto nit = m_normRow.constFind(normalizeKey(stripped));
        if (nit != m_normRow.constEnd()) {
            return nit.value();
        }
        return -1;
    };

    return findInMaps();
}

QStringList BrushPresetRegistry::allPresetNames()
{
    ensureIndex();
    return m_allNames;
}

bool BrushPresetRegistry::presetExists(const QString &name)
{
    return resolveRow(name) >= 0;
}

QString BrushPresetRegistry::canonicalPresetName(const QString &name)
{
    const int row = resolveRow(name);
    if (row < 0 || !m_model) {
        return {};
    }
    return m_model->data(m_model->index(row, KisAbstractResourceModel::Name), Qt::DisplayRole).toString();
}

KisPaintOpPresetSP BrushPresetRegistry::resolvePreset(const QString &name)
{
    int row = resolveRow(name);
    if (row < 0) {
        // Retry once after rebuilding index in case a brand-new preset was just created
        m_indexBuilt = false;
        row = resolveRow(name);
    }
    if (row < 0 || !m_model) {
        return {};
    }
    KoResourceSP res = m_model->resourceForIndex(m_model->index(row, 0));
    return res.dynamicCast<KisPaintOpPreset>();
}

QPixmap BrushPresetRegistry::missingPixmap(int size)
{
    auto it = m_missingPixmaps.constFind(size);
    if (it != m_missingPixmaps.constEnd()) {
        return it.value();
    }
    QPixmap pm(size, size);
    pm.fill(QColor(55, 55, 60));
    QPainter painter(&pm);
    painter.setPen(QColor(150, 150, 160));
    painter.drawRect(1, 1, size - 3, size - 3);
    painter.drawText(pm.rect(), Qt::AlignCenter, QStringLiteral("?"));
    painter.end();
    m_missingPixmaps.insert(size, pm);
    return pm;
}

QImage BrushPresetRegistry::baseImage(const QString &name)
{
    auto it = m_baseImages.constFind(name);
    if (it != m_baseImages.constEnd()) {
        return it.value();
    }
    const int row = resolveRow(name);
    if (row < 0 || !m_model) {
        return {};
    }
    QImage img = m_model->data(m_model->index(row, KisAbstractResourceModel::Thumbnail), Qt::DisplayRole).value<QImage>();
    if (img.isNull()) {
        KoResourceSP res = m_model->resourceForIndex(m_model->index(row, 0));
        if (res) {
            img = res->image();
        }
    }
    if (img.isNull()) {
        m_baseImages.insert(name, QImage());
        return {};
    }
    if (img.width() > 192 || img.height() > 192) {
        img = img.scaled(192, 192, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    m_baseImages.insert(name, img);
    return img;
}

QPixmap BrushPresetRegistry::thumbnailPixmap(const QString &name, int size)
{
    const int clamped = qMax(8, size);
    const QPair<QString, int> key(name, clamped);
    auto it = m_scaledPixmaps.constFind(key);
    if (it != m_scaledPixmaps.constEnd()) {
        return it.value();
    }
    const QImage img = baseImage(name);
    if (img.isNull()) {
        return missingPixmap(clamped);
    }
    const QImage scaled = img.scaled(clamped, clamped, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    const QPixmap pm = QPixmap::fromImage(scaled);
    if (m_scaledPixmaps.size() > 3000) {
        m_scaledPixmaps.clear();
    }
    m_scaledPixmaps.insert(key, pm);
    return pm;
}

QString BrushPresetRegistry::presetXml(const QString &name)
{
    KisPaintOpPresetSP preset = resolvePreset(name);
    if (!preset) {
        return {};
    }
    QDomDocument xmlDoc;
    QDomElement root = xmlDoc.createElement(QStringLiteral("Preset"));
    preset->toXML(xmlDoc, root);
    xmlDoc.appendChild(root);
    return xmlDoc.toString();
}

QMap<QString, QStringList> BrushPresetRegistry::readKritaTags()
{
    QMap<QString, QStringList> tagMap;
    KisResourceModel *model = ensureModel();
    if (!model) {
        return tagMap;
    }
    const int rows = model->rowCount();
    for (int r = 0; r < rows; ++r) {
        const QString name = model->data(model->index(r, KisAbstractResourceModel::Name), Qt::DisplayRole).toString();
        if (name.isEmpty()) {
            continue;
        }
        const QStringList tags = model->data(model->index(r, 0), Qt::UserRole + KisAbstractResourceModel::Tags).toStringList();
        for (const QString &t : tags) {
            if (!t.isEmpty()) {
                tagMap[t].append(name);
            }
        }
    }
    return tagMap;
}

QPair<bool, int> BrushPresetRegistry::rescanDisk()
{
    ensureIndex();
    const int before = m_allNames.size();
    bool synced = false;
    if (auto *locator = KisResourceLocator::instance()) {
        synced = locator->synchronizeFolderStorage();
    }
    invalidateCache();
    const int after = m_allNames.size();
    return {synced, after - before};
}
