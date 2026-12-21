/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisSutParser.h"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QUuid>
#include <QVariant>
#include <QtEndian>

#include <cstring>
#include <zlib.h>

namespace {

constexpr quint32 EFF_PRESSURE = 0x10;
constexpr quint32 EFF_TILT     = 0x20;
constexpr quint32 EFF_VELOCITY = 0x40;
constexpr quint32 EFF_RANDOM   = 0x80;

inline quint32 readBE32(const uchar *p)
{
    return qFromBigEndian<quint32>(p);
}

inline quint64 readBE64(const uchar *p)
{
    return qFromBigEndian<quint64>(p);
}

inline double readBEDouble(const uchar *p)
{
    const quint64 bits = readBE64(p);
    double val = 0.0;
    std::memcpy(&val, &bits, sizeof(double));
    return val;
}

bool isPngMagic(const QByteArray &data)
{
    static const char kPngSig[8] = {'\x89', 'P', 'N', 'G', '\r', '\n', '\x1a', '\n'};
    return data.size() >= 8 && std::memcmp(data.constData(), kPngSig, 8) == 0;
}

bool isC2fMagic(const QByteArray &data)
{
    static const char kC2fSig[8] = {'\x89', 'C', '2', 'F', '\r', '\n', '\x1a', '\n'};
    return data.size() >= 8 && std::memcmp(data.constData(), kC2fSig, 8) == 0;
}

bool isCsfChunkMagic(const QByteArray &data)
{
    return data.size() >= 8 && std::memcmp(data.constData(), "CSFCHUNK", 8) == 0;
}

bool isSqliteFile(const QString &filePath)
{
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QByteArray hdr = f.read(16);
    return hdr.startsWith("SQLite format 3\0");
}

QByteArray zlibInflate(const uchar *src, int srcLen, int maxOut = 64 * 1024 * 1024)
{
    if (!src || srcLen <= 0) {
        return {};
    }
    z_stream strm {};
    if (inflateInit(&strm) != Z_OK) {
        return {};
    }
    strm.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(src));
    strm.avail_in = static_cast<uInt>(srcLen);

    QByteArray out;
    uchar buf[65536];
    int ret = Z_OK;
    while (ret == Z_OK) {
        strm.next_out = buf;
        strm.avail_out = sizeof(buf);
        ret = inflate(&strm, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            inflateEnd(&strm);
            return {};
        }
        const int produced = static_cast<int>(sizeof(buf) - strm.avail_out);
        if (out.size() + produced > maxOut) {
            inflateEnd(&strm);
            return {};
        }
        out.append(reinterpret_cast<const char *>(buf), produced);
    }
    inflateEnd(&strm);
    return out;
}

struct TarEntry {
    QString name;
    QByteArray data;
};

QVector<TarEntry> parseUncompressedTar(const QByteArray &blob)
{
    QVector<TarEntry> entries;
    int pos = 0;
    const int n = blob.size();

    while (pos + 512 <= n) {
        const char *hdr = blob.constData() + pos;
        // Two consecutive zero blocks mark end of archive
        bool allZero = true;
        for (int i = 0; i < 512; ++i) {
            if (hdr[i] != 0) {
                allZero = false;
                break;
            }
        }
        if (allZero) {
            break;
        }

        // Validate octal size field at offset 124 (12 bytes)
        QByteArray sizeField(hdr + 124, 12);
        const int nulIdx = sizeField.indexOf('\0');
        if (nulIdx >= 0) {
            sizeField.truncate(nulIdx);
        }
        sizeField = sizeField.trimmed();
        bool okSize = false;
        const qint64 fileSize = sizeField.isEmpty() ? 0 : sizeField.toLongLong(&okSize, 8);
        if (!okSize || fileSize < 0 || fileSize > n - (pos + 512)) {
            break;
        }

        // Entry name (100 bytes) + optional ustar prefix (offset 345, 155 bytes)
        QByteArray rawName(hdr, 100);
        const int nameNul = rawName.indexOf('\0');
        if (nameNul >= 0) {
            rawName.truncate(nameNul);
        }
        QString entryName = QString::fromUtf8(rawName);
        if (std::memcmp(hdr + 257, "ustar", 5) == 0) {
            QByteArray prefix(hdr + 345, 155);
            const int preNul = prefix.indexOf('\0');
            if (preNul >= 0) {
                prefix.truncate(preNul);
            }
            if (!prefix.isEmpty()) {
                entryName = QString::fromUtf8(prefix) + QLatin1Char('/') + entryName;
            }
        }

        const char typeFlag = hdr[156];
        pos += 512;

        if ((typeFlag == '\0' || typeFlag == '0') && fileSize > 0) {
            TarEntry e;
            e.name = entryName;
            e.data = blob.mid(pos, static_cast<int>(fileSize));
            entries.append(e);
        }

        const qint64 padded = ((fileSize + 511) / 512) * 512;
        pos += static_cast<int>(padded);
    }

    return entries;
}

/**
 * Extracts a normalized lookup key from a CSP material path such as
 * ".:Paint110:10791a6665-6b47-e5bb-cb76-09b4bd4ae1:data:material_0.layer"
 * -> returns the UUID segment ("10791a6665-6b47-e5bb-cb76-09b4bd4ae1") and
 * relative subdir ("Paint110/10791a6665-6b47-e5bb-cb76-09b4bd4ae1").
 */
QString extractUuidFromCspPath(const QString &cspPath)
{
    const QStringList parts = cspPath.split(QLatin1Char(':'), Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        // CSP UUIDs are 10-4-4-4-10 hex with 4 hyphens (36 chars)
        if (part.size() >= 32 && part.count(QLatin1Char('-')) == 4) {
            return part;
        }
    }
    return QString();
}

