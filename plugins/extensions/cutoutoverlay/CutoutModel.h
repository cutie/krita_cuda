/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CUTOUT_MODEL_H
#define CUTOUT_MODEL_H

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRectF>
#include <QString>
#include <QVector>

#include <KConfigGroup>
#include <KSharedConfig>

#include <kis_image.h>
#include <kis_node.h>

struct CutoutBox {
    qint64 id = 0;
    QString shortid;
    QString status; // "OPEN" | "WON"
    bool done = false;
    int benchRounds = 0;
    QString note;
    qint64 wumpas = 0; // minor units (divide by 100 for display)
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
    int queue = 0;
    QString sourceShortid;
    QString resultShortid;
    bool housePick = false;

    int wumpasDisplay() const { return int((wumpas + 50) / 100); }
    bool isOpen() const { return status == QLatin1String("OPEN"); }
    bool isWon() const { return status == QLatin1String("WON"); }
    bool isDeveloped() const { return !resultShortid.isEmpty(); }
};

struct CutoutSyncConfig {
    QString serverUrl;
    QString apiKey;

    bool isValid() const { return !serverUrl.isEmpty() && !apiKey.isEmpty(); }
};

inline CutoutSyncConfig readCutoutSyncConfig()
{
    CutoutSyncConfig cfg;
    KConfigGroup grp(KSharedConfig::openConfig(), QString());
    cfg.serverUrl = grp.readEntry("sketchbookmode_sync_server_url", QStringLiteral("http://localhost:5000")).trimmed();
    while (cfg.serverUrl.endsWith(QLatin1Char('/'))) {
        cfg.serverUrl.chop(1);
    }
    cfg.apiKey = grp.readEntry("sketchbookmode_sync_api_key", QString()).trimmed();
    return cfg;
}

/**
 * Walk up from kraPath to find .sync.json and extract the document's sync UUID
 * (matches gumdrops_sync/website.py doc_uuid).
 */
inline QString resolveDocumentSyncUuid(const QString &kraPath)
{
    if (kraPath.isEmpty()) return {};
    QFileInfo fi(kraPath);
    const QString canonFile = fi.canonicalFilePath().isEmpty() ? fi.absoluteFilePath() : fi.canonicalFilePath();
    QDir dir = QFileInfo(canonFile).dir();

    for (int depth = 0; depth < 10; ++depth) {
        const QString manifestPath = dir.filePath(QStringLiteral(".sync.json"));
        QFile f(manifestPath);
        if (f.exists() && f.open(QIODevice::ReadOnly)) {
            const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
            f.close();
            if (doc.isObject()) {
                const QJsonObject root = doc.object();
                QJsonObject files = root.value(QStringLiteral("files")).toObject();
                if (files.isEmpty()) {
                    files = root.value(QStringLiteral("synced")).toObject();
                }
                const QString rel = dir.relativeFilePath(canonFile);
                const QJsonObject entry = files.value(rel).toObject();
                const QString uuid = entry.value(QStringLiteral("uuid")).toString();
                if (!uuid.isEmpty()) return uuid;
            }
            // Stop at the first .sync.json found (it's the art root)
            break;
        }
        if (!dir.cdUp()) break;
    }
    return {};
}

namespace CutoutCropDetail {

inline bool hasTag(const QString &name, const QString &tag)
{
    return name.contains(tag, Qt::CaseInsensitive);
}

inline void collectCropBounds(KisNodeSP node, bool ignoredAncestor, QRect &unionRect)
{
    if (!node) return;
    const QString name = node->name();
    const bool ignored = ignoredAncestor || hasTag(name, QStringLiteral("[ignore]"));
    if (!ignored && hasTag(name, QStringLiteral("[crop]"))) {
        const QRect b = node->exactBounds();
        if (!b.isEmpty()) {
            unionRect = unionRect.isEmpty() ? b : unionRect.united(b);
        }
    }
    for (KisNodeSP child = node->firstChild(); child; child = child->nextSibling()) {
        collectCropBounds(child, ignored, unionRect);
    }
}

} // namespace CutoutCropDetail

/**
 * Resolve the effective published frame of an image in image-pixel coordinates.
 * If the document has non-ignored [crop] layers with non-empty bounds smaller than the
 * canvas, returns their clamped union AABB; otherwise returns the full image bounds.
 */
inline QRectF resolveCutoutFrame(KisImageSP image)
{
    if (!image) return {};
    const QRect imgBounds = image->bounds();
    if (imgBounds.isEmpty()) return {};

    QRect cropRect;
    CutoutCropDetail::collectCropBounds(image->root(), false, cropRect);
    cropRect = cropRect.intersected(imgBounds);
    if (!cropRect.isEmpty() && cropRect != imgBounds) {
        return QRectF(cropRect);
    }
    return QRectF(imgBounds);
}

inline QRectF cutoutImageRect(const CutoutBox &box, const QRectF &frame)
{
    return QRectF(
        frame.x() + box.x * frame.width(),
        frame.y() + box.y * frame.height(),
        box.w * frame.width(),
        box.h * frame.height());
}

#endif // CUTOUT_MODEL_H
