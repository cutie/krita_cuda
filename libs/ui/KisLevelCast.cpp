/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisLevelCast.h"

#include <QDataStream>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QSet>
#include <QUuid>
#include <algorithm>

#include <klocalizedstring.h>
#include <kundo2command.h>

#include <KisGpuMergeHook.h>
#include <KisSpriteLayer.h>
#include <KisViewManager.h>
#include <commands/kis_image_layer_add_command.h>
#include <commands/kis_image_layer_remove_command.h>
#include <kis_annotation.h>
#include <kis_command_utils.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_keyframe_channel.h>
#include <kis_layer_utils.h>
#include <kis_node_manager.h>
#include <kis_paint_device.h>
#include <kis_paint_device_frames_interface.h>
#include <kis_paint_layer.h>
#include <kis_painter.h>
#include <kis_processing_applicator.h>
#include <kis_raster_keyframe_channel.h>

namespace {

QJsonObject readCastJson(KisImageSP image)
{
    if (!image) return QJsonObject();
    KisAnnotationSP ann = image->annotation(KisLevelCast::CAST_ANNOTATION);
    if (!ann) return QJsonObject();
    return QJsonDocument::fromJson(ann->annotation()).object();
}

void writeCastJson(KisImageSP image, const QJsonObject &obj)
{
    if (!image) return;
    image->addAnnotation(KisAnnotationSP(
        new KisAnnotation(KisLevelCast::CAST_ANNOTATION,
                          QStringLiteral("OpenToonz-compatible Level Cast metadata"),
                          QJsonDocument(obj).toJson(QJsonDocument::Compact))));
    image->setModifiedWithoutUndo();
}

QString normalizeFolder(QString path)
{
    path = path.trimmed();
    while (path.startsWith('/')) path.remove(0, 1);
    while (path.endsWith('/')) path.chop(1);
    return path;
}

void collectGroupTimes(const KisNode *node, QSet<int> &out, int depth = 0)
{
    if (!node || depth >= 8) return;
    for (KisNodeSP c = node->firstChild(); c; c = c->nextSibling()) {
        if (auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(c->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
            for (int t : ch->allKeyframeTimes()) out.insert(t);
        }
        if (qobject_cast<KisGroupLayer *>(c.data())) {
            collectGroupTimes(c.data(), out, depth + 1);
        }
    }
}

bool subXsheetWouldCycle(KisNodeSP candidateLevel, KisNodeSP targetContainer, int depth = 0)
{
    if (!candidateLevel || !targetContainer || depth >= 8) return false;
    if (candidateLevel == targetContainer) return true;
    for (KisNodeSP p = targetContainer->parent(); p; p = p->parent()) {
        if (p == candidateLevel) return true;
    }
    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(candidateLevel.data())) {
        for (KisNodeSP c = grp->firstChild(); c; c = c->nextSibling()) {
            if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(c.data())) {
                if (subXsheetWouldCycle(sp->drawingSet(), targetContainer, depth + 1)) return true;
            } else if (qobject_cast<KisGroupLayer *>(c.data())) {
                if (subXsheetWouldCycle(c, targetContainer, depth + 1)) return true;
            }
        }
    }
    return false;
}

} // namespace

KisGroupLayerSP KisLevelCast::findLevelsRoot(KisImageSP image)
{
    if (!image || !image->rootLayer()) return KisGroupLayerSP();
    const QJsonObject obj = readCastJson(image);
    const QString rootUuid = obj.value(QStringLiteral("levelsRootUuid")).toString();
    if (!rootUuid.isEmpty()) {
        if (KisNodeSP found = KisLayerUtils::findNodeByUuid(image->root(), QUuid(rootUuid))) {
            if (KisGroupLayerSP grp = qobject_cast<KisGroupLayer *>(found.data())) {
                return grp;
            }
        }
    }
    for (KisNodeSP c = image->rootLayer()->firstChild(); c; c = c->nextSibling()) {
        if (c->name() == QLatin1String(LEVELS_GROUP_NAME)) {
            if (KisGroupLayerSP grp = qobject_cast<KisGroupLayer *>(c.data())) {
                return grp;
            }
        }
    }
    return KisGroupLayerSP();
}

KisGroupLayerSP KisLevelCast::ensureLevelsRoot(KisImageSP image)
{
    if (!image || !image->rootLayer()) return KisGroupLayerSP();
    if (KisGroupLayerSP existing = findLevelsRoot(image)) {
        return existing;
    }

    KisGroupLayerSP root = new KisGroupLayer(image, QLatin1String(LEVELS_GROUP_NAME), OPACITY_OPAQUE_U8);
    root->setVisible(false);
    root->setPassThroughMode(false);
    root->setCollapsed(true);
    root->setPinnedToTimeline(false);

    // Place at bottom of rootLayer so it stays out of the way in vanilla Krita too
    image->addNode(root, image->rootLayer(), KisNodeSP());

    QJsonObject obj = readCastJson(image);
    obj.insert(QStringLiteral("version"), 1);
    obj.insert(QStringLiteral("levelsRootUuid"), root->uuid().toString());
    if (!obj.contains(QStringLiteral("folders"))) {
        obj.insert(QStringLiteral("folders"), QJsonObject());
    }
    writeCastJson(image, obj);
    return root;
}

