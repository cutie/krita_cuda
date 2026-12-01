/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisSpriteLayer.h"
#include <kis_painter.h>
#include <KoCompositeOpRegistry.h>
#include <kis_selection.h>

#include <QDomElement>
#include <QPainter>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QUuid>
#include <algorithm>
#include <QtMath>
#include <climits>
#include <cstring>
#include <thread>

#include <kis_icon_utils.h>

#include "KisCelSampler.h"
#include "kis_annotation.h"
#include "kis_default_bounds_node_wrapper.h"
#include "kis_scalar_keyframe_channel.h"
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
const char *ATTR_MODE = "sprite-mode";
const char *ATTR_SAMPLING = "sprite-sampling";
const char *ATTR_PIVOT = "sprite-pivot";

qreal poseDefault(const QString &id)
{
    return (id == KisKeyframeChannel::ScaleX.id() || id == KisKeyframeChannel::ScaleY.id()) ? 100.0 : 0.0;
}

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

    m_mode = rhs.m_mode;
    m_sampling = rhs.m_sampling;
    m_pivot = rhs.m_pivot;
    m_hasPivot = rhs.m_hasPivot;
    // a node copy only carries opacity and raster: copy the pose channels
    for (const QString &id : poseChannelIds()) {
        auto *src = dynamic_cast<KisScalarKeyframeChannel *>(rhs.getKeyframeChannel(id));
        if (!src) continue;
        auto *ch = new KisScalarKeyframeChannel(*src);
        ch->setNode(this);
        ch->setDefaultBounds(new KisDefaultBoundsNodeWrapper(this));
        addKeyframeChannel(ch);
        watchPoseChannel(ch);
    }
}

KisSpriteLayer::~KisSpriteLayer()
{
    disconnect(m_imageConnection);
    disconnect(m_timeConnection);
}

QIcon KisSpriteLayer::icon() const
{
    return KisIconUtils::loadIcon("spriteLayer");
}

void KisSpriteLayer::setImage(KisImageWSP image)
{
    KisPaintLayer::setImage(image);
    disconnect(m_imageConnection);
    disconnect(m_timeConnection);
    // No strong reference here: while KisImage copies itself (render clones
    // for playback) it has no owner yet, and a temporary KisImageSP dropping
    // back to zero deletes the half-built image.
    const KisImage *img = image;
    if (img) {
        m_imageConnection = connect(img, &KisImage::sigImageModified, this, [this]() { slotImageModified(); },
                                    Qt::QueuedConnection);
        if (KisImageAnimationInterface *anim = img->animationInterface()) {
            // frame switched: remember what both sides look like now, so the
            // first stroke on the new frame is recognised as an edit
            m_timeConnection = connect(anim, &KisImageAnimationInterface::sigUiTimeChanged, this,
                                       [this](int) { rememberCurrent(); }, Qt::QueuedConnection);
        }
    }
}

void KisSpriteLayer::setDrawingSet(KisNodeSP set)
{
    m_set = set;
    m_setUuid = set ? set->uuid().toString() : QString();
    m_seenSeq.clear();
    rememberCurrent();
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
    rememberCurrent();      // baselines now, so the first edit after this is recognised
}

