/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BRUSH_PRESET_REGISTRY_H
#define BRUSH_PRESET_REGISTRY_H

#include <QHash>
#include <QImage>
#include <QMap>
#include <QObject>
#include <QPair>
#include <QPixmap>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <brushengine/kis_paintop_preset.h>

class KisResourceModel;

class BrushPresetRegistry : public QObject
{
    Q_OBJECT
public:
    explicit BrushPresetRegistry(QObject *parent = nullptr);

    QStringList allPresetNames();
    bool presetExists(const QString &name);
    QString canonicalPresetName(const QString &name);
    KisPaintOpPresetSP resolvePreset(const QString &name);

    QPixmap thumbnailPixmap(const QString &name, int size);
    QImage baseImage(const QString &name);

    QString presetXml(const QString &name);
    QMap<QString, QStringList> readKritaTags();

    // Returns {syncedFromDisk, deltaPresetCount}
    QPair<bool, int> rescanDisk();
    void invalidateCache();

Q_SIGNALS:
    void presetsChanged();

private Q_SLOTS:
    void scheduleRebuild();
    void rebuildIndex();

private:
    KisResourceModel *ensureModel();
    void ensureIndex();
    int resolveRow(const QString &name);
    QPixmap missingPixmap(int size);
    static QString normalizeKey(const QString &name);

    KisResourceModel *m_model = nullptr;
    bool m_indexBuilt = false;
    QStringList m_allNames;
    QHash<QString, int> m_exactRow;
    QHash<QString, int> m_normRow;

    QHash<QString, QImage> m_baseImages;
    QHash<QPair<QString, int>, QPixmap> m_scaledPixmaps;
    QHash<int, QPixmap> m_missingPixmaps;

    QTimer m_rebuildTimer;
};

#endif // BRUSH_PRESET_REGISTRY_H
