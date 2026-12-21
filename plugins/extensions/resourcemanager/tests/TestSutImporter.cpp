/*
 * SPDX-FileCopyrightText: 2026 Krita Contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <simpletest.h>

#include "sut/KisSutParser.h"
#include "sut/KisSutToKritaConverter.h"

#include <KisBrushModel.h>
#include <KisGlobalResourcesInterface.h>
#include <KisLocalStrokeResources.h>
#include <KisMimeDatabase.h>
#include <KisTextureOptionData.h>
#include <KoColor.h>
#include <KoColorSpaceRegistry.h>
#include <KoCanvasResourceProvider.h>
#include <KoCompositeOpRegistry.h>
#include <kis_canvas_resource_provider.h>
#include <kis_image.h>
#include <kis_imagepipe_brush.h>
#include <kis_node.h>
#include <kis_paint_device.h>
#include <kis_paint_information.h>
#include <kis_paint_layer.h>
#include <kis_painter.h>
#include <kis_paintop.h>
#include <kis_paintop_preset.h>
#include <kis_paintop_registry.h>
#include <kis_paintop_settings.h>
#include <kis_pipebrush_parasite.h>
#include <kis_resources_snapshot.h>
#include <kis_undo_stores.h>
#include <KisAsynchronousStrokeUpdateHelper.h>
#include <KisRunnableStrokeJobData.h>
#include <tool/strokes/KisFreehandStrokeInfo.h>
#include <tool/strokes/freehand_stroke.h>

#include <QBuffer>
#include <QFileInfo>
#include <QPainter>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QUuid>
#include <QtEndian>

#include <cstring>

namespace {

void appendBE32(QByteArray &ba, quint32 v)
{
    uchar buf[4];
    qToBigEndian<quint32>(v, buf);
    ba.append(reinterpret_cast<const char *>(buf), 4);
}

void appendBEDouble(QByteArray &ba, double v)
{
    quint64 bits = 0;
    std::memcpy(&bits, &v, sizeof(double));
    uchar buf[8];
    qToBigEndian<quint64>(bits, buf);
    ba.append(reinterpret_cast<const char *>(buf), 8);
}

QByteArray buildPatternArrayBlob(const QStringList &paths)
{
    QByteArray out;
    appendBE32(out, 8);
    appendBE32(out, static_cast<quint32>(paths.size()));
    for (const QString &p : paths) {
        QByteArray utf16;
        utf16.resize(p.size() * 2);
        for (int i = 0; i < p.size(); ++i) {
            qToLittleEndian<quint16>(p[i].unicode(),
                                     reinterpret_cast<uchar *>(utf16.data() + i * 2));
        }
        const quint32 entryLen = static_cast<quint32>(8 + utf16.size());
        appendBE32(out, entryLen);
        appendBE32(out, static_cast<quint32>(utf16.size()));
        out.append(utf16);
    }
    return out;
}

QByteArray buildEffectorBlob(quint32 enabledMask,
                             quint32 pressureMin,
                             const QVector<QPair<double, double>> &pressurePts)
{
    QByteArray curve;
    if (!pressurePts.isEmpty()) {
        appendBE32(curve, 12);
        appendBE32(curve, static_cast<quint32>(pressurePts.size()));
        appendBE32(curve, 16);
        for (const auto &pt : pressurePts) {
            appendBEDouble(curve, pt.first);
            appendBEDouble(curve, pt.second);
        }
    }

    QByteArray out;
    appendBE32(out, 48); // header len
    appendBE32(out, 0x1f0);
    appendBE32(out, enabledMask);
    appendBE32(out, pressureMin);
    appendBE32(out, 0); // tilt min
    appendBE32(out, 0); // velocity min
    appendBE32(out, 25); // random min
    appendBE32(out, 0);
    appendBE32(out, static_cast<quint32>(curve.size()));
    appendBE32(out, 0);
    appendBE32(out, 100);
    appendBE32(out, 0);
    out.append(curve);
    return out;
}

QByteArray buildUncompressedTar(const QVector<QPair<QString, QByteArray>> &files)
{
    QByteArray tar;
    for (const auto &kv : files) {
        QByteArray hdr(512, '\0');
        const QByteArray nameUtf8 = kv.first.toUtf8();
        std::memcpy(hdr.data(), nameUtf8.constData(), qMin(99, nameUtf8.size()));
        std::memcpy(hdr.data() + 100, "0000644", 7);
        const QByteArray octSize = QByteArray::number(kv.second.size(), 8).rightJustified(11, '0');
        std::memcpy(hdr.data() + 124, octSize.constData(), 11);
        hdr[156] = '0';
        std::memcpy(hdr.data() + 257, "ustar", 5);

        tar.append(hdr);
        tar.append(kv.second);
        const int pad = (512 - (kv.second.size() % 512)) % 512;
        if (pad > 0) {
            tar.append(QByteArray(pad, '\0'));
        }
    }
    tar.append(QByteArray(1024, '\0'));
    return tar;
}

QByteArray makeTestPngBytes(int w, int h, bool colorful, bool circle)
{
    QImage img(w, h, QImage::Format_ARGB32);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    p.setBrush(colorful ? QColor(220, 60, 40, 255) : QColor(0, 0, 0, 255));
    if (circle) {
        p.drawEllipse(QRect(4, 4, w - 8, h - 8));
    } else {
        p.drawRect(QRect(6, 6, w - 12, h - 12));
    }
    p.end();
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return out;
}

} // namespace

class TestSutImporter : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testMimeRegistration()
    {
        QCOMPARE(KisMimeDatabase::mimeTypeForSuffix(QStringLiteral("sut")),
                 QStringLiteral("application/x-clipstudio-subtool"));
        QCOMPARE(KisMimeDatabase::mimeTypeForFile(QStringLiteral("/tmp/test_brush.sut"), false),
                 QStringLiteral("application/x-clipstudio-subtool"));
    }

    void testEffectorParsing()
    {
        const QByteArray blob = buildEffectorBlob(0x90, 20, {{0.0, 0.0}, {0.5, 0.35}, {1.0, 1.0}});
        const KisSutEffector eff = KisSutParser::parseEffectorBlob(blob);
        QVERIFY(eff.valid);
        QVERIFY(eff.pressureEnabled);
        QVERIFY(!eff.tiltEnabled);
        QVERIFY(!eff.velocityEnabled);
        QVERIFY(eff.randomEnabled);
        QCOMPARE(eff.pressureMin, 20);
        QCOMPARE(eff.randomMin, 25);
        QCOMPARE(eff.pressureCurve.size(), 3);
        QVERIFY(qAbs(eff.pressureCurve[1].x - 0.5) < 1e-6);
        QVERIFY(qAbs(eff.pressureCurve[1].y - 0.35) < 1e-6);
    }

    void testPatternArrayParsing()
    {
        const QStringList expected = {
            QStringLiteral(".:Paint110:10791a6665-6b47-e5bb-cb76-09b4bd4ae1:data:material_0.layer"),
            QStringLiteral(".:Paint002:64c5a7dfad-a845-a6a6-5daf-b57703d6d8:data:material.layer")
        };
        const QByteArray blob = buildPatternArrayBlob(expected);
        const QStringList parsed = KisSutParser::parsePatternImageArray(blob);
        QCOMPARE(parsed, expected);
    }

    void testSyntheticSutImportAndConvert()
    {
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString sutPath = tmpDir.filePath(QStringLiteral("SyntheticPencil.sut"));

        const QString tipPath = QStringLiteral(".:Paint001:1111111111-2222-3333-4444-5555555555:data:material_0.layer");
        const QString texPath = QStringLiteral(".:Paint001:aaaaaaaaaa-bbbb-cccc-dddd-eeeeeeeeee:data:material_0.layer");

        const QByteArray tipTar = buildUncompressedTar({
            {QStringLiteral("data/material_0.layer"), QByteArray("\x89" "C2F\r\n\x1a\nHEADdummy", 16)},
            {QStringLiteral("thumbnail/thumbnail.png"), makeTestPngBytes(64, 64, false, true)}
        });
        const QByteArray texTar = buildUncompressedTar({
            {QStringLiteral("data/texture.png"), makeTestPngBytes(64, 64, false, false)}
        });

        const QString conn = QStringLiteral("test_sut_create_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(sutPath);
            QVERIFY(db.open());

            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE Node (_PW_ID INTEGER PRIMARY KEY, NodeUuid BLOB, NodeName TEXT, NodeVariantID INTEGER, NodeInitVariantID INTEGER)")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE Variant ("
                "VariantID INTEGER PRIMARY KEY, Opacity INTEGER, CompositeMode INTEGER, AntiAlias INTEGER, "
                "BrushSize REAL, BrushSizeEffector BLOB, BrushFlow INTEGER, BrushFlowEffector BLOB, "
                "BrushHardness INTEGER, BrushInterval REAL, BrushAutoIntervalType INTEGER, "
                "BrushThickness INTEGER, BrushRotation REAL, BrushRotationEffector INTEGER, "
                "BrushUsePatternImage INTEGER, BrushPatternImageArray BLOB, BrushPatternOrderType INTEGER, "
                "TextureImage BLOB, TextureCompositeMode INTEGER, TextureScale2 REAL, TextureDensity INTEGER, "
                "BrushUseWaterColor INTEGER, BrushUseWaterEdge INTEGER)")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE MaterialFile (_PW_ID INTEGER PRIMARY KEY, OriginalPath TEXT, FileData BLOB)")));

            q.prepare(QStringLiteral("INSERT INTO Node VALUES (1, ?, 'Protagonist Pencil Test', 10, 10)"));
            q.addBindValue(QByteArray("uuid1"));
            QVERIFY(q.exec());

            q.prepare(QStringLiteral(
                "INSERT INTO Variant VALUES "
                "(10, 85, 0, 2, 24.0, ?, 75, ?, 80, 12.0, 0, 100, 15.0, 19, 1, ?, 0, ?, 0, 60.0, 65, 0, 1)"));
            q.addBindValue(buildEffectorBlob(0x10, 10, {{0.0, 0.0}, {0.5, 0.4}, {1.0, 1.0}}));
            q.addBindValue(buildEffectorBlob(0x10, 25, {{0.0, 0.0}, {1.0, 1.0}}));
            q.addBindValue(buildPatternArrayBlob({tipPath}));
            q.addBindValue(buildPatternArrayBlob({texPath}));
            QVERIFY(q.exec());

            q.prepare(QStringLiteral("INSERT INTO MaterialFile VALUES (1, ?, ?)"));
            q.addBindValue(tipPath);
            q.addBindValue(tipTar);
            QVERIFY(q.exec());

            q.prepare(QStringLiteral("INSERT INTO MaterialFile VALUES (2, ?, ?)"));
            q.addBindValue(texPath);
            q.addBindValue(texTar);
            QVERIFY(q.exec());
            db.close();
        }
        QSqlDatabase::removeDatabase(conn);

        const KisSutParseResult parsed = KisSutParser::parseFile(sutPath);
        QVERIFY2(parsed.ok, qPrintable(parsed.errorMessage));
        QCOMPARE(parsed.brushes.size(), 1);
        const KisSutBrush &sb = parsed.brushes.first();
        QCOMPARE(sb.name, QStringLiteral("Protagonist Pencil Test"));
        QCOMPARE(sb.tipImages.size(), 1);
        QVERIFY(sb.tipImages.first().fromThumbnailFallback);
        QVERIFY(sb.hasTexture);
        QVERIFY(!sb.textureImage.fromThumbnailFallback);
        QVERIFY(sb.useWaterEdge);

        const KisSutConvertedBrush conv = KisSutToKritaConverter::convert(sb, KisSutToKritaConverter::KritaBuiltInEngines);
        QVERIFY2(conv.ok, qPrintable(conv.errorMessage));
        QVERIFY(conv.preset);
        QCOMPARE(conv.preset->paintOp().id(), QStringLiteral("paintbrush"));
        QCOMPARE(conv.extractedBrushes.size(), 1);
        QCOMPARE(conv.extractedPatterns.size(), 1);
        QCOMPARE(conv.preset->image().size(), QSize(200, 200));
        QVERIFY(!conv.warnings.isEmpty()); // watercolor edge warning on built-in engine

        // Verify native Clip Studio Brush engine ("cspbrush") conversion & stroke rendering
        const KisSutConvertedBrush cspConv = KisSutToKritaConverter::convert(sb, KisSutToKritaConverter::AutoNativeCsp);
        QVERIFY2(cspConv.ok, qPrintable(cspConv.errorMessage));
        QCOMPARE(cspConv.preset->paintOp().id(), QStringLiteral("cspbrush"));
        QCOMPARE(cspConv.preset->settings()->getBool(QStringLiteral("Csp/WatercolorEdgeEnabled")), true);
        QCOMPARE(cspConv.preset->settings()->getBool(QStringLiteral("Csp/TextureEnabled")), true);
        QVERIFY(cspConv.warnings.isEmpty()); // Watercolor edge is natively supported in cspbrush!

        // Render a real stroke using the native cspbrush engine (including Watercolor Edge post-process!)
        {
            KisPaintDeviceSP dev(new KisPaintDevice(KoColorSpaceRegistry::instance()->rgb8()));
            {
                KisPainter painter(dev);
                painter.setPaintColor(KoColor(QColor(40, 120, 210), dev->colorSpace()));
                painter.setPaintOpPreset(cspConv.preset, nullptr, nullptr);
                KisDistanceInformation dist;
                painter.paintLine(KisPaintInformation(QPointF(20, 20), 0.4),
                                  KisPaintInformation(QPointF(160, 100), 0.9),
                                  &dist);
            } // destructor flushes ending taper & watercolor edge
            QVERIFY(!dev->exactBounds().isEmpty());
        }

        // Verify .kpp save -> load round-trip
        QBuffer kppBuf;
        kppBuf.open(QIODevice::ReadWrite);
        QVERIFY(conv.preset->saveToDevice(&kppBuf));
        QVERIFY(kppBuf.size() > 200);
        kppBuf.seek(0);

        KisPaintOpPresetSP reloaded(new KisPaintOpPreset());
        QVERIFY(reloaded->loadFromDevice(&kppBuf, KisGlobalResourcesInterface::instance()));
        QCOMPARE(reloaded->paintOp().id(), QStringLiteral("paintbrush"));
        KisTextureOptionData texData;
        QVERIFY(texData.read(reloaded->settings().data()));
        QVERIFY(texData.isEnabled);
    }

    void testSyntheticMultiTipColorMix()
    {
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString sutPath = tmpDir.filePath(QStringLiteral("OilMultiTip.sut"));

        const QString tip1 = QStringLiteral(".:Paint110:1111111111-1111-1111-1111-1111111111:data:material_0.layer");
        const QString tip2 = QStringLiteral(".:Paint110:2222222222-2222-2222-2222-2222222222:data:material_0.layer");

        const QString conn = QStringLiteral("test_sut_multi_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(sutPath);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("CREATE TABLE Node (_PW_ID INTEGER PRIMARY KEY, NodeUuid BLOB, NodeName TEXT, NodeVariantID INTEGER)")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE Variant ("
                "VariantID INTEGER PRIMARY KEY, Opacity INTEGER, BrushSize REAL, BrushFlow INTEGER, "
                "BrushUsePatternImage INTEGER, BrushPatternImageArray BLOB, BrushPatternOrderType INTEGER, "
                "BrushUseWaterColor INTEGER, BrushWaterColor INTEGER, BrushMixColor INTEGER, "
                "BrushMixAlpha INTEGER, BrushMixColorExtension INTEGER)")));
            QVERIFY(q.exec(QStringLiteral("CREATE TABLE MaterialFile (_PW_ID INTEGER PRIMARY KEY, OriginalPath TEXT, FileData BLOB)")));

            q.prepare(QStringLiteral("INSERT INTO Node VALUES (1, ?, 'Oil Multi', 5)"));
            q.addBindValue(QByteArray("uuid2"));
            QVERIFY(q.exec());

            q.prepare(QStringLiteral("INSERT INTO Variant VALUES (5, 100, 60.0, 90, 1, ?, 2, 1, 0, 65, 80, 70)"));
            q.addBindValue(buildPatternArrayBlob({tip1, tip2}));
            QVERIFY(q.exec());

            q.prepare(QStringLiteral("INSERT INTO MaterialFile VALUES (1, ?, ?)"));
            q.addBindValue(tip1);
            q.addBindValue(makeTestPngBytes(48, 48, false, true));
            QVERIFY(q.exec());

            q.prepare(QStringLiteral("INSERT INTO MaterialFile VALUES (2, ?, ?)"));
            q.addBindValue(tip2);
            q.addBindValue(makeTestPngBytes(56, 40, false, false));
            QVERIFY(q.exec());
            db.close();
        }
        QSqlDatabase::removeDatabase(conn);

        const KisSutParseResult parsed = KisSutParser::parseFile(sutPath);
        QVERIFY2(parsed.ok, qPrintable(parsed.errorMessage));
        QCOMPARE(parsed.brushes.size(), 1);
        QCOMPARE(parsed.brushes.first().tipImages.size(), 2);

        const KisSutConvertedBrush conv = KisSutToKritaConverter::convert(parsed.brushes.first(), KisSutToKritaConverter::KritaBuiltInEngines);
        QVERIFY2(conv.ok, qPrintable(conv.errorMessage));
        QCOMPARE(conv.preset->paintOp().id(), QStringLiteral("colorsmudge"));
        QCOMPARE(conv.extractedBrushes.size(), 1);
        KisImagePipeBrushSP pipe = conv.extractedBrushes.first().dynamicCast<KisImagePipeBrush>();
        QVERIFY(pipe);
        QCOMPARE(pipe->brushes().size(), 2);
        QCOMPARE(pipe->parasite().selection[0], KisParasite::Random);

        // Verify .gih save -> load round-trip preserves selection mode
        QBuffer gihBuf;
        gihBuf.open(QIODevice::ReadWrite);
        QVERIFY(pipe->saveToDevice(&gihBuf));
        gihBuf.seek(0);
        KisImagePipeBrush reloadedPipe(QStringLiteral("reloaded.gih"));
        QVERIFY(reloadedPipe.loadFromDevice(&gihBuf, KisGlobalResourcesInterface::instance()));
        QCOMPARE(reloadedPipe.parasiteSelection(), QStringLiteral("random"));
    }

    void testRealLocalCspDatabase()
    {
        const QString todbPath = QStringLiteral(
            "/home/user/.wine-csp/drive_c/users/user/AppData/Roaming/CELSYSUserData/CELSYS/CLIPStudioPaintVer1_5_0/Tool/EditImageTool.todb");
        if (!QFileInfo::exists(todbPath)) {
            QSKIP("Local Clip Studio EditImageTool.todb not present on this machine");
        }

        const KisSutParseResult parsed = KisSutParser::parseFile(todbPath);
        QVERIFY2(parsed.ok, qPrintable(parsed.errorMessage));
        QVERIFY2(parsed.brushes.size() >= 30, qPrintable(QString::number(parsed.brushes.size())));

        int convertedCount = 0;
        int withTips = 0;
        int withTextures = 0;
        int smudgeCount = 0;
        bool sawGpen = false;
        bool sawOilPaint = false;
        bool sawDroplet = false;

        for (const KisSutBrush &sb : parsed.brushes) {
            const KisSutConvertedBrush conv = KisSutToKritaConverter::convert(sb);
            QVERIFY2(conv.ok, qPrintable(sb.name + ": " + conv.errorMessage));
            QVERIFY(conv.preset);
            QVERIFY(conv.preset->valid());

            convertedCount++;
            if (!conv.extractedBrushes.isEmpty()) {
                withTips++;
            }
            if (!conv.extractedPatterns.isEmpty()) {
                withTextures++;
            }
            if (conv.preset->paintOp().id() == QStringLiteral("colorsmudge")) {
                smudgeCount++;
            }

            if (sb.name == QStringLiteral("G-pen")) {
                sawGpen = true;
                QCOMPARE(conv.preset->paintOp().id(), QStringLiteral("cspbrush"));
                // Actually render a real stroke with the native cspbrush G-pen preset!
                KisPaintDeviceSP dev(new KisPaintDevice(KoColorSpaceRegistry::instance()->rgb8()));
                {
                    KisPainter painter(dev);
                    painter.setPaintColor(KoColor(Qt::black, dev->colorSpace()));
                    painter.setPaintOpPreset(conv.preset, nullptr, nullptr);
                    KisDistanceInformation dist;
                    painter.paintLine(KisPaintInformation(QPointF(20, 20), 0.3),
                                      KisPaintInformation(QPointF(180, 120), 0.9),
                                      &dist);
                }
                QVERIFY(!dev->exactBounds().isEmpty());
            } else if (sb.name == QStringLiteral("Oil paint")) {
                sawOilPaint = true;
                QCOMPARE(conv.preset->paintOp().id(), QStringLiteral("cspbrush"));
                QCOMPARE(conv.preset->settings()->getBool(QStringLiteral("Csp/ColorMixEnabled")), true);
                QCOMPARE(conv.extractedBrushes.size(), 1);
                QCOMPARE(conv.extractedPatterns.size(), 1);
            } else if (sb.name == QStringLiteral("Droplet")) {
                sawDroplet = true;
                QCOMPARE(conv.preset->paintOp().id(), QStringLiteral("cspbrush"));
                QCOMPARE(conv.preset->settings()->getBool(QStringLiteral("Csp/SprayEnabled")), true);
                QCOMPARE(conv.extractedBrushes.size(), 1);
                KisImagePipeBrushSP pipe = conv.extractedBrushes.first().dynamicCast<KisImagePipeBrush>();
                QVERIFY(pipe);
                QCOMPARE(pipe->brushes().size(), 15);
            }
        }

        qInfo() << "Converted" << convertedCount << "real CSP brushes:"
                << withTips << "with custom tips,"
                << withTextures << "with paper textures,"
                << smudgeCount << "using Color Smudge.";
        QVERIFY(sawGpen);
        QVERIFY(sawOilPaint);
        QVERIFY(sawDroplet);
    }

    void testCspFreehandStrokeUndoAndRedo()
    {
        if (!KisPaintOpRegistry::instance()->contains(QStringLiteral("cspbrush"))) {
            QSKIP("cspbrush plugin not loaded in test environment");
        }

        const KoColorSpace *cs = KoColorSpaceRegistry::instance()->rgb8();
        const int W = 320, H = 240;

        auto runStrokeAndVerifyUndo = [&](const QString &label,
                                          bool taperOut,
                                          bool watercolorEdge,
                                          bool blendDarken,
                                          bool dualBrush) {
            KisSurrogateUndoStore *undoStore = new KisSurrogateUndoStore();
            KisImageSP img = new KisImage(undoStore, W, H, cs, label);
            KisPaintLayerSP bg = new KisPaintLayer(img, "bg", OPACITY_OPAQUE_U8, cs);
            bg->paintDevice()->fill(QRect(0, 0, W, H), KoColor(Qt::white, cs));
            KisPaintLayerSP layer = new KisPaintLayer(img, "paint", OPACITY_OPAQUE_U8, cs);
            img->addNode(bg);
            img->addNode(layer);
            img->initialRefreshGraph();
            img->waitForDone();

            KisPaintOpPresetSP preset = KisPaintOpRegistry::instance()->defaultPreset(
                KoID(QStringLiteral("cspbrush"), QStringLiteral("Clip Studio Brush")),
                KisGlobalResourcesInterface::instance());
            QVERIFY(preset && preset->settings());
            auto s = preset->settings();
            s->setProperty(QStringLiteral("Csp/BrushSize"), 24.0);
            s->setProperty(QStringLiteral("Csp/Opacity"), 70.0);
            s->setProperty(QStringLiteral("Csp/BlendTipsWithDarken"), blendDarken);
            s->setProperty(QStringLiteral("Csp/TaperOutEnabled"), taperOut);
            s->setProperty(QStringLiteral("Csp/TaperOutLength"), 60.0);
            s->setProperty(QStringLiteral("Csp/WatercolorEdgeEnabled"), watercolorEdge);
            s->setProperty(QStringLiteral("Csp/WatercolorEdgeRadius"), 4.0);
            s->setProperty(QStringLiteral("Csp/WatercolorEdgeAlpha"), 40.0);
            s->setProperty(QStringLiteral("Csp/WatercolorEdgeDarkness"), 40.0);
            s->setProperty(QStringLiteral("Csp/DualEnabled"), dualBrush);
            s->setProperty(QStringLiteral("Csp/DualSize"), 18.0);
            s->setProperty(QStringLiteral("Csp/DualCombineMode"), 0);

            QScopedPointer<KoCanvasResourceProvider> resMgr(new KoCanvasResourceProvider());
            resMgr->setResource(KoCanvasResource::ForegroundColor, QVariant::fromValue(KoColor(QColor(30, 80, 200), cs)));
            resMgr->setResource(KoCanvasResource::BackgroundColor, QVariant::fromValue(KoColor(Qt::white, cs)));
            resMgr->setResource(KoCanvasResource::CurrentPaintOpPreset, QVariant::fromValue(preset));
            resMgr->setResource(KoCanvasResource::CurrentCompositeOp, QVariant::fromValue(QString(COMPOSITE_OVER)));
            resMgr->setResource(KoCanvasResource::CurrentEffectiveCompositeOp, QVariant::fromValue(QString(COMPOSITE_OVER)));
            resMgr->setResource(KoCanvasResource::Opacity, QVariant::fromValue(qreal(1.0)));
            resMgr->setResource(KoCanvasResource::MirrorHorizontal, QVariant::fromValue(false));
            resMgr->setResource(KoCanvasResource::MirrorVertical, QVariant::fromValue(false));

            KisResourcesSnapshotSP snap = new KisResourcesSnapshot(img, layer, resMgr.get());
            KisStrokeId id = img->startStroke(new FreehandStrokeStrategy(
                snap, new KisFreehandStrokeInfo(), kundo2_noi18n("CSP Stroke")));
            img->addJob(id, new FreehandStrokeStrategy::Data(
                0, KisPaintInformation(QPointF(40, 120), 0.7), KisPaintInformation(QPointF(180, 120), 0.9)));
            img->addJob(id, new KisAsynchronousStrokeUpdateHelper::UpdateData(true));
            img->endStroke(id);
            img->waitForDone();

            const QImage afterStroke = layer->paintDevice()->convertToQImage(nullptr, 0, 0, W, H);
            QVERIFY2(!layer->paintDevice()->exactBounds().isEmpty(), qPrintable(label + ": stroke produced no pixels"));

            // Undo MUST restore the layer to 100% transparent empty (including Ending Taper & Watercolor Edge!)
            undoStore->undo();
            img->waitForDone();
            const QImage afterUndo = layer->paintDevice()->convertToQImage(nullptr, 0, 0, W, H);
            int nonZeroAlphaAfterUndo = 0;
            for (int y = 0; y < H; ++y) {
                for (int x = 0; x < W; ++x) {
                    if (qAlpha(afterUndo.pixel(x, y)) != 0) {
                        nonZeroAlphaAfterUndo++;
                    }
                }
            }
            QCOMPARE(nonZeroAlphaAfterUndo, 0);

            // Redo MUST restore the exact post-stroke pixels (including Ending Taper & Watercolor Edge!)
            undoStore->redo();
            img->waitForDone();
            const QImage afterRedo = layer->paintDevice()->convertToQImage(nullptr, 0, 0, W, H);
            QCOMPARE(afterRedo, afterStroke);
        };

        // 1. Wash mode (indirect) + Ending Taper
        runStrokeAndVerifyUndo(QStringLiteral("wash_taper"), true, false, false, false);
        // 2. Direct buildup + Ending Taper + Watercolor Edge
        runStrokeAndVerifyUndo(QStringLiteral("direct_taper_wc"), true, true, true, false);
        // 3. Direct buildup + Dual Brush (2-Brush Shape)
        runStrokeAndVerifyUndo(QStringLiteral("direct_dual"), false, false, true, true);
    }
};

SIMPLE_TEST_MAIN(TestSutImporter)
#include "TestSutImporter.moc"