QString extractMaterialSubdirFromCspPath(const QString &cspPath)
{
    const QStringList parts = cspPath.split(QLatin1Char(':'), Qt::SkipEmptyParts);
    for (int i = 0; i < parts.size(); ++i) {
        if (parts[i].size() >= 32 && parts[i].count(QLatin1Char('-')) == 4) {
            if (i > 0 && parts[i - 1] != QLatin1String(".")) {
                return parts[i - 1] + QLatin1Char('/') + parts[i];
            }
            return parts[i];
        }
    }
    return QString();
}

QString extractMaterialNameFromCspPath(const QString &cspPath)
{
    const QString uuid = extractUuidFromCspPath(cspPath);
    if (!uuid.isEmpty()) {
        return uuid.left(10);
    }
    const QStringList parts = cspPath.split(QLatin1Char(':'), Qt::SkipEmptyParts);
    return parts.isEmpty() ? QStringLiteral("tip") : parts.last();
}

QImage loadImageFromMaterialDir(const QString &matDir, bool *usedThumbnailFallback)
{
    if (usedThumbnailFallback) {
        *usedThumbnailFallback = false;
    }

    QDir dir(matDir);
    if (!dir.exists()) {
        return {};
    }

    // 1. Check data/ for unencrypted PNG or CSFCHUNK .layer
    QDir dataDir(dir.filePath(QStringLiteral("data")));
    if (dataDir.exists()) {
        const QStringList pngs = dataDir.entryList({QStringLiteral("*.png")}, QDir::Files);
        for (const QString &png : pngs) {
            QImage img(dataDir.filePath(png));
            if (!img.isNull()) {
                return img;
            }
        }
        const QStringList layers = dataDir.entryList({QStringLiteral("*.layer")}, QDir::Files);
        for (const QString &layer : layers) {
            QFile f(dataDir.filePath(layer));
            if (f.open(QIODevice::ReadOnly)) {
                const QByteArray bytes = f.readAll();
                if (isPngMagic(bytes)) {
                    QImage img = QImage::fromData(bytes, "PNG");
                    if (!img.isNull()) {
                        return img;
                    }
                } else if (isCsfChunkMagic(bytes)) {
                    QImage img = KisSutParser::decodeCsfChunkLayer(bytes);
                    if (!img.isNull()) {
                        return img;
                    }
                }
            }
        }
    }

    // 2. Fallback to unencrypted thumbnail/thumbnail.png (typically ~300px RGBA PNG)
    const QString thumbPath = dir.filePath(QStringLiteral("thumbnail/thumbnail.png"));
    if (QFileInfo::exists(thumbPath)) {
        QImage img(thumbPath);
        if (!img.isNull()) {
            if (usedThumbnailFallback) {
                *usedThumbnailFallback = true;
            }
            return img;
        }
    }

    return {};
}

class ScopedSqlDb
{
public:
    explicit ScopedSqlDb(const QString &connName)
        : m_connName(connName)
    {
    }
    ~ScopedSqlDb()
    {
        if (QSqlDatabase::contains(m_connName)) {
            {
                QSqlDatabase db = QSqlDatabase::database(m_connName, false);
                if (db.isOpen()) {
                    db.close();
                }
            }
            QSqlDatabase::removeDatabase(m_connName);
        }
    }

private:
    QString m_connName;
};

} // namespace

KisSutEffector KisSutParser::parseEffectorBlob(const QByteArray &blob)
{
    KisSutEffector eff;
    if (blob.size() < 40) {
        return eff;
    }

    const auto *p = reinterpret_cast<const uchar *>(blob.constData());
    const quint32 headerLen = readBE32(p);
    if (headerLen < 40 || headerLen > static_cast<quint32>(blob.size()) || (headerLen % 4) != 0) {
        return eff;
    }

    const int nWords = static_cast<int>(headerLen / 4);
    QVector<quint32> w(nWords);
    for (int i = 0; i < nWords; ++i) {
        w[i] = readBE32(p + i * 4);
    }

    eff.valid = true;
    const quint32 enabledMask = w[2];
    eff.pressureEnabled = (enabledMask & EFF_PRESSURE) != 0;
    eff.tiltEnabled     = (enabledMask & EFF_TILT) != 0;
    eff.velocityEnabled = (enabledMask & EFF_VELOCITY) != 0;
    eff.randomEnabled   = (enabledMask & EFF_RANDOM) != 0;

    eff.pressureMin = static_cast<int>(qBound<quint32>(0, w[3], 100));
    eff.tiltMin     = static_cast<int>(qBound<quint32>(0, w[4], 100));
    eff.velocityMin = static_cast<int>(qBound<quint32>(0, w[5], 100));
    eff.randomMin   = static_cast<int>(qBound<quint32>(0, w[6], 100));

    const quint32 pressureCurveBytes = w[8];
    const quint32 tiltCurveBytes     = w[9];
    eff.tiltMaxScale = (nWords > 10 && w[10] > 0) ? static_cast<int>(w[10]) : 100;
    const quint32 velocityCurveBytes = (nWords > 11) ? w[11] : 0;

    auto readCurve = [&](int &offset, quint32 expectedBytes) -> QVector<KisSutCurvePoint> {
        QVector<KisSutCurvePoint> pts;
        if (expectedBytes == 0) {
            return pts;
        }
        if (offset + static_cast<int>(expectedBytes) > blob.size() || expectedBytes < 12) {
            offset = blob.size();
            return pts;
        }
        const uchar *cp = p + offset;
        const quint32 curveHdrLen = readBE32(cp);
        const quint32 numPts = readBE32(cp + 4);
        const quint32 stride = readBE32(cp + 8);
        if (curveHdrLen >= 12 && stride == 16 && curveHdrLen + numPts * stride <= expectedBytes) {
            pts.reserve(static_cast<int>(numPts));
            for (quint32 i = 0; i < numPts; ++i) {
                const uchar *ptp = cp + curveHdrLen + i * stride;
                KisSutCurvePoint pt;
                pt.x = qBound(0.0, readBEDouble(ptp), 1.0);
                pt.y = qBound(0.0, readBEDouble(ptp + 8), 1.0);
                pts.append(pt);
            }
        }
        offset += static_cast<int>(expectedBytes);
        return pts;
    };

    int pos = static_cast<int>(headerLen);
    eff.pressureCurve = readCurve(pos, pressureCurveBytes);
    eff.tiltCurve     = readCurve(pos, tiltCurveBytes);
    eff.velocityCurve = readCurve(pos, velocityCurveBytes);

    return eff;
}

