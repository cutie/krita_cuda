/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "SyncBridgePlugin.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QRunnable>
#include <QThreadPool>
#include <QUuid>
#include <QVector>
#include <algorithm>
#include <cmath>
#include <future>
#include <memory>
#include <vector>

#include <webp/encode.h>
#include <webp/mux.h>

#include <kpluginfactory.h>

#include <KoColorConversionTransformation.h>
#include <KoColorSpaceRegistry.h>
#include <KisDocument.h>
#include <KisGpuMergeHook.h>
#include <KisPart.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_node.h>
#include <kis_paint_device.h>

namespace {

struct ExportJob {
    QString id;
    QString outPath;
    QString format; // "png", "webp", "webp_anim"
    bool hasCrop = false;
    QRect crop;
    bool hasVis = false;
    QHash<QString, bool> vis;
    bool isolateGroups = false;
    int startFrame = 0;
    int endFrame = 0;
    int fps = 12;
    qint64 maxBytes = 0;
};

struct JobOutcome {
    QString id;
    bool ok = false;
    QString path;
    qint64 bytes = 0;
    QString error;
};

KisDocument *findDocumentByPath(const QString &docPath)
{
    if (docPath.isEmpty()) return nullptr;
    const QString targetCanon = QFileInfo(docPath).canonicalFilePath();
    const QList<QPointer<KisDocument>> docs = KisPart::instance()->documents();
    for (const QPointer<KisDocument> &doc : docs) {
        if (!doc || !doc->image()) continue;
        if (doc->path() == docPath) return doc.data();
        if (!targetCanon.isEmpty() && QFileInfo(doc->path()).canonicalFilePath() == targetCanon) {
            return doc.data();
        }
    }
    return nullptr;
}

void mapClonedNodes(KisNodeSP orig, KisNodeSP cloned, QHash<QString, KisNodeSP> &outMap)
{
    if (!orig || !cloned) return;
    outMap.insert(orig->uuid().toString(), cloned);
    KisNodeSP oc = orig->firstChild();
    KisNodeSP cc = cloned->firstChild();
    while (oc && cc) {
        mapClonedNodes(oc, cc, outMap);
        oc = oc->nextSibling();
        cc = cc->nextSibling();
    }
}

void applyVisibilityToClone(const QHash<QString, KisNodeSP> &nodeMap,
                            const QHash<QString, bool> &vis,
                            bool isolateGroups)
{
    for (auto it = vis.constBegin(); it != vis.constEnd(); ++it) {
        auto nit = nodeMap.constFind(it.key());
        if (nit == nodeMap.constEnd() || !nit.value()) continue;
        KisNodeSP node = nit.value();
        node->setVisible(it.value());
        if (isolateGroups && it.value()) {
            if (auto *grp = dynamic_cast<KisGroupLayer *>(node.data())) {
                grp->setPassThroughMode(false);
            }
        }
    }
}

QImage deviceToSRGBImage(KisPaintDeviceSP dev, const QRect &rect)
{
    if (!dev || rect.isEmpty()) return {};
    const KoColorProfile *srgb = KoColorSpaceRegistry::instance()->p709SRGBProfile();
    QImage img = dev->convertToQImage(
        srgb,
        rect.x(), rect.y(), rect.width(), rect.height(),
        KoColorConversionTransformation::internalRenderingIntent(),
        KoColorConversionTransformation::internalConversionFlags());
    if (img.isNull()) return {};
    if (img.format() != QImage::Format_ARGB32 && img.format() != QImage::Format_RGB32) {
        img = img.convertToFormat(QImage::Format_ARGB32);
    }
    return img;
}

bool saveLosslessWebP(const QImage &srcImg, const QString &outPath, qint64 &outBytes, QString &err)
{
    if (srcImg.isNull()) {
        err = QStringLiteral("null image");
        return false;
    }
    QImage img = (srcImg.format() == QImage::Format_ARGB32)
                     ? srcImg
                     : srcImg.convertToFormat(QImage::Format_ARGB32);

    WebPConfig config;
    if (!WebPConfigInit(&config)) {
        err = QStringLiteral("WebPConfigInit failed");
        return false;
    }
    config.lossless = 1;
    config.quality = 75.0f;
    config.method = 4;
    config.thread_level = 1;

    WebPPicture pic;
    if (!WebPPictureInit(&pic)) {
        err = QStringLiteral("WebPPictureInit failed");
        return false;
    }
    pic.use_argb = 1;
    pic.width = img.width();
    pic.height = img.height();

    if (!WebPPictureImportBGRA(&pic, img.constBits(), img.bytesPerLine())) {
        WebPPictureFree(&pic);
        err = QStringLiteral("WebPPictureImportBGRA failed");
        return false;
    }

    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    pic.writer = WebPMemoryWrite;
    pic.custom_ptr = &writer;

    const int ok = WebPEncode(&config, &pic);
    WebPPictureFree(&pic);
    if (!ok) {
        WebPMemoryWriterClear(&writer);
        err = QStringLiteral("WebPEncode failed");
        return false;
    }

    QDir().mkpath(QFileInfo(outPath).absolutePath());
    QFile f(outPath);
    if (!f.open(QIODevice::WriteOnly)) {
        WebPMemoryWriterClear(&writer);
        err = QStringLiteral("failed to open output file");
        return false;
    }
    const qint64 written = f.write(reinterpret_cast<const char *>(writer.mem), qint64(writer.size));
    f.close();
    const qint64 expected = qint64(writer.size);
    WebPMemoryWriterClear(&writer);

    if (written != expected) {
        err = QStringLiteral("short write");
        return false;
    }
    outBytes = written;
    return true;
}

bool savePng(const QImage &img, const QString &outPath, qint64 &outBytes, QString &err)
{
    if (img.isNull()) {
        err = QStringLiteral("null image");
        return false;
    }
    QDir().mkpath(QFileInfo(outPath).absolutePath());
    if (!img.save(outPath, "PNG")) {
        err = QStringLiteral("QImage::save PNG failed");
        return false;
    }
    outBytes = QFileInfo(outPath).size();
    return outBytes > 0;
}

bool encodeAnimWebPAtScale(const QVector<QImage> &frames, int fps, double scale,
                           QByteArray &outData, QString &err)
{
    if (frames.isEmpty()) {
        err = QStringLiteral("no frames");
        return false;
    }
    const int baseW = frames.first().width();
    const int baseH = frames.first().height();
    const int w = std::max(2, int(std::round(baseW * scale)));
    const int h = std::max(2, int(std::round(baseH * scale)));

    WebPAnimEncoderOptions encOpts;
    if (!WebPAnimEncoderOptionsInit(&encOpts)) {
        err = QStringLiteral("WebPAnimEncoderOptionsInit failed");
        return false;
    }
    encOpts.anim_params.loop_count = 0; // infinite loop
    encOpts.minimize_size = 0;          // fast encode

    WebPAnimEncoder *enc = WebPAnimEncoderNew(w, h, &encOpts);
    if (!enc) {
        err = QStringLiteral("WebPAnimEncoderNew failed");
        return false;
    }

    WebPConfig config;
    WebPConfigInit(&config);
    config.lossless = 1;
    config.quality = 75.0f;
    config.method = 4;
    config.thread_level = 1;

    const int frameMs = std::max(1, int(std::round(1000.0 / double(std::max(1, fps)))));
    int timestampMs = 0;

    for (const QImage &raw : frames) {
        QImage img = (raw.width() == w && raw.height() == h)
                         ? raw
                         : raw.scaled(w, h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (img.format() != QImage::Format_ARGB32) {
            img = img.convertToFormat(QImage::Format_ARGB32);
        }

        WebPPicture pic;
        if (!WebPPictureInit(&pic)) {
            WebPAnimEncoderDelete(enc);
            err = QStringLiteral("WebPPictureInit failed");
            return false;
        }
        pic.use_argb = 1;
        pic.width = w;
        pic.height = h;
        if (!WebPPictureImportBGRA(&pic, img.constBits(), img.bytesPerLine())) {
            WebPPictureFree(&pic);
            WebPAnimEncoderDelete(enc);
            err = QStringLiteral("WebPPictureImportBGRA failed");
            return false;
        }
        const int added = WebPAnimEncoderAdd(enc, &pic, timestampMs, &config);
        WebPPictureFree(&pic);
        if (!added) {
            err = QString::fromUtf8(WebPAnimEncoderGetError(enc));
            WebPAnimEncoderDelete(enc);
            return false;
        }
        timestampMs += frameMs;
    }

    // Flush final frame duration
    if (!WebPAnimEncoderAdd(enc, nullptr, timestampMs, nullptr)) {
        err = QString::fromUtf8(WebPAnimEncoderGetError(enc));
        WebPAnimEncoderDelete(enc);
        return false;
    }

    WebPData webpData;
    WebPDataInit(&webpData);
    const int assembled = WebPAnimEncoderAssemble(enc, &webpData);
    if (!assembled) {
        err = QString::fromUtf8(WebPAnimEncoderGetError(enc));
        WebPDataClear(&webpData);
        WebPAnimEncoderDelete(enc);
        return false;
    }
    WebPAnimEncoderDelete(enc);

    outData = QByteArray(reinterpret_cast<const char *>(webpData.bytes), int(webpData.size));
    WebPDataClear(&webpData);
    return !outData.isEmpty();
}

bool saveAnimWebP(const QVector<QImage> &frames, int fps, qint64 maxBytes,
                  const QString &outPath, qint64 &outBytes, QString &err)
{
    static const double kScales[] = { 1.0, 0.75, 0.5, 0.35 };
    QByteArray encoded;
    for (double sc : kScales) {
        QByteArray candidate;
        QString candErr;
        if (!encodeAnimWebPAtScale(frames, fps, sc, candidate, candErr)) {
            err = candErr;
            return false;
        }
        encoded = std::move(candidate);
        if (maxBytes <= 0 || encoded.size() <= maxBytes) {
            break;
        }
    }
    if (maxBytes > 0 && encoded.size() > maxBytes) {
        err = QStringLiteral("animated WebP exceeded max_bytes (%1 > %2)").arg(encoded.size()).arg(maxBytes);
        return false;
    }
    QDir().mkpath(QFileInfo(outPath).absolutePath());
    QFile f(outPath);
    if (!f.open(QIODevice::WriteOnly)) {
        err = QStringLiteral("failed to open output file");
        return false;
    }
    const qint64 written = f.write(encoded);
    f.close();
    if (written != encoded.size()) {
        err = QStringLiteral("short write");
        return false;
    }
    outBytes = written;
    return true;
}

struct ExportBatchData {
    QString jobId;
    QRect imageBounds;
    KisPaintDeviceSP projSnap; // CoW projection snapshot for no-vis flat still
    KisImageSP clonedImage;    // CoW cloned image for visibility-overridden / animated jobs
    QHash<QString, KisNodeSP> clonedNodeMap;
    QVector<ExportJob> jobs;
};

} // namespace

// ---------------------------------------------------------------------------
// NativeSyncExporter
// ---------------------------------------------------------------------------

NativeSyncExporter::NativeSyncExporter(QObject *parent)
    : QObject(parent)
{
    setObjectName(QStringLiteral("gumdrops_native_exporter"));
}

NativeSyncExporter::~NativeSyncExporter() = default;

QString NativeSyncExporter::startExport(const QString &specJson)
{
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(specJson.toUtf8(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        return {};
    }

    const QJsonObject root = doc.object();
    const QString docPath = root.value(QStringLiteral("doc_path")).toString();
    KisDocument *kisDoc = findDocumentByPath(docPath);
    if (!kisDoc || !kisDoc->image()) {
        return {};
    }

    KisImageSP origImg = kisDoc->image();
    const QJsonArray jobsArr = root.value(QStringLiteral("jobs")).toArray();
    if (jobsArr.isEmpty()) {
        return {};
    }

    auto batch = std::make_shared<ExportBatchData>();
    batch->imageBounds = origImg->bounds();

    bool needsProjSnap = false;
    bool needsClone = false;

    for (const QJsonValue &jv : jobsArr) {
        const QJsonObject jo = jv.toObject();
        ExportJob job;
        job.id = jo.value(QStringLiteral("id")).toString();
        job.outPath = jo.value(QStringLiteral("out_path")).toString();
        job.format = jo.value(QStringLiteral("format")).toString(QStringLiteral("png"));
        if (jo.contains(QStringLiteral("crop")) && jo.value(QStringLiteral("crop")).isArray()) {
            const QJsonArray ca = jo.value(QStringLiteral("crop")).toArray();
            if (ca.size() == 4) {
                job.hasCrop = true;
                job.crop = QRect(ca[0].toInt(), ca[1].toInt(), ca[2].toInt(), ca[3].toInt());
            }
        }
        job.hasVis = jo.value(QStringLiteral("has_vis")).toBool(false);
        if (job.hasVis && jo.value(QStringLiteral("vis")).isObject()) {
            const QJsonObject vo = jo.value(QStringLiteral("vis")).toObject();
            for (auto it = vo.constBegin(); it != vo.constEnd(); ++it) {
                job.vis.insert(it.key(), it.value().toBool());
            }
        }
        job.isolateGroups = jo.value(QStringLiteral("isolate_groups")).toBool(false);
        job.startFrame = jo.value(QStringLiteral("start")).toInt(0);
        job.endFrame = jo.value(QStringLiteral("end")).toInt(0);
        job.fps = std::max(1, jo.value(QStringLiteral("fps")).toInt(12));
        job.maxBytes = qint64(jo.value(QStringLiteral("max_bytes")).toDouble(0.0));

        if (job.format == QLatin1String("webp_anim") || job.hasVis) {
            needsClone = true;
        } else {
            needsProjSnap = true;
        }
        batch->jobs.append(std::move(job));
    }

    // Fast CoW snapshot on UI thread (never mutates the live document!)
    if (needsProjSnap && origImg->projection()) {
        KisGpuMergeHook::flushImageBarrier(origImg.data(), /*invalidateGpu=*/false);
        batch->projSnap = new KisPaintDevice(*origImg->projection(), KritaUtils::CopySnapshot, nullptr);
    }
    if (needsClone) {
        batch->clonedImage = KisImageSP(origImg->clone(true));
        if (batch->clonedImage && batch->clonedImage->root() && origImg->root()) {
            mapClonedNodes(origImg->root(), batch->clonedImage->root(), batch->clonedNodeMap);
        }
    }

    QString jobId;
    {
        QMutexLocker lock(&m_mutex);
        jobId = QStringLiteral("sync_%1").arg(m_nextId++);
        m_results.insert(jobId, QString()); // empty = running
    }
    batch->jobId = jobId;

    // Run compositing + PNG/WebP encoding completely off the UI thread
    QThreadPool::globalInstance()->start([this, batch]() {
        std::vector<std::future<JobOutcome>> encodeFutures;
        QVector<const ExportJob *> animJobs;

        // 1. Process still jobs (compositing on clone sequentially, encoding in parallel!)
        for (const ExportJob &job : batch->jobs) {
            if (job.format == QLatin1String("webp_anim")) {
                animJobs.append(&job);
                continue;
            }

            const QRect rect = job.hasCrop
                                   ? job.crop.intersected(batch->imageBounds)
                                   : batch->imageBounds;
            QImage rendered;
            if (!job.hasVis && batch->projSnap) {
                rendered = deviceToSRGBImage(batch->projSnap, rect);
            } else if (batch->clonedImage) {
                if (job.hasVis) {
                    applyVisibilityToClone(batch->clonedNodeMap, job.vis, job.isolateGroups);
                }
                batch->clonedImage->refreshGraphAsync();
                batch->clonedImage->waitForDone();
                rendered = deviceToSRGBImage(batch->clonedImage->projection(), rect);
            }

            const QString id = job.id;
            const QString outPath = job.outPath;
            const QString fmt = job.format;

            encodeFutures.push_back(std::async(std::launch::async, [id, outPath, fmt, rendered]() -> JobOutcome {
                JobOutcome out;
                out.id = id;
                out.path = outPath;
                if (rendered.isNull()) {
                    out.error = QStringLiteral("empty projection");
                    return out;
                }
                if (fmt == QLatin1String("webp")) {
                    out.ok = saveLosslessWebP(rendered, outPath, out.bytes, out.error);
                } else {
                    out.ok = savePng(rendered, outPath, out.bytes, out.error);
                }
                return out;
            }));
        }

        // 2. Process animated jobs (shared timeline walk on clone, then parallel WebPAnimEncoder!)
        if (!animJobs.isEmpty() && batch->clonedImage && batch->clonedImage->animationInterface()) {
            int minStart = animJobs.first()->startFrame;
            int maxEnd = animJobs.first()->endFrame;
            for (const ExportJob *j : animJobs) {
                minStart = std::min(minStart, j->startFrame);
                maxEnd = std::max(maxEnd, j->endFrame);
            }

            QVector<QVector<QImage>> roleFrames(animJobs.size());
            KisImageAnimationInterface *anim = batch->clonedImage->animationInterface();

            for (int f = minStart; f <= maxEnd; ++f) {
                anim->switchCurrentTimeAsync(f, KisImageAnimationInterface::STAO_NONE);
                batch->clonedImage->waitForDone();

                for (int i = 0; i < animJobs.size(); ++i) {
                    const ExportJob *j = animJobs[i];
                    if (f < j->startFrame || f > j->endFrame) continue;
                    if (j->hasVis) {
                        applyVisibilityToClone(batch->clonedNodeMap, j->vis, j->isolateGroups);
                    }
                    batch->clonedImage->refreshGraphAsync();
                    batch->clonedImage->waitForDone();
                    const QRect rect = j->hasCrop
                                           ? j->crop.intersected(batch->imageBounds)
                                           : batch->imageBounds;
                    QImage frameImg = deviceToSRGBImage(batch->clonedImage->projection(), rect);
                    if (!frameImg.isNull()) {
                        roleFrames[i].append(std::move(frameImg));
                    }
                }
            }

            for (int i = 0; i < animJobs.size(); ++i) {
                const ExportJob *j = animJobs[i];
                const QString id = j->id;
                const QString outPath = j->outPath;
                const int fps = j->fps;
                const qint64 maxBytes = j->maxBytes;
                QVector<QImage> frames = std::move(roleFrames[i]);

                encodeFutures.push_back(std::async(std::launch::async,
                    [id, outPath, fps, maxBytes, frames = std::move(frames)]() -> JobOutcome {
                        JobOutcome out;
                        out.id = id;
                        out.path = outPath;
                        out.ok = saveAnimWebP(frames, fps, maxBytes, outPath, out.bytes, out.error);
                        return out;
                    }));
            }
        }

        QJsonObject resultsObj;
        for (auto &fut : encodeFutures) {
            const JobOutcome out = fut.get();
            QJsonObject jo;
            jo.insert(QStringLiteral("ok"), out.ok);
            jo.insert(QStringLiteral("path"), out.path);
            jo.insert(QStringLiteral("bytes"), double(out.bytes));
            if (!out.error.isEmpty()) {
                jo.insert(QStringLiteral("error"), out.error);
            }
            resultsObj.insert(out.id, jo);
        }

        QJsonObject resp;
        resp.insert(QStringLiteral("ok"), true);
        resp.insert(QStringLiteral("results"), resultsObj);
        const QString json = QString::fromUtf8(QJsonDocument(resp).toJson(QJsonDocument::Compact));

        QMutexLocker lock(&m_mutex);
        m_results.insert(batch->jobId, json);
    });

    return jobId;
}

QString NativeSyncExporter::pollExport(const QString &jobId)
{
    QMutexLocker lock(&m_mutex);
    auto it = m_results.find(jobId);
    if (it == m_results.end()) {
        return QStringLiteral("{\"ok\":false,\"error\":\"unknown job\"}");
    }
    if (it.value().isEmpty()) {
        return {}; // still running
    }
    const QString result = it.value();
    m_results.erase(it);
    return result;
}

// ---------------------------------------------------------------------------
// SyncBridgePlugin
// ---------------------------------------------------------------------------

K_PLUGIN_FACTORY_WITH_JSON(SyncBridgePluginFactory, "kritasyncbridge.json", registerPlugin<SyncBridgePlugin>();)

SyncBridgePlugin::SyncBridgePlugin(QObject *parent, const QVariantList &)
    : KisActionPlugin(parent)
{
    if (qApp && !qApp->findChild<QObject *>(QStringLiteral("gumdrops_native_exporter"))) {
        new NativeSyncExporter(qApp);
    }
}

SyncBridgePlugin::~SyncBridgePlugin() = default;

#include "SyncBridgePlugin.moc"
