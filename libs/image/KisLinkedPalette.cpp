/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisLinkedPalette.h"

#include <QByteArray>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QStandardPaths>
#include <QUuid>
#include <algorithm>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

#include <KoColor.h>
#include <KoColorSpace.h>
#include <KoColorSpaceRegistry.h>
#include <kundo2command.h>

#include "KisSpriteLayer.h"
#include "kis_annotation.h"
#include "kis_group_layer.h"
#include "kis_image.h"
#include "kis_image_animation_interface.h"
#include "kis_layer_utils.h"
#include "kis_paint_device.h"
#include "kis_paint_device_frames_interface.h"
#include "kis_paint_layer.h"
#include "kis_random_accessor_ng.h"
#include "kis_raster_keyframe_channel.h"
#include "kis_time_span.h"
#include "kis_transaction.h"

namespace {

QJsonObject readPalettesJson(KisImageSP image)
{
    if (!image) return QJsonObject();
    KisAnnotationSP ann = image->annotation(KisLinkedPaletteManager::PALETTES_ANNOTATION);
    if (!ann) return QJsonObject();
    return QJsonDocument::fromJson(ann->annotation()).object();
}

void writePalettesJson(KisImageSP image, const QJsonObject &obj)
{
    if (!image) return;
    image->addAnnotation(KisAnnotationSP(new KisAnnotation(
        KisLinkedPaletteManager::PALETTES_ANNOTATION,
        QStringLiteral("OpenToonz Linked Indexed Palettes"),
        QJsonDocument(obj).toJson(QJsonDocument::Compact))));
    image->setModifiedWithoutUndo();
}

QJsonObject paletteToJson(const KisLinkedPalette &p)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("id"), p.id);
    obj.insert(QStringLiteral("name"), p.name);
    obj.insert(QStringLiteral("activeVariant"), p.activeVariant);

    QJsonArray stylesArr;
    for (const KisLinkedStyle &s : p.styles) {
        QJsonObject so;
        so.insert(QStringLiteral("id"), s.id);
        so.insert(QStringLiteral("name"), s.name);
        so.insert(QStringLiteral("color"), s.color.name(QColor::HexArgb));
        stylesArr.append(so);
    }
    obj.insert(QStringLiteral("styles"), stylesArr);

    QJsonObject varsObj;
    for (auto it = p.variants.constBegin(); it != p.variants.constEnd(); ++it) {
        QJsonObject vo;
        for (auto cit = it.value().constBegin(); cit != it.value().constEnd(); ++cit) {
            vo.insert(QString::number(cit.key()), cit.value().name(QColor::HexArgb));
        }
        varsObj.insert(it.key(), vo);
    }
    obj.insert(QStringLiteral("variants"), varsObj);
    return obj;
}

KisLinkedPalette paletteFromJson(const QJsonObject &obj)
{
    KisLinkedPalette p;
    p.id = obj.value(QStringLiteral("id")).toString();
    p.name = obj.value(QStringLiteral("name")).toString();
    p.activeVariant = obj.value(QStringLiteral("activeVariant")).toString();

    const QJsonArray stylesArr = obj.value(QStringLiteral("styles")).toArray();
    for (const QJsonValue &v : stylesArr) {
        const QJsonObject so = v.toObject();
        KisLinkedStyle s;
        s.id = so.value(QStringLiteral("id")).toInt();
        s.name = so.value(QStringLiteral("name")).toString();
        s.color = QColor(so.value(QStringLiteral("color")).toString());
        if (s.id > 0 && s.color.isValid()) {
            p.styles.append(s);
        }
    }

    const QJsonObject varsObj = obj.value(QStringLiteral("variants")).toObject();
    for (auto it = varsObj.constBegin(); it != varsObj.constEnd(); ++it) {
        QMap<int, QColor> cmap;
        const QJsonObject vo = it.value().toObject();
        for (auto cit = vo.constBegin(); cit != vo.constEnd(); ++cit) {
            QColor c(cit.value().toString());
            if (c.isValid()) cmap.insert(cit.key().toInt(), c);
        }
        p.variants.insert(it.key(), cmap);
    }
    return p;
}

int currentLayerFrameId(KisPaintLayer *layer)
{
    if (!layer || !layer->paintDevice()) return 0;
    if (KisPaintDeviceFramesInterface *fi = layer->paintDevice()->framesInterface()) {
        const int fid = fi->currentFrameId();
        return fid >= 0 ? fid : 0;
    }
    return 0;
}

QString indexAnnotationKey(const QString &layerUuid, int frameId)
{
    return QString::fromLatin1(KisLinkedPaletteManager::INDEX_ANNOTATION_PREFIX)
        + layerUuid + QLatin1Char('/') + QString::number(frameId);
}

// Style-ID index devices use graya8 (2 bytes/px: [gray = styleId (1..255), alpha = 255]).
// Using alpha=255 for indexed pixels ensures KisPaintDevice::exactBounds() is 100% exact
// (unlike alpha16 where values 1..128 quantize to opacityU8==0 and yield empty exactBounds!).
inline quint16 encodeStylePixel(int sid)
{
    if (sid <= 0) return 0;
    return quint16(0xFF00u | quint8(qBound(1, sid, 255)));
}

inline quint16 decodeStylePixel(quint16 raw)
{
    return (raw & 0xFF00u) ? quint16(raw & 0x00FFu) : 0u;
}

KisPaintDeviceSP createEmptyIndexDevice()
{
    return new KisPaintDevice(KoColorSpaceRegistry::instance()->graya8());
}