bool KisLevelCast::isLevelsRoot(const KisNode *node)
{
    if (!node) return false;
    if (!qobject_cast<const KisGroupLayer *>(node)) return false;
    if (node->name() == QLatin1String(LEVELS_GROUP_NAME)) return true;
    KisImageSP img = node->image().toStrongRef();
    if (!img) return false;
    const QString rootUuid = readCastJson(img).value(QStringLiteral("levelsRootUuid")).toString();
    return !rootUuid.isEmpty() && node->uuid().toString() == rootUuid;
}

bool KisLevelCast::isInsideLevelsRoot(const KisNode *node)
{
    if (!node) return false;
    for (KisNodeSP p = node->parent(); p; p = p->parent()) {
        if (isLevelsRoot(p.data())) return true;
    }
    return false;
}

QStringList KisLevelCast::folders(KisImageSP image)
{
    QStringList out;
    out << QString(); // root "Cast"
    const QJsonObject fObj = readCastJson(image).value(QStringLiteral("folders")).toObject();
    for (auto it = fObj.begin(); it != fObj.end(); ++it) {
        const QString f = normalizeFolder(it.key());
        if (!f.isEmpty() && !out.contains(f)) {
            out << f;
        }
    }
    std::sort(out.begin() + 1, out.end(), [](const QString &a, const QString &b) {
        return a.compare(b, Qt::CaseInsensitive) < 0;
    });
    return out;
}

void KisLevelCast::createFolder(KisImageSP image, const QString &folderPath)
{
    const QString norm = normalizeFolder(folderPath);
    if (!image || norm.isEmpty()) return;
    QJsonObject obj = readCastJson(image);
    QJsonObject fObj = obj.value(QStringLiteral("folders")).toObject();
    if (!fObj.contains(norm)) {
        fObj.insert(norm, QJsonArray());
        obj.insert(QStringLiteral("folders"), fObj);
        writeCastJson(image, obj);
    }
}

void KisLevelCast::renameFolder(KisImageSP image, const QString &oldPath, const QString &newPath)
{
    const QString o = normalizeFolder(oldPath);
    const QString n = normalizeFolder(newPath);
    if (!image || o.isEmpty() || n.isEmpty() || o == n) return;
    QJsonObject obj = readCastJson(image);
    QJsonObject fObj = obj.value(QStringLiteral("folders")).toObject();
    QJsonObject updated;
    for (auto it = fObj.begin(); it != fObj.end(); ++it) {
        QString key = normalizeFolder(it.key());
        if (key == o) {
            key = n;
        } else if (key.startsWith(o + QLatin1Char('/'))) {
            key = n + key.mid(o.length());
        }
        updated.insert(key, it.value());
    }
    obj.insert(QStringLiteral("folders"), updated);
    writeCastJson(image, obj);
}

void KisLevelCast::removeFolder(KisImageSP image, const QString &folderPath)
{
    const QString norm = normalizeFolder(folderPath);
    if (!image || norm.isEmpty()) return;
    QJsonObject obj = readCastJson(image);
    QJsonObject fObj = obj.value(QStringLiteral("folders")).toObject();
    QJsonArray rootArr = fObj.value(QString()).toArray();
    QJsonObject updated;
    for (auto it = fObj.begin(); it != fObj.end(); ++it) {
        const QString key = normalizeFolder(it.key());
        if (key == norm || key.startsWith(norm + QLatin1Char('/'))) {
            const QJsonArray arr = it.value().toArray();
            for (const QJsonValue &v : arr) rootArr.append(v);
        } else {
            updated.insert(key, it.value());
        }
    }
    updated.insert(QString(), rootArr);
    obj.insert(QStringLiteral("folders"), updated);
    writeCastJson(image, obj);
}

QString KisLevelCast::levelFolder(KisImageSP image, const QString &levelUuid)
{
    if (!image || levelUuid.isEmpty()) return QString();
    const QJsonObject fObj = readCastJson(image).value(QStringLiteral("folders")).toObject();
    for (auto it = fObj.begin(); it != fObj.end(); ++it) {
        const QJsonArray arr = it.value().toArray();
        for (const QJsonValue &v : arr) {
            if (v.toString() == levelUuid) return normalizeFolder(it.key());
        }
    }
    return QString();
}

void KisLevelCast::moveLevelToFolder(KisImageSP image, const QString &levelUuid, const QString &folderPath)
{
    if (!image || levelUuid.isEmpty()) return;
    const QString dst = normalizeFolder(folderPath);
    QJsonObject obj = readCastJson(image);
    QJsonObject fObj = obj.value(QStringLiteral("folders")).toObject();

    // Remove from any existing folder
    for (auto it = fObj.begin(); it != fObj.end(); ++it) {
        QJsonArray arr = it.value().toArray();
        QJsonArray cleaned;
        for (const QJsonValue &v : arr) {
            if (v.toString() != levelUuid) cleaned.append(v);
        }
        it.value() = cleaned;
    }

    QJsonArray dstArr = fObj.value(dst).toArray();
    dstArr.append(levelUuid);
    fObj.insert(dst, dstArr);
    obj.insert(QStringLiteral("folders"), fObj);
    writeCastJson(image, obj);
}