QStringList KisSutParser::parsePatternImageArray(const QByteArray &blob)
{
    QStringList paths;
    if (blob.size() < 8) {
        return paths;
    }

    const auto *p = reinterpret_cast<const uchar *>(blob.constData());
    const quint32 hdrLen = readBE32(p);
    const quint32 count  = readBE32(p + 4);
    if (hdrLen < 8 || hdrLen > static_cast<quint32>(blob.size()) || count > 4096) {
        return paths;
    }

    int pos = static_cast<int>(hdrLen);
    for (quint32 i = 0; i < count; ++i) {
        if (pos + 8 > blob.size()) {
            break;
        }
        const quint32 entryLen = readBE32(p + pos);
        if (entryLen < 8 || pos + static_cast<int>(entryLen) > blob.size()) {
            break;
        }
        const quint32 strByteLen = readBE32(p + pos + 4);
        if (8 + strByteLen <= entryLen && (strByteLen % 2) == 0) {
            const int charCount = static_cast<int>(strByteLen / 2);
            QString path;
            path.resize(charCount);
            const uchar *sp = p + pos + 8;
            for (int c = 0; c < charCount; ++c) {
                const quint16 ch = qFromLittleEndian<quint16>(sp + c * 2);
                path[c] = QChar(ch);
            }
            if (!path.isEmpty()) {
                paths.append(path);
            }
        }
        pos += static_cast<int>(entryLen);
    }

    return paths;
}

QImage KisSutParser::decodeCsfChunkLayer(const QByteArray &data)
{
    // Unencrypted CSP .layer/.clip chunk stream:
    // 24-byte header ("CSFCHUNK" + u64 fileSize + u64 reserved) followed by
    // chunks: 8-byte tag ("CHNKHead", "CHNKSQLi", "CHNKExta", "CHNKFoot") + u64 chunkSize + payload.
    // For unencrypted single-layer brush materials, CHNKExta may contain a PNG or
    // a BlockDataToFile zlib-compressed 256x256 tile stream.
    if (!isCsfChunkMagic(data) || data.size() < 24) {
        return {};
    }

    const auto *p = reinterpret_cast<const uchar *>(data.constData());
    int pos = 24;
    while (pos + 16 <= data.size()) {
        const QByteArray tag(reinterpret_cast<const char *>(p + pos), 8);
        const quint64 chunkSize = readBE64(p + pos + 8);
        pos += 16;
        if (chunkSize > static_cast<quint64>(data.size() - pos)) {
            break;
        }
        const QByteArray payload = data.mid(pos, static_cast<int>(chunkSize));
        pos += static_cast<int>(chunkSize);

        if (tag == "CHNKExta") {
            // Check if a raw PNG is embedded directly inside CHNKExta
            const int pngOff = payload.indexOf("\x89PNG\r\n\x1a\n");
            if (pngOff >= 0) {
                QImage img = QImage::fromData(payload.mid(pngOff), "PNG");
                if (!img.isNull()) {
                    return img;
                }
            }
            // Check for embedded zlib stream containing a PNG
            for (int off = 0; off + 2 < qMin(payload.size(), 256); ++off) {
                const uchar b0 = static_cast<uchar>(payload[off]);
                const uchar b1 = static_cast<uchar>(payload[off + 1]);
                if (b0 == 0x78 && (b1 == 0x01 || b1 == 0x5e || b1 == 0x9c || b1 == 0xda)) {
                    const QByteArray inflated = zlibInflate(
                        reinterpret_cast<const uchar *>(payload.constData()) + off,
                        payload.size() - off);
                    if (isPngMagic(inflated)) {
                        QImage img = QImage::fromData(inflated, "PNG");
                        if (!img.isNull()) {
                            return img;
                        }
                    }
                    break;
                }
            }
        }
    }

    return {};
}

