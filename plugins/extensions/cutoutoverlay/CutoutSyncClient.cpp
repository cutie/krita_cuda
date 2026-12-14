/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "CutoutSyncClient.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>

CutoutSyncClient::CutoutSyncClient(QObject *parent)
    : QObject(parent)
    , m_net(new QNetworkAccessManager(this))
{
}

QString CutoutSyncClient::serverBaseUrl() const
{
    return readCutoutSyncConfig().serverUrl;
}

QString CutoutSyncClient::cachedShortIdForUuid(const QString &uuid) const
{
    return m_uuidToShortId.value(uuid);
}

QVector<CutoutBox> CutoutSyncClient::cutoutsForShortId(const QString &shortid) const
{
    QVector<CutoutBox> out;
    if (shortid.isEmpty()) return out;
    for (const CutoutBox &b : m_allCutouts) {
        if (b.sourceShortid == shortid) {
            out.append(b);
        }
    }
    return out;
}

void CutoutSyncClient::postJson(const QString &endpoint, const QJsonObject &body,
                                std::function<void(bool, const QJsonObject &, const QString &)> cb)
{
    const CutoutSyncConfig cfg = readCutoutSyncConfig();
    if (!cfg.isValid()) {
        cb(false, {}, QStringLiteral("Gumdrops sync server URL or API key is not configured"));
        return;
    }

    QNetworkRequest req(QUrl(cfg.serverUrl + QStringLiteral("/api/sync/") + endpoint));
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    req.setRawHeader("X-API-Key", cfg.apiKey.toUtf8());
    req.setTransferTimeout(15000);

    const QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    QNetworkReply *reply = m_net->post(req, payload);
    connect(reply, &QNetworkReply::finished, this, [reply, cb = std::move(cb)]() {
        const QByteArray raw = reply->readAll();
        const QJsonDocument doc = QJsonDocument::fromJson(raw);
        const QJsonObject obj = doc.isObject() ? doc.object() : QJsonObject{};
        if (reply->error() == QNetworkReply::NoError) {
            cb(true, obj, {});
        } else {
            QString err = obj.value(QStringLiteral("error")).toString();
            if (err.isEmpty()) {
                err = reply->errorString();
            }
            cb(false, obj, err);
        }
        reply->deleteLater();
    });
}

void CutoutSyncClient::resolveUuid(const QString &uuid)
{
    if (uuid.isEmpty()) return;
    if (m_uuidToShortId.contains(uuid)) {
        Q_EMIT shortIdResolved(uuid, m_uuidToShortId.value(uuid));
        return;
    }
    if (m_resolvingUuids.contains(uuid)) return;
    m_resolvingUuids.insert(uuid);

    QJsonObject body;
    body.insert(QStringLiteral("uuids"), QJsonArray{uuid});

    postJson(QStringLiteral("check-uuids"), body, [this, uuid](bool ok, const QJsonObject &resp, const QString &err) {
        m_resolvingUuids.remove(uuid);
        if (!ok) {
            Q_EMIT errorOccurred(QStringLiteral("Cutout UUID lookup failed: %1").arg(err));
            return;
        }
        const QJsonObject existing = resp.value(QStringLiteral("existing")).toObject();
        const QJsonObject fileObj = existing.value(uuid).toObject();
        const QString shortid = fileObj.value(QStringLiteral("shortid")).toString();
        m_uuidToShortId.insert(uuid, shortid);
        Q_EMIT shortIdResolved(uuid, shortid);
    });
}

void CutoutSyncClient::fetchCutouts()
{
    if (m_fetchingCutouts) return;
    m_fetchingCutouts = true;

    postJson(QStringLiteral("cutouts"), QJsonObject{}, [this](bool ok, const QJsonObject &resp, const QString &err) {
        m_fetchingCutouts = false;
        if (!ok) {
            Q_EMIT errorOccurred(QStringLiteral("Failed to fetch cutouts: %1").arg(err));
            return;
        }
        QVector<CutoutBox> parsed;
        const QJsonArray rows = resp.value(QStringLiteral("rows")).toArray();
        parsed.reserve(rows.size());
        for (const QJsonValue &v : rows) {
            const QJsonObject o = v.toObject();
            CutoutBox b;
            b.id = qint64(o.value(QStringLiteral("id")).toDouble());
            b.shortid = o.value(QStringLiteral("shortid")).toString();
            b.status = o.value(QStringLiteral("status")).toString();
            b.done = o.value(QStringLiteral("done")).toBool();
            b.benchRounds = o.value(QStringLiteral("bench_rounds")).toInt();
            b.note = o.value(QStringLiteral("note")).toString();
            b.wumpas = qint64(o.value(QStringLiteral("wumpas")).toDouble());
            b.x = o.value(QStringLiteral("x")).toDouble();
            b.y = o.value(QStringLiteral("y")).toDouble();
            b.w = o.value(QStringLiteral("w")).toDouble();
            b.h = o.value(QStringLiteral("h")).toDouble();
            b.queue = o.value(QStringLiteral("queue")).toInt();
            b.sourceShortid = o.value(QStringLiteral("source_shortid")).toString();
            b.resultShortid = o.value(QStringLiteral("result_shortid")).toString();
            b.housePick = o.value(QStringLiteral("house_pick")).toBool();
            if (b.id > 0 && b.w > 0.0 && b.h > 0.0) {
                parsed.append(b);
            }
        }
        m_allCutouts = std::move(parsed);
        m_hasFetched = true;
        Q_EMIT cutoutsUpdated();
    });
}

void CutoutSyncClient::callAdminAction(const QString &action, const QJsonObject &args)
{
    QJsonObject body;
    body.insert(QStringLiteral("action"), action);
    body.insert(QStringLiteral("args"), args);

    postJson(QStringLiteral("admin"), body, [this, action](bool ok, const QJsonObject &, const QString &err) {
        if (!ok) {
            Q_EMIT adminActionCompleted(false, err);
            return;
        }
        Q_EMIT adminActionCompleted(true, action);
        fetchCutouts();
    });
}