QList<KisNodeSP> KisLevelCast::allLevels(KisImageSP image)
{
    QList<KisNodeSP> result;
    if (!image || !image->rootLayer()) return result;

    QSet<QString> seen;
    // 1. Direct children of __Levels__ (includes unused levels!)
    if (KisGroupLayerSP root = findLevelsRoot(image)) {
        for (KisNodeSP c = root->firstChild(); c; c = c->nextSibling()) {
            if (qobject_cast<KisPaintLayer *>(c.data()) || qobject_cast<KisGroupLayer *>(c.data())) {
                if (!qobject_cast<KisSpriteLayer *>(c.data())) {
                    seen.insert(c->uuid().toString());
                    result.append(c);
                }
            }
        }
    }
    // 2. Also surface any legacy Drawing Set referenced by an existing KisSpriteLayer outside __Levels__
    KisLayerUtils::recursiveApplyNodes(image->root(), [&](KisNodeSP node) {
        if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(node.data())) {
            if (KisNodeSP set = sp->drawingSet()) {
                const QString u = set->uuid().toString();
                if (!seen.contains(u)) {
                    seen.insert(u);
                    result.append(set);
                }
            }
        }
    });
    return result;
}

QList<KisNodeSP> KisLevelCast::levelsInFolder(KisImageSP image, const QString &folderPath, bool recursive)
{
    const QString target = normalizeFolder(folderPath);
    QList<KisNodeSP> out;
    for (const KisNodeSP &lvl : allLevels(image)) {
        const QString f = levelFolder(image, lvl->uuid().toString());
        if (target.isEmpty()) {
            if (recursive || f.isEmpty()) out.append(lvl);
        } else {
            if (f == target || (recursive && f.startsWith(target + QLatin1Char('/')))) {
                out.append(lvl);
            }
        }
    }
    return out;
}

bool KisLevelCast::isSymbolLevel(const KisNode *levelNode)
{
    return qobject_cast<const KisGroupLayer *>(levelNode) != nullptr;
}

QList<int> KisLevelCast::levelDrawings(KisNodeSP levelNode)
{
    if (!levelNode) return {};
    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(levelNode.data())) {
        QSet<int> timeSet;
        collectGroupTimes(grp, timeSet);
        if (timeSet.isEmpty()) timeSet.insert(0);
        QList<int> times = timeSet.values();
        std::sort(times.begin(), times.end());
        return times;
    }
    if (auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(levelNode->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
        QList<int> times = ch->allKeyframeTimes().values();
        std::sort(times.begin(), times.end());
        return times;
    }
    return {0};
}

QString KisLevelCast::drawingLabel(KisImageSP image, KisNodeSP levelNode, int drawing, int ordinalZeroBased)
{
    if (!levelNode) return QString();
    const QString custom = KisSpriteLayer::drawingName(image, levelNode->uuid().toString(), drawing);
    if (!custom.isEmpty()) return custom;
    const int num = (ordinalZeroBased >= 0) ? (ordinalZeroBased + 1) : (drawing + 1);
    return QStringLiteral("%1").arg(num, 4, 10, QLatin1Char('0'));
}

QImage KisLevelCast::drawingThumbnail(KisNodeSP levelNode, int drawing, int size)
{
    if (!levelNode) return QImage();
    KisPaintDeviceSP px;
    if (KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(levelNode.data())) {
        if (auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(pl->getKeyframeChannel(KisKeyframeChannel::Raster.id()))) {
            if (KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(drawing)) {
                px = new KisPaintDevice(pl->paintDevice()->colorSpace());
                pl->paintDevice()->framesInterface()->writeFrameToDevice(kf->frameID(), px);
            }
        } else {
            px = pl->paintDevice();
        }
    } else if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(levelNode.data())) {
        // Use a lightweight temporary KisSpriteLayer to composite the group at `drawing`
        KisImageSP img = grp->image().toStrongRef();
        if (img) {
            KisSpriteLayer tmp(img, QString(), OPACITY_OPAQUE_U8, img->colorSpace());
            tmp.setDrawingSet(levelNode);
            return tmp.drawingThumbnail(drawing, size);
        }
    }
    if (!px || px->exactBounds().isEmpty()) return QImage();
    const QRect bounds = px->exactBounds();
    const qreal k = qMin<qreal>(1.0, qreal(size) / qMax(bounds.width(), bounds.height()));
    QImage thumb = px->createThumbnailUncached(qMax(1, qRound(bounds.width() * k)),
                                               qMax(1, qRound(bounds.height() * k)),
                                               bounds);
    const bool small = thumb.width() < size && thumb.height() < size;
    thumb = thumb.scaled(size, size, Qt::KeepAspectRatio,
                         small ? Qt::FastTransformation : Qt::SmoothTransformation);
    QImage square(size, size, QImage::Format_ARGB32_Premultiplied);
    square.fill(Qt::transparent);
    QPainter p(&square);
    p.drawImage((size - thumb.width()) / 2, (size - thumb.height()) / 2, thumb);
    p.end();
    return square;
}

int KisLevelCast::levelUsageCount(KisImageSP image, const QString &levelUuid)
{
    if (!image || levelUuid.isEmpty()) return 0;
    int count = 0;
    KisLayerUtils::recursiveApplyNodes(image->root(), [&](KisNodeSP node) {
        if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(node.data())) {
            if (sp->drawingSetUuid() == levelUuid) ++count;
        }
    });
    return count;
}