QImage KisSutParser::extractImageFromMaterialData(const QByteArray &fileData,
                                                  bool *usedThumbnailFallback)
{
    if (usedThumbnailFallback) {
        *usedThumbnailFallback = false;
    }
    if (fileData.isEmpty()) {
        return {};
    }

    // Case 1: Raw PNG directly stored in MaterialFile.FileData
    if (isPngMagic(fileData)) {
        return QImage::fromData(fileData, "PNG");
    }

    // Case 2: Raw unencrypted CSFCHUNK
    if (isCsfChunkMagic(fileData)) {
        return decodeCsfChunkLayer(fileData);
    }

    // Case 3: Uncompressed TAR archive (standard CSP .sut MaterialFile payload)
    const QVector<TarEntry> entries = parseUncompressedTar(fileData);
    if (!entries.isEmpty()) {
        // Pass 1: Prefer full-resolution non-thumbnail PNG in data/ or root
        for (const TarEntry &e : entries) {
            const QString lower = e.name.toLower();
            if (lower.endsWith(QStringLiteral(".png"))
                && !lower.contains(QStringLiteral("thumbnail"))) {
                QImage img = QImage::fromData(e.data, "PNG");
                if (!img.isNull()) {
                    return img;
                }
            }
        }

        // Pass 2: Try unencrypted data/*.layer (PNG or CSFCHUNK)
        bool sawC2fLayer = false;
        for (const TarEntry &e : entries) {
            const QString lower = e.name.toLower();
            if (lower.endsWith(QStringLiteral(".layer"))) {
                if (isPngMagic(e.data)) {
                    QImage img = QImage::fromData(e.data, "PNG");
                    if (!img.isNull()) {
                        return img;
                    }
                } else if (isCsfChunkMagic(e.data)) {
                    QImage img = decodeCsfChunkLayer(e.data);
                    if (!img.isNull()) {
                        return img;
                    }
                } else if (isC2fMagic(e.data)) {
                    sawC2fLayer = true;
                }
            }
        }

        // Pass 3: Fall back to embedded unencrypted thumbnail/thumbnail.png
        // (CSP stores clean ~300px RGBA brush tip / texture PNGs here even when .layer is C2F)
        for (const TarEntry &e : entries) {
            const QString lower = e.name.toLower();
            if (lower.endsWith(QStringLiteral(".png"))) {
                QImage img = QImage::fromData(e.data, "PNG");
                if (!img.isNull()) {
                    if (usedThumbnailFallback) {
                        *usedThumbnailFallback = sawC2fLayer || lower.contains(QStringLiteral("thumbnail"));
                    }
                    return img;
                }
            }
        }
    }

    // Case 4: Last-resort scan for an embedded PNG signature inside FileData
    const int pngOff = fileData.indexOf("\x89PNG\r\n\x1a\n");
    if (pngOff >= 0) {
        QImage img = QImage::fromData(fileData.mid(pngOff), "PNG");
        if (!img.isNull()) {
            if (usedThumbnailFallback) {
                *usedThumbnailFallback = true;
            }
            return img;
        }
    }

    return {};
}

QStringList KisSutParser::inferMaterialRootsForFile(const QString &filePath)
{
    QStringList roots;
    QFileInfo fi(filePath);
    QDir dir = fi.absoluteDir();

    // Walk up looking for CELSYS / drive_c so .todb files inside a Windows or Wine prefix
    // automatically find ProgramData/CELSYS/CLIPStudio/Common/Material/Install and CLIPStudioCommon/Material.
    for (int depth = 0; depth < 10; ++depth) {
        const QString candCommon = dir.filePath(QStringLiteral("CLIPStudioCommon/Material"));
        if (QDir(candCommon).exists() && !roots.contains(candCommon)) {
            roots << candCommon;
        }
        const QString candInstall = dir.filePath(QStringLiteral("CLIPStudioCommon/Material/Install"));
        if (QDir(candInstall).exists() && !roots.contains(candInstall)) {
            roots << candInstall;
        }
        const QString candProgramData = dir.filePath(QStringLiteral("ProgramData/CELSYS/CLIPStudio/Common/Material/Install"));
        if (QDir(candProgramData).exists() && !roots.contains(candProgramData)) {
            roots << candProgramData;
        }
        const QString candProgramDataRoot = dir.filePath(QStringLiteral("ProgramData/CELSYS/CLIPStudio/Common/Material"));
        if (QDir(candProgramDataRoot).exists() && !roots.contains(candProgramDataRoot)) {
            roots << candProgramDataRoot;
        }
        if (!dir.cdUp()) {
            break;
        }
    }

    return roots;
}