void recolorDeviceWithIndex(KisPaintDeviceSP pxDev,
                            KisPaintDeviceSP idxDev,
                            const QHash<quint16, QColor> &styleColors,
                            QRect *outTouchedRect = nullptr)
{
    if (!pxDev || !idxDev || styleColors.isEmpty()) return;

    const KoColorSpace *cs = pxDev->colorSpace();
    const int ps = int(cs->pixelSize());
    const bool isRgb8 = (cs->colorModelId().id() == QLatin1String("RGBA") &&
                         cs->colorDepthId().id() == QLatin1String("U8") && ps == 4);

    if (isRgb8 && styleColors.size() == 1) {
        // Ultra-fast cached sparse horizontal-span writer!
        // Scans idxDev ONCE per (device, sequenceNumber, styleId); every subsequent drag tick
        // skips exactBounds() and skips readBytes()/writeBytes() (saves ~88 MB/tick on 9MP layers!).
        auto it = styleColors.constBegin();
        const quint16 targetEncoded = encodeStylePixel(it.key());
        KoColor kc(it.value(), cs);
        const quint8 r = kc.data()[2];
        const quint8 g = kc.data()[1];
        const quint8 b = kc.data()[0];

        struct Run { int y, x0, x1; };
        struct SpanCacheEntry {
            int idxSeq {-1};
            quint16 encoded {0};
            QRect bounds;
            std::vector<Run> runs;
        };
        // Per-device cache! Previously a single slot thrashed across all 14+ layers
        // on every drag tick, causing ~460ms/tick of full idxDev->readBytes() rescans!
        thread_local QHash<const KisPaintDevice *, SpanCacheEntry> s_spanCacheMap;
        if (s_spanCacheMap.size() > 128) s_spanCacheMap.clear();
        SpanCacheEntry &cache = s_spanCacheMap[idxDev.data()];

        const int curSeq = idxDev->sequenceNumber();
        if (cache.idxSeq != curSeq || cache.encoded != targetEncoded) {
            cache.idxSeq = curSeq;
            cache.encoded = targetEncoded;
            cache.runs.clear();
            cache.bounds = QRect();

            const QRect idxRc = idxDev->exactBounds();
            if (!idxRc.isEmpty()) {
                const int iw = idxRc.width();
                const int ih = idxRc.height();
                thread_local std::vector<quint16> s_scanBuf;
                const size_t scanPx = size_t(iw) * size_t(ih);
                if (s_scanBuf.size() < scanPx) s_scanBuf.resize(scanPx);
                idxDev->readBytes(reinterpret_cast<quint8 *>(s_scanBuf.data()), idxRc);

                int minX = iw, minY = ih, maxX = -1, maxY = -1;
                for (int ly = 0; ly < ih; ++ly) {
                    const quint16 *row = s_scanBuf.data() + size_t(ly) * size_t(iw);
                    const int gy = idxRc.y() + ly;
                    int lx = 0;
                    while (lx < iw) {
                        if (row[lx] != targetEncoded) {
                            ++lx;
                            continue;
                        }
                        const int runStart = lx;
                        ++lx;
                        while (lx < iw && row[lx] == targetEncoded) ++lx;
                        cache.runs.push_back({gy, idxRc.x() + runStart, idxRc.x() + lx - 1});
                        if (runStart < minX) minX = runStart;
                        if (lx - 1 > maxX) maxX = lx - 1;
                        if (ly < minY) minY = ly;
                        if (ly > maxY) maxY = ly;
                    }
                }
                if (maxX >= 0) {
                    cache.bounds = QRect(idxRc.x() + minX, idxRc.y() + minY, maxX - minX + 1, maxY - minY + 1);
                }
            }
        }

        if (cache.runs.empty()) return;
        if (outTouchedRect) *outTouchedRect = cache.bounds;

        QElapsedTimer tWrite;
        const bool profWrite = qEnvironmentVariableIsSet("KRITA_GPU_PROFILE");
        if (profWrite) tWrite.start();

        // Write ONLY the matching horizontal spans straight into Krita's live tiles!
        // Split across CPU threads by 64px tile-row band so disjoint tiles never contend.
        const int numRuns = int(cache.runs.size());
        const int threads = (numRuns >= 256)
            ? qBound(1, int(std::thread::hardware_concurrency()), numRuns / 64)
            : 1;
        auto writeSlice = [&](int from, int to) {
            KisRandomAccessorSP acc = pxDev->createRandomAccessorNG();
            for (int i = from; i < to; ++i) {
                const Run &run = cache.runs[size_t(i)];
                int x = run.x0;
                while (x <= run.x1) {
                    acc->moveTo(x, run.y);
                    const int contig = qMin(run.x1 - x + 1, acc->numContiguousColumns(x));
                    quint8 *dst = acc->rawData();
                    for (int k = 0; k < contig; ++k, dst += 4) {
                        if (dst[3] != 0) {
                            dst[0] = b;
                            dst[1] = g;
                            dst[2] = r;
                        }
                    }
                    x += contig;
                }
            }
        };
        if (threads > 1) {
            // Find tile-row-aligned split boundaries (y >> 6) so two threads never touch the same 64x64 tile!
            std::vector<int> splits;
            splits.push_back(0);
            const int targetChunk = (numRuns + threads - 1) / threads;
            for (int idx = targetChunk; idx < numRuns; ) {
                const int tileY = cache.runs[size_t(idx)].y >> 6;
                while (idx < numRuns && (cache.runs[size_t(idx)].y >> 6) == tileY) ++idx;
                if (idx < numRuns) {
                    splits.push_back(idx);
                    idx += targetChunk;
                }
            }
            splits.push_back(numRuns);
            std::vector<std::thread> pool;
            for (size_t s = 1; s + 1 < splits.size(); ++s) {
                pool.emplace_back(writeSlice, splits[s], splits[s + 1]);
            }
            writeSlice(splits[0], splits[1]);
            for (std::thread &th : pool) th.join();
        } else {
            writeSlice(0, numRuns);
        }
        if (profWrite) {
            const qreal wms = tWrite.nsecsElapsed() * 1e-6;
            if (wms >= 5.0) {
                static const QString s_logPath = qEnvironmentVariable("KRITA_GPU_PROFILE_LOG", QStringLiteral("/tmp/krita_gpu_profile.log"));
                QFile f(s_logPath);
                if (f.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
                    f.write(QStringLiteral("[PALETTE_SPAN] runs=%1 bounds=%2x%3 writeMs=%4\n")
                                .arg(cache.runs.size())
                                .arg(cache.bounds.width()).arg(cache.bounds.height())
                                .arg(wms, 0, 'f', 2)
                                .toUtf8());
                }
            }
        }
        return;
    }

    const QRect rc = pxDev->exactBounds().intersected(idxDev->exactBounds());
    if (rc.isEmpty()) return;

    const int w = rc.width();
    const int h = rc.height();
    const size_t pxCount = size_t(w) * size_t(h);

    thread_local std::vector<quint8> s_pxBytes;
    thread_local std::vector<quint16> s_idxBytes;
    const size_t needPxBytes = pxCount * size_t(ps);
    if (s_pxBytes.size() < needPxBytes) s_pxBytes.resize(needPxBytes);
    if (s_idxBytes.size() < pxCount) s_idxBytes.resize(pxCount);

    pxDev->readBytes(s_pxBytes.data(), rc);
    idxDev->readBytes(reinterpret_cast<quint8 *>(s_idxBytes.data()), rc);

    QHash<quint16, QVector<quint8>> convertedColors;
    for (auto it = styleColors.constBegin(); it != styleColors.constEnd(); ++it) {
        KoColor kc(it.value(), cs);
        QVector<quint8> raw(ps);
        std::memcpy(raw.data(), kc.data(), size_t(ps));
        convertedColors.insert(it.key(), raw);
    }

    struct RowBand { int y0, y1; };
    const int stripH = qMax(32, (h + 7) / 8);
    QVector<RowBand> bands;
    for (int y = 0; y < h; y += stripH) bands.append({y, qMin(h, y + stripH)});

    auto runBand = [&](const RowBand &b) {
        for (int y = b.y0; y < b.y1; ++y) {
            const quint16 *idxRow = s_idxBytes.data() + size_t(y) * size_t(w);
            quint8 *pxRow = s_pxBytes.data() + size_t(y) * size_t(w) * size_t(ps);
            for (int x = 0; x < w; ++x) {
                const quint16 sid = decodeStylePixel(idxRow[x]);
                if (sid == 0) continue;
                auto cit = convertedColors.constFind(sid);
                if (cit == convertedColors.constEnd()) continue;

                quint8 *dst = pxRow + size_t(x) * size_t(ps);
                if (isRgb8) {
                    const quint8 alpha = dst[3];
                    if (alpha == 0) continue;
                    const quint8 *src = cit.value().constData();
                    dst[0] = src[0];
                    dst[1] = src[1];
                    dst[2] = src[2];
                    dst[3] = alpha;
                } else {
                    const qreal alpha = cs->opacityF(dst);
                    if (alpha <= 0.0) continue;
                    std::memcpy(dst, cit.value().constData(), size_t(ps));
                    cs->setOpacity(dst, alpha, 1);
                }
            }
        }
    };

    const int threads = (pxCount >= 250000)
        ? qBound(1, int(std::thread::hardware_concurrency()), bands.size())
        : 1;
    if (threads > 1 && bands.size() > 1) {
        std::vector<std::thread> pool;
        const int perThread = (bands.size() + threads - 1) / threads;
        auto runSlice = [&](int from, int to) {
            for (int k = from; k < to; ++k) runBand(bands[k]);
        };
        for (int t = 1; t < threads; ++t) {
            const int from = t * perThread;
            if (from < bands.size()) {
                pool.emplace_back(runSlice, from, qMin(bands.size(), from + perThread));
            }
        }
        runSlice(0, qMin(bands.size(), perThread));
        for (std::thread &th : pool) th.join();
    } else {
        for (const RowBand &b : bands) runBand(b);
    }

    if (outTouchedRect) *outTouchedRect = rc;
    pxDev->writeBytes(s_pxBytes.data(), rc);
}

} // namespace