KisPaintLayerSP KisLevelCast::createPaintLevel(KisImageSP image,
                                               const QString &name,
                                               const QString &folderPath)
{
    if (!image) return KisPaintLayerSP();
    KisGroupLayerSP root = ensureLevelsRoot(image);
    if (!root) return KisPaintLayerSP();

    KisPaintLayerSP level = new KisPaintLayer(image, name, OPACITY_OPAQUE_U8, image->colorSpace());
    level->setVisible(true); // MUST stay visible=true inside hidden __Levels__ for CUDA Level View!
    level->setPinnedToTimeline(false);
    level->enableAnimation();
    if (KisKeyframeChannel *ch = level->getKeyframeChannel(KisKeyframeChannel::Raster.id(), true)) {
        if (!ch->keyframeAt(0)) ch->addKeyframe(0);
    }

    image->addNode(level, root, root->lastChild());
    moveLevelToFolder(image, level->uuid().toString(), folderPath);
    return level;
}

KisGroupLayerSP KisLevelCast::createSymbolLevel(KisImageSP image,
                                                const QString &name,
                                                const QString &folderPath,
                                                const QList<KisNodeSP> &sourceNodes)
{
    if (!image) return KisGroupLayerSP();
    KisGroupLayerSP root = ensureLevelsRoot(image);
    if (!root) return KisGroupLayerSP();

    KisGroupLayerSP sym = new KisGroupLayer(image, name, OPACITY_OPAQUE_U8);
    sym->setVisible(true);
    sym->setPassThroughMode(false);
    sym->setPinnedToTimeline(false);

    image->addNode(sym, root, root->lastChild());

    if (sourceNodes.isEmpty()) {
        // Create ready-to-draw Fill + Line layers inside the new symbol
        auto makeSub = [&](const QString &subName) {
            KisPaintLayerSP l = new KisPaintLayer(image, subName, OPACITY_OPAQUE_U8, image->colorSpace());
            l->setVisible(true);
            l->setPinnedToTimeline(false);
            l->enableAnimation();
            if (KisKeyframeChannel *ch = l->getKeyframeChannel(KisKeyframeChannel::Raster.id(), true)) {
                if (!ch->keyframeAt(0)) ch->addKeyframe(0);
            }
            image->addNode(l, sym, sym->lastChild());
        };
        makeSub(i18n("Color"));
        makeSub(i18n("Line"));
    } else {
        for (const KisNodeSP &src : sourceNodes) {
            if (!src || isLevelsRoot(src.data())) continue;
            KisNodeSP cloned = src->clone();
            cloned->setPinnedToTimeline(false);
            image->addNode(cloned, sym, sym->lastChild());
        }
    }

    moveLevelToFolder(image, sym->uuid().toString(), folderPath);
    return sym;
}

KisNodeSP KisLevelCast::collapseToSubXsheet(KisImageSP image,
                                            const QList<KisNodeSP> &sourceNodes,
                                            const QString &name,
                                            const QString &folderPath)
{
    if (!image || sourceNodes.isEmpty()) return KisNodeSP();

    // Filter to valid scene layers (exclude root, __Levels__, anything inside __Levels__,
    // and any node whose ancestor is already in sourceNodes to avoid duplicating children).
    QSet<const KisNode *> rawSet;
    for (const KisNodeSP &n : sourceNodes) {
        if (n && n != image->root() && !isLevelsRoot(n.data()) && !isInsideLevelsRoot(n.data())) {
            rawSet.insert(n.data());
        }
    }
    // Collect in true bottom-to-top scene stacking order so compositing inside the Sub-Xsheet matches 1:1!
    QList<KisNodeSP> filtered;
    KisLayerUtils::recursiveApplyNodes(image->root(), [&](KisNodeSP n) {
        if (!n || !rawSet.contains(n.data())) return;
        for (KisNodeSP p = n->parent(); p; p = p->parent()) {
            if (rawSet.contains(p.data())) return;
        }
        filtered.append(n);
    });
    if (filtered.isEmpty()) return KisNodeSP();

    // Check whether any collapsed layer is static (no raster keyframe channel -> visible from frame 0)
    bool hasStaticLayer = false;
    for (const KisNodeSP &n : filtered) {
        if (!n->getKeyframeChannel(KisKeyframeChannel::Raster.id())) {
            hasStaticLayer = true;
            break;
        }
    }

    KisGroupLayerSP sub = createSymbolLevel(image, name, folderPath, filtered);
    if (!sub) return KisNodeSP();

    QList<int> drws = levelDrawings(sub);
    if (drws.isEmpty() || (hasStaticLayer && !drws.contains(0))) {
        drws.prepend(0);
    }

    KisSpriteLayerSP sprite = new KisSpriteLayer(image, name, OPACITY_OPAQUE_U8, image->colorSpace());
    sprite->setDrawingSet(sub);
    sprite->setPinnedToTimeline(true);

    KisNodeSP topSelected = filtered.last();
    KisNodeSP parentNode = (topSelected->parent() && !isLevelsRoot(topSelected->parent().data()))
        ? topSelected->parent()
        : KisNodeSP(image->rootLayer());
    KisNodeSP aboveNode = topSelected;

    // Single atomic undoable stroke: add Sub-Xsheet column, expose every frame at its exact original time,
    // and remove the original collapsed scene layers.
    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Collapse to Sub-Xsheet '%1'", name),
        [image, sprite, parentNode, aboveNode, drws, filtered]() mutable -> KUndo2Command * {
            KUndo2Command *parent = new KUndo2Command();
            auto *addCmd = new KisImageLayerAddCommand(image, sprite, parentNode, aboveNode, true, parent);
            addCmd->redo();
            if (!drws.isEmpty() && drws.first() > 0) {
                sprite->showDrawing(0, KisSpriteLayer::NoDrawing, parent);
            }
            for (int d : drws) {
                sprite->showDrawing(d, d, parent);
            }
            for (const KisNodeSP &n : filtered) {
                auto *rmCmd = new KisImageLayerRemoveCommand(image, n, true, parent);
                rmCmd->redo();
            }
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(image, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
    sprite->resyncAll();
    image->refreshGraphAsync();
    return sprite;
}

int KisLevelCast::addDrawingToLevel(KisImageSP image, KisNodeSP levelNode, bool duplicateFromTime, int sourceTime)
{
    if (!image || !levelNode) return -1;
    const QList<int> existing = levelDrawings(levelNode);
    const int nextTime = existing.isEmpty() ? 0 : (existing.last() + 1);

    if (KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(levelNode.data())) {
        pl->enableAnimation();
        auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(pl->getKeyframeChannel(KisKeyframeChannel::Raster.id(), true));
        if (!ch) return -1;
        KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
            duplicateFromTime ? kundo2_i18n("Duplicate Level Drawing") : kundo2_i18n("Add Level Drawing"),
            [ch, nextTime, duplicateFromTime, sourceTime]() -> KUndo2Command * {
                KUndo2Command *parent = new KUndo2Command();
                if (duplicateFromTime && sourceTime >= 0 && ch->activeKeyframeAt(sourceTime)) {
                    ch->copyKeyframe(ch->activeKeyframeTime(sourceTime), nextTime, parent);
                } else {
                    ch->addKeyframe(nextTime, parent);
                }
                return parent;
            });
        KisProcessingApplicator::runSingleCommandStroke(image, cmd,
                                                        KisStrokeJobData::BARRIER,
                                                        KisStrokeJobData::EXCLUSIVE);
        return nextTime;
    }

    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(levelNode.data())) {
        KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
            duplicateFromTime ? kundo2_i18n("Duplicate Symbol Frame") : kundo2_i18n("Add Symbol Frame"),
            [grp, nextTime, duplicateFromTime, sourceTime]() -> KUndo2Command * {
                KUndo2Command *parent = new KUndo2Command();
                KisLayerUtils::recursiveApplyNodes(KisNodeSP(grp), [&](KisNodeSP child) {
                    if (KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(child.data())) {
                        pl->enableAnimation();
                        auto *ch = dynamic_cast<KisRasterKeyframeChannel *>(
                            pl->getKeyframeChannel(KisKeyframeChannel::Raster.id(), true));
                        if (!ch) return;
                        if (duplicateFromTime && sourceTime >= 0 && ch->activeKeyframeAt(sourceTime)) {
                            ch->copyKeyframe(ch->activeKeyframeTime(sourceTime), nextTime, parent);
                        } else {
                            ch->addKeyframe(nextTime, parent);
                        }
                    }
                });
                return parent;
            });
        KisProcessingApplicator::runSingleCommandStroke(image, cmd,
                                                        KisStrokeJobData::BARRIER,
                                                        KisStrokeJobData::EXCLUSIVE);
        return nextTime;
    }

    return -1;
}

