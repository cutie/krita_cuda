/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisSpriteLayer.h"

#include <QDomElement>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QUuid>
#include <algorithm>
#include <climits>

#include <kis_icon_utils.h>

#include "kis_annotation.h"
#include "kis_image.h"
#include "kis_image_animation_interface.h"
#include "kis_layer_utils.h"
#include "kis_paint_device.h"
#include "kis_paint_device_frames_interface.h"
#include "kis_raster_keyframe_channel.h"
#include "kis_time_span.h"

namespace {
const char *ATTR_SET = "sprite-set";
const char *ATTR_DRAWINGS = "sprite-drawings";
const char *NAMES_ANNOTATION = "krita-cuda/drawing-names";

QJsonObject readNames(KisImageSP image)
{
    KisAnnotationSP a = image ? image->annotation(NAMES_ANNOTATION) : KisAnnotationSP();
    return a ? QJsonDocument::fromJson(a->annotation()).object() : QJsonObject();
}

KisRasterKeyframeChannel *rasterChannel(KisNodeSP node)
{
    return node ? dynamic_cast<KisRasterKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Raster.id()))
                : nullptr;
}
}

KisSpriteLayer::KisSpriteLayer(KisImageWSP image, const QString &name, quint8 opacity, const KoColorSpace *cs)
    : KisPaintLayer(image, name, opacity, cs)
{
    getKeyframeChannel(KisKeyframeChannel::Raster.id(), true);
    if (image) setImage(image);
}

KisSpriteLayer::KisSpriteLayer(const KisSpriteLayer &rhs)
    : KisPaintLayer(rhs)
    , m_setUuid(rhs.m_setUuid)
{
    // the copy's keyframes have new frame ids: carry the mapping over by time
    rhs.resolvePending();
    if (KisRasterKeyframeChannel *ch = rasterChannel(const_cast<KisSpriteLayer *>(&rhs))) {
        for (int t : ch->allKeyframeTimes()) {
            const int d = rhs.drawingAt(t);
            if (d != -1) m_pending.insert(t, d);
        }
    }
    for (auto it = rhs.m_pending.begin(); it != rhs.m_pending.end(); ++it) m_pending.insert(it.key(), it.value());
}

KisSpriteLayer::~KisSpriteLayer()
{
    disconnect(m_imageConnection);
}

QIcon KisSpriteLayer::icon() const
{
    return KisIconUtils::loadIcon("spriteLayer");
}

void KisSpriteLayer::setImage(KisImageWSP image)
{
    KisPaintLayer::setImage(image);
    disconnect(m_imageConnection);
    // No strong reference here: while KisImage copies itself (render clones
    // for playback) it has no owner yet, and a temporary KisImageSP dropping
    // back to zero deletes the half-built image.
    const KisImage *img = image;
    if (img) {
        m_imageConnection = connect(img, &KisImage::sigImageModified, this, [this]() { slotImageModified(); },
                                    Qt::QueuedConnection);
    }
}

void KisSpriteLayer::setDrawingSet(KisNodeSP set)
{
    m_set = set;
    m_setUuid = set ? set->uuid().toString() : QString();
    m_seenSeq.clear();
}

KisNodeSP KisSpriteLayer::drawingSet() const
{
    if (KisNodeSP s = m_set.toStrongRef()) {
        if (s->graphListener() || !image()) return s;      // still in the document
    }
    KisImageSP img = image().toStrongRef();
    if (!img || m_setUuid.isEmpty()) return KisNodeSP();
    KisNodeSP s = KisLayerUtils::findNodeByUuid(img->root(), QUuid(m_setUuid));
    m_set = s;
    return s;
}

QList<int> KisSpriteLayer::drawings() const
{
    KisRasterKeyframeChannel *ch = rasterChannel(drawingSet());
    if (!ch) return {};
    QList<int> times = ch->allKeyframeTimes().values();
    std::sort(times.begin(), times.end());
    return times;
}

void KisSpriteLayer::resolvePending() const
{
    if (m_pending.isEmpty()) return;
    KisRasterKeyframeChannel *ch = rasterChannel(const_cast<KisSpriteLayer *>(this));
    if (!ch) return;
    for (auto it = m_pending.begin(); it != m_pending.end();) {
        KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(it.key());
        if (kf) {
            m_frameDrawing.insert(kf->frameID(), it.value());
            it = m_pending.erase(it);
        } else {
            ++it;           // keyframes not loaded yet
        }
    }
}