// =========================================================================
// KisLinkedPalette
// =========================================================================

QColor KisLinkedPalette::effectiveColor(int styleId) const
{
    if (!activeVariant.isEmpty()) {
        auto vit = variants.constFind(activeVariant);
        if (vit != variants.constEnd()) {
            auto cit = vit.value().constFind(styleId);
            if (cit != vit.value().constEnd() && cit.value().isValid()) {
                return cit.value();
            }
        }
    }
    for (const KisLinkedStyle &s : styles) {
        if (s.id == styleId) return s.color;
    }
    return QColor();
}

void KisLinkedPalette::setEffectiveColor(int styleId, const QColor &color)
{
    if (!color.isValid()) return;
    if (!activeVariant.isEmpty()) {
        variants[activeVariant].insert(styleId, color);
        return;
    }
    for (KisLinkedStyle &s : styles) {
        if (s.id == styleId) {
            s.color = color;
            return;
        }
    }
}

int KisLinkedPalette::nextStyleId() const
{
    int maxId = 0;
    for (const KisLinkedStyle &s : styles) maxId = qMax(maxId, s.id);
    return maxId + 1;
}

int KisLinkedPalette::indexOfStyle(int styleId) const
{
    for (int i = 0; i < styles.size(); ++i) {
        if (styles[i].id == styleId) return i;
    }
    return -1;
}

// =========================================================================
// KisLinkedPaletteManager
// =========================================================================

KisLinkedPaletteManager *KisLinkedPaletteManager::instance()
{
    static KisLinkedPaletteManager s_instance;
    return &s_instance;
}

KisLinkedPaletteManager::KisLinkedPaletteManager(QObject *parent)
    : QObject(parent)
{
}

QVector<KisLinkedPalette> KisLinkedPaletteManager::palettes(KisImageSP image) const
{
    QVector<KisLinkedPalette> out;
    if (!image) return out;
    const QJsonArray arr = readPalettesJson(image).value(QStringLiteral("palettes")).toArray();
    for (const QJsonValue &v : arr) {
        KisLinkedPalette p = paletteFromJson(v.toObject());
        if (!p.id.isEmpty()) out.append(p);
    }
    return out;
}

KisLinkedPalette KisLinkedPaletteManager::paletteById(KisImageSP image, const QString &paletteId, bool *found) const
{
    if (found) *found = false;
    if (!image || paletteId.isEmpty()) return KisLinkedPalette();
    for (const KisLinkedPalette &p : palettes(image)) {
        if (p.id == paletteId) {
            if (found) *found = true;
            return p;
        }
    }
    return KisLinkedPalette();
}

KisLinkedPalette KisLinkedPaletteManager::createDefaultPalette(KisImageSP image, const QString &name)
{
    KisLinkedPalette p;
    p.id = QUuid::createUuid().toString();
    p.name = name.isEmpty() ? QStringLiteral("Character Palette") : name;
    p.styles = {
        {1, QStringLiteral("Line"),     QColor(28, 26, 34)},
        {2, QStringLiteral("Skin"),     QColor(246, 206, 182)},
        {3, QStringLiteral("Skin Shd"), QColor(214, 158, 134)},
        {4, QStringLiteral("Hair"),     QColor(72, 54, 92)},
        {5, QStringLiteral("Primary"),  QColor(92, 156, 218)},
        {6, QStringLiteral("Accent"),   QColor(232, 102, 112)},
        {7, QStringLiteral("White"),    QColor(248, 248, 250)},
    };
    if (image) {
        savePalette(image, p);
    }
    return p;
}

void KisLinkedPaletteManager::savePalette(KisImageSP image, const KisLinkedPalette &palette)
{
    if (!image || palette.id.isEmpty()) return;
    QJsonObject root = readPalettesJson(image);
    QJsonArray arr = root.value(QStringLiteral("palettes")).toArray();
    QJsonArray updated;
    bool replaced = false;
    for (const QJsonValue &v : arr) {
        if (v.toObject().value(QStringLiteral("id")).toString() == palette.id) {
            updated.append(paletteToJson(palette));
            replaced = true;
        } else {
            updated.append(v);
        }
    }
    if (!replaced) updated.append(paletteToJson(palette));
    root.insert(QStringLiteral("palettes"), updated);
    if (!root.contains(QStringLiteral("bindings"))) {
        root.insert(QStringLiteral("bindings"), QJsonObject());
    }
    writePalettesJson(image, root);
    Q_EMIT sigPalettesChanged(image.data());
}

void KisLinkedPaletteManager::removePalette(KisImageSP image, const QString &paletteId)
{
    if (!image || paletteId.isEmpty()) return;
    QJsonObject root = readPalettesJson(image);
    QJsonArray arr = root.value(QStringLiteral("palettes")).toArray();
    QJsonArray updated;
    for (const QJsonValue &v : arr) {
        if (v.toObject().value(QStringLiteral("id")).toString() != paletteId) {
            updated.append(v);
        }
    }
    root.insert(QStringLiteral("palettes"), updated);

    QJsonObject bindings = root.value(QStringLiteral("bindings")).toObject();
    QJsonObject cleanedBindings;
    for (auto it = bindings.constBegin(); it != bindings.constEnd(); ++it) {
        if (it.value().toString() != paletteId) cleanedBindings.insert(it.key(), it.value());
    }
    root.insert(QStringLiteral("bindings"), cleanedBindings);
    writePalettesJson(image, root);
    Q_EMIT sigPalettesChanged(image.data());
}

QString KisLinkedPaletteManager::boundPaletteId(KisImageSP image, const QString &levelUuid) const
{
    if (!image || levelUuid.isEmpty()) return QString();
    return readPalettesJson(image).value(QStringLiteral("bindings")).toObject().value(levelUuid).toString();
}

void KisLinkedPaletteManager::bindPaletteToLevel(KisImageSP image, const QString &levelUuid, const QString &paletteId)
{
    if (!image || levelUuid.isEmpty()) return;
    QJsonObject root = readPalettesJson(image);
    QJsonObject bindings = root.value(QStringLiteral("bindings")).toObject();
    if (paletteId.isEmpty()) bindings.remove(levelUuid);
    else bindings.insert(levelUuid, paletteId);
    root.insert(QStringLiteral("bindings"), bindings);
    writePalettesJson(image, root);
    Q_EMIT sigPalettesChanged(image.data());
}

QString KisLinkedPaletteManager::resolvePaletteIdForNode(KisImageSP image, const KisNode *node) const
{
    if (!image || !node) return QString();
    const QJsonObject bindings = readPalettesJson(image).value(QStringLiteral("bindings")).toObject();
    if (bindings.isEmpty()) return QString();

    // 1. Direct binding on node
    const QString direct = bindings.value(node->uuid().toString()).toString();
    if (!direct.isEmpty()) return direct;

    // 2. If node is a KisSpriteLayer, check its drawingSet
    if (const auto *sp = qobject_cast<const KisSpriteLayer *>(node)) {
        if (KisNodeSP set = sp->drawingSet()) {
            const QString setBind = bindings.value(set->uuid().toString()).toString();
            if (!setBind.isEmpty()) return setBind;
        }
    }

    // 3. Check ancestor Sub-Xsheet / group binding
    for (KisNodeSP p = node->parent(); p; p = p->parent()) {
        const QString pBind = bindings.value(p->uuid().toString()).toString();
        if (!pBind.isEmpty()) return pBind;
    }
    return QString();
}