int KisLevelCast::removeUnusedLevels(KisImageSP image)
{
    KisGroupLayerSP root = findLevelsRoot(image);
    if (!root) return 0;

    QList<KisNodeSP> toRemove;
    for (KisNodeSP c = root->firstChild(); c; c = c->nextSibling()) {
        if (levelUsageCount(image, c->uuid().toString()) == 0) {
            toRemove.append(c);
        }
    }
    if (toRemove.isEmpty()) return 0;

    KUndo2Command *cmd = new KUndo2Command(kundo2_i18n("Remove Unused Levels"));
    for (const KisNodeSP &n : toRemove) {
        new KisImageLayerRemoveCommand(image, n, true, cmd);
    }
    KisProcessingApplicator::runSingleCommandStroke(image, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
    return toRemove.size();
}

KisNodeSP KisLevelCast::exposeLevel(KisImageSP image,
                                    KisNodeSP levelNode,
                                    int startFrame,
                                    KisSpriteLayer *targetSprite,
                                    const QList<int> &drawings,
                                    KisNodeSP insertAbove,
                                    KisNodeSP targetContainer)
{
    if (!image || !levelNode) return KisNodeSP();
    if (targetContainer && subXsheetWouldCycle(levelNode, targetContainer)) {
        return KisNodeSP();
    }
    const int baseFrame = qMax(0, startFrame);
    const QList<int> list = drawings.isEmpty() ? levelDrawings(levelNode) : drawings;
    if (list.isEmpty()) return KisNodeSP();

    const QString levelUuid = levelNode->uuid().toString();
    if (targetSprite && targetSprite->drawingSetUuid() == levelUuid) {
        KisSpriteLayerSP sp(targetSprite);
        KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
            kundo2_i18n("Expose Level Drawings"),
            [sp, baseFrame, list]() mutable -> KUndo2Command * {
                KUndo2Command *parent = new KUndo2Command();
                for (int i = 0; i < list.size(); ++i) {
                    sp->showDrawing(baseFrame + i, list[i], parent);
                }
                return parent;
            });
        KisProcessingApplicator::runSingleCommandStroke(image, cmd,
                                                        KisStrokeJobData::BARRIER,
                                                        KisStrokeJobData::EXCLUSIVE);
        return sp;
    }

    // Create a brand new KisSpriteLayer exposing this level!
    KisSpriteLayerSP sprite = new KisSpriteLayer(image, levelNode->name(), OPACITY_OPAQUE_U8, image->colorSpace());
    sprite->setDrawingSet(levelNode);
    sprite->setPinnedToTimeline(!targetContainer);

    KisNodeSP parentNode = image->rootLayer();
    KisNodeSP aboveNode = image->rootLayer()->lastChild();
    if (targetContainer && qobject_cast<KisGroupLayer *>(targetContainer.data())) {
        parentNode = targetContainer;
        aboveNode = (insertAbove && insertAbove->parent() == targetContainer)
            ? insertAbove
            : targetContainer->lastChild();
    } else if (insertAbove && insertAbove->parent() && !isInsideLevelsRoot(insertAbove.data()) && !isLevelsRoot(insertAbove.data())) {
        parentNode = insertAbove->parent();
        aboveNode = insertAbove;
    }

    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Expose Level '%1'", levelNode->name()),
        [image, sprite, parentNode, aboveNode, baseFrame, list, targetContainer]() mutable -> KUndo2Command * {
            KUndo2Command *parent = new KUndo2Command();
            auto *addCmd = new KisImageLayerAddCommand(image, sprite, parentNode, aboveNode, true, parent);
            addCmd->redo();
            if (baseFrame > 0) {
                sprite->showDrawing(0, KisSpriteLayer::NoDrawing, parent);
            }
            for (int i = 0; i < list.size(); ++i) {
                sprite->showDrawing(baseFrame + i, list[i], parent);
            }
            return parent;
        });
    KisProcessingApplicator::runSingleCommandStroke(image, cmd,
                                                    KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);

    // If exposed inside an open Sub-Xsheet, refresh any parent exposures of that Sub-Xsheet!
    if (targetContainer) {
        const QString subUuid = targetContainer->uuid().toString();
        KisLayerUtils::recursiveApplyNodes(image->root(), [subUuid](KisNodeSP n) {
            if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(n.data())) {
                if (sp->drawingSetUuid() == subUuid) sp->resyncAll();
            }
        });
    }
    return sprite;
}