int KisSpriteLayer::drawingAt(int time) const
{
    resolvePending();
    KisRasterKeyframeChannel *ch = rasterChannel(const_cast<KisSpriteLayer *>(this));
    if (!ch) return -1;
    KisRasterKeyframeSP kf = ch->activeKeyframeAt<KisRasterKeyframe>(time);
    return kf ? m_frameDrawing.value(kf->frameID(), -1) : -1;
}

KisPaintDeviceSP KisSpriteLayer::drawingPixels(int drawing) const
{
    KisNodeSP set = drawingSet();
    KisRasterKeyframeChannel *ch = rasterChannel(set);
    if (!ch || !set->paintDevice()) return KisPaintDeviceSP();
    KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(drawing);
    if (!kf) return KisPaintDeviceSP();
    KisPaintDeviceSP tmp = new KisPaintDevice(set->paintDevice()->colorSpace());
    set->paintDevice()->framesInterface()->writeFrameToDevice(kf->frameID(), tmp);
    if (!(*tmp->colorSpace() == *paintDevice()->colorSpace())) tmp->convertTo(paintDevice()->colorSpace());
    return tmp;
}

void KisSpriteLayer::showDrawing(int time, int drawing, KUndo2Command *parent)
{
    resolvePending();
    KisRasterKeyframeChannel *ch = dynamic_cast<KisRasterKeyframeChannel *>(
        getKeyframeChannel(KisKeyframeChannel::Raster.id(), true));
    KisPaintDeviceSP pixels = drawing == NoDrawing ? KisPaintDeviceSP() : drawingPixels(drawing);
    if (!ch || (!pixels && drawing != NoDrawing)) return;

    // a keyframe already showing this drawing: clone it (shares the copy)
    int cloneFrom = INT_MIN;
    for (int t : ch->allKeyframeTimes()) {
        if (t == time) continue;
        KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(t);
        if (kf && m_frameDrawing.value(kf->frameID(), -1) == drawing) { cloneFrom = t; break; }
    }
    if (ch->keyframeAt(time)) ch->removeKeyframe(time, parent);
    if (cloneFrom != INT_MIN) {
        ch->cloneKeyframe(cloneFrom, time, parent);
    } else {
        ch->addKeyframe(time, parent);
        KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(time);
        if (!kf) return;
        m_frameDrawing.insert(kf->frameID(), drawing);
        if (pixels) paintDevice()->framesInterface()->uploadFrame(kf->frameID(), pixels);   // NoDrawing: stays blank
    }
    setDirty();
    invalidateTimes({time});
}

QImage KisSpriteLayer::drawingThumbnail(int drawing, int size) const
{
    KisPaintDeviceSP px = drawingPixels(drawing);
    if (!px || px->exactBounds().isEmpty()) return QImage();
    return px->createThumbnail(size, size, Qt::KeepAspectRatio);
}

QString KisSpriteLayer::drawingName(KisImageSP image, const QString &setUuid, int drawing)
{
    return readNames(image).value(setUuid).toObject().value(QString::number(drawing)).toString();
}

void KisSpriteLayer::setDrawingName(KisImageSP image, const QString &setUuid, int drawing, const QString &name)
{
    if (!image || setUuid.isEmpty()) return;
    QJsonObject all = readNames(image);
    QJsonObject names = all.value(setUuid).toObject();
    if (name.isEmpty()) names.remove(QString::number(drawing));
    else names.insert(QString::number(drawing), name);
    all.insert(setUuid, names);
    // ponytail: renames are not on the undo stack (they mark the file modified)
    image->addAnnotation(KisAnnotationSP(new KisAnnotation(NAMES_ANNOTATION, "Sprite drawing names",
                                                           QJsonDocument(all).toJson(QJsonDocument::Compact))));
    image->setModifiedWithoutUndo();
}