void KisLinkedPaletteManager::setActiveSwatch(const QString &paletteId, int styleId)
{
    {
        QMutexLocker l(&m_mutex);
        m_activePaletteId = paletteId;
        m_activeStyleId = qMax(0, styleId);
    }
    Q_EMIT sigActiveSwatchChanged(paletteId, qMax(0, styleId));
}

QString KisLinkedPaletteManager::activePaletteId() const
{
    QMutexLocker l(&m_mutex);
    return m_activePaletteId;
}

int KisLinkedPaletteManager::activeStyleId() const
{
    QMutexLocker l(&m_mutex);
    return m_activeStyleId;
}

KisPaintDeviceSP KisLinkedPaletteManager::loadIndexDeviceIfPresent(KisImageSP image, KisNode *layer, int frameId)
{
    if (!image || !layer) return KisPaintDeviceSP();
    const QString uuid = layer->uuid().toString();
    {
        QMutexLocker l(&m_mutex);
        auto it = m_indexBuffers.constFind(uuid);
        if (it != m_indexBuffers.constEnd()) {
            auto fit = it.value().constFind(frameId);
            if (fit != it.value().constEnd() && fit.value()) {
                return fit.value();
            }
        }
    }

    // Try loading persisted index buffer from document annotation
    const QString annKey = indexAnnotationKey(uuid, frameId);
    KisAnnotationSP ann = image->annotation(annKey);
    if (!ann || ann->annotation().isEmpty()) return KisPaintDeviceSP();

    const QByteArray raw = qUncompress(ann->annotation());
    if (raw.isEmpty()) return KisPaintDeviceSP();

    QDataStream ds(raw);
    qint32 x = 0, y = 0, w = 0, h = 0;
    ds >> x >> y >> w >> h;
    if (w <= 0 || h <= 0) return KisPaintDeviceSP();

    const qint64 byteCount = qint64(w) * qint64(h) * 2;
    QByteArray pixels(int(byteCount), Qt::Uninitialized);
    if (ds.readRawData(pixels.data(), int(byteCount)) != int(byteCount)) return KisPaintDeviceSP();

    KisPaintDeviceSP idxDev = createEmptyIndexDevice();
    idxDev->writeBytes(reinterpret_cast<const quint8 *>(pixels.constData()), QRect(x, y, w, h));

    QMutexLocker l(&m_mutex);
    m_indexBuffers[uuid].insert(frameId, idxDev);
    return idxDev;
}

KisPaintDeviceSP KisLinkedPaletteManager::ensureIndexDevice(KisImageSP image, KisNode *layer, int frameId)
{
    if (KisPaintDeviceSP existing = loadIndexDeviceIfPresent(image, layer, frameId)) {
        return existing;
    }
    if (!layer) return KisPaintDeviceSP();
    KisPaintDeviceSP idxDev = createEmptyIndexDevice();
    QMutexLocker l(&m_mutex);
    m_indexBuffers[layer->uuid().toString()].insert(frameId, idxDev);
    return idxDev;
}

void KisLinkedPaletteManager::persistIndexDevice(KisImageSP image, KisNode *layer, int frameId, KisPaintDeviceSP idxDev)
{
    if (!image || !layer || !idxDev) return;
    const QString annKey = indexAnnotationKey(layer->uuid().toString(), frameId);
    const QRect rc = idxDev->exactBounds();
    if (rc.isEmpty()) {
        image->removeAnnotation(annKey);
        return;
    }

    QByteArray raw;
    {
        QDataStream ds(&raw, QIODevice::WriteOnly);
        ds << qint32(rc.x()) << qint32(rc.y()) << qint32(rc.width()) << qint32(rc.height());
        const qint64 byteCount = qint64(rc.width()) * qint64(rc.height()) * 2;
        QByteArray pixels(int(byteCount), Qt::Uninitialized);
        idxDev->readBytes(reinterpret_cast<quint8 *>(pixels.data()), rc);
        ds.writeRawData(pixels.constData(), int(byteCount));
    }
    const QByteArray compressed = qCompress(raw, 4);
    image->addAnnotation(KisAnnotationSP(new KisAnnotation(
        annKey, QStringLiteral("OpenToonz Style-ID index"), compressed)));
}

bool KisLinkedPaletteManager::shouldTrackNode(KisNode *node) const
{
    if (!node) return false;
    int sid = 0;
    QString palId;
    {
        QMutexLocker l(&m_mutex);
        sid = m_activeStyleId;
        palId = m_activePaletteId;
    }
    if (sid <= 0 || palId.isEmpty()) return false;
    KisImageWSP imgW = node->image();
    if (!imgW.isValid() || imgW->refCount() <= 0) return false;
    KisImageSP img = imgW.toStrongRef();
    if (!img) return false;
    return resolvePaletteIdForNode(img, node) == palId;
}

void KisLinkedPaletteManager::stampChangedPixels(KisNode *node,
                                                 const QVector<quint8> &beforeBytes,
                                                 KisPaintDeviceSP afterDev,
                                                 const QRect &rect)
{
    if (!node || !afterDev || rect.isEmpty()) return;
    int sid = 0;
    QString palId;
    {
        QMutexLocker l(&m_mutex);
        sid = m_activeStyleId;
        palId = m_activePaletteId;
    }
    if (sid <= 0 || palId.isEmpty()) return;

    KisImageWSP imgW = node->image();
    if (!imgW.isValid() || imgW->refCount() <= 0) return;
    KisImageSP img = imgW.toStrongRef();
    if (!img) return;

    KisPaintLayer *targetLayer = qobject_cast<KisPaintLayer *>(node);
    if (!targetLayer || qobject_cast<KisSpriteLayer *>(node)) return;
    if (resolvePaletteIdForNode(img, targetLayer) != palId) return;

    const KoColorSpace *cs = afterDev->colorSpace();
    const int ps = int(cs->pixelSize());
    const int w = rect.width();
    const int h = rect.height();
    const size_t expectedBytes = size_t(w) * size_t(h) * size_t(ps);
    if (size_t(beforeBytes.size()) != expectedBytes) return;

    QVector<quint8> afterBytes(expectedBytes);
    afterDev->readBytes(afterBytes.data(), rect);

    const int frameId = currentLayerFrameId(targetLayer);
    KisPaintDeviceSP idxDev = ensureIndexDevice(img, targetLayer, frameId);
    if (!idxDev) return;

    QVector<quint16> idxBytes(size_t(w) * size_t(h));
    idxDev->readBytes(reinterpret_cast<quint8 *>(idxBytes.data()), rect);

    const quint16 stampVal = encodeStylePixel(sid);
    bool any = false;
    for (int i = 0; i < w * h; ++i) {
        const quint8 *bPx = beforeBytes.constData() + size_t(i) * size_t(ps);
        const quint8 *aPx = afterBytes.constData() + size_t(i) * size_t(ps);
        if (std::memcmp(bPx, aPx, size_t(ps)) != 0) {
            idxBytes[i] = (cs->opacityU8(aPx) > 0) ? stampVal : 0;
            any = true;
        }
    }
    if (any) {
        idxDev->writeBytes(reinterpret_cast<const quint8 *>(idxBytes.constData()), rect);
        persistIndexDevice(img, targetLayer, frameId, idxDev);
    }
}