QMimeData *KisLevelCast::createLevelMime(KisImageSP image, KisNodeSP levelNode)
{
    if (!image || !levelNode) return nullptr;
    QByteArray ba;
    QDataStream ds(&ba, QIODevice::WriteOnly);
    ds << image->root()->uuid().toString() << levelNode->uuid().toString();
    auto *mime = new QMimeData();
    mime->setData(QLatin1String(MIME_LEVEL), ba);
    return mime;
}

QMimeData *KisLevelCast::createDrawingsMime(KisImageSP image, KisNodeSP levelNode, const QList<int> &drawings)
{
    if (!image || !levelNode || drawings.isEmpty()) return nullptr;
    QByteArray ba;
    QDataStream ds(&ba, QIODevice::WriteOnly);
    ds << image->root()->uuid().toString() << levelNode->uuid().toString() << drawings;
    auto *mime = new QMimeData();
    mime->setData(QLatin1String(MIME_DRAWINGS), ba);
    return mime;
}

bool KisLevelCast::hasLevelMime(const QMimeData *mime)
{
    return mime && (mime->hasFormat(QLatin1String(MIME_LEVEL)) || mime->hasFormat(QLatin1String(MIME_DRAWINGS)));
}

KisLevelCast::DragPayload KisLevelCast::decodeMime(const QMimeData *mime)
{
    DragPayload p;
    if (!mime) return p;
    if (mime->hasFormat(QLatin1String(MIME_DRAWINGS))) {
        QByteArray ba = mime->data(QLatin1String(MIME_DRAWINGS));
        QDataStream ds(&ba, QIODevice::ReadOnly);
        ds >> p.rootUuid >> p.levelUuid >> p.drawings;
        p.valid = !p.rootUuid.isEmpty() && !p.levelUuid.isEmpty();
    } else if (mime->hasFormat(QLatin1String(MIME_LEVEL))) {
        QByteArray ba = mime->data(QLatin1String(MIME_LEVEL));
        QDataStream ds(&ba, QIODevice::ReadOnly);
        ds >> p.rootUuid >> p.levelUuid;
        p.valid = !p.rootUuid.isEmpty() && !p.levelUuid.isEmpty();
    }
    return p;
}

// =========================================================================
// KisLevelViewController (OpenToonz Scene View <-> Level View dual cursor)
// =========================================================================

KisLevelViewController *KisLevelViewController::instance()
{
    static KisLevelViewController s_instance;
    return &s_instance;
}

KisLevelViewController::KisLevelViewController(QObject *parent)
    : QObject(parent)
{
}

bool KisLevelViewController::isInLevelView(KisImageSP image) const
{
    if (!image) return false;
    auto it = m_states.constFind(image.data());
    return it != m_states.constEnd() && it->active;
}

KisNodeSP KisLevelViewController::activeLevel(KisImageSP image) const
{
    if (!image) return KisNodeSP();
    auto it = m_states.constFind(image.data());
    return (it != m_states.constEnd() && it->active) ? it->levelNode.toStrongRef() : KisNodeSP();
}

int KisLevelViewController::savedSceneTime(KisImageSP image) const
{
    if (!image) return 0;
    auto it = m_states.constFind(image.data());
    return (it != m_states.constEnd()) ? it->savedSceneTime : 0;
}

QImage KisLevelViewController::parentSnapshot(KisImageSP image) const
{
    if (!image) return QImage();
    auto it = m_states.constFind(image.data());
    return (it != m_states.constEnd() && it->active) ? it->parentSnapshot : QImage();
}