QImage KisSpriteLayer::drawingThumbnail(int drawing, int size) const
{
    KisPaintDeviceSP px = drawingPixels(drawing);
    if (!px || px->exactBounds().isEmpty()) return QImage();
    // fill a size x size square: small drawings scale UP (crisp pixels) -
    // menu icons never upscale, so a tiny mouth would stay a few pixels
    // crop to the drawing itself (the thumbnail overloads use the tile extent)
    const QRect bounds = px->exactBounds();
    const qreal k = qMin<qreal>(1.0, qreal(size) / qMax(bounds.width(), bounds.height()));
    QImage thumb = px->createThumbnailUncached(qMax(1, qRound(bounds.width() * k)), qMax(1, qRound(bounds.height() * k)),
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

int KisSpriteLayer::setFrameIdOf(int drawing) const
{
    KisRasterKeyframeChannel *ch = rasterChannel(drawingSet());
    KisRasterKeyframeSP kf = ch ? ch->keyframeAt<KisRasterKeyframe>(drawing) : KisRasterKeyframeSP();
    return kf ? kf->frameID() : -1;
}

void KisSpriteLayer::rememberCurrent()
{
    if (KisNodeSP set = drawingSet()) {
        if (KisPaintDeviceSP dev = set->paintDevice()) {
            const int f = dev->framesInterface()->currentFrameId();
            if (!m_seenSeq.contains(f)) m_seenSeq.insert(f, dev->sequenceNumber());
        }
    }
    // only frames without a baseline: a queued call landing after a quick
    // edit must not swallow that edit
    const int f = paintDevice()->framesInterface()->currentFrameId();
    if (!m_ownSeq.contains(f)) m_ownSeq.insert(f, paintDevice()->sequenceNumber());
}

void KisSpriteLayer::refreshDrawing(int drawing)
{
    resolvePending();
    KisRasterKeyframeChannel *ch = rasterChannel(this);
    KisPaintDeviceSP px = ch ? drawingPixels(drawing) : KisPaintDeviceSP();
    if (!px) return;
    QList<int> changedTimes;
    QSet<int> done;
    for (int t : ch->allKeyframeTimes()) {
        KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(t);
        if (!kf || done.contains(kf->frameID()) || m_frameDrawing.value(kf->frameID(), -1) != drawing) continue;
        done.insert(kf->frameID());
        paintDevice()->framesInterface()->uploadFrame(kf->frameID(), px);
        m_ownSeq.remove(kf->frameID());       // off-screen frames get a fresh baseline when shown
        changedTimes += ch->timesForFrameID(kf->frameID()).values();
    }
    if (changedTimes.isEmpty()) return;
    // our own write is not an edit
    m_ownSeq.insert(paintDevice()->framesInterface()->currentFrameId(), paintDevice()->sequenceNumber());
    setDirty();
    invalidateTimes(changedTimes);
}

bool KisSpriteLayer::pushBackEdit()
{
    // painted on directly? edits land on this layer's current frame
    KisPaintDeviceSP own = paintDevice();
    const int ownFrame = own->framesInterface()->currentFrameId();
    const int ownSeq = own->sequenceNumber();
    const int seen = m_ownSeq.value(ownFrame, INT_MIN);
    m_ownSeq.insert(ownFrame, ownSeq);
    if (seen == INT_MIN || seen == ownSeq) return false;    // no baseline yet / unchanged

    const int drawing = m_frameDrawing.value(ownFrame, -1);
    KisNodeSP set = drawingSet();
    const int setFrame = drawing >= 0 ? setFrameIdOf(drawing) : -1;
    if (setFrame < 0 || !set->paintDevice()) return false;      // blank / detached keyframe: stays its own

    // write the edited frame into the set's drawing
    KisPaintDeviceSP setDev = set->paintDevice();
    KisPaintDeviceSP px = new KisPaintDevice(own->colorSpace());
    own->framesInterface()->writeFrameToDevice(ownFrame, px);
    if (!(*px->colorSpace() == *setDev->colorSpace())) px->convertTo(setDev->colorSpace());
    setDev->framesInterface()->uploadFrame(setFrame, px);
    if (setDev->framesInterface()->currentFrameId() == setFrame) {
        m_seenSeq.insert(setFrame, setDev->sequenceNumber());    // our write, not an edit in the set
    } else {
        m_seenSeq.remove(setFrame);                              // fresh baseline when it is shown
    }
    set->setDirty();
    if (KisImageSP img = image().toStrongRef()) {
        for (int t : rasterChannel(set)->timesForFrameID(setFrame)) {
            img->animationInterface()->invalidateFrames(KisTimeSpan::calculateNodeIdenticalFrames(set.data(), t),
                                                        img->bounds());
        }
        // and to every other sprite layer of this set (this one's clones share the frame already)
        const QString uuid = m_setUuid;
        KisLayerUtils::recursiveApplyNodes(img->root(), [this, uuid, drawing](KisNodeSP node) {
            KisSpriteLayer *other = qobject_cast<KisSpriteLayer *>(node.data());
            if (other && other != this && other->drawingSetUuid() == uuid) other->refreshDrawing(drawing);
        });
    }
    return true;
}

// ---- pose ---------------------------------------------------------------

bool KisSpriteLayer::Pose::isIdentity() const
{
    return qFuzzyIsNull(x) && qFuzzyIsNull(y) && qFuzzyIsNull(rotation)
        && qFuzzyCompare(scaleX, 100.0) && qFuzzyCompare(scaleY, 100.0);
}

bool KisSpriteLayer::Pose::operator==(const Pose &o) const
{
    return qFuzzyCompare(1 + x, 1 + o.x) && qFuzzyCompare(1 + y, 1 + o.y)
        && qFuzzyCompare(1 + rotation, 1 + o.rotation)
        && qFuzzyCompare(scaleX, o.scaleX) && qFuzzyCompare(scaleY, o.scaleY);
}

QList<QString> KisSpriteLayer::poseChannelIds()
{
    return {KisKeyframeChannel::PositionX.id(), KisKeyframeChannel::PositionY.id(),
            KisKeyframeChannel::RotationZ.id(), KisKeyframeChannel::ScaleX.id(),
            KisKeyframeChannel::ScaleY.id()};
}

bool KisSpriteLayer::supportsKeyframeChannel(const QString &id)
{
    return poseChannelIds().contains(id) || KisPaintLayer::supportsKeyframeChannel(id);
}

KisKeyframeChannel *KisSpriteLayer::requestKeyframeChannel(const QString &id)
{
    if (!poseChannelIds().contains(id)) return KisPaintLayer::requestKeyframeChannel(id);
    KoID koid;
    for (const KoID &k : {KisKeyframeChannel::PositionX, KisKeyframeChannel::PositionY, KisKeyframeChannel::RotationZ,
                          KisKeyframeChannel::ScaleX, KisKeyframeChannel::ScaleY}) {
        if (k.id() == id) koid = k;
    }
    auto *ch = new KisScalarKeyframeChannel(koid, new KisDefaultBoundsNodeWrapper(this));
    ch->setNode(this);
    ch->setDefaultValue(poseDefault(id));
    ch->setDefaultInterpolationMode(KisScalarKeyframe::Constant);     // hold, unless a key says tween
    watchPoseChannel(ch);
    enableAnimation();
    return ch;
}

void KisSpriteLayer::watchPoseChannel(KisKeyframeChannel *channel)
{
    // any key edit (docker, timeline, curves, undo, transform tool) re-renders
    // the pose: the cache revision moves at once, in the editing thread, so a
    // render right after the edit already sees it; dirtying follows in the GUI thread
    auto bump = [this]() {
        m_poseRevision.fetchAndAddOrdered(1);
        QMetaObject::invokeMethod(this, [this]() { poseChanged(); }, Qt::QueuedConnection);
    };
    connect(channel, &KisKeyframeChannel::sigAddedKeyframe, this, bump, Qt::DirectConnection);
    connect(channel, &KisKeyframeChannel::sigKeyframeHasBeenRemoved, this, bump, Qt::DirectConnection);
    connect(channel, &KisKeyframeChannel::sigKeyframeChanged, this, bump, Qt::DirectConnection);
}

QPointF KisSpriteLayer::boundsPivot(const QRect &b)
{
    return QPointF(qRound(b.x() + b.width() / 2.0), qRound(b.y() + b.height() / 2.0));
}

QPointF KisSpriteLayer::pivotFor(const QRect &bounds) const
{
    return m_hasPivot ? m_pivot : boundsPivot(bounds);
}

QPointF KisSpriteLayer::pivot() const
{
    return pivotFor(paintDevice()->exactBounds());
}

void KisSpriteLayer::setPivot(const QPointF &pivot, KUndo2Command *parent)
{
    struct SetPivot : KUndo2Command {
        KisSpriteLayer *layer;
        QPointF to, from;
        bool hadPivot;
        SetPivot(KisSpriteLayer *l, const QPointF &p, KUndo2Command *parent)
            : KUndo2Command(parent), layer(l), to(p), from(l->m_pivot), hadPivot(l->m_hasPivot) {}
        void redo() override { set(to, true); }
        void undo() override { set(from, hadPivot); }
        void set(const QPointF &p, bool has) {
            layer->m_pivot = p;
            layer->m_hasPivot = has;
            layer->poseChanged();
        }
    };
    // applied now, like keyframe edits; `parent` replays it on undo / redo
    auto *cmd = new SetPivot(this, pivot, parent);
    cmd->redo();
    if (!parent) delete cmd;
}

QTransform KisSpriteLayer::poseTransform(const Pose &pose, const QRect &b)
{
    return poseTransform(pose, boundsPivot(b));
}

KisSpriteLayer::Pose KisSpriteLayer::poseFromTransform(const QTransform &t, const QRect &b)
{
    return poseFromTransform(t, boundsPivot(b));
}

QTransform KisSpriteLayer::poseTransform(const Pose &pose, const QPointF &c)
{
    QTransform t;
    t.translate(c.x() + pose.x, c.y() + pose.y);
    t.rotate(pose.rotation);
    t.scale(pose.scaleX / 100.0, pose.scaleY / 100.0);
    t.translate(-c.x(), -c.y());
    return t;
}

KisSpriteLayer::Pose KisSpriteLayer::poseFromTransform(const QTransform &t, const QPointF &c)
{
    // row-vector matrix of scale-then-rotate: m11 = sx cos, m12 = sx sin,
    // m21 = -sy sin, m22 = sy cos
    Pose p;
    const qreal sx = std::hypot(t.m11(), t.m12());
    if (sx < 1e-9) return p;
    p.rotation = qRadiansToDegrees(std::atan2(t.m12(), t.m11()));
    const qreal det = t.m11() * t.m22() - t.m12() * t.m21();
    p.scaleX = sx * 100.0;
    p.scaleY = det / sx * 100.0;                     // negative: flipped
    // a horizontal flip reads as rotation 180 + vertical flip: prefer the flip
    if (qAbs(qAbs(p.rotation) - 180.0) < 1e-6 && p.scaleY < 0) {
        p.rotation = 0;
        p.scaleX = -p.scaleX;
        p.scaleY = -p.scaleY;
    }
    // tidy tiny float noise so exact poses stay exact
    auto snap = [](qreal v, qreal step) { const qreal r = qRound(v / step) * step; return qAbs(v - r) < 1e-6 ? r : v; };
    p.rotation = snap(p.rotation, 1.0);
    p.scaleX = snap(p.scaleX, 1.0);
    p.scaleY = snap(p.scaleY, 1.0);
    const QPointF moved = t.map(c) - c;
    p.x = snap(moved.x(), 1.0);
    p.y = snap(moved.y(), 1.0);
    return p;
}

void KisSpriteLayer::poseChanged()
{
    m_poseRevision.fetchAndAddOrdered(1);
    KisImageSP img = image().toStrongRef();
    if (!img) return;
    setDirty(img->bounds());
    img->animationInterface()->invalidateFrames(KisTimeSpan::infinite(0), img->bounds());
}

KisSpriteLayer::Pose KisSpriteLayer::poseAt(int time) const
{
    auto value = [&](const KoID &id) {
        auto *ch = dynamic_cast<KisScalarKeyframeChannel *>(getKeyframeChannel(id.id()));
        return (ch && ch->keyframeCount() > 0) ? ch->valueAt(time) : poseDefault(id.id());
    };
    Pose p;
    p.x = value(KisKeyframeChannel::PositionX);
    p.y = value(KisKeyframeChannel::PositionY);
    p.rotation = value(KisKeyframeChannel::RotationZ);
    p.scaleX = value(KisKeyframeChannel::ScaleX);
    p.scaleY = value(KisKeyframeChannel::ScaleY);
    return p;
}

bool KisSpriteLayer::hasPoseKeyAt(int time) const
{
    for (const QString &id : poseChannelIds()) {
        KisKeyframeChannel *ch = getKeyframeChannel(id);
        if (ch && ch->keyframeAt(time)) return true;
    }
    return false;
}

void KisSpriteLayer::setPoseValue(const QString &channelId, int time, qreal value, KUndo2Command *parent)
{
    if (!m_hasPivot) {
        // from now on flips and turns go around this point, however the drawing grows
        const QRect bounds = paintDevice()->exactBounds();
        if (!bounds.isEmpty()) {
            m_pivot = boundsPivot(bounds);
            m_hasPivot = true;
        }
    }
    auto *ch = dynamic_cast<KisScalarKeyframeChannel *>(getKeyframeChannel(channelId, true));
    if (!ch) return;
    if (KisScalarKeyframeSP kf = ch->keyframeAt<KisScalarKeyframe>(time)) {
        kf->setValue(value, parent);
    } else {
        ch->addScalarKeyframe(time, value, parent);
    }
}

void KisSpriteLayer::setPose(int time, const Pose &pose, KUndo2Command *parent)
{
    setPoseValue(KisKeyframeChannel::PositionX.id(), time, pose.x, parent);
    setPoseValue(KisKeyframeChannel::PositionY.id(), time, pose.y, parent);
    setPoseValue(KisKeyframeChannel::RotationZ.id(), time, pose.rotation, parent);
    setPoseValue(KisKeyframeChannel::ScaleX.id(), time, pose.scaleX, parent);
    setPoseValue(KisKeyframeChannel::ScaleY.id(), time, pose.scaleY, parent);
}

void KisSpriteLayer::clearPoseKeys(int time, KUndo2Command *parent)
{
    for (const QString &id : poseChannelIds()) {
        KisKeyframeChannel *ch = getKeyframeChannel(id);
        if (ch && ch->keyframeAt(time)) ch->removeKeyframe(time, parent);
    }
}

void KisSpriteLayer::setMode(Mode mode)
{
    if (m_mode == mode) return;
    m_mode = mode;
    poseChanged();
    baseNodeChangedCallback();       // the layers docker shows the mode
}

void KisSpriteLayer::setSampling(Sampling sampling)
{
    if (m_sampling == sampling) return;
    m_sampling = sampling;
    poseChanged();
}

bool KisSpriteLayer::posedAt(int time, Pose *pose) const
{
    if (m_mode == EditDrawing) return false;
    bool keyed = false;
    for (const QString &id : poseChannelIds()) {
        KisKeyframeChannel *ch = getKeyframeChannel(id);
        keyed = keyed || (ch && ch->keyframeCount() > 0);
    }
    if (!keyed) return false;
    *pose = poseAt(time);
    return !pose->isIdentity();
}

bool KisSpriteLayer::isPosed() const
{
    KisPaintDeviceSP dev = paintDevice();
    Pose pose;
    return dev && posedAt(dev->defaultBounds()->currentTime(), &pose);
}

bool KisSpriteLayer::supportsNonIndirectPainting() const
{
    return !isPosed();
}

void KisSpriteLayer::mergeToLayerThreaded(KisNodeSP layer, KUndo2Command *parentCommand,
                                          const KUndo2MagicString &transactionText, int timedID,
                                          QVector<KisRunnableStrokeJobData *> *jobs)
{
    // the transform the stroke was painted under: the pivot is the drawing's
    // bounds now, before the merge jobs grow them
    KisPaintDeviceSP dev = paintDevice();
    Pose pose;
    m_mergePosed = dev && posedAt(dev->defaultBounds()->currentTime(), &pose);
    if (m_mergePosed) m_mergeFwd = poseTransform(gridPose(pose), pivotFor(dev->exactBounds()));
    KisPaintLayer::mergeToLayerThreaded(layer, parentCommand, transactionText, timedID, jobs);
}

void KisSpriteLayer::writeMergeData(KisPainter *painter, KisPaintDeviceSP src, const QRect &rc)
{
    if (!m_mergePosed) {
        KisPaintLayer::writeMergeData(painter, src, rc);
        return;
    }
    bool invertible = false;
    const QTransform inv = m_mergeFwd.inverted(&invertible);
    if (!invertible) return;

    // the selection is in canvas space, like the stroke: apply it before mapping
    KisPaintDeviceSP stroke = src;
    if (KisSelectionSP selection = painter->selection()) {
        stroke = new KisPaintDevice(src->colorSpace());
        KisPainter masked(stroke, selection);
        masked.setCompositeOpId(COMPOSITE_COPY);
        masked.bitBlt(rc.topLeft(), src, rc);
        masked.end();
        painter->setSelection(nullptr);
    }

    const int ps = int(src->pixelSize());
    QVector<quint8> in(size_t(rc.width()) * rc.height() * ps);
    stroke->readBytes(in.data(), rc);
    const QRect out = inv.mapRect(QRectF(rc)).toAlignedRect();
    QVector<quint8> mapped(size_t(out.width()) * out.height() * ps);
    const quint8 *blank = src->defaultPixel().data();
    for (int i = 0; i < out.width() * out.height(); ++i) std::memcpy(mapped.data() + size_t(i) * ps, blank, size_t(ps));
    // each drawing pixel takes the stroke pixel the pose puts its centre on:
    // every canvas pixel lands in exactly one rc, so the merge jobs never overlap
    for (int y = 0; y < out.height(); ++y) {
        for (int x = 0; x < out.width(); ++x) {
            const QPointF c = m_mergeFwd.map(QPointF(out.x() + x + 0.5, out.y() + y + 0.5));
            const int sx = int(std::floor(c.x())) - rc.x(), sy = int(std::floor(c.y())) - rc.y();
            if (sx < 0 || sy < 0 || sx >= rc.width() || sy >= rc.height()) continue;
            std::memcpy(mapped.data() + (size_t(y) * out.width() + x) * ps,
                        in.constData() + (size_t(sy) * rc.width() + sx) * ps, size_t(ps));
        }
    }
    KisPaintDeviceSP back = new KisPaintDevice(src->colorSpace());
    back->writeBytes(mapped.constData(), out);
    painter->bitBlt(out.topLeft(), back, out);
}

QRect KisSpriteLayer::amortizedProjectionRectForCleanupInChangePass() const
{
    KisPaintDeviceSP dev = KisPaintLayer::original();
    Pose pose;
    if (!dev || hasEffectMasks() || !posedAt(dev->defaultBounds()->currentTime(), &pose)) {
        return KisPaintLayer::amortizedProjectionRectForCleanupInChangePass();
    }
    const QRect bounds = dev->exactBoundsAmortized();
    return bounds.isEmpty() ? bounds
                            : poseTransform(gridPose(pose), pivotFor(bounds)).mapRect(QRectF(bounds)).toAlignedRect();
}

KisPaintDeviceSP KisSpriteLayer::original() const
{
    KisPaintDeviceSP dev = KisPaintLayer::original();
    if (m_mode == EditDrawing || !dev) return dev;
    bool keyed = false;
    for (const QString &id : poseChannelIds()) {
        KisKeyframeChannel *ch = getKeyframeChannel(id);
        keyed = keyed || (ch && ch->keyframeCount() > 0);
    }
    if (!keyed) return dev;

    const int time = dev->defaultBounds()->currentTime();
    PosedKey key;
    key.time = time;
    key.frameId = dev->framesInterface() ? dev->framesInterface()->currentFrameId() : -1;
    key.seq = dev->sequenceNumber();
    key.revision = m_poseRevision.loadAcquire();
    key.sampling = int(m_sampling);

    QMutexLocker l(&m_posedMutex);
    if (!(key == m_posedKey)) {
        const Pose pose = poseAt(time);
        m_posed = pose.isIdentity() ? KisPaintDeviceSP() : renderPosed(dev, pose);
        m_posedKey = key;
    }
    return m_posed ? m_posed : dev;
}

KisSpriteLayer::Pose KisSpriteLayer::gridPose(const Pose &pose, bool *quarter) const
{
    Pose p = pose;
    const bool q = std::fmod(qAbs(p.rotation), 90.0) < 1e-9 && qAbs(qAbs(p.scaleX) - 100) < 1e-9
                   && qAbs(qAbs(p.scaleY) - 100) < 1e-9;
    if (q && m_sampling == Crisp) {
        p.x = qRound(p.x);
        p.y = qRound(p.y);
    }
    if (quarter) *quarter = q;
    return p;
}

KisPaintDeviceSP KisSpriteLayer::renderPosed(KisPaintDeviceSP src, const Pose &pose) const
{
    const KoColorSpace *cs = src->colorSpace();
    KisPaintDeviceSP dst = new KisPaintDevice(cs);
    dst->setDefaultBounds(src->defaultBounds());
    const QRect bounds = src->exactBounds();
    if (bounds.isEmpty()) return dst;

    // forward map in pixel-corner coordinates: p' = R S (p - c) + c + t,
    // pivot c on the grid so moves, flips and quarter turns stay exact
    bool quarter = false;
    const Pose p = gridPose(pose, &quarter);
    const bool wholeMove = p.x == std::round(p.x) && p.y == std::round(p.y);

    // a plain move: the drawing's own tiles, shifted
    if (quarter && wholeMove && std::fmod(qAbs(p.rotation), 360.0) < 1e-9 && p.scaleX > 0 && p.scaleY > 0) {
        KisPaintDeviceSP moved = new KisPaintDevice(*src);
        moved->moveTo(src->x() + int(p.x), src->y() + int(p.y));
        return moved;
    }

    const QTransform fwd = poseTransform(p, pivotFor(bounds));
    bool invertible = false;
    const QTransform inv = fwd.inverted(&invertible);
    if (!invertible) return dst;
    const QRect out = fwd.mapRect(QRectF(bounds)).toAlignedRect();
    const int ps = int(src->colorSpace()->pixelSize());

    // flips / quarter turns on the grid: every output pixel is one input pixel
    if (quarter && wholeMove) {
        QVector<quint8> srcBytes(bounds.width() * bounds.height() * ps);
        src->readBytes(srcBytes.data(), bounds);
        QVector<quint8> outBytes(out.width() * out.height() * ps, 0);
        for (int y = 0; y < out.height(); ++y) {
            for (int x = 0; x < out.width(); ++x) {
                const QPointF s = inv.map(QPointF(out.x() + x + 0.5, out.y() + y + 0.5));
                const int sx = int(std::floor(s.x())) - bounds.x(), sy = int(std::floor(s.y())) - bounds.y();
                if (sx < 0 || sy < 0 || sx >= bounds.width() || sy >= bounds.height()) continue;
                std::memcpy(outBytes.data() + (size_t(y) * out.width() + x) * ps,
                            srcBytes.constData() + (size_t(sy) * bounds.width() + sx) * ps, size_t(ps));
            }
        }
        dst->writeBytes(outBytes.constData(), out);
        return dst;
    }

    KisCelSampler::Params params;
    params.kind = m_sampling == Crisp ? KisCelSampler::Cel : KisCelSampler::Bilinear;
    params.antialias = false;
    KisCelSampler sampler(cs, params);
    const QRect srcRect = bounds.adjusted(-sampler.margin(), -sampler.margin(), sampler.margin(), sampler.margin());
    QVector<quint8> srcBytes(srcRect.width() * srcRect.height() * ps);
    src->readBytes(srcBytes.data(), srcRect);
    sampler.setSource(srcBytes.constData(), srcRect);

    // d(source)/d(dest) for the sampler (constant for an affine map)
    const qreal j[4] = {inv.m11(), inv.m21(), inv.m12(), inv.m22()};
    QVector<quint8> outBytes(out.width() * out.height() * ps, 0);
    // rows split across the cores (the sampler only reads its source)
    const int threads = qBound(1, int(std::thread::hardware_concurrency()), qMax(1, out.height() / 16));
    auto rows = [&](int from, int to) {
        for (int y = from; y < to; ++y) {
            for (int x = 0; x < out.width(); ++x) {
                const QPointF s = inv.map(QPointF(out.x() + x + 0.5, out.y() + y + 0.5)) - QPointF(0.5, 0.5);
                sampler.sample(s, j, outBytes.data() + (size_t(y) * out.width() + x) * ps);
            }
        }
    };
    std::vector<std::thread> pool;
    const int step = (out.height() + threads - 1) / threads;
    for (int k = 1; k < threads; ++k) pool.emplace_back(rows, k * step, qMin(out.height(), (k + 1) * step));
    rows(0, qMin(out.height(), step));
    for (std::thread &t : pool) t.join();
    dst->writeBytes(outBytes.constData(), out);
    return dst;
}

qint32 KisSpriteLayer::x() const
{
    const int px = paintDevice()->x();
    if (m_mode == EditDrawing || !graphListener()) return px;
    return px + qRound(poseAt(paintDevice()->defaultBounds()->currentTime()).x);
}

qint32 KisSpriteLayer::y() const
{
    const int py = paintDevice()->y();
    if (m_mode == EditDrawing || !graphListener()) return py;
    return py + qRound(poseAt(paintDevice()->defaultBounds()->currentTime()).y);
}

void KisSpriteLayer::setX(qint32 x)
{
    // Animate mode: the Move tool keys the position, the drawing stays put;
    // not in an image yet (the .kra loader placing the layer): the drawing's own offset
    if (m_mode == EditDrawing || !graphListener()) { paintDevice()->setX(x); return; }
    setPoseValue(KisKeyframeChannel::PositionX.id(), paintDevice()->defaultBounds()->currentTime(),
                 x - paintDevice()->x(), nullptr);
}

void KisSpriteLayer::setY(qint32 y)
{
    // not in an image yet (the .kra loader placing the layer): the drawing's own offset
    if (m_mode == EditDrawing || !graphListener()) { paintDevice()->setY(y); return; }
    setPoseValue(KisKeyframeChannel::PositionY.id(), paintDevice()->defaultBounds()->currentTime(),
                 y - paintDevice()->y(), nullptr);
}

// ---- skins --------------------------------------------------------------

void KisSpriteLayer::switchDrawingSet(KisNodeSP newSet)
{
    resolvePending();
    KisImageSP img = image().toStrongRef();
    const QList<int> oldDrawings = drawings();
    const QString oldUuid = m_setUuid;
    setDrawingSet(newSet);
    const QList<int> newDrawings = drawings();
    QHash<QString, int> byName;
    for (int d : newDrawings) {
        const QString n = drawingName(img, m_setUuid, d);
        if (!n.isEmpty()) byName.insert(n, d);
    }
    for (auto it = m_frameDrawing.begin(); it != m_frameDrawing.end(); ++it) {
        const int d = it.value();
        if (d < 0) continue;
        const QString n = drawingName(img, oldUuid, d);
        if (!n.isEmpty() && byName.contains(n)) {
            it.value() = byName.value(n);
        } else {
            const int at = oldDrawings.indexOf(d);
            it.value() = (at >= 0 && at < newDrawings.size()) ? newDrawings[at] : NoDrawing;
        }
    }
    resyncAll();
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

    if (pushBackEdit()) return;      // edited here: the set now follows this layer

    // edits land on the set's current frame; its sequence number says
    // whether that drawing changed since it was last copied
    KisPaintDeviceSP setDev = set->paintDevice();
    const int setFrame = setDev->framesInterface()->currentFrameId();
    const int seq = setDev->sequenceNumber();
    // first look at this frame: just remember it. Copying here would
    // overwrite an edit made on the sprite before anything was recorded.
    if (!m_seenSeq.contains(setFrame)) { m_seenSeq.insert(setFrame, seq); return; }
    if (m_seenSeq.value(setFrame) == seq) return;
    m_seenSeq.insert(setFrame, seq);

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
            m_ownSeq.remove(kf->frameID());
            changedTimes += ch->timesForFrameID(kf->frameID()).values();
        }
    }
    if (changedTimes.isEmpty()) return;
    m_ownSeq.insert(paintDevice()->framesInterface()->currentFrameId(), paintDevice()->sequenceNumber());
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
    element.setAttribute(ATTR_MODE, m_mode == EditDrawing ? "edit" : "animate");
    element.setAttribute(ATTR_SAMPLING, m_sampling == Smooth ? "smooth" : "crisp");
    if (m_hasPivot) element.setAttribute(ATTR_PIVOT, QString("%1,%2").arg(int(m_pivot.x())).arg(int(m_pivot.y())));
    // x()/y() include the pose in Animate mode; the file keeps the drawing's own offset
    element.setAttribute("x", paintDevice()->x());
    element.setAttribute("y", paintDevice()->y());
}

bool KisSpriteLayer::isSpriteElement(const QDomElement &element)
{
    return element.hasAttribute(ATTR_SET);
}

void KisSpriteLayer::loadSpriteAttributes(const QDomElement &element)
{
    m_setUuid = element.attribute(ATTR_SET);
    m_mode = element.attribute(ATTR_MODE) == "edit" ? EditDrawing : Animate;
    m_sampling = element.attribute(ATTR_SAMPLING) == "smooth" ? Smooth : Crisp;
    const QStringList pivot = element.attribute(ATTR_PIVOT).split(',');
    m_hasPivot = pivot.size() == 2;
    if (m_hasPivot) m_pivot = QPointF(pivot[0].toInt(), pivot[1].toInt());
    m_set = KisNodeWSP();
    m_pending.clear();
    for (const QString &pair : element.attribute(ATTR_DRAWINGS).split(',', Qt::SkipEmptyParts)) {
        const QStringList tv = pair.split(':');
        if (tv.size() == 2) m_pending.insert(tv[0].toInt(), tv[1].toInt());
    }
}