void KisLinkedPaletteManager::stampLayerPixels(KisNode *node, KisPaintDeviceSP srcOrResult, const QRect &rect, bool isEraser)
{
    if (!node || !srcOrResult || rect.isEmpty()) return;
    int sid = 0;
    QString palId;
    {
        QMutexLocker l(&m_mutex);
        sid = m_activeStyleId;
        palId = m_activePaletteId;
    }
    if (sid <= 0 && !isEraser) return;

    KisImageWSP imgW = node->image();
    if (!imgW.isValid() || imgW->refCount() <= 0) return;
    KisImageSP img = imgW.toStrongRef();
    if (!img) return;

    // Resolve target paint layer (if painting on a KisSpriteLayer, stamp its underlying drawingSet!)
    KisPaintLayer *targetLayer = nullptr;
    int frameId = 0;
    if (auto *sp = qobject_cast<KisSpriteLayer *>(node)) {
        if (sp->isSymbolGroup()) return;
        KisNodeSP set = sp->drawingSet();
        targetLayer = qobject_cast<KisPaintLayer *>(set.data());
        if (!targetLayer) return;
        const int curTime = img->animationInterface() ? img->animationInterface()->currentTime() : 0;
        const int drawing = sp->drawingAt(curTime);
        auto *setCh = dynamic_cast<KisRasterKeyframeChannel *>(targetLayer->getKeyframeChannel(KisKeyframeChannel::Raster.id()));
        KisRasterKeyframeSP setKf = (setCh && drawing >= 0) ? setCh->keyframeAt<KisRasterKeyframe>(drawing) : KisRasterKeyframeSP();
        frameId = setKf ? setKf->frameID() : currentLayerFrameId(targetLayer);
    } else {
        targetLayer = qobject_cast<KisPaintLayer *>(node);
        if (!targetLayer) return;
        frameId = currentLayerFrameId(targetLayer);
    }

    const QString boundPal = resolvePaletteIdForNode(img, targetLayer);
    if (boundPal.isEmpty() || (!isEraser && boundPal != palId)) return;

    KisPaintDeviceSP idxDev = isEraser
        ? loadIndexDeviceIfPresent(img, targetLayer, frameId)
        : ensureIndexDevice(img, targetLayer, frameId);
    if (!idxDev) return;

    const QRect rc = rect;
    const KoColorSpace *cs = srcOrResult->colorSpace();
    const int ps = int(cs->pixelSize());
    const int w = rc.width();
    const int h = rc.height();

    QVector<quint8> srcBytes(size_t(w) * size_t(h) * size_t(ps));
    QVector<quint16> idxBytes(size_t(w) * size_t(h));
    srcOrResult->readBytes(srcBytes.data(), rc);
    idxDev->readBytes(reinterpret_cast<quint8 *>(idxBytes.data()), rc);

    const quint16 stampVal = isEraser ? 0 : encodeStylePixel(sid);
    for (int i = 0; i < w * h; ++i) {
        const quint8 op = cs->opacityU8(srcBytes.constData() + size_t(i) * size_t(ps));
        if (op > 0) {
            idxBytes[i] = stampVal;
        }
    }
    idxDev->writeBytes(reinterpret_cast<const quint8 *>(idxBytes.constData()), rc);
    persistIndexDevice(img, targetLayer, frameId, idxDev);
}

void KisLinkedPaletteManager::stampMaskPixels(KisNode *node, KisPaintDeviceSP mask, const QRect &rect)
{
    if (!node || !mask || rect.isEmpty()) return;
    int sid = 0;
    QString palId;
    {
        QMutexLocker l(&m_mutex);
        sid = m_activeStyleId;
        palId = m_activePaletteId;
    }
    if (sid <= 0 || palId.isEmpty()) return;

    KisImageWSP imgW = node->image();
    if (!imgW.isValid() || imgW->refCount() <= 0) return;
    KisImageSP img = imgW.toStrongRef();
    if (!img) return;

    KisPaintLayer *targetLayer = qobject_cast<KisPaintLayer *>(node);
    if (!targetLayer) return;
    if (resolvePaletteIdForNode(img, targetLayer) != palId) return;

    const int frameId = currentLayerFrameId(targetLayer);
    KisPaintDeviceSP idxDev = ensureIndexDevice(img, targetLayer, frameId);
    if (!idxDev) return;

    const int w = rect.width();
    const int h = rect.height();
    QVector<quint8> maskBytes(size_t(w) * size_t(h));
    QVector<quint16> idxBytes(size_t(w) * size_t(h));
    mask->readBytes(maskBytes.data(), rect);
    idxDev->readBytes(reinterpret_cast<quint8 *>(idxBytes.data()), rect);

    const quint16 stampVal = encodeStylePixel(sid);
    for (int i = 0; i < w * h; ++i) {
        if (maskBytes[i] > 0) idxBytes[i] = stampVal;
    }
    idxDev->writeBytes(reinterpret_cast<const quint8 *>(idxBytes.constData()), rect);
    persistIndexDevice(img, targetLayer, frameId, idxDev);
}

namespace {

void collectTargetPaintLayers(KisNodeSP root,
                              QVector<KisPaintLayer *> &out,
                              QSet<QString> &visitedUuids,
                              bool followRootSprite = false)
{
    if (!root) return;
    const QString uid = root->uuid().toString();
    if (visitedUuids.contains(uid)) return;
    visitedUuids.insert(uid);

    if (auto *sp = qobject_cast<KisSpriteLayer *>(root.data())) {
        if (followRootSprite) {
            if (KisNodeSP set = sp->drawingSet()) {
                collectTargetPaintLayers(set, out, visitedUuids, false);
            }
        }
        return;
    }
    if (auto *pl = qobject_cast<KisPaintLayer *>(root.data())) {
        if (pl->paintDevice()) out.append(pl);
        return;
    }
    for (KisNodeSP child = root->firstChild(); child; child = child->nextSibling()) {
        // Never recurse into nested KisSpriteLayer columns (other Sub-Xsheets / Levels)
        if (qobject_cast<KisSpriteLayer *>(child.data())) continue;
        collectTargetPaintLayers(child, out, visitedUuids, false);
    }
}

} // namespace