static bool isExcludedForSnapshot(const KisNode *n, const KisNode *excludeLevel, const QString &excludeUuid)
{
    if (!n) return false;
    if (excludeLevel && n == excludeLevel) return true;
    if (!excludeUuid.isEmpty()) {
        if (const KisSpriteLayer *sp = qobject_cast<const KisSpriteLayer *>(n)) {
            if (sp->drawingSetUuid() == excludeUuid) return true;
        }
    }
    return false;
}

static bool containsExcludedForSnapshot(const KisNode *root, const KisNode *excludeLevel, const QString &excludeUuid)
{
    if (!root) return false;
    for (KisNodeSP c = root->firstChild(); c; c = c->nextSibling()) {
        if (!c->visible(false)) continue;
        if (isExcludedForSnapshot(c.data(), excludeLevel, excludeUuid)) return true;
        if (containsExcludedForSnapshot(c.data(), excludeLevel, excludeUuid)) return true;
    }
    return false;
}

static void compositeExcluding(KisPainter &dst,
                               const KisNode *group,
                               const KisNode *excludeLevel,
                               const QString &excludeUuid,
                               const QRect &bounds)
{
    if (!group) return;
    for (KisNodeSP c = group->firstChild(); c; c = c->nextSibling()) {
        if (!c->visible(false)) continue;
        if (KisLevelCast::isLevelsRoot(c.data())) continue;
        if (isExcludedForSnapshot(c.data(), excludeLevel, excludeUuid)) continue;

        if (const KisGroupLayer *sub = qobject_cast<const KisGroupLayer *>(c.data())) {
            if (containsExcludedForSnapshot(sub, excludeLevel, excludeUuid)) {
                KisPaintDeviceSP subDev = new KisPaintDevice(dst.device()->colorSpace());
                KisPainter subPainter(subDev);
                compositeExcluding(subPainter, sub, excludeLevel, excludeUuid, bounds);
                subPainter.end();
                dst.setCompositeOpId(sub->compositeOpId());
                dst.setOpacityU8(sub->opacity());
                dst.bitBlt(bounds.topLeft(), subDev, bounds);
                continue;
            }
        }

        if (KisPaintDeviceSP proj = c->projection()) {
            dst.setCompositeOpId(c->compositeOpId());
            dst.setOpacityU8(c->opacity());
            dst.bitBlt(bounds.topLeft(), proj, bounds);
        }
    }
}

static QImage snapshotDevice(KisPaintDeviceSP dev, const QRect &b)
{
    if (!dev || b.isEmpty()) return QImage();
    // Cap snapshot at 1600px on longest side so capture & overlay repaint stay instantaneous
    const int maxDim = qMax(b.width(), b.height());
    if (maxDim > 1600) {
        const qreal k = 1600.0 / qreal(maxDim);
        return dev->createThumbnailUncached(qMax(1, qRound(b.width() * k)),
                                            qMax(1, qRound(b.height() * k)), b);
    }
    return dev->convertToQImage(nullptr, b.x(), b.y(), b.width(), b.height());
}

static QImage captureParentSnapshot(KisImageSP img, KisNodeSP excludeLevel)
{
    if (!img || !img->projection()) return QImage();
    const QRect b = img->bounds();
    if (b.isEmpty()) return QImage();

    KisNodeSP scopeRoot = img->isolationRootNode() ? img->isolationRootNode() : KisNodeSP(img->rootLayer());
    const QString excludeUuid = excludeLevel ? excludeLevel->uuid().toString() : QString();
    if (scopeRoot && excludeLevel && containsExcludedForSnapshot(scopeRoot.data(), excludeLevel.data(), excludeUuid)) {
        KisPaintDeviceSP temp = new KisPaintDevice(img->colorSpace());
        KisPainter gc(temp);
        compositeExcluding(gc, scopeRoot.data(), excludeLevel.data(), excludeUuid, b);
        gc.end();
        return snapshotDevice(temp, b);
    }
    return snapshotDevice(img->projection(), b);
}

void KisLevelViewController::enterLevelView(KisViewManager *vm, KisNodeSP levelNode, int drawingTime)
{
    if (!vm || !vm->image() || !levelNode) return;
    KisImageSP img = vm->image();
    State &st = m_states[img.data()];

    const bool switchingLevel = (!st.active || !img->isolationRootNode() || st.levelNode.toStrongRef() != levelNode);
    const QImage snap = switchingLevel ? captureParentSnapshot(img, levelNode) : QImage();

    if (!st.active || !img->isolationRootNode()) {
        st.savedSceneTime = img->animationInterface()->currentUITime();
        st.savedSceneNode = vm->activeNode();
        st.parentStack.clear();
        st.parentSnapshot = snap;
        st.active = true;
    } else {
        KisNodeSP curLvl = st.levelNode.toStrongRef();
        if (curLvl && curLvl != levelNode) {
            Frame f;
            f.levelNode = curLvl;
            f.savedTime = img->animationInterface()->currentUITime();
            f.savedNode = vm->activeNode();
            f.parentSnapshot = st.parentSnapshot;
            st.parentStack.append(f);
            st.parentSnapshot = snap;
        }
    }
    st.levelNode = levelNode;
    st.currentDrawing = qMax(0, drawingTime);

    // Pick editable target node (for multi-layer Symbol groups, activate top-most paint child and isolate group!)
    if (KisGroupLayerSP levelsRoot = KisLevelCast::findLevelsRoot(img)) {
        levelsRoot->setCollapsed(false);
    }
    KisNodeSP targetToActivate = levelNode;
    bool isolateGroup = false;
    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(levelNode.data())) {
        grp->setCollapsed(false);
        isolateGroup = true;
        for (KisNodeSP c = grp->lastChild(); c; c = c->prevSibling()) {
            if (qobject_cast<KisPaintLayer *>(c.data())) {
                targetToActivate = c;
                break;
            }
        }
    }

    KisGpuMergeHook::flushImageBarrier(img.data(), true);

    if (isolateGroup && targetToActivate != levelNode) {
        img->startIsolatedMode(targetToActivate, false, true);
    } else {
        img->startIsolatedMode(levelNode, true, false);
    }

    // Emit sigLevelViewChanged(true) BEFORE activating targetToActivate so
    // KisNodeFilterProxyModel reveals the Level/Sub-Xsheet in the Layers docker first!
    Q_EMIT sigLevelViewChanged(true, levelNode, st.currentDrawing);

    if (vm->nodeManager()) {
        vm->nodeManager()->slotNonUiActivatedNode(targetToActivate);
    }

    img->animationInterface()->switchCurrentTimeAsync(st.currentDrawing);
}