void KisSpriteLayer::resyncAll()
{
    m_seenSeq.clear();
    resolvePending();
    KisRasterKeyframeChannel *ch = rasterChannel(this);
    if (!ch) return;
    QSet<int> done;
    for (int t : ch->allKeyframeTimes()) {
        KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(t);
        if (!kf || done.contains(kf->frameID())) continue;
        done.insert(kf->frameID());
        const int d = m_frameDrawing.value(kf->frameID(), -1);
        if (d < 0) continue;
        if (KisPaintDeviceSP px = drawingPixels(d)) paintDevice()->framesInterface()->uploadFrame(kf->frameID(), px);
    }
    setDirty();
    if (KisImageSP img = image().toStrongRef()) {
        img->animationInterface()->invalidateFrames(KisTimeSpan::infinite(0), img->bounds());
    }
}

void KisSpriteLayer::syncChanged()
{
    KisNodeSP set = drawingSet();
    KisRasterKeyframeChannel *setCh = rasterChannel(set);
    KisRasterKeyframeChannel *ch = rasterChannel(this);
    if (!setCh || !ch || !set->paintDevice()) return;
    resolvePending();

    // edits land on the set's current frame; its sequence number says
    // whether that drawing changed since it was last copied
    KisPaintDeviceSP setDev = set->paintDevice();
    const int setFrame = setDev->framesInterface()->currentFrameId();
    const int seq = setDev->sequenceNumber();
    if (m_seenSeq.value(setFrame, INT_MIN) == seq) return;
    m_seenSeq.insert(setFrame, seq);     // first look copies too: the edit may be what we see first

    const QSet<int> drawingsOfFrame = setCh->timesForFrameID(setFrame);   // clones share it
    QList<int> changedTimes;
    QSet<int> done;
    for (int t : ch->allKeyframeTimes()) {
        KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(t);
        if (!kf || done.contains(kf->frameID())) continue;
        done.insert(kf->frameID());
        const int d = m_frameDrawing.value(kf->frameID(), -1);
        if (!drawingsOfFrame.contains(d)) continue;
        if (KisPaintDeviceSP px = drawingPixels(d)) {
            paintDevice()->framesInterface()->uploadFrame(kf->frameID(), px);
            changedTimes += ch->timesForFrameID(kf->frameID()).values();
        }
    }
    if (changedTimes.isEmpty()) return;
    setDirty();
    invalidateTimes(changedTimes);
}

void KisSpriteLayer::invalidateTimes(const QList<int> &times)
{
    KisImageSP img = image().toStrongRef();
    if (!img) return;
    for (int t : times) {
        img->animationInterface()->invalidateFrames(KisTimeSpan::calculateNodeIdenticalFrames(this, t), img->bounds());
    }
}

void KisSpriteLayer::slotImageModified()
{
    if (m_syncQueued) return;
    m_syncQueued = true;
    QTimer::singleShot(0, this, [this]() {
        m_syncQueued = false;
        KisImageSP img = image().toStrongRef();
        if (!img) return;
        if (!img->tryBarrierLock()) {               // a stroke is running: after it
            m_syncQueued = true;
            QTimer::singleShot(50, this, [this]() { m_syncQueued = false; slotImageModified(); });
            return;
        }
        syncChanged();
        img->unlock();
    });
}

void KisSpriteLayer::saveSpriteAttributes(QDomElement &element) const
{
    resolvePending();
    element.setAttribute(ATTR_SET, m_setUuid);
    QStringList pairs;
    if (KisRasterKeyframeChannel *ch = rasterChannel(const_cast<KisSpriteLayer *>(this))) {
        QList<int> times = ch->allKeyframeTimes().values();
        std::sort(times.begin(), times.end());
        for (int t : times) {
            const int d = drawingAt(t);
            if (d != -1) pairs << QString("%1:%2").arg(t).arg(d);
        }
    }
    for (auto it = m_pending.begin(); it != m_pending.end(); ++it) pairs << QString("%1:%2").arg(it.key()).arg(it.value());
    element.setAttribute(ATTR_DRAWINGS, pairs.join(','));
}

bool KisSpriteLayer::isSpriteElement(const QDomElement &element)
{
    return element.hasAttribute(ATTR_SET);
}

void KisSpriteLayer::loadSpriteAttributes(const QDomElement &element)
{
    m_setUuid = element.attribute(ATTR_SET);
    m_set = KisNodeWSP();
    m_pending.clear();
    for (const QString &pair : element.attribute(ATTR_DRAWINGS).split(',', Qt::SkipEmptyParts)) {
        const QStringList tv = pair.split(':');
        if (tv.size() == 2) m_pending.insert(tv[0].toInt(), tv[1].toInt());
    }
}