int KisLinkedPaletteManager::indexExistingLevelFromPalette(KisImageSP image,
                                                           KisNodeSP levelNode,
                                                           KisLinkedPalette &palette,
                                                           int tolerance,
                                                           bool extractMissingColors,
                                                           int *outAddedStyles)
{
    if (outAddedStyles) *outAddedStyles = 0;
    if (!image || !levelNode) return 0;

    QVector<KisPaintLayer *> targetLayers;
    QSet<QString> visited;
    collectTargetPaintLayers(levelNode, targetLayers, visited, true);
    if (targetLayers.isEmpty()) return 0;

    auto forEachLayerFrame = [](KisPaintLayer *pl, const std::function<void(KisPaintDeviceSP, int)> &fn) {
        KisPaintDeviceSP dev = pl->paintDevice();
        if (!dev) return;
        const KoColorSpace *cs = dev->colorSpace();
        if (auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(pl->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
            if (!dev->framesInterface()) return;
            QSet<int> doneIds;
            for (int t : ch->allKeyframeTimes()) {
                KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(t);
                if (!kf || doneIds.contains(kf->frameID())) continue;
                doneIds.insert(kf->frameID());
                KisPaintDeviceSP tmp = new KisPaintDevice(cs);
                dev->framesInterface()->writeFrameToDevice(kf->frameID(), tmp);
                fn(tmp, kf->frameID());
            }
        } else {
            fn(dev, 0);
        }
    };

    // Pass 1: Auto-extract dominant flat colors from the artwork that aren't already in the palette
    int addedStyles = 0;
    if (extractMissingColors) {
        struct Bucket {
            quint64 count {0};
            quint64 sumR {0}, sumG {0}, sumB {0};
        };
        QHash<quint16, Bucket> hist;
        quint64 totalOpaque = 0;

        for (KisPaintLayer *pl : targetLayers) {
            forEachLayerFrame(pl, [&](KisPaintDeviceSP frameDev, int) {
                const QRect rc = frameDev->exactBounds();
                if (rc.isEmpty()) return;
                const KoColorSpace *cs = frameDev->colorSpace();
                const int ps = int(cs->pixelSize());
                const int w = rc.width();
                const int h = rc.height();
                QVector<quint8> pxBytes(size_t(w) * size_t(h) * size_t(ps));
                frameDev->readBytes(pxBytes.data(), rc);

                const int step = (w * h > 500000) ? 2 : 1;
                for (int y = 0; y < h; y += step) {
                    for (int x = 0; x < w; x += step) {
                        const quint8 *px = pxBytes.constData() + (size_t(y) * size_t(w) + size_t(x)) * size_t(ps);
                        if (cs->opacityU8(px) < 200) continue;
                        QColor c;
                        cs->toQColor(px, &c);
                        const quint16 key = quint16(((c.red() >> 3) << 10) | ((c.green() >> 3) << 5) | (c.blue() >> 3));
                        Bucket &b = hist[key];
                        b.count++;
                        b.sumR += quint64(c.red());
                        b.sumG += quint64(c.green());
                        b.sumB += quint64(c.blue());
                        totalOpaque++;
                    }
                }
            });
        }

        if (totalOpaque > 0 && !hist.isEmpty()) {
            QVector<Bucket> sorted;
            sorted.reserve(hist.size());
            for (const Bucket &b : std::as_const(hist)) sorted.append(b);
            std::sort(sorted.begin(), sorted.end(), [](const Bucket &a, const Bucket &b) {
                return a.count > b.count;
            });

            // Existing swatch colors so we don't duplicate them
            QVector<QColor> knownColors;
            for (const KisLinkedStyle &s : palette.styles) {
                const QColor c = palette.effectiveColor(s.id);
                if (c.isValid()) knownColors.append(c);
            }

            const quint64 minCount = qMax<quint64>(16, totalOpaque / 800);
            const int mergeDistSq = 26 * 26 * 3;
            constexpr int MAX_AUTO_STYLES = 24;

            for (const Bucket &b : sorted) {
                if (b.count < minCount || addedStyles >= MAX_AUTO_STYLES) break;
                const int r = int(b.sumR / b.count);
                const int g = int(b.sumG / b.count);
                const int bl = int(b.sumB / b.count);

                bool alreadyCovered = false;
                for (const QColor &kc : knownColors) {
                    const int dr = r - kc.red();
                    const int dg = g - kc.green();
                    const int db = bl - kc.blue();
                    if (dr * dr + dg * dg + db * db <= mergeDistSq) {
                        alreadyCovered = true;
                        break;
                    }
                }
                if (alreadyCovered) continue;

                const int sid = palette.nextStyleId();
                const QColor nc(r, g, bl);
                palette.styles.append({sid, QStringLiteral("Art %1").arg(sid), nc});
                knownColors.append(nc);
                ++addedStyles;
            }

            if (addedStyles > 0) {
                savePalette(image, palette);
            }
        }
    }
    if (outAddedStyles) *outAddedStyles = addedStyles;

    // Collect effective RGB for every style in the palette
    struct RefStyle { quint16 id; int r, g, b; };
    QVector<RefStyle> refs;
    for (const KisLinkedStyle &s : palette.styles) {
        const QColor c = palette.effectiveColor(s.id);
        if (c.isValid()) refs.append({quint16(s.id), c.red(), c.green(), c.blue()});
    }
    if (refs.isEmpty()) return 0;

    const int maxDistSq = tolerance * tolerance * 3;
    const int aaDistSq = (tolerance * 3 / 2) * (tolerance * 3 / 2) * 3;
    int indexedFrames = 0;

    // Pass 2: Index every frame of every collected paint layer
    for (KisPaintLayer *pl : targetLayers) {
        const KoColorSpace *cs = pl->paintDevice()->colorSpace();
        const int ps = int(cs->pixelSize());

        forEachLayerFrame(pl, [&](KisPaintDeviceSP frameDev, int frameId) {
            const QRect rc = frameDev->exactBounds();
            if (rc.isEmpty()) return;
            const int w = rc.width();
            const int h = rc.height();
            QVector<quint8> pxBytes(size_t(w) * size_t(h) * size_t(ps));
            frameDev->readBytes(pxBytes.data(), rc);

            KisPaintDeviceSP idxDev = ensureIndexDevice(image, pl, frameId);
            QVector<quint16> idxBytes(size_t(w) * size_t(h), 0);

            int matchedPixels = 0;
            for (int i = 0; i < w * h; ++i) {
                const quint8 *px = pxBytes.constData() + size_t(i) * size_t(ps);
                const quint8 op = cs->opacityU8(px);
                if (op == 0) continue;
                QColor c;
                cs->toQColor(px, &c);
                quint16 bestId = 0;
                int bestDist = (op >= 128 ? maxDistSq : aaDistSq) + 1;
                for (const RefStyle &ref : refs) {
                    const int dr = c.red() - ref.r;
                    const int dg = c.green() - ref.g;
                    const int db = c.blue() - ref.b;
                    const int dist = dr * dr + dg * dg + db * db;
                    if (dist < bestDist) {
                        bestDist = dist;
                        bestId = ref.id;
                    }
                }
                if (bestId > 0) {
                    idxBytes[i] = encodeStylePixel(bestId);
                    ++matchedPixels;
                }
            }
            if (matchedPixels > 0) {
                idxDev->writeBytes(reinterpret_cast<const quint8 *>(idxBytes.constData()), rc);
                persistIndexDevice(image, pl, frameId, idxDev);
                ++indexedFrames;
            }
        });
    }
    return indexedFrames;
}

QRect KisLinkedPaletteManager::recolorPaintLayer(KisImageSP image,
                                                 KisPaintLayer *layer,
                                                 const KisLinkedPalette &palette,
                                                 int styleIdFilter,
                                                 KUndo2Command *undoParent,
                                                 bool currentFrameOnly)
{
    if (!image || !layer || !layer->paintDevice()) return QRect();
    QHash<quint16, QColor> styleColors;
    for (const KisLinkedStyle &s : palette.styles) {
        if (styleIdFilter > 0 && s.id != styleIdFilter) continue;
        const QColor c = palette.effectiveColor(s.id);
        if (c.isValid()) styleColors.insert(quint16(s.id), c);
    }
    if (styleColors.isEmpty()) return QRect();

    KisPaintDeviceSP dev = layer->paintDevice();
    QRect dirtyRect;

    if (auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(layer->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
        if (!dev->framesInterface()) return QRect();
        const int curTime = image->animationInterface() ? image->animationInterface()->currentUITime() : 0;
        const int curFid = currentLayerFrameId(layer);
        QSet<int> doneIds;
        QList<int> times = currentFrameOnly ? QList<int>{curTime} : ch->allKeyframeTimes().values();
        for (int t : times) {
            KisRasterKeyframeSP kf = currentFrameOnly
                ? ch->activeKeyframeAt<KisRasterKeyframe>(t)
                : ch->keyframeAt<KisRasterKeyframe>(t);
            const int fid = kf ? kf->frameID() : (currentFrameOnly ? curFid : -1);
            if (fid < 0 || doneIds.contains(fid)) continue;
            doneIds.insert(fid);

            KisPaintDeviceSP idxDev = loadIndexDeviceIfPresent(image, layer, fid);
            if (!idxDev) continue;
            const QRect idxBounds = idxDev->exactBounds();
            if (idxBounds.isEmpty()) continue;

            if (currentFrameOnly && !undoParent) {
                // Fast live-preview path: mutate active frame device directly in-place (zero clone allocations!)
                QRect touched;
                recolorDeviceWithIndex(dev, idxDev, styleColors, &touched);
                dirtyRect |= touched;
            } else {
                KisPaintDeviceSP before = new KisPaintDevice(dev->colorSpace());
                before->setDefaultBounds(dev->defaultBounds());
                dev->framesInterface()->writeFrameToDevice(fid, before);

                KisPaintDeviceSP after = new KisPaintDevice(*before);
                recolorDeviceWithIndex(after, idxDev, styleColors);
                dev->framesInterface()->uploadFrame(fid, after);
                dirtyRect |= idxBounds;

                if (undoParent) {
                    struct RecolorFrameCmd : public KUndo2Command {
                        KisPaintDeviceSP d;
                        int frameId;
                        KisPaintDeviceSP b, a;
                        KisNodeWSP layerW;
                        bool first {true};
                        RecolorFrameCmd(KisPaintDeviceSP dev_, int fid_, KisPaintDeviceSP before_, KisPaintDeviceSP after_,
                                        KisNodeWSP lw, KUndo2Command *parent)
                            : KUndo2Command(parent), d(dev_), frameId(fid_), b(before_), a(after_), layerW(lw) {}
                        void redo() override {
                            if (first) { first = false; return; }
                            if (d && d->framesInterface()) d->framesInterface()->uploadFrame(frameId, a);
                            if (layerW.isValid() && layerW->refCount() > 0) layerW.toStrongRef()->setDirty();
                        }
                        void undo() override {
                            if (d && d->framesInterface()) d->framesInterface()->uploadFrame(frameId, b);
                            if (layerW.isValid() && layerW->refCount() > 0) layerW.toStrongRef()->setDirty();
                        }
                    };
                    new RecolorFrameCmd(dev, fid, before, after, KisNodeWSP(layer), undoParent);
                }
            }
        }
    } else {
        KisPaintDeviceSP idxDev = loadIndexDeviceIfPresent(image, layer, 0);
        if (idxDev) {
            const QRect idxBounds = idxDev->exactBounds();
            if (!idxBounds.isEmpty()) {
                if (currentFrameOnly && !undoParent) {
                    recolorDeviceWithIndex(dev, idxDev, styleColors);
                } else {
                    KisTransaction txn(dev);
                    recolorDeviceWithIndex(dev, idxDev, styleColors);
                    KUndo2Command *c = txn.endAndTake();
                    if (undoParent && c) {
                        struct WrapTxn : public KUndo2Command {
                            std::unique_ptr<KUndo2Command> inner;
                            KisNodeWSP lw;
                            bool first {true};
                            WrapTxn(KUndo2Command *i, KisNodeWSP l, KUndo2Command *p) : KUndo2Command(p), inner(i), lw(l) {}
                            void redo() override {
                                if (first) { first = false; return; }
                                inner->redo();
                                if (lw.isValid() && lw->refCount() > 0) lw.toStrongRef()->setDirty();
                            }
                            void undo() override {
                                inner->undo();
                                if (lw.isValid() && lw->refCount() > 0) lw.toStrongRef()->setDirty();
                            }
                        };
                        new WrapTxn(c, KisNodeWSP(layer), undoParent);
                    } else {
                        delete c;
                    }
                }
                dirtyRect |= idxBounds;
            }
        }
    }

    if (!dirtyRect.isEmpty()) {
        // During live drag, defer setDirty() to applyPaletteRecolor() so we coalesce
        // into a single projection update instead of queueing 14+ overlapping merges!
        if (!currentFrameOnly) {
            layer->setDirty(dirtyRect);
            if (image->animationInterface()) {
                image->animationInterface()->invalidateFrames(KisTimeSpan::infinite(0), dirtyRect);
            }
        }
    }
    return dirtyRect;
}

void KisLinkedPaletteManager::applyPaletteRecolor(KisImageSP image,
                                                  const KisLinkedPalette &palette,
                                                  int styleIdFilter,
                                                  KisNodeSP specificLevel,
                                                  KUndo2Command *undoParent,
                                                  bool currentFrameOnly)
{
    if (!image || palette.id.isEmpty()) return;

    const bool prof = qEnvironmentVariableIsSet("KRITA_GPU_PROFILE");
    QElapsedTimer tRecolor;
    if (prof) tRecolor.start();
    int layersChecked = 0;
    int layersRecolored = 0;

    // Parse bindings JSON ONCE (previously parsed QJsonDocument::fromJson() for every layer!).
    const QJsonObject bindingsObj = readPalettesJson(image).value(QStringLiteral("bindings")).toObject();
    auto resolveFast = [&bindingsObj](const KisNode *node) -> QString {
        if (!node || bindingsObj.isEmpty()) return QString();
        const QString direct = bindingsObj.value(node->uuid().toString()).toString();
        if (!direct.isEmpty()) return direct;
        if (const auto *sp = qobject_cast<const KisSpriteLayer *>(node)) {
            if (KisNodeSP set = sp->drawingSet()) {
                const QString setBind = bindingsObj.value(set->uuid().toString()).toString();
                if (!setBind.isEmpty()) return setBind;
            }
        }
        for (KisNodeSP p = node->parent(); p; p = p->parent()) {
            const QString pBind = bindingsObj.value(p->uuid().toString()).toString();
            if (!pBind.isEmpty()) return pBind;
        }
        return QString();
    };

    QSet<QString> touchedLevelUuids;
    QSet<QString> recoloredLayerUuids;
    QRect totalDirtyRect;
    qreal layersTotalMs = 0.0;
    qreal spriteTotalMs = 0.0;
    int spritesDirtied = 0;

    auto recolorConcreteLayer = [&](KisPaintLayer *pl) {
        if (!pl || qobject_cast<KisSpriteLayer *>(pl)) return;
        if (currentFrameOnly && !pl->visible(false)) return;
        const QString uid = pl->uuid().toString();
        if (recoloredLayerUuids.contains(uid)) return;
        recoloredLayerUuids.insert(uid);
        ++layersRecolored;
        QElapsedTimer tL;
        if (prof) tL.start();
        const QRect drc = recolorPaintLayer(image, pl, palette, styleIdFilter, undoParent, currentFrameOnly);
        if (prof) {
            const qreal lms = tL.nsecsElapsed() * 1e-6;
            layersTotalMs += lms;
            if (lms >= 5.0) {
                static const QString s_logPath = qEnvironmentVariable("KRITA_GPU_PROFILE_LOG", QStringLiteral("/tmp/krita_gpu_profile.log"));
                QFile f(s_logPath);
                if (f.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
                    f.write(QStringLiteral("[PALETTE_LAYER] name='%1' ms=%2\n")
                                .arg(pl->name()).arg(lms, 0, 'f', 2).toUtf8());
                }
            }
        }
        if (!drc.isEmpty()) {
            totalDirtyRect |= drc;
            touchedLevelUuids.insert(uid);
            for (KisNodeSP p = pl->parent(); p; p = p->parent()) {
                if (p == image->root() || p->name() == QLatin1String("__Levels__")) break;
                touchedLevelUuids.insert(p->uuid().toString());
            }
        }
    };

    if (specificLevel) {
        QVector<KisPaintLayer *> layers;
        QSet<QString> visited;
        collectTargetPaintLayers(specificLevel, layers, visited, true);
        layersChecked = layers.size();
        for (KisPaintLayer *pl : layers) recolorConcreteLayer(pl);
    } else {
        KisLayerUtils::recursiveApplyNodes(image->root(), [&](KisNodeSP n) {
            if (!n) return;
            if (qobject_cast<KisSpriteLayer *>(n.data())) return;
            if (KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(n.data())) {
                ++layersChecked;
                if (resolveFast(pl) == palette.id) {
                    recolorConcreteLayer(pl);
                }
            }
        });
    }

    // Refresh exposed KisSpriteLayer columns referencing the recolored Level/Sub-Xsheet!
    // NEVER call sp->exactBounds() during live drag — on deeply nested Sub-Xsheets it
    // recursively walks every child's exactBounds() and burns ~840ms per tick!
    // Coalesce live-drag dirty updates: emit ONE projection update instead of 19!
    if (currentFrameOnly) {
        QElapsedTimer tSp;
        if (prof) tSp.start();
        const QRect useDirty = totalDirtyRect.isEmpty() ? image->bounds() : totalDirtyRect;
        if (image->isolationRootNode()) {
            // Inside Level View / Sub-Xsheet: request ONE async projection update on the isolated root.
            image->requestProjectionUpdate(image->isolationRootNode().data(), {useDirty}, KisProjectionUpdateFlag::None);
            spritesDirtied = 1;
        } else if (!touchedLevelUuids.isEmpty()) {
            // In Scene View: request projection update only on visible top-level KisSpriteLayer(s).
            for (KisNodeSP c = image->rootLayer()->firstChild(); c; c = c->nextSibling()) {
                if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(c.data())) {
                    if (sp->visible(false) && touchedLevelUuids.contains(sp->drawingSetUuid())) {
                        image->requestProjectionUpdate(sp, {useDirty}, KisProjectionUpdateFlag::None);
                        ++spritesDirtied;
                    }
                }
            }
        }
        if (prof) spriteTotalMs = tSp.nsecsElapsed() * 1e-6;
    } else if (!touchedLevelUuids.isEmpty()) {
        QElapsedTimer tSp;
        if (prof) tSp.start();
        KisLayerUtils::recursiveApplyNodes(image->root(), [&](KisNodeSP n) {
            if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(n.data())) {
                if (touchedLevelUuids.contains(sp->drawingSetUuid())) {
                    sp->resyncAll();
                    ++spritesDirtied;
                }
            }
        });
        image->refreshGraphAsync();
        if (prof) spriteTotalMs = tSp.nsecsElapsed() * 1e-6;
    }

    if (prof) {
        static const QString s_logPath = qEnvironmentVariable("KRITA_GPU_PROFILE_LOG", QStringLiteral("/tmp/krita_gpu_profile.log"));
        QFile f(s_logPath);
        if (f.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
            f.write(QStringLiteral("[PALETTE_RECOLOR] curOnly=%1 sid=%2 checked=%3 recolored=%4 layersMs=%5 spriteMs=%6 sprites=%7 totalMs=%8\n")
                        .arg(currentFrameOnly ? 1 : 0)
                        .arg(styleIdFilter)
                        .arg(layersChecked)
                        .arg(layersRecolored)
                        .arg(layersTotalMs, 0, 'f', 2)
                        .arg(spriteTotalMs, 0, 'f', 2)
                        .arg(spritesDirtied)
                        .arg(tRecolor.nsecsElapsed() * 1e-6, 0, 'f', 2)
                        .toUtf8());
        }
    }
}

