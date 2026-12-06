/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SYNC_BRIDGE_PLUGIN_H
#define SYNC_BRIDGE_PLUGIN_H

#include <QHash>
#include <QMutex>
#include <QObject>
#include <QString>
#include <KisActionPlugin.h>

class NativeSyncExporter : public QObject
{
    Q_OBJECT
public:
    explicit NativeSyncExporter(QObject *parent = nullptr);
    ~NativeSyncExporter() override;

    // Async API (callable from Python via QMetaObject.invokeMethod):
    // Takes CoW snapshot on UI thread, runs compositing + PNG/WebP encoding on worker thread.
    // Returns a job ID (empty string on immediate error).
    Q_INVOKABLE QString startExport(const QString &specJson);

    // Returns "" while still running, or result JSON once complete (and removes job entry).
    Q_INVOKABLE QString pollExport(const QString &jobId);

private:
    QMutex m_mutex;
    int m_nextId = 1;
    QHash<QString, QString> m_results; // empty value = running, non-empty = done JSON
};

class SyncBridgePlugin : public KisActionPlugin
{
    Q_OBJECT
public:
    SyncBridgePlugin(QObject *parent, const QVariantList &);
    ~SyncBridgePlugin() override;
};

#endif // SYNC_BRIDGE_PLUGIN_H
