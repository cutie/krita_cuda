/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CUTOUT_SYNC_CLIENT_H
#define CUTOUT_SYNC_CLIENT_H

#include "CutoutModel.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QVector>

class QNetworkAccessManager;

class CutoutSyncClient : public QObject
{
    Q_OBJECT
public:
    explicit CutoutSyncClient(QObject *parent = nullptr);
    ~CutoutSyncClient() override = default;

    QString serverBaseUrl() const;
    QString cachedShortIdForUuid(const QString &uuid) const;
    QVector<CutoutBox> cutoutsForShortId(const QString &shortid) const;
    const QVector<CutoutBox> &allCutouts() const { return m_allCutouts; }
    bool hasFetchedCutouts() const { return m_hasFetched; }

    void resolveUuid(const QString &uuid);
    void fetchCutouts();
    void callAdminAction(const QString &action, const QJsonObject &args);

Q_SIGNALS:
    void shortIdResolved(const QString &uuid, const QString &shortid);
    void cutoutsUpdated();
    void adminActionCompleted(bool ok, const QString &message);
    void errorOccurred(const QString &message);

private:
    void postJson(const QString &endpoint, const QJsonObject &body,
                  std::function<void(bool ok, const QJsonObject &resp, const QString &err)> cb);

    QNetworkAccessManager *m_net = nullptr;
    QHash<QString, QString> m_uuidToShortId;
    QSet<QString> m_resolvingUuids;
    QVector<CutoutBox> m_allCutouts;
    bool m_hasFetched = false;
    bool m_fetchingCutouts = false;
};

#endif // CUTOUT_SYNC_CLIENT_H