bool KisLinkedPaletteManager::requestEditStyle(KisImageSP image, const QString &paletteId, int styleId)
{
    if (!image || paletteId.isEmpty() || styleId <= 0) return false;
    if (receivers(SIGNAL(sigRequestEditStyle(KisImage*,QString,int))) <= 0) return false;
    Q_EMIT sigRequestEditStyle(image.data(), paletteId, styleId);
    return true;
}

int KisLinkedPaletteManager::styleIdAtPoint(KisImageSP image, KisNodeSP rootNode, const QPoint &imagePos) const
{
    if (!image || !rootNode) return 0;

    auto *self = const_cast<KisLinkedPaletteManager *>(this);
    auto sampleIdxDev = [&](KisPaintDeviceSP idxDev) -> int {
        if (!idxDev || idxDev->exactBounds().isEmpty()) return 0;
        // Exact pixel first, then 3x3 neighborhood for thin lineart / AA edges
        static const QPoint offsets[9] = {
            {0, 0}, {-1, 0}, {1, 0}, {0, -1}, {0, 1},
            {-1, -1}, {1, -1}, {-1, 1}, {1, 1}
        };
        for (const QPoint &off : offsets) {
            const QPoint pt = imagePos + off;
            quint16 raw = 0;
            idxDev->readBytes(reinterpret_cast<quint8 *>(&raw), pt.x(), pt.y(), 1, 1);
            const quint16 sid = decodeStylePixel(raw);
            if (sid > 0) return int(sid);
        }
        return 0;
    };

    QSet<QString> visited;
    std::function<int(KisNodeSP, int)> searchNode = [&](KisNodeSP n, int forcedTime) -> int {
        if (!n) return 0;
        const QString uid = n->uuid().toString();
        if (visited.contains(uid)) return 0;
        visited.insert(uid);

        if (auto *sp = qobject_cast<KisSpriteLayer *>(n.data())) {
            KisNodeSP set = sp->drawingSet();
            if (!set) return 0;
            const int curTime = (forcedTime >= 0) ? forcedTime
                : (image->animationInterface() ? image->animationInterface()->currentTime() : 0);
            const int drw = sp->drawingAt(curTime);
            return searchNode(set, drw >= 0 ? drw : curTime);
        }

        if (auto *pl = qobject_cast<KisPaintLayer *>(n.data())) {
            int fid = currentLayerFrameId(pl);
            if (forcedTime >= 0) {
                if (auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(pl->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
                    KisRasterKeyframeSP kf = ch->activeKeyframeAt<KisRasterKeyframe>(forcedTime);
                    if (kf) fid = kf->frameID();
                }
            }
            if (KisPaintDeviceSP idxDev = self->loadIndexDeviceIfPresent(image, pl, fid)) {
                const int sid = sampleIdxDev(idxDev);
                if (sid > 0) return sid;
            }
            return 0;
        }

        // Group / Sub-Xsheet: walk top-to-bottom (lastChild -> prevSibling), visible children first
        for (KisNodeSP child = n->lastChild(); child; child = child->prevSibling()) {
            if (!child->visible()) continue;
            const int sid = searchNode(child, forcedTime);
            if (sid > 0) return sid;
        }
        return 0;
    };

    return searchNode(rootNode, -1);
}

// =========================================================================
// Studio Palettes (~/.local/share/krita/opentoonz_palettes/*.json)
// =========================================================================

QString KisLinkedPaletteManager::studioPalettesDir()
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
        + QStringLiteral("/krita/opentoonz_palettes");
    QDir().mkpath(dir);
    return dir;
}

QVector<KisLinkedPalette> KisLinkedPaletteManager::loadStudioPalettes()
{
    QVector<KisLinkedPalette> out;
    QDir dir(studioPalettesDir());
    const QStringList files = dir.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name);
    for (const QString &fn : files) {
        QFile f(dir.filePath(fn));
        if (!f.open(QIODevice::ReadOnly)) continue;
        KisLinkedPalette p = paletteFromJson(QJsonDocument::fromJson(f.readAll()).object());
        if (!p.id.isEmpty()) out.append(p);
    }
    return out;
}

bool KisLinkedPaletteManager::saveStudioPalette(const KisLinkedPalette &palette)
{
    if (palette.id.isEmpty() || palette.name.isEmpty()) return false;
    QString safeName = palette.name;
    for (QChar &ch : safeName) {
        if (!ch.isLetterOrNumber() && ch != QLatin1Char('_') && ch != QLatin1Char('-')) {
            ch = QLatin1Char('_');
        }
    }
    QFile f(studioPalettesDir() + QLatin1Char('/') + safeName + QStringLiteral(".json"));
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    f.write(QJsonDocument(paletteToJson(palette)).toJson(QJsonDocument::Indented));
    return true;
}