KisSutParseResult KisSutParser::parseFile(const QString &filePath,
                                          const QStringList &extraMaterialSearchRoots)
{
    KisSutParseResult result;

    if (!QFileInfo::exists(filePath)) {
        result.errorMessage = QStringLiteral("File does not exist: %1").arg(filePath);
        return result;
    }
    if (!isSqliteFile(filePath)) {
        result.errorMessage = QStringLiteral("Not a valid Clip Studio Paint .sut / .todb SQLite database: %1").arg(filePath);
        return result;
    }

    const QString connName = QStringLiteral("krita_sut_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
    ScopedSqlDb dbGuard(connName);

    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
    db.setDatabaseName(filePath);
    db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    if (!db.open()) {
        result.errorMessage = QStringLiteral("Failed to open SQLite database: %1").arg(db.lastError().text());
        return result;
    }

    // Discover available tables
    QSet<QString> tables;
    {
        QSqlQuery q(db);
        if (q.exec(QStringLiteral("SELECT name FROM sqlite_master WHERE type='table'"))) {
            while (q.next()) {
                tables.insert(q.value(0).toString());
            }
        }
    }

    if (!tables.contains(QStringLiteral("Node")) || !tables.contains(QStringLiteral("Variant"))) {
        result.errorMessage = QStringLiteral("Missing required Node/Variant tables in %1").arg(filePath);
        return result;
    }

    // 1. Load embedded MaterialFile entries if present (standard in .sut files)
    struct EmbeddedMaterial {
        QImage image;
        bool fromThumbnailFallback = false;
    };
    QHash<QString, EmbeddedMaterial> materialByPath;
    QHash<QString, EmbeddedMaterial> materialByUuid;
    QVector<EmbeddedMaterial> materialList;

    if (tables.contains(QStringLiteral("MaterialFile"))) {
        QSqlQuery mq(db);
        if (mq.exec(QStringLiteral("SELECT OriginalPath, FileData FROM MaterialFile"))) {
            while (mq.next()) {
                const QString origPath = mq.value(0).toString();
                const QByteArray fileData = mq.value(1).toByteArray();
                bool usedThumb = false;
                QImage img = extractImageFromMaterialData(fileData, &usedThumb);
                if (!img.isNull()) {
                    EmbeddedMaterial em {img, usedThumb};
                    materialList.append(em);
                    if (!origPath.isEmpty()) {
                        materialByPath.insert(origPath, em);
                        const QString uuid = extractUuidFromCspPath(origPath);
                        if (!uuid.isEmpty()) {
                            materialByUuid.insert(uuid, em);
                        }
                    }
                }
            }
        }
    }

    // Build filesystem search roots for external materials (used by .todb or linked .sut)
    QStringList searchRoots = extraMaterialSearchRoots;
    for (const QString &r : inferMaterialRootsForFile(filePath)) {
        if (!searchRoots.contains(r)) {
            searchRoots << r;
        }
    }

    // Cache filesystem material lookups across brushes
    QHash<QString, EmbeddedMaterial> fsCache;
    auto resolveMaterial = [&](const QString &cspPath, int fallbackIndex) -> KisSutMaterialImage {
        KisSutMaterialImage out;
        out.cspPath = cspPath;
        out.name = extractMaterialNameFromCspPath(cspPath);

        // Exact OriginalPath match in embedded MaterialFile
        if (materialByPath.contains(cspPath)) {
            const auto &em = materialByPath[cspPath];
            out.image = em.image;
            out.fromThumbnailFallback = em.fromThumbnailFallback;
            return out;
        }

        // UUID match in embedded MaterialFile
        const QString uuid = extractUuidFromCspPath(cspPath);
        if (!uuid.isEmpty() && materialByUuid.contains(uuid)) {
            const auto &em = materialByUuid[uuid];
            out.image = em.image;
            out.fromThumbnailFallback = em.fromThumbnailFallback;
            return out;
        }

        // Filesystem lookup (e.g. Paint110/<uuid>)
        if (!uuid.isEmpty()) {
            if (fsCache.contains(uuid)) {
                const auto &em = fsCache[uuid];
                out.image = em.image;
                out.fromThumbnailFallback = em.fromThumbnailFallback;
                return out;
            }
            const QString subdir = extractMaterialSubdirFromCspPath(cspPath);
            for (const QString &root : searchRoots) {
                const QString direct = QDir(root).filePath(subdir);
                bool usedThumb = false;
                QImage img = loadImageFromMaterialDir(direct, &usedThumb);
                if (!img.isNull()) {
                    EmbeddedMaterial em {img, usedThumb};
                    fsCache.insert(uuid, em);
                    out.image = img;
                    out.fromThumbnailFallback = usedThumb;
                    return out;
                }
            }
        }

        // Last resort for single-material .sut where OriginalPath format differs
        if (fallbackIndex >= 0 && fallbackIndex < materialList.size()) {
            const auto &em = materialList[fallbackIndex];
            out.image = em.image;
            out.fromThumbnailFallback = em.fromThumbnailFallback;
        }

        return out;
    };

    // 2. Discover Variant columns dynamically (CSP schemas vary by version)
    QSet<QString> variantCols;
    {
        QSqlQuery cq(db);
        if (cq.exec(QStringLiteral("PRAGMA table_info('Variant')"))) {
            while (cq.next()) {
                variantCols.insert(cq.value(1).toString());
            }
        }
    }

    // 3. Read Node hierarchy so we can attach parent group names (useful for .todb)
    struct RawNode {
        int id = 0;
        QByteArray uuid;
        QByteArray nextUuid;
        QByteArray firstChildUuid;
        QString name;
        int variantId = 0;
        int initVariantId = 0;
        QByteArray customIcon;
    };
    QVector<RawNode> nodes;
    QHash<QByteArray, int> nodeIdxByUuid;
    {
        QSet<QString> nodeCols;
        QSqlQuery ncq(db);
        if (ncq.exec(QStringLiteral("PRAGMA table_info('Node')"))) {
            while (ncq.next()) {
                nodeCols.insert(ncq.value(1).toString());
            }
        }
        const bool hasCustomIcon = nodeCols.contains(QStringLiteral("NodeCustomIcon"));
        const bool hasInitVar = nodeCols.contains(QStringLiteral("NodeInitVariantID"));
        const bool hasNext = nodeCols.contains(QStringLiteral("NodeNextUuid"));
        const bool hasChild = nodeCols.contains(QStringLiteral("NodeFirstChildUuid"));

        QString sql = QStringLiteral("SELECT _PW_ID, NodeUuid, NodeName, NodeVariantID");
        sql += hasInitVar ? QStringLiteral(", NodeInitVariantID") : QStringLiteral(", 0");
        sql += hasCustomIcon ? QStringLiteral(", NodeCustomIcon") : QStringLiteral(", NULL");
        sql += hasNext ? QStringLiteral(", NodeNextUuid") : QStringLiteral(", NULL");
        sql += hasChild ? QStringLiteral(", NodeFirstChildUuid") : QStringLiteral(", NULL");
        sql += QStringLiteral(" FROM Node");

        QSqlQuery nq(db);
        if (!nq.exec(sql)) {
            result.errorMessage = QStringLiteral("Failed to query Node table: %1").arg(nq.lastError().text());
            return result;
        }
        while (nq.next()) {
            RawNode rn;
            rn.id = nq.value(0).toInt();
            rn.uuid = nq.value(1).toByteArray();
            rn.name = nq.value(2).toString();
            rn.variantId = nq.value(3).toInt();
            rn.initVariantId = nq.value(4).toInt();
            rn.customIcon = nq.value(5).toByteArray();
            rn.nextUuid = nq.value(6).toByteArray();
            rn.firstChildUuid = nq.value(7).toByteArray();
            nodeIdxByUuid.insert(rn.uuid, nodes.size());
            nodes.append(rn);
        }
    }

    // Build parent map via firstChild -> nextUuid linked lists
    QHash<int, QString> parentNameByNodeIdx;
    for (int i = 0; i < nodes.size(); ++i) {
        QByteArray childUuid = nodes[i].firstChildUuid;
        QSet<QByteArray> visited;
        while (!childUuid.isEmpty() && !visited.contains(childUuid) && nodeIdxByUuid.contains(childUuid)) {
            visited.insert(childUuid);
            const int cIdx = nodeIdxByUuid.value(childUuid);
            parentNameByNodeIdx.insert(cIdx, nodes[i].name);
            childUuid = nodes[cIdx].nextUuid;
        }
    }

    // 4. Load Variant rows into memory indexed by VariantID
    QHash<int, QHash<QString, QVariant>> variantsById;
    {
        QSqlQuery vq(db);
        if (!vq.exec(QStringLiteral("SELECT * FROM Variant"))) {
            result.errorMessage = QStringLiteral("Failed to query Variant table: %1").arg(vq.lastError().text());
            return result;
        }
        const QSqlRecord rec = vq.record();
        const int colCount = rec.count();
        QVector<QString> colNames(colCount);
        int vidCol = -1;
        for (int c = 0; c < colCount; ++c) {
            colNames[c] = rec.fieldName(c);
            if (colNames[c] == QStringLiteral("VariantID")) {
                vidCol = c;
            }
        }
        if (vidCol < 0) {
            result.errorMessage = QStringLiteral("Variant table has no VariantID column");
            return result;
        }
        while (vq.next()) {
            const int vid = vq.value(vidCol).toInt();
            QHash<QString, QVariant> row;
            row.reserve(colCount);
            for (int c = 0; c < colCount; ++c) {
                const QVariant val = vq.value(c);
                if (!val.isNull()) {
                    row.insert(colNames[c], val);
                }
            }
            variantsById.insert(vid, row);
        }
    }

    // 5. Assemble KisSutBrush objects for every Node with a valid brush Variant
    bool anyThumbFallback = false;
    for (int i = 0; i < nodes.size(); ++i) {
        const RawNode &rn = nodes[i];
        int vid = rn.variantId > 0 ? rn.variantId : rn.initVariantId;
        if (vid <= 0 || !variantsById.contains(vid)) {
            continue;
        }
        const auto &v = variantsById[vid];

        // Skip non-brush tools (Zoom, Hand, Fill, Text, Vector control, Shape, Ruler, Balloon, Liquify, etc.):
        // Real painting/erasing/blending brushes always define BrushSize and BrushFlow/BrushHardness.
        // In full tool databases (EditImageTool.todb) that contain non-brush tools alongside brushes,
        // BrushMixColor is only populated on actual brush/eraser/blend sub-tools.
        if (!v.contains(QStringLiteral("BrushSize"))) {
            continue;
        }
        if (!v.contains(QStringLiteral("BrushFlow"))
            && !v.contains(QStringLiteral("BrushHardness"))
            && !v.contains(QStringLiteral("BrushUsePatternImage"))) {
            continue;
        }
        if (nodes.size() > 1
            && variantCols.contains(QStringLiteral("BrushMixColor"))
            && !v.contains(QStringLiteral("BrushMixColor"))) {
            continue;
        }

        auto getInt = [&](const char *col, int def) -> int {
            const QString k = QLatin1String(col);
            return v.contains(k) ? v.value(k).toInt() : def;
        };
        auto getDouble = [&](const char *col, double def) -> double {
            const QString k = QLatin1String(col);
            return v.contains(k) ? v.value(k).toDouble() : def;
        };
        auto getBlob = [&](const char *col) -> QByteArray {
            const QString k = QLatin1String(col);
            return v.contains(k) ? v.value(k).toByteArray() : QByteArray();
        };

        KisSutBrush b;
        b.nodeId = rn.id;
        b.variantId = vid;
        b.name = rn.name.trimmed().isEmpty() ? QFileInfo(filePath).completeBaseName() : rn.name.trimmed();
        b.groupName = parentNameByNodeIdx.value(i);
        if (!rn.customIcon.isEmpty() && isPngMagic(rn.customIcon)) {
            b.customIcon = QImage::fromData(rn.customIcon, "PNG");
        }

        b.brushSize = qMax(0.5, getDouble("BrushSize", 10.0));
        b.opacity = qBound(0, getInt("Opacity", 100), 100);
        b.compositeMode = getInt("CompositeMode", 0);
        b.antiAlias = qBound(0, getInt("AntiAlias", 2), 3);

        b.brushFlow = qBound(1, getInt("BrushFlow", 100), 100);
        b.adjustFlowByInterval = getInt("BrushAdjustFlowByInterval", 0) != 0;
        b.blendPatternByDarken = getInt("BrushBlendPatternByDarken", 0) != 0;
        b.hardness = qBound(0, getInt("BrushHardness", 100), 100);
        b.interval = qMax(0.1, getDouble("BrushInterval", 10.0));
        b.autoIntervalType = getInt("BrushAutoIntervalType", 0);
        b.continuousPlot = getInt("BrushContinuousPlot", 0) != 0;
        b.thickness = qBound(1, getInt("BrushThickness", 100), 1000);
        b.verticalThickness = getInt("BrushVerticalThicknes", 1) != 0;
        b.rotation = getDouble("BrushRotation", 0.0);
        b.rotationEffector = getInt("BrushRotationEffector", 0);
        b.rotationRandomScale = qBound(0, getInt("BrushRotationRandomScale", 100), 100);

        b.usePatternImage = getInt("BrushUsePatternImage", 0) != 0;
        b.patternOrderType = v.contains(QStringLiteral("BrushPatternOrderType2"))
            ? getInt("BrushPatternOrderType2", 0)
            : getInt("BrushPatternOrderType", 0);
        b.patternReverseHorizontal = getInt("BrushPatternReverseHorizontal", 0);
        b.patternReverseVertical = getInt("BrushPatternReverseVertical", 0);

        // Parse brush tips
        const QByteArray patBlob = getBlob("BrushPatternImageArray");
        if (!patBlob.isEmpty()) {
            b.tipPaths = parsePatternImageArray(patBlob);
            for (int t = 0; t < b.tipPaths.size(); ++t) {
                KisSutMaterialImage mi = resolveMaterial(b.tipPaths[t], b.tipPaths.size() == 1 ? 0 : t);
                if (!mi.image.isNull()) {
                    if (mi.fromThumbnailFallback) {
                        anyThumbFallback = true;
                    }
                    b.tipImages.append(mi);
                }
            }
        }

        // Parse paper texture
        const QByteArray texBlob = getBlob("TextureImage");
        if (!texBlob.isEmpty()) {
            const QStringList texPaths = parsePatternImageArray(texBlob);
            if (!texPaths.isEmpty()) {
                b.texturePath = texPaths.first();
                b.textureImage = resolveMaterial(b.texturePath, -1);
                if (!b.textureImage.image.isNull()) {
                    b.hasTexture = true;
                    if (b.textureImage.fromThumbnailFallback) {
                        anyThumbFallback = true;
                    }
                }
            }
        }
        b.textureCompositeMode = getInt("TextureCompositeMode", 0);
        b.textureReverseDensity = getInt("TextureReverseDensity", 0) != 0;
        b.textureScale = v.contains(QStringLiteral("TextureScale2"))
            ? getDouble("TextureScale2", 100.0)
            : getDouble("TextureScale", 100.0);
        b.textureRotate = getDouble("TextureRotate", 0.0);
        b.textureBrightness = getInt("TextureBrightness", 0);
        b.textureContrast = getInt("TextureContrast", 0);
        b.textureDensity = qBound(0, getInt("TextureDensity", 50), 100);
        b.textureForPlot = getInt("TextureForPlot", 0) != 0;
        b.textureStressDensity = getInt("TextureStressDensity", 0) != 0;

        // Color mixing
        b.useWaterColor = (getInt("BrushUseWaterColor", 0) != 0)
            || (getInt("BrushUseWaterColor2", 0) != 0);
        b.waterColorMode = getInt("BrushWaterColor", 0);
        b.mixColor = qBound(0, getInt("BrushMixColor", 50), 100);
        b.mixAlpha = qBound(0, getInt("BrushMixAlpha", 50), 100);
        b.mixColorExtension = qBound(0, getInt("BrushMixColorExtension", 10), 100);
        b.colorMixingMode = getInt("BrushColorMixingMode", 0);

        // Spray / scatter
        b.useSpray = getInt("BrushUseSpray", 0) != 0;
        b.spraySize = qMax(0.5, getDouble("BrushSpraySize", 5.0));
        b.sprayDensity = qBound(1, getInt("BrushSprayDensity", 5), 10);
        b.sprayBias = qBound(-100, getInt("BrushSprayBias", 0), 100);
        b.rotationInSpray = getDouble("BrushRotationInSpray", 0.0);
        b.rotationEffectorInSpray = getInt("BrushRotationEffectorInSpray", 0);
        b.rotationRandomInSpray = qBound(0, getInt("BrushRotationRandomInSpray", 100), 100);

        // Color jitter
        b.changePatternColor = getInt("BrushChangePatternColor", 0) != 0;
        b.subColorMix = qBound(0, getInt("BrushSubColor", 0), 100);
        b.hueChange = getInt("BrushHueChange", 0);
        b.saturationChange = getInt("BrushSaturationChange", 0);
        b.valueChange = getInt("BrushValueChange", 0);
        b.changeStrokeColor = getInt("BrushChangeStrokeColor", 0) != 0;
        b.strokeHueChange = getInt("BrushStrokeHueChange", 0);
        b.strokeSaturationChange = getInt("BrushStrokeSaturationChange", 0);
        b.strokeValueChange = getInt("BrushStrokeValueChange", 0);

        // Dual brush
        b.dualCompositeMode = getInt("DualBrushCompositeMode", 0);
        const QByteArray dualPatBlob = getBlob("DualPatternImageArray");
        b.dualUsePatternImage = getInt("DualUsePatternImage", 0) != 0;
        if (variantCols.contains(QStringLiteral("UseDualBrush"))) {
            b.dualEnabled = getInt("UseDualBrush", 0) != 0;
        } else {
            b.dualEnabled = (b.dualCompositeMode > 0)
                || (b.dualUsePatternImage && !dualPatBlob.isEmpty());
        }
        if (b.dualEnabled) {
            b.dualSize = qMax(0.5, getDouble("DualSize", b.brushSize));
            b.dualSizeSync = v.contains(QStringLiteral("SyncDualBrushSize"))
                ? (getInt("SyncDualBrushSize", 1) != 0)
                : (getInt("DualSpraySizeSyncBrushSize", 1) != 0);
            b.dualFlow = qBound(1, getInt("DualFlow", 100), 100);
            b.dualHardness = qBound(0, getInt("DualHardness", 100), 100);
            b.dualInterval = qMax(0.1, getDouble("DualInterval", 10.0));
            b.dualAutoIntervalType = getInt("DualAutoIntervalType", 0);
            b.dualThickness = qBound(1, getInt("DualThickness", 100), 1000);
            b.dualRotation = getDouble("DualRotation", 0.0);
            b.dualRotationEffector = getInt("DualRotationEffector", 0);
            b.dualRotationRandomScale = qBound(0, getInt("DualRotationRandomScale", 100), 100);
            b.dualPatternOrderType = getInt("DualPatternOrderType", 0);
            if (!dualPatBlob.isEmpty()) {
                b.dualTipPaths = parsePatternImageArray(dualPatBlob);
                for (int t = 0; t < b.dualTipPaths.size(); ++t) {
                    KisSutMaterialImage mi = resolveMaterial(b.dualTipPaths[t], -1);
                    if (!mi.image.isNull()) {
                        if (mi.fromThumbnailFallback) {
                            anyThumbFallback = true;
                        }
                        b.dualTipImages.append(mi);
                    }
                }
            }
        }

        // CSP-specific features (Ribbon, Watercolor Edge, Starting & Ending Taper)
        b.ribbon = getInt("BrushRibbon", 0) != 0;
        b.useWaterEdge = getInt("BrushUseWaterEdge", 0) != 0;
        b.waterEdgeRadius = qBound(0.5, getDouble("BrushWaterEdgeRadius", 3.0), 30.0);
        b.waterEdgeAlpha = qBound(0, getInt("BrushWaterEdgeAlphaPower", 25), 100);
        b.waterEdgeDarkness = qBound(0, getInt("BrushWaterEdgeValuePower", 30), 100);
        b.waterEdgeBlur = qBound(0.0, getDouble("BrushWaterEdgeBlur", 2.0), 20.0);
        b.waterEdgeAfterDrag = getInt("BrushWaterEdgeAfterDrag", 1) != 0;

        // Check BrushInOutTarget blob: CSP stores BrushUseIn/BrushUseOut=1 as dormant defaults
        // even when no Starting/Ending target parameter is enabled in BrushInOutTarget.
        bool anyInOutTargetActive = true;
        const QByteArray inOutTargetBlob = getBlob("BrushInOutTarget");
        if (inOutTargetBlob.size() >= 12) {
            const uchar *raw = reinterpret_cast<const uchar *>(inOutTargetBlob.constData());
            const quint32 hdrLen = readBE32(raw);
            const quint32 count = readBE32(raw + 4);
            const quint32 entryLen = readBE32(raw + 8);
            if (hdrLen >= 12 && entryLen >= 12 && int(hdrLen + count * entryLen) <= inOutTargetBlob.size()) {
                anyInOutTargetActive = false;
                for (quint32 idx = 0; idx < count; ++idx) {
                    const int off = int(hdrLen + idx * entryLen);
                    const quint32 flag1 = readBE32(raw + off + 4);
                    const quint32 flag2 = readBE32(raw + off + 8);
                    if (flag1 != 0 || flag2 != 0) {
                        anyInOutTargetActive = true;
                        break;
                    }
                }
            }
        }
        b.useTaperIn = anyInOutTargetActive && (getInt("BrushUseIn", 0) != 0);
        b.taperInLength = qBound(1.0, getDouble("BrushInLength", 40.0), 500.0);
        b.useTaperOut = anyInOutTargetActive && (getInt("BrushUseOut", 0) != 0);
        b.taperOutLength = qBound(1.0, getDouble("BrushOutLength", 40.0), 500.0);

        // Dynamics effectors
        b.sizeEffector           = parseEffectorBlob(getBlob("BrushSizeEffector"));
        b.opacityEffector        = parseEffectorBlob(getBlob("BrushOpacityEffector"));
        b.flowEffector           = parseEffectorBlob(getBlob("BrushFlowEffector"));
        b.thicknessEffector      = parseEffectorBlob(getBlob("BrushThicknessEffector"));
        b.intervalEffector       = parseEffectorBlob(getBlob("BrushIntervalEffector"));
        b.textureDensityEffector = parseEffectorBlob(getBlob("TextureDensityEffector"));
        b.mixColorEffector       = parseEffectorBlob(getBlob("BrushMixColorEffector"));
        b.mixAlphaEffector       = parseEffectorBlob(getBlob("BrushMixAlphaEffector"));
        b.spraySizeEffector      = parseEffectorBlob(getBlob("BrushSpraySizeEffector"));
        b.sprayDensityEffector   = parseEffectorBlob(getBlob("BrushSprayDensityEffector"));
        b.subColorMixEffector    = parseEffectorBlob(getBlob("BrushSubColorEffector"));
        b.hueChangeEffector      = parseEffectorBlob(getBlob("BrushHueChangeEffector"));
        b.saturationChangeEffector = parseEffectorBlob(getBlob("BrushSaturationChangeEffector"));
        b.valueChangeEffector    = parseEffectorBlob(getBlob("BrushValueChangeEffector"));

        b.dualSizeEffector       = parseEffectorBlob(getBlob("DualSizeEffector"));
        b.dualFlowEffector       = parseEffectorBlob(getBlob("DualFlowEffector"));
        b.dualThicknessEffector  = parseEffectorBlob(getBlob("DualThicknessEffector"));
        b.dualIntervalEffector   = parseEffectorBlob(getBlob("DualIntervalEffector"));

        result.brushes.append(b);
    }

    if (anyThumbFallback) {
        result.warnings << QStringLiteral("One or more brush tips or textures used embedded preview PNGs because the raw .layer payload uses Clip Studio's protected C2F format.");
    }

    if (result.brushes.isEmpty()) {
        result.errorMessage = QStringLiteral("No compatible brush tools were found in %1").arg(filePath);
        return result;
    }

    result.ok = true;
    return result;
}