void KisLevelViewController::switchLevelDrawing(KisViewManager *vm, KisNodeSP levelNode, int drawingTime)
{
    enterLevelView(vm, levelNode, drawingTime);
}

void KisLevelViewController::exitLevelView(KisViewManager *vm, bool restoreSceneTime)
{
    if (!vm || !vm->image()) return;
    KisImageSP img = vm->image();
    auto it = m_states.find(img.data());
    if (it == m_states.end() || !it->active) return;

    QSet<QString> exitedUuids;
    if (KisNodeSP exitedLvl = (it->levelNode.isValid() && it->levelNode->refCount() > 0)
            ? it->levelNode.toStrongRef() : KisNodeSP()) {
        for (KisNodeSP n = exitedLvl; n; n = n->parent()) {
            if (KisLevelCast::isLevelsRoot(n.data()) || n == img->root()) break;
            exitedUuids.insert(n->uuid().toString());
        }
    }
    auto resyncExitedSprites = [&img, &exitedUuids]() {
        if (exitedUuids.isEmpty() || !img->root()) return;
        KisLayerUtils::recursiveApplyNodes(img->root(), [&exitedUuids](KisNodeSP n) {
            if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(n.data())) {
                if (exitedUuids.contains(sp->drawingSetUuid())) {
                    sp->resyncAll();
                }
            }
        });
    };

    KisGpuMergeHook::flushImageBarrier(img.data(), true);

    // Pop nested Sub-Xsheet / Level parent stack first (step out one level at a time!)
    while (!it->parentStack.isEmpty()) {
        Frame parentFrame = it->parentStack.takeLast();
        KisNodeSP parentLvl = (parentFrame.levelNode.isValid() && parentFrame.levelNode->refCount() > 0)
            ? parentFrame.levelNode.toStrongRef() : KisNodeSP();
        if (!parentLvl || !parentLvl->graphListener()) {
            continue;
        }
        it->levelNode = parentLvl;
        it->currentDrawing = qMax(0, parentFrame.savedTime);
        it->parentSnapshot = parentFrame.parentSnapshot;

        KisNodeSP targetToActivate = (parentFrame.savedNode.isValid() && parentFrame.savedNode->refCount() > 0)
            ? parentFrame.savedNode.toStrongRef() : KisNodeSP();
        if (!targetToActivate || !targetToActivate->graphListener()) {
            targetToActivate = parentLvl;
            if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(parentLvl.data())) {
                for (KisNodeSP c = grp->lastChild(); c; c = c->prevSibling()) {
                    if (qobject_cast<KisPaintLayer *>(c.data())) {
                        targetToActivate = c;
                        break;
                    }
                }
            }
        }

        const bool isolateGroup = qobject_cast<KisGroupLayer *>(parentLvl.data()) != nullptr;
        if (isolateGroup && targetToActivate != parentLvl) {
            img->startIsolatedMode(targetToActivate, false, true);
        } else {
            img->startIsolatedMode(parentLvl, true, false);
        }

        resyncExitedSprites();

        Q_EMIT sigLevelViewChanged(true, parentLvl, it->currentDrawing);
        if (vm->nodeManager()) {
            vm->nodeManager()->slotNonUiActivatedNode(targetToActivate);
        }
        if (restoreSceneTime) {
            img->animationInterface()->switchCurrentTimeAsync(it->currentDrawing);
        }
        return;
    }

    const int restoreTime = it->savedSceneTime;
    KisNodeSP restoreNode = it->savedSceneNode.toStrongRef();
    it->active = false;
    it->levelNode = KisNodeWSP();
    it->parentSnapshot = QImage();
    it->parentStack.clear();

    if (img->isolationRootNode()) {
        img->stopIsolatedMode();
    }
    resyncExitedSprites();
    // Emit sigLevelViewChanged(false) BEFORE activating restoreNode so
    // KisNodeFilterProxyModel restores the full scene tree first!
    Q_EMIT sigLevelViewChanged(false, KisNodeSP(), -1);
    if (restoreNode && restoreNode->graphListener() && vm->nodeManager()) {
        vm->nodeManager()->slotNonUiActivatedNode(restoreNode);
    }
    if (restoreSceneTime) {
        img->animationInterface()->switchCurrentTimeAsync(restoreTime);
    }
}
