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
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QUuid>
#include <algorithm>
#include <QtMath>
#include <climits>
#include <cstring>
#include <thread>

#include <kis_icon_utils.h>

#include "KisCelSampler.h"
#include "KisGpuMergeHook.h"
#include "KisRunnableStrokeJobUtils.h"
#include "kis_annotation.h"
#include "kis_default_bounds_node_wrapper.h"
#include "kis_group_layer.h"
#include "kis_image.h"
#include "kis_image_animation_interface.h"
#include "kis_image_config.h"
#include "kis_layer_utils.h"
#include "kis_onion_skin_compositor.h"
#include "kis_paint_device.h"
#include "kis_paint_device_frames_interface.h"
#include "kis_perspectivetransform_worker.h"
#include "kis_raster_keyframe_channel.h"
#include "kis_scalar_keyframe_channel.h"
#include "kis_time_span.h"
#include "kis_transaction.h"
#include "kundo2command.h"

namespace {
const char *ATTR_SET = "sprite-set";
const char *ATTR_DRAWINGS = "sprite-drawings";
const char *NAMES_ANNOTATION = "krita-cuda/drawing-names";
const char *HOOKS_ANNOTATION = "krita-cuda/drawing-hooks";
const char *ATTR_MODE = "sprite-mode";
const char *ATTR_SAMPLING = "sprite-sampling";
const char *ATTR_PIVOT = "sprite-pivot";
const char *ATTR_PARENT = "sprite-parent";
const char *ATTR_PARENT_HOOK = "sprite-parent-hook";

constexpr int kMaxSymbolDepth = 8;
constexpr int kMaxPegDepth = 16;

// KisWeakSharedPtr::toStrongRef() increments _ref even when _ref == 0 (during
// KisImage::clone() construction or ~KisImage() teardown, before ~KisShared()
// clears the weak-ref odd bit). Calling toStrongRef() on a dying KisImage
// resurrects it 0->1 and re-enters ~KisImage() on deref -> infinite recursion!
template <typename T>
KisSharedPtr<T> safeStrongRef(KisWeakSharedPtr<T> w)
{
    if (!w.isValid() || w->refCount() <= 0) return KisSharedPtr<T>();
    return w.toStrongRef();
}

qreal poseDefault(const QString &id)
{
    return (id == KisKeyframeChannel::ScaleX.id() || id == KisKeyframeChannel::ScaleY.id()) ? 100.0 : 0.0;
}

QJsonObject readAnnotationJson(KisImageSP image, const char *key)
{
    KisAnnotationSP a = image ? image->annotation(key) : KisAnnotationSP();
    return a ? QJsonDocument::fromJson(a->annotation()).object() : QJsonObject();
}

void writeAnnotationJson(KisImageSP image, const char *key, const QString &desc, const QJsonObject &obj)
{
    if (!image) return;
    image->addAnnotation(KisAnnotationSP(new KisAnnotation(key, desc, QJsonDocument(obj).toJson(QJsonDocument::Compact))));
    image->setModifiedWithoutUndo();
}

KisRasterKeyframeChannel *rasterChannel(const KisNode *node)
{
    return node ? dynamic_cast<KisRasterKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Raster.id()))
                : nullptr;
}

KisRasterKeyframeChannel *rasterChannel(const KisNodeSP &node)
{
    return rasterChannel(node.data());
}

quint64 mixHash(quint64 h, quint64 v)
{
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

quint64 hashDouble(qreal v)
{
    qint64 scaled = qRound64(v * 1000.0);
    return quint64(scaled);
}

quint8 layerOpacityAt(const KisNode *node, int time)
{
    if (!node) return OPACITY_OPAQUE_U8;
    if (auto *opCh = dynamic_cast<KisScalarKeyframeChannel *>(node->getKeyframeChannel(KisKeyframeChannel::Opacity.id()))) {
        if (opCh->keyframeCount() > 0) {
            return quint8(qBound(0, qRound(opCh->valueAt(time) * 255.0 / 100.0), 255));
        }
    }
    return node->opacity();
}

void collectGroupDrawingTimes(const KisNode *node, QSet<int> &out, int depth)
{
    if (!node || depth >= kMaxSymbolDepth) return;
    for (KisNodeSP child = node->firstChild(); child; child = child->nextSibling()) {
        if (auto *ch = rasterChannel(child)) {
            const QSet<int> times = ch->allKeyframeTimes();
            for (int t : times) out.insert(t);
        }
        if (qobject_cast<KisGroupLayer *>(child.data())) {
            collectGroupDrawingTimes(child.data(), out, depth + 1);
        }
    }
}

void collectGroupBoundsAtTime(const KisNode *node, int childTime, QRect &out, int depth)
{
    if (!node || depth >= kMaxSymbolDepth) return;
    for (KisNodeSP child = node->firstChild(); child; child = child->nextSibling()) {
        if (!child->visible()) continue;
        if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(child.data())) {
            out |= sp->amortizedProjectionBoundsAtTime(childTime, depth + 1);
        } else if (KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(child.data())) {
            if (KisPaintDeviceSP dev = pl->paintDevice()) {
                if (auto *ch = rasterChannel(child)) {
                    if (KisRasterKeyframeSP kf = ch->activeKeyframeAt<KisRasterKeyframe>(childTime)) {
                        out |= dev->framesInterface()->frameBounds(kf->frameID());
                    }
                } else {
                    out |= dev->exactBoundsAmortized();
                }
            }
        } else if (qobject_cast<KisGroupLayer *>(child.data())) {
            collectGroupBoundsAtTime(child.data(), childTime, out, depth + 1);
        }
    }
}

} // namespace

KisSpriteLayer::KisSpriteLayer(KisImageWSP image, const QString &name, quint8 opacity, const KoColorSpace *cs)
    : KisPaintLayer(image, name, opacity, cs)
{
    getKeyframeChannel(KisKeyframeChannel::Raster.id(), true);
    if (image) setImage(image);
    connect(this, &QObject::objectNameChanged, this, [this](const QString &newName) {
        if (newName.isEmpty() || m_setUuid.isEmpty()) return;
        KisImageSP img = safeStrongRef(this->image());
        if (!img) return;
        KisNodeSP set = drawingSet();
        if (!set || set->name() == newName) return;
        int refs = 0;
        KisLayerUtils::recursiveApplyNodes(img->root(), [&](KisNodeSP n) {
            if (auto *sp = qobject_cast<KisSpriteLayer *>(n.data())) {
                if (sp->drawingSetUuid() == m_setUuid) ++refs;
            }
        });
        if (refs <= 1) {
            set->setName(newName);
        }
    });
}

KisSpriteLayer::KisSpriteLayer(const KisSpriteLayer &rhs)
    : KisPaintLayer(rhs)
    , m_setUuid(rhs.m_setUuid)
    , m_parentUuid(rhs.m_parentUuid)
    , m_parentHook(rhs.m_parentHook)
{
    // the copy's keyframes have new frame ids: carry the mapping over by time
    rhs.resolvePending();
    if (KisRasterKeyframeChannel *ch = rasterChannel(&rhs)) {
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
    return KisIconUtils::loadIcon(isSymbolGroup() ? "groupLayer" : "spriteLayer");
}

void KisSpriteLayer::setImage(KisImageWSP image)
{
    disconnect(m_imageConnection);
    disconnect(m_timeConnection);
    // Guard against re-entrant original() -> drawingSet() -> image().toStrongRef()
    // during BOTH KisImage teardown (!image) AND KisImage::clone() (copyFromImageImpl,
    // where the half-built clone has m_ref == 0 and root() may still be null).
    m_detaching = true;
    {
        QMutexLocker ml(&m_mapMutex);
        m_set = KisNodeWSP();
        m_parentPeg = KisNodeWSP();
    }
    if (!image) {
        {
            QMutexLocker l(&m_posedMutex);
            m_posed = nullptr;
            m_posedKey = {};
        }
        {
            QMutexLocker l(&m_onionMutex);
            m_onionProj = nullptr;
            m_onionKey = {};
        }
    }
    KisPaintLayer::setImage(image);
    if (image) {
        m_detaching = false;
        const KisImage *img = image;
        m_imageConnection = connect(img, &KisImage::sigImageModified, this, [this]() { slotImageModified(); },
                                    Qt::QueuedConnection);
    }
}

void KisSpriteLayer::setDrawingSet(KisNodeSP set)
{
    // Prevent self-reference or ancestor-group cycles (sprite inside its own symbol group)
    if (set) {
        if (set.data() == this) return;
        for (KisNodeSP p = parent(); p; p = p->parent()) {
            if (p.data() == set.data()) return;
        }
    }
    {
        QMutexLocker ml(&m_mapMutex);
        m_set = set;
        m_setUuid = set ? set->uuid().toString() : QString();
        m_frameToSetFrameId.clear();
    }
    {
        QMutexLocker bl(&m_boundsMutex);
        m_unposedBoundsCache.clear();
    }
    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(set.data())) {
        m_lastSetSeq = groupSequenceHash(grp);
    } else if (set && set->paintDevice()) {
        m_lastSetSeq = quint64(set->paintDevice()->sequenceNumber());
    } else {
        m_lastSetSeq = 0;
    }
    m_poseRevision.fetchAndAddOrdered(1);
}

KisNodeSP KisSpriteLayer::drawingSet() const
{
    if (m_detaching) return KisNodeSP();
    QMutexLocker ml(&m_mapMutex);
    if (KisNodeSP s = safeStrongRef(m_set)) {
        if ((s->graphListener() && (!image() || s->image() == image())) || !image()) return s;
    }
    KisImageSP img = safeStrongRef(image());
    if (!img || !img->root() || m_setUuid.isEmpty()) return KisNodeSP();
    KisNodeSP s = KisLayerUtils::findNodeByUuid(img->root(), QUuid(m_setUuid));
    m_set = s;
    return s;
}

KisNodeSP KisSpriteLayer::masterPaintLayer() const
{
    KisNodeSP set = drawingSet();
    if (!set) return KisNodeSP();
    if (qobject_cast<KisPaintLayer *>(set.data()) && !qobject_cast<KisSpriteLayer *>(set.data())) {
        return set;
    }
    KisNodeSP firstVisible;
    KisNodeSP firstAny;
    // Walk top-to-bottom (lastChild -> prevSibling)
    for (KisNodeSP c = set->lastChild(); c; c = c->prevSibling()) {
        if (!qobject_cast<KisPaintLayer *>(c.data()) || qobject_cast<KisSpriteLayer *>(c.data())) {
            continue;
        }
        if (!firstAny) firstAny = c;
        if (c->visible(false)) {
            if (c->name().compare(QLatin1String("Line"), Qt::CaseInsensitive) == 0) {
                return c;
            }
            if (!firstVisible) firstVisible = c;
        }
    }
    return firstVisible ? firstVisible : firstAny;
}

bool KisSpriteLayer::isSymbolGroup() const
{
    return qobject_cast<KisGroupLayer *>(drawingSet().data()) != nullptr;
}

void KisSpriteLayer::setParentPeg(KisNodeSP parent, int parentHookIndex)
{
    // Prevent self-parenting or cycles in the pegbar chain
    if (parent && parent.data() == this) return;
    if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(parent.data())) {
        KisNodeSP walk = sp;
        int guard = 0;
        while (walk && guard++ < kMaxPegDepth) {
            if (walk.data() == this) return;
            KisSpriteLayer *wsp = qobject_cast<KisSpriteLayer *>(walk.data());
            walk = wsp ? wsp->parentPeg() : KisNodeSP();
        }
    }
    {
        QMutexLocker ml(&m_mapMutex);
        m_parentPeg = parent;
        m_parentUuid = parent ? parent->uuid().toString() : QString();
        m_parentHook = parent ? qBound(0, parentHookIndex, MaxHookIndex) : 0;
    }
    poseChanged(-1);
}

KisNodeSP KisSpriteLayer::parentPeg() const
{
    if (m_detaching) return KisNodeSP();
    QMutexLocker ml(&m_mapMutex);
    if (KisNodeSP p = safeStrongRef(m_parentPeg)) {
        if ((p->graphListener() && (!image() || p->image() == image())) || !image()) return p;
    }
    KisImageSP img = safeStrongRef(image());
    if (!img || !img->root() || m_parentUuid.isEmpty()) return KisNodeSP();
    KisNodeSP p = KisLayerUtils::findNodeByUuid(img->root(), QUuid(m_parentUuid));
    m_parentPeg = p;
    return p;
}

QList<int> KisSpriteLayer::drawings() const
{
    KisNodeSP set = drawingSet();
    if (!set) return {};
    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(set.data())) {
        QSet<int> timeSet;
        collectGroupDrawingTimes(grp, timeSet, 0);
        if (timeSet.isEmpty()) timeSet.insert(0);
        QList<int> times = timeSet.values();
        std::sort(times.begin(), times.end());
        return times;
    }
    KisRasterKeyframeChannel *ch = rasterChannel(set);
    if (!ch) return {};
    QList<int> times = ch->allKeyframeTimes().values();
    std::sort(times.begin(), times.end());
    return times;
}

void KisSpriteLayer::resolvePending() const
{
    QMutexLocker ml(&m_mapMutex);
    if (m_pending.isEmpty()) return;
    KisRasterKeyframeChannel *ch = rasterChannel(this);
    KisNodeSP set = drawingSet();
    if (!ch || !set) return;

    const bool isGroup = qobject_cast<KisGroupLayer *>(set.data()) != nullptr;
    KisRasterKeyframeChannel *setCh = isGroup ? nullptr : rasterChannel(set);

    for (auto it = m_pending.begin(); it != m_pending.end();) {
        KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(it.key());
        if (kf) {
            if (it.value() == NoDrawing) {
                m_frameToSetFrameId.insert(kf->frameID(), NoDrawing);
                it = m_pending.erase(it);
            } else if (isGroup) {
                m_frameToSetFrameId.insert(kf->frameID(), it.value());
                it = m_pending.erase(it);
            } else if (setCh) {
                KisRasterKeyframeSP setKf = setCh->keyframeAt<KisRasterKeyframe>(it.value());
                if (setKf) {
                    m_frameToSetFrameId.insert(kf->frameID(), setKf->frameID());
                    it = m_pending.erase(it);
                } else {
                    ++it;
                }
            } else {
                ++it;
            }
        } else {
            ++it;
        }
    }
}

int KisSpriteLayer::drawingTimeOfSetFrame(int setFrameId) const
{
    if (setFrameId == NoDrawing) return NoDrawing;
    if (setFrameId < 0) return -1;
    if (isSymbolGroup()) return setFrameId; // Group symbols index directly by child frame time
    KisRasterKeyframeChannel *setCh = rasterChannel(drawingSet());
    if (!setCh) return -1;
    const QSet<int> times = setCh->timesForFrameID(setFrameId);
    if (times.isEmpty()) return -1;
    int earliest = INT_MAX;
    for (int t : times) earliest = qMin(earliest, t);
    return earliest;
}

int KisSpriteLayer::setFrameIdAt(int time) const
{
    QMutexLocker ml(&m_mapMutex);
    resolvePending();
    KisRasterKeyframeChannel *ch = rasterChannel(this);
    if (!ch) return -1;
    KisRasterKeyframeSP kf = ch->activeKeyframeAt<KisRasterKeyframe>(time);
    return kf ? m_frameToSetFrameId.value(kf->frameID(), -1) : -1;
}

int KisSpriteLayer::drawingAt(int time) const
{
    QMutexLocker ml(&m_mapMutex);
    const int setFrameId = setFrameIdAt(time);
    if (setFrameId == NoDrawing) return NoDrawing;
    if (setFrameId >= 0) return drawingTimeOfSetFrame(setFrameId);
    if (!m_pending.isEmpty()) {
        auto it = m_pending.upperBound(time);
        if (it != m_pending.begin()) {
            --it;
            return it.value();
        }
    }
    return -1;
}

quint64 KisSpriteLayer::groupSequenceHash(KisGroupLayer *group, int depth) const
{
    if (!group || depth >= kMaxSymbolDepth) return 0;
    quint64 h = 1469598103934665603ULL;
    for (KisNodeSP child = group->firstChild(); child; child = child->nextSibling()) {
        h = mixHash(h, child->visible() ? 1ULL : 0ULL);
        if (!child->visible()) continue;
        h = mixHash(h, quint64(child->opacity()));
        h = mixHash(h, qHash(child->compositeOpId()));
        if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(child.data())) {
            h = mixHash(h, quint64(sp->m_poseRevision.loadAcquire()));
            if (KisGroupLayer *subG = qobject_cast<KisGroupLayer *>(sp->drawingSet().data())) {
                h = mixHash(h, sp->groupSequenceHash(subG, depth + 1));
            } else if (sp->drawingSet() && sp->drawingSet()->paintDevice()) {
                h = mixHash(h, quint64(sp->drawingSet()->paintDevice()->sequenceNumber()));
            }
        } else if (KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(child.data())) {
            if (pl->paintDevice()) {
                h = mixHash(h, quint64(pl->paintDevice()->sequenceNumber()));
            }
        } else if (KisGroupLayer *sub = qobject_cast<KisGroupLayer *>(child.data())) {
            h = mixHash(h, groupSequenceHash(sub, depth + 1));
        }
    }
    return h;
}

KisPaintDeviceSP KisSpriteLayer::compositeGroupAtTime(KisGroupLayer *group, int childTime, int depth) const
{
    KisPaintDeviceSP out = new KisPaintDevice(paintDevice()->colorSpace());
    out->setDefaultBounds(paintDevice()->defaultBounds());
    if (!group || depth >= kMaxSymbolDepth) return out;

    KisPainter gc(out);
    for (KisNodeSP child = group->firstChild(); child; child = child->nextSibling()) {
        if (!child->visible()) continue;
        const quint8 op = layerOpacityAt(child.data(), childTime);
        if (op == OPACITY_TRANSPARENT_U8) continue;

        KisPaintDeviceSP childDev;
        if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(child.data())) {
            childDev = sp->resolveDeviceAtTime(childTime, depth + 1);
        } else if (KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(child.data())) {
            KisPaintDeviceSP dev = pl->paintDevice();
            if (!dev) continue;
            if (auto *ch = rasterChannel(child)) {
                if (KisRasterKeyframeSP kf = ch->activeKeyframeAt<KisRasterKeyframe>(childTime)) {
                    if (dev->framesInterface()->currentFrameId() == kf->frameID() &&
                        *dev->colorSpace() == *out->colorSpace()) {
                        childDev = dev;
                    } else {
                        childDev = new KisPaintDevice(dev->colorSpace());
                        dev->framesInterface()->writeFrameToDevice(kf->frameID(), childDev);
                    }
                }
            } else {
                childDev = dev;
            }
        } else if (KisGroupLayer *sub = qobject_cast<KisGroupLayer *>(child.data())) {
            childDev = compositeGroupAtTime(sub, childTime, depth + 1);
        }

        if (!childDev) continue;
        const QRect bounds = childDev->exactBounds();
        if (bounds.isEmpty()) continue;

        if (!(*childDev->colorSpace() == *out->colorSpace())) {
            KisPaintDeviceSP conv = new KisPaintDevice(*childDev);
            conv->convertTo(out->colorSpace());
            childDev = conv;
        }
        gc.setCompositeOpId(child->compositeOpId());
        gc.setOpacityU8(op);
        gc.bitBlt(bounds.topLeft(), childDev, bounds);
    }
    gc.end();
    return out;
}

KisPaintDeviceSP KisSpriteLayer::drawingPixelsBySetFrameId(int setFrameId) const
{
    if (setFrameId < 0) return KisPaintDeviceSP();
    KisNodeSP set = drawingSet();
    if (!set) return KisPaintDeviceSP();
    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(set.data())) {
        return compositeGroupAtTime(grp, setFrameId, 0);
    }
    if (!set->paintDevice()) return KisPaintDeviceSP();
    KisPaintDeviceSP setDev = set->paintDevice();
    KisPaintDeviceSP tmp = new KisPaintDevice(setDev->colorSpace());
    tmp->setDefaultBounds(paintDevice()->defaultBounds());
    setDev->framesInterface()->writeFrameToDevice(setFrameId, tmp);
    if (!(*tmp->colorSpace() == *paintDevice()->colorSpace())) tmp->convertTo(paintDevice()->colorSpace());
    return tmp;
}

KisPaintDeviceSP KisSpriteLayer::drawingPixels(int drawing, int depth) const
{
    if (depth >= kMaxSymbolDepth) return KisPaintDeviceSP();
    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(drawingSet().data())) {
        return compositeGroupAtTime(grp, drawing, depth);
    }
    const int setFrameId = setFrameIdOf(drawing);
    return drawingPixelsBySetFrameId(setFrameId);
}

void KisSpriteLayer::showDrawing(int time, int drawing, KUndo2Command *parent)
{
    QMutexLocker ml(&m_mapMutex);
    resolvePending();
    KisRasterKeyframeChannel *ch = dynamic_cast<KisRasterKeyframeChannel *>(
        getKeyframeChannel(KisKeyframeChannel::Raster.id(), true));
    const bool isGroup = isSymbolGroup();
    const int targetId = (drawing == NoDrawing) ? NoDrawing
                                                : (isGroup ? drawing : setFrameIdOf(drawing));
    if (!ch || (targetId < 0 && drawing != NoDrawing)) return;

    // A keyframe already showing this drawing: clone it (zero-copy exposure stub)
    int cloneFrom = INT_MIN;
    for (int t : ch->allKeyframeTimes()) {
        if (t == time) continue;
        KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(t);
        if (kf && m_frameToSetFrameId.value(kf->frameID(), -1) == targetId) { cloneFrom = t; break; }
    }
    if (ch->keyframeAt(time)) ch->removeKeyframe(time, parent);
    if (cloneFrom != INT_MIN) {
        ch->cloneKeyframe(cloneFrom, time, parent);
    } else {
        ch->addKeyframe(time, parent);
        KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(time);
        if (!kf) return;
        m_frameToSetFrameId.insert(kf->frameID(), targetId);
    }
    m_poseRevision.fetchAndAddOrdered(1);
    setDirty();
    invalidateTimes({time});
    notifyDependentSprites(time);
}

QImage KisSpriteLayer::drawingThumbnail(int drawing, int size) const
{
    KisPaintDeviceSP px = drawingPixels(drawing);
    if (!px || px->exactBounds().isEmpty()) return QImage();
    const QRect bounds = px->exactBounds();
    const qreal k = qMin<qreal>(1.0, qreal(size) / qMax(bounds.width(), bounds.height()));
    QImage thumb = px->createThumbnailUncached(qMax(1, qRound(bounds.width() * k)), qMax(1, qRound(bounds.height() * k)),
                                       bounds, 4.0);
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
    return readAnnotationJson(image, NAMES_ANNOTATION).value(setUuid).toObject().value(QString::number(drawing)).toString();
}

void KisSpriteLayer::setDrawingName(KisImageSP image, const QString &setUuid, int drawing, const QString &name)
{
    if (!image || setUuid.isEmpty()) return;
    QJsonObject all = readAnnotationJson(image, NAMES_ANNOTATION);
    QJsonObject names = all.value(setUuid).toObject();
    if (name.isEmpty()) names.remove(QString::number(drawing));
    else names.insert(QString::number(drawing), name);
    all.insert(setUuid, names);
    writeAnnotationJson(image, NAMES_ANNOTATION, QStringLiteral("Sprite drawing names"), all);
}

// ---- Per-drawing attachment hooks (Phase 3B, OpenToonz HookSet H1..H8) --

QPointF KisSpriteLayer::drawingHook(KisImageSP image, const QString &setUuid, int drawing, int hookIndex, bool *found)
{
    if (found) *found = false;
    if (!image || setUuid.isEmpty() || hookIndex < 1 || hookIndex > MaxHookIndex) return QPointF();
    const QJsonObject setObj = readAnnotationJson(image, HOOKS_ANNOTATION).value(setUuid).toObject();
    const QJsonObject drawObj = setObj.value(QString::number(drawing)).toObject();
    const QJsonArray pt = drawObj.value(QString::number(hookIndex)).toArray();
    if (pt.size() != 2) return QPointF();
    if (found) *found = true;
    return QPointF(pt[0].toDouble(), pt[1].toDouble());
}

void KisSpriteLayer::setDrawingHook(KisImageSP image, const QString &setUuid, int drawing, int hookIndex, const QPointF &pos)
{
    if (!image || setUuid.isEmpty() || hookIndex < 1 || hookIndex > MaxHookIndex) return;
    QJsonObject all = readAnnotationJson(image, HOOKS_ANNOTATION);
    QJsonObject setObj = all.value(setUuid).toObject();
    QJsonObject drawObj = setObj.value(QString::number(drawing)).toObject();
    QJsonArray pt;
    pt.append(pos.x());
    pt.append(pos.y());
    drawObj.insert(QString::number(hookIndex), pt);
    setObj.insert(QString::number(drawing), drawObj);
    all.insert(setUuid, setObj);
    writeAnnotationJson(image, HOOKS_ANNOTATION, QStringLiteral("Sprite drawing hooks"), all);

    // Notify any sprites hooked to this set or layer
    KisLayerUtils::recursiveApplyNodes(image->root(), [setUuid](KisNodeSP node) {
        if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(node.data())) {
            if (sp->parentHookIndex() >= 1) {
                KisNodeSP p = sp->parentPeg();
                if (p && (p->uuid().toString() == setUuid ||
                          (qobject_cast<KisSpriteLayer *>(p.data()) &&
                           qobject_cast<KisSpriteLayer *>(p.data())->drawingSetUuid() == setUuid))) {
                    sp->poseChanged(-1);
                }
            }
        }
    });
}

void KisSpriteLayer::clearDrawingHook(KisImageSP image, const QString &setUuid, int drawing, int hookIndex)
{
    if (!image || setUuid.isEmpty() || hookIndex < 1 || hookIndex > MaxHookIndex) return;
    QJsonObject all = readAnnotationJson(image, HOOKS_ANNOTATION);
    QJsonObject setObj = all.value(setUuid).toObject();
    QJsonObject drawObj = setObj.value(QString::number(drawing)).toObject();
    drawObj.remove(QString::number(hookIndex));
    if (drawObj.isEmpty()) setObj.remove(QString::number(drawing));
    else setObj.insert(QString::number(drawing), drawObj);
    if (setObj.isEmpty()) all.remove(setUuid);
    else all.insert(setUuid, setObj);
    writeAnnotationJson(image, HOOKS_ANNOTATION, QStringLiteral("Sprite drawing hooks"), all);
}

QMap<int, QPointF> KisSpriteLayer::drawingHooks(KisImageSP image, const QString &setUuid, int drawing)
{
    QMap<int, QPointF> out;
    if (!image || setUuid.isEmpty()) return out;
    const QJsonObject drawObj = readAnnotationJson(image, HOOKS_ANNOTATION)
                                    .value(setUuid).toObject()
                                    .value(QString::number(drawing)).toObject();
    for (auto it = drawObj.begin(); it != drawObj.end(); ++it) {
        const QJsonArray pt = it.value().toArray();
        if (pt.size() == 2) {
            out.insert(it.key().toInt(), QPointF(pt[0].toDouble(), pt[1].toDouble()));
        }
    }
    return out;
}

int KisSpriteLayer::setFrameIdOf(int drawing) const
{
    if (isSymbolGroup()) return drawing;
    KisRasterKeyframeChannel *ch = rasterChannel(drawingSet());
    KisRasterKeyframeSP kf = ch ? ch->keyframeAt<KisRasterKeyframe>(drawing) : KisRasterKeyframeSP();
    return kf ? kf->frameID() : -1;
}

void KisSpriteLayer::refreshDrawing(int drawing)
{
    const int targetId = isSymbolGroup() ? drawing : setFrameIdOf(drawing);
    if (targetId >= 0) {
        invalidateSetFrame(targetId);
    }
}

void KisSpriteLayer::invalidateSetFrame(int setFrameId)
{
    QList<int> changedTimes;
    {
        QMutexLocker ml(&m_mapMutex);
        resolvePending();
        KisRasterKeyframeChannel *ch = rasterChannel(this);
        if (!ch) return;
        QSet<int> done;
        for (int t : ch->allKeyframeTimes()) {
            KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(t);
            if (!kf || done.contains(kf->frameID()) || m_frameToSetFrameId.value(kf->frameID(), -1) != setFrameId) continue;
            done.insert(kf->frameID());
            changedTimes += ch->timesForFrameID(kf->frameID()).values();
        }
    }
    if (changedTimes.isEmpty()) return;
    m_poseRevision.fetchAndAddOrdered(1);
    setDirty();
    invalidateTimes(changedTimes);
    notifyDependentSprites(-1);
}

void KisSpriteLayer::notifyDependentSprites(int time, int depth)
{
    if (depth >= kMaxPegDepth) return;
    KisImageSP img = safeStrongRef(image());
    if (!img) return;
    const QString myUuid = uuid().toString();
    KisLayerUtils::recursiveApplyNodes(img->root(), [this, myUuid, time, depth](KisNodeSP node) {
        KisSpriteLayer *child = qobject_cast<KisSpriteLayer *>(node.data());
        if (child && child != this && child->parentPegUuid() == myUuid) {
            child->poseChanged(time, depth + 1);
        }
    });
}

// ---- pose & pegbar hierarchy --------------------------------------------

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
    auto bump = [this](const KisKeyframeChannel *, int time) {
        m_poseRevision.fetchAndAddOrdered(1);
        if (m_poseBatchDepth.loadAcquire() > 0) return;
        if (!m_poseUpdatePending.testAndSetOrdered(0, 1)) return;
        QMetaObject::invokeMethod(this, [this, time]() {
            m_poseUpdatePending.storeRelease(0);
            poseChanged(time);
        }, Qt::QueuedConnection);
    };
    connect(channel, &KisKeyframeChannel::sigAddedKeyframe, this, bump, Qt::DirectConnection);
    connect(channel, &KisKeyframeChannel::sigKeyframeHasBeenRemoved, this, bump, Qt::DirectConnection);
    connect(channel, &KisKeyframeChannel::sigKeyframeChanged, this, bump, Qt::DirectConnection);
}

void KisSpriteLayer::beginPoseBatch()
{
    m_poseBatchDepth.fetchAndAddOrdered(1);
}

void KisSpriteLayer::endPoseBatch(int time)
{
    const int prev = m_poseBatchDepth.fetchAndAddOrdered(-1);
    if (prev == 1) {
        m_poseRevision.fetchAndAddOrdered(1);
        if (m_poseUpdatePending.testAndSetOrdered(0, 1)) {
            QMetaObject::invokeMethod(this, [this, time]() {
                m_poseUpdatePending.storeRelease(0);
                poseChanged(time);
            }, Qt::QueuedConnection);
        }
    }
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
    const QRect b = unposedDrawingBounds(paintDevice()->defaultBounds()->currentTime());
    return pivotFor(b.isEmpty() ? paintDevice()->exactBounds() : b);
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
            layer->poseChanged(-1);
        }
    };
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
    Pose p;
    const qreal sx = std::hypot(t.m11(), t.m12());
    if (sx < 1e-9) return p;
    p.rotation = qRadiansToDegrees(std::atan2(t.m12(), t.m11()));
    const qreal det = t.m11() * t.m22() - t.m12() * t.m21();
    p.scaleX = sx * 100.0;
    p.scaleY = det / sx * 100.0;
    if (qAbs(qAbs(p.rotation) - 180.0) < 1e-6 && p.scaleY < 0) {
        p.rotation = 0;
        p.scaleX = -p.scaleX;
        p.scaleY = -p.scaleY;
    }
    auto snap = [](qreal v, qreal step) { const qreal r = qRound(v / step) * step; return qAbs(v - r) < 1e-6 ? r : v; };
    p.rotation = snap(p.rotation, 1.0);
    p.scaleX = snap(p.scaleX, 1.0);
    p.scaleY = snap(p.scaleY, 1.0);
    const QPointF moved = t.map(c) - c;
    p.x = snap(moved.x(), 1.0);
    p.y = snap(moved.y(), 1.0);
    return p;
}

void KisSpriteLayer::poseChanged(int time, int depth)
{
    if (depth >= kMaxPegDepth) return;
    m_poseRevision.fetchAndAddOrdered(1);
    KisImageSP img = safeStrongRef(image());
    if (!img) return;

    const int evalTime = (time >= 0) ? time : (paintDevice() ? paintDevice()->defaultBounds()->currentTime() : 0);
    QRect newBounds;
    const QRect unposed = unposedDrawingBounds(evalTime, depth);
    if (!unposed.isEmpty()) {
        Pose p;
        const QTransform xf = posedAt(evalTime, &p) ? poseTransform(p, pivotFor(unposed)) : QTransform();
        newBounds = xf.isIdentity()
            ? unposed
            : xf.mapRect(QRectF(unposed)).toAlignedRect().adjusted(-4, -4, 4, 4);
    }
    const QRect oldBounds = m_lastPosedBounds;
    m_lastPosedBounds = newBounds;
    QRect dirtyRect = (oldBounds | newBounds) & img->bounds();
    if (dirtyRect.isEmpty()) {
        dirtyRect = img->bounds();
    }

    setDirty(dirtyRect);
    if (time >= 0) {
        KisTimeSpan span;
        for (const QString &id : poseChannelIds()) {
            if (KisKeyframeChannel *ch = getKeyframeChannel(id)) {
                span |= ch->affectedFrames(time);
            }
        }
        if (span.isValid()) {
            img->animationInterface()->invalidateFrames(span, dirtyRect);
            notifyDependentSprites(time, depth + 1);
            return;
        }
    }
    img->animationInterface()->invalidateFrames(KisTimeSpan::infinite(0), dirtyRect);
    notifyDependentSprites(time, depth + 1);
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

bool KisSpriteLayer::hasAnyLocalPoseKey() const
{
    for (const QString &id : poseChannelIds()) {
        KisKeyframeChannel *ch = getKeyframeChannel(id);
        if (ch && ch->keyframeCount() > 0) return true;
    }
    return false;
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
        const QRect bounds = unposedDrawingBounds(time);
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
    beginPoseBatch();
    setPoseValue(KisKeyframeChannel::PositionX.id(), time, pose.x, parent);
    setPoseValue(KisKeyframeChannel::PositionY.id(), time, pose.y, parent);
    setPoseValue(KisKeyframeChannel::RotationZ.id(), time, pose.rotation, parent);
    setPoseValue(KisKeyframeChannel::ScaleX.id(), time, pose.scaleX, parent);
    setPoseValue(KisKeyframeChannel::ScaleY.id(), time, pose.scaleY, parent);
    endPoseBatch(time);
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
    poseChanged(-1);
    baseNodeChangedCallback();
}

void KisSpriteLayer::setSampling(Sampling sampling)
{
    if (m_sampling == sampling) return;
    m_sampling = sampling;
    poseChanged(-1);
}

QTransform KisSpriteLayer::worldTransformAt(int time, const QRect &localBounds, int depth) const
{
    if (m_mode == EditDrawing || depth >= kMaxPegDepth) return QTransform();

    const QPointF piv = pivotFor(localBounds);
    QTransform local;
    if (hasAnyLocalPoseKey()) {
        const Pose p = gridPose(poseAt(time));
        if (!p.isIdentity()) {
            local = poseTransform(p, piv);
        }
    }

    KisNodeSP parent = parentPeg();
    if (!parent) return local;

    KisImageSP img = safeStrongRef(image());
    QTransform hookSnap;
    QTransform parentWorld;

    if (KisSpriteLayer *parentSprite = qobject_cast<KisSpriteLayer *>(parent.data())) {
        const QRect pBounds = parentSprite->unposedDrawingBounds(time);
        parentWorld = parentSprite->worldTransformAt(time, pBounds, depth + 1);
        if (m_parentHook >= 1 && img) {
            const int pDrawing = parentSprite->drawingAt(time);
            bool found = false;
            const QPointF hookPt = drawingHook(img, parentSprite->drawingSetUuid(), pDrawing, m_parentHook, &found);
            if (found) {
                const QPointF delta = hookPt - piv;
                hookSnap.translate(delta.x(), delta.y());
            }
        }
    } else if (m_parentHook >= 1 && img) {
        // Parent is a regular hand-drawn KisPaintLayer with per-drawing hooks!
        int keyTime = 0;
        if (auto *pch = rasterChannel(parent)) {
            keyTime = pch->activeKeyframeTime(time);
        }
        bool found = false;
        const QPointF hookPt = drawingHook(img, parent->uuid().toString(), keyTime, m_parentHook, &found);
        if (found) {
            const QPointF delta = hookPt - piv;
            hookSnap.translate(delta.x(), delta.y());
        }
    }

    // Qt QTransform is row-vector: p * local * hookSnap * parentWorld
    // 1) local pose around child's pivot
    // 2) align child's pivot onto parent's hook (if any)
    // 3) apply parent pegbar's world transform
    return local * hookSnap * parentWorld;
}

quint64 KisSpriteLayer::parentTransformHash(int time, int depth) const
{
    if (m_parentUuid.isEmpty() || depth >= kMaxPegDepth) return 0;
    KisNodeSP parent = parentPeg();
    if (!parent) return 0;

    quint64 h = qHash(m_parentUuid);
    h = mixHash(h, quint64(m_parentHook));

    KisImageSP img = safeStrongRef(image());
    if (KisSpriteLayer *psp = qobject_cast<KisSpriteLayer *>(parent.data())) {
        const Pose pp = psp->poseAt(time);
        h = mixHash(h, hashDouble(pp.x));
        h = mixHash(h, hashDouble(pp.y));
        h = mixHash(h, hashDouble(pp.rotation));
        h = mixHash(h, hashDouble(pp.scaleX));
        h = mixHash(h, hashDouble(pp.scaleY));
        h = mixHash(h, quint64(psp->m_poseRevision.loadAcquire()));
        if (m_parentHook >= 1 && img) {
            bool found = false;
            const QPointF hp = drawingHook(img, psp->drawingSetUuid(), psp->drawingAt(time), m_parentHook, &found);
            h = mixHash(h, found ? 1ULL : 0ULL);
            h = mixHash(h, hashDouble(hp.x()));
            h = mixHash(h, hashDouble(hp.y()));
        }
        h = mixHash(h, psp->parentTransformHash(time, depth + 1));
    } else if (m_parentHook >= 1 && img) {
        int keyTime = 0;
        if (auto *pch = rasterChannel(parent)) keyTime = pch->activeKeyframeTime(time);
        bool found = false;
        const QPointF hp = drawingHook(img, parent->uuid().toString(), keyTime, m_parentHook, &found);
        h = mixHash(h, found ? 1ULL : 0ULL);
        h = mixHash(h, hashDouble(hp.x()));
        h = mixHash(h, hashDouble(hp.y()));
    }
    return h;
}

bool KisSpriteLayer::posedAt(int time, Pose *pose) const
{
    if (m_mode == EditDrawing) return false;
    const bool localKeyed = hasAnyLocalPoseKey();
    if (pose) *pose = localKeyed ? poseAt(time) : Pose();
    if (localKeyed && pose && !pose->isIdentity()) return true;
    if (!m_parentUuid.isEmpty()) {
        const QTransform w = worldTransformAt(time, unposedDrawingBounds(time));
        return !w.isIdentity();
    }
    return false;
}

bool KisSpriteLayer::isPosed() const
{
    KisPaintDeviceSP dev = paintDevice();
    Pose pose;
    return dev && posedAt(dev->defaultBounds()->currentTime(), &pose);
}

bool KisSpriteLayer::supportsNonIndirectPainting() const
{
    if (isSymbolGroup() && masterPaintLayer()) return true;
    if (isPosed()) return false;
    if (isSymbolGroup()) return false;
    KisPaintDeviceSP dev = paintDevice();
    if (!dev) return true;
    const int setFrameId = setFrameIdAt(dev->defaultBounds()->currentTime());
    return setFrameId < 0;
}

void KisSpriteLayer::mergeToLayerThreaded(KisNodeSP layer, KUndo2Command *parentCommand,
                                          const KUndo2MagicString &transactionText, int timedID,
                                          QVector<KisRunnableStrokeJobData *> *jobs)
{
    // Multi-layer symbol groups must be edited inside the group's child layers
    if (isSymbolGroup()) return;

    KisPaintDeviceSP dev = paintDevice();
    const int time = dev ? dev->defaultBounds()->currentTime() : 0;
    const QRect localBounds = unposedDrawingBounds(time);
    m_mergeFwd = worldTransformAt(time, localBounds);
    m_mergePosed = !m_mergeFwd.isIdentity();
    m_mergeSetFrameId = setFrameIdAt(time);

    KisNodeSP set = (m_mergeSetFrameId >= 0) ? drawingSet() : KisNodeSP();
    KisPaintDeviceSP setDev = set ? set->paintDevice() : KisPaintDeviceSP();

    // Zero-copy direct-to-drawing-set merge with atomic native Undo/Redo!
    if (set && setDev && setDev->framesInterface()) {
        const int setFrameId = m_mergeSetFrameId;
        const bool isActiveSetFrame = (setDev->framesInterface()->currentFrameId() == setFrameId);

        if (isActiveSetFrame && *setDev->colorSpace() == *dev->colorSpace()) {
            KisPaintLayer::mergeToLayerThreaded(set, parentCommand, transactionText, timedID, jobs);
        } else {
            KisPaintDeviceSP frameBuf = new KisPaintDevice(dev->colorSpace());
            frameBuf->setDefaultBounds(dev->defaultBounds());
            setDev->framesInterface()->writeFrameToDevice(setFrameId, frameBuf);
            if (!(*frameBuf->colorSpace() == *dev->colorSpace())) {
                frameBuf->convertTo(dev->colorSpace());
            }

            KisPaintDeviceSP beforeSnap;
            if (parentCommand) {
                beforeSnap = new KisPaintDevice(*frameBuf);
            }

            KisPaintLayerSP tmpProxy = new KisPaintLayer(image(), name(), opacity(), frameBuf);
            KisPaintLayer::mergeToLayerThreaded(tmpProxy, nullptr, transactionText, timedID, jobs);

            const QString uuid = m_setUuid;
            KisImageWSP imgW = image();
            KritaUtils::addJobSequential(*jobs,
                [setDev, setFrameId, frameBuf, beforeSnap, parentCommand, set, uuid, imgW]() mutable {
                    KisPaintDeviceSP afterSnap = new KisPaintDevice(*frameBuf);
                    if (!(*afterSnap->colorSpace() == *setDev->colorSpace())) {
                        afterSnap->convertTo(setDev->colorSpace());
                    }

                    struct UploadSetFrameCmd : public KUndo2Command {
                        KisPaintDeviceSP dev;
                        int frameId;
                        KisPaintDeviceSP before;
                        KisPaintDeviceSP after;
                        KisNodeWSP setNode;
                        QString setUuid;
                        KisImageWSP img;
                        bool firstRedo = true;

                        UploadSetFrameCmd(KisPaintDeviceSP d, int fid, KisPaintDeviceSP b, KisPaintDeviceSP a,
                                          KisNodeWSP s, const QString &u, KisImageWSP im, KUndo2Command *parent)
                            : KUndo2Command(parent), dev(d), frameId(fid), before(b), after(a)
                            , setNode(s), setUuid(u), img(im) {}

                        void apply(KisPaintDeviceSP px) {
                            if (!dev || !dev->framesInterface() || !px) return;
                            dev->framesInterface()->uploadFrame(frameId, px);
                            if (KisNodeSP s = safeStrongRef(setNode)) s->setDirty();
                            if (KisImageSP im = safeStrongRef(img)) {
                                KisLayerUtils::recursiveApplyNodes(im->root(), [this](KisNodeSP node) {
                                    if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(node.data())) {
                                        if (sp->drawingSetUuid() == setUuid) sp->invalidateSetFrame(frameId);
                                    }
                                });
                            }
                        }

                        void redo() override {
                            if (firstRedo) { firstRedo = false; return; }
                            apply(after);
                        }
                        void undo() override {
                            if (before) {
                                KisPaintDeviceSP b = new KisPaintDevice(*before);
                                if (!(*b->colorSpace() == *dev->colorSpace())) b->convertTo(dev->colorSpace());
                                apply(b);
                            }
                        }
                    };

                    setDev->framesInterface()->uploadFrame(setFrameId, afterSnap);
                    if (parentCommand) {
                        new UploadSetFrameCmd(setDev, setFrameId, beforeSnap, afterSnap, set, uuid, imgW, parentCommand);
                    }
                });
        }

        // Notify drawing set and all sibling sprites (zero pixel copies)
        const QString uuid = m_setUuid;
        KisImageWSP imgW = image();
        KritaUtils::addJobSequential(*jobs, [this, set, setFrameId, uuid, imgW]() mutable {
            if (set) set->setDirty();
            if (KisImageSP img = safeStrongRef(imgW)) {
                if (KisRasterKeyframeChannel *setCh = rasterChannel(set)) {
                    for (int t : setCh->timesForFrameID(setFrameId)) {
                        img->animationInterface()->invalidateFrames(
                            KisTimeSpan::calculateNodeIdenticalFrames(set.data(), t), img->bounds());
                    }
                }
                KisLayerUtils::recursiveApplyNodes(img->root(), [uuid, setFrameId](KisNodeSP node) {
                    if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(node.data())) {
                        if (sp->drawingSetUuid() == uuid) sp->invalidateSetFrame(setFrameId);
                    }
                });
            } else {
                invalidateSetFrame(setFrameId);
            }
        });
        return;
    }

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

QRect KisSpriteLayer::unposedDrawingBounds(int time, int depth) const
{
    if (depth >= kMaxSymbolDepth) return QRect();
    const int setFrameId = setFrameIdAt(time);
    if (setFrameId == NoDrawing) return QRect();
    if (setFrameId < 0) {
        KisPaintDeviceSP own = KisPaintLayer::original();
        return own ? own->exactBounds() : QRect();
    }
    KisNodeSP set = drawingSet();
    if (!set) return QRect();
    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(set.data())) {
        const quint64 seq = groupSequenceHash(grp);
        {
            QMutexLocker bl(&m_boundsMutex);
            auto it = m_unposedBoundsCache.constFind(setFrameId);
            if (it != m_unposedBoundsCache.constEnd() && it.value().first == seq) {
                return it.value().second;
            }
        }
        QRect bounds;
        collectGroupBoundsAtTime(grp, setFrameId, bounds, depth);
        {
            QMutexLocker bl(&m_boundsMutex);
            m_unposedBoundsCache.insert(setFrameId, qMakePair(seq, bounds));
        }
        return bounds;
    }
    if (KisPaintDeviceSP setDev = set->paintDevice()) {
        if (setDev->framesInterface() && setDev->framesInterface()->currentFrameId() == setFrameId) {
            return setDev->exactBounds();
        }
        const quint64 seq = quint64(setDev->sequenceNumber());
        {
            QMutexLocker bl(&m_boundsMutex);
            auto it = m_unposedBoundsCache.constFind(setFrameId);
            if (it != m_unposedBoundsCache.constEnd() && it.value().first == seq) {
                return it.value().second;
            }
        }
        QRect bounds;
        if (KisPaintDeviceSP px = drawingPixelsBySetFrameId(setFrameId)) {
            bounds = px->exactBounds();
        }
        {
            QMutexLocker bl(&m_boundsMutex);
            m_unposedBoundsCache.insert(setFrameId, qMakePair(seq, bounds));
        }
        return bounds;
    }
    return QRect();
}

QRect KisSpriteLayer::amortizedProjectionBoundsAtTime(int time, int depth) const
{
    if (depth >= kMaxSymbolDepth) return QRect();
    const QRect bounds = unposedDrawingBounds(time, depth);
    if (bounds.isEmpty()) return bounds;
    const QTransform world = worldTransformAt(time, bounds, depth);
    return world.isIdentity() ? bounds : world.mapRect(QRectF(bounds)).toAlignedRect();
}

QRect KisSpriteLayer::amortizedProjectionRectForCleanupInChangePass() const
{
    KisPaintDeviceSP dev = KisPaintLayer::original();
    if (!dev || hasEffectMasks()) {
        return KisPaintLayer::amortizedProjectionRectForCleanupInChangePass();
    }
    return amortizedProjectionBoundsAtTime(dev->defaultBounds()->currentTime(), 0);
}

KisPaintDeviceSP KisSpriteLayer::resolveUnposedDevice(int time, int depth) const
{
    KisPaintDeviceSP own = KisPaintLayer::original();
    if (!own || depth >= kMaxSymbolDepth) return own;

    const int setFrameId = setFrameIdAt(time);
    if (setFrameId == NoDrawing) {
        KisPaintDeviceSP blank = new KisPaintDevice(own->colorSpace());
        blank->setDefaultBounds(own->defaultBounds());
        return blank;
    }
    if (setFrameId < 0) {
        return own;
    }

    KisNodeSP set = drawingSet();
    if (!set) return own;

    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(set.data())) {
        return compositeGroupAtTime(grp, setFrameId, depth);
    }

    KisPaintDeviceSP setDev = set->paintDevice();
    if (!setDev || !setDev->framesInterface()) return own;

    // True zero-copy fast path: drawing set's active frame IS setFrameId and same colorSpace!
    if (setDev->framesInterface()->currentFrameId() == setFrameId &&
        *setDev->colorSpace() == *own->colorSpace()) {
        return setDev;
    }

    return drawingPixelsBySetFrameId(setFrameId);
}

KisPaintDeviceSP KisSpriteLayer::resolveDeviceAtTime(int time, int depth) const
{
    if (depth >= kMaxSymbolDepth) return KisPaintDeviceSP();
    KisPaintDeviceSP src = resolveUnposedDevice(time, depth);
    if (!src) return src;
    const QRect bounds = src->exactBounds();
    if (bounds.isEmpty()) return src;
    const QTransform world = worldTransformAt(time, bounds);
    if (world.isIdentity()) return src;
    return renderTransform(src, world, isExactGridTransform(world));
}

KisPaintDeviceSP KisSpriteLayer::original() const
{
    KisPaintDeviceSP own = KisPaintLayer::original();
    if (!own || m_detaching) return own;
    {
        KisImageWSP imgW = image();
        if (imgW.isValid() && imgW->refCount() <= 0) return own;
    }

    const int time = own->defaultBounds()->currentTime();
    const int ownFrameId = own->framesInterface() ? own->framesInterface()->currentFrameId() : -1;
    const int setFrameId = setFrameIdAt(time);
    const bool hasParent = !m_parentUuid.isEmpty();
    const bool localKeyed = (m_mode != EditDrawing) && hasAnyLocalPoseKey();
    const bool mayTransform = (m_mode != EditDrawing) && (localKeyed || hasParent);

    KisNodeSP set = (setFrameId >= 0) ? drawingSet() : KisNodeSP();
    KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(set.data());
    KisPaintDeviceSP setDev = (!grp && set) ? set->paintDevice() : KisPaintDeviceSP();

    // True zero-copy fast path when unposed, unparented, and single-layer set is on setFrameId
    if (!mayTransform && !grp && setFrameId >= 0 && setDev && setDev->framesInterface() &&
        setDev->framesInterface()->currentFrameId() == setFrameId &&
        *setDev->colorSpace() == *own->colorSpace()) {
        return setDev;
    }

    // Unlinked and unposed: direct own device
    if (!mayTransform && setFrameId < 0 && setFrameId != NoDrawing) {
        return own;
    }

    PosedKey key;
    key.time = time;
    key.ownFrameId = ownFrameId;
    key.setFrameId = setFrameId;
    key.seq = grp ? groupSequenceHash(grp) : quint64(setDev ? setDev->sequenceNumber() : own->sequenceNumber());
    key.parentHash = mayTransform ? parentTransformHash(time) : 0;
    key.revision = m_poseRevision.loadAcquire();
    key.sampling = int(m_sampling);
    key.mode = int(m_mode);

    QMutexLocker l(&m_posedMutex);
    if (!(key == m_posedKey)) {
        KisPaintDeviceSP src = resolveUnposedDevice(time);
        if (mayTransform && src) {
            const QRect bounds = src->exactBounds();
            const QTransform world = bounds.isEmpty() ? QTransform() : worldTransformAt(time, bounds);
            m_posed = world.isIdentity() ? src : renderTransform(src, world, isExactGridTransform(world));
        } else {
            m_posed = src;
        }
        m_posedKey = key;
    }
    return m_posed ? m_posed : own;
}

KisPaintDeviceSP KisSpriteLayer::cachedOnionSkinProjection() const
{
    if (KisOnionSkinCompositor::gpuOverlayEnabled() ||
        !onionSkinEnabled() || !decorationsVisible() || !paintDevice() ||
        paintDevice()->defaultBounds()->externalFrameActive()) {
        return nullptr;
    }
    KisRasterKeyframeChannel *ch = rasterChannel(this);
    if (!ch || ch->keyframeCount() <= 1) return nullptr;

    KisOnionSkinCompositor *comp = KisOnionSkinCompositor::instance();
    const int time = paintDevice()->defaultBounds()->currentTime();
    KisNodeSP set = drawingSet();
    KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(set.data());
    const quint64 setSeq = grp ? groupSequenceHash(grp)
                               : quint64((set && set->paintDevice()) ? set->paintDevice()->sequenceNumber() : 0);

    OnionKey key;
    key.time = ch->activeKeyframeTime(time);
    key.configSeq = comp->configSeqNo();
    key.poseRev = m_poseRevision.loadAcquire();
    key.setSeq = setSeq;

    QMutexLocker l(&m_onionMutex);
    if (m_onionProj && key == m_onionKey) {
        return m_onionProj;
    }

    KisImageConfig cfg(true);
    const int numSkins = cfg.numberOfOnionSkins();
    const int tintFactor = cfg.onionSkinTintFactor();
    const QColor bckColor = cfg.onionSkinTintColorBackward();
    const QColor fwdColor = cfg.onionSkinTintColorForward();
    const qreal mainScale = int(cfg.onionSkinState(0)) * cfg.onionSkinOpacity(0) / 255.0;

    KisPaintDeviceSP out = new KisPaintDevice(paintDevice()->colorSpace());
    out->setDefaultBounds(paintDevice()->defaultBounds());

    KisPaintDeviceSP bckTint = new KisPaintDevice(paintDevice()->colorSpace());
    bckTint->setDefaultPixel(KoColor(bckColor, paintDevice()->colorSpace()));
    KisPaintDeviceSP fwdTint = new KisPaintDevice(paintDevice()->colorSpace());
    fwdTint->setDefaultPixel(KoColor(fwdColor, paintDevice()->colorSpace()));

    KisPainter gcDest(out);
    gcDest.setCompositeOpId(COMPOSITE_BEHIND);

    const bool stEnabled = comp->shiftTraceEnabled();
    const auto flipMode = comp->shiftTraceFlipMode();

    auto compositeGhost = [&](int ghostTime, const KisPaintDeviceSP &tintDev, int opacity, const QTransform &stXf, bool applyTint) {
        if (opacity == OPACITY_TRANSPARENT_U8) return;
        KisPaintDeviceSP frame = resolveDeviceAtTime(ghostTime);
        if (!frame) return;
        QRect bounds = frame->exactBounds();
        if (bounds.isEmpty()) return;

        KisPaintDeviceSP work;
        if (!stXf.isIdentity()) {
            bounds = stXf.mapRect(QRectF(bounds)).toAlignedRect().adjusted(-2, -2, 2, 2);
            work = new KisPaintDevice(paintDevice()->colorSpace());
            if (!KisGpuMergeHook::tryTransformDeviceProjective(frame.data(), work.data(), stXf, bounds, false)) {
                KisPerspectiveTransformWorker worker(frame, stXf, false, nullptr);
                worker.runPartialDst(frame, work, bounds);
            }
        } else {
            work = new KisPaintDevice(*frame);
        }

        if (applyTint && tintDev) {
            KisPainter gcTint(work);
            gcTint.setChannelFlags(paintDevice()->colorSpace()->channelFlags(true, false));
            gcTint.setOpacityU8(tintFactor);
            gcTint.bitBlt(bounds.topLeft(), tintDev, bounds);
            gcTint.end();
        }
        gcDest.setOpacityU8(opacity);
        gcDest.bitBlt(bounds.topLeft(), work, bounds);
    };

    int tBack = key.time;
    int tFwd = key.time;
    if (stEnabled && flipMode != KisOnionSkinCompositor::ShiftTraceFlipMode::None) {
        if (flipMode == KisOnionSkinCompositor::ShiftTraceFlipMode::PrevGhost) {
            tBack = ch->previousKeyframeTime(tBack);
            if (ch->keyframeAt(tBack)) {
                compositeGhost(tBack, nullptr, OPACITY_OPAQUE_U8, comp->shiftTraceGhostTransform(0), false);
            }
        } else if (flipMode == KisOnionSkinCompositor::ShiftTraceFlipMode::NextGhost) {
            tFwd = ch->nextKeyframeTime(tFwd);
            if (ch->keyframeAt(tFwd)) {
                compositeGhost(tFwd, nullptr, OPACITY_OPAQUE_U8, comp->shiftTraceGhostTransform(1), false);
            }
        }
    } else {
        for (int offset = 1; offset <= numSkins; ++offset) {
            if (ch->keyframeAt(tBack)) {
                tBack = ch->previousKeyframeTime(tBack);
                if (ch->keyframeAt(tBack)) {
                    const int op = qRound(mainScale * int(cfg.onionSkinState(-offset)) * cfg.onionSkinOpacity(-offset));
                    const QTransform xf = (stEnabled && offset == 1) ? comp->shiftTraceGhostTransform(0) : QTransform();
                    compositeGhost(tBack, bckTint, op, xf, true);
                }
            }
            if (ch->keyframeAt(tFwd)) {
                tFwd = ch->nextKeyframeTime(tFwd);
                if (ch->keyframeAt(tFwd)) {
                    const int op = qRound(mainScale * int(cfg.onionSkinState(offset)) * cfg.onionSkinOpacity(offset));
                    const QTransform xf = (stEnabled && offset == 1) ? comp->shiftTraceGhostTransform(1) : QTransform();
                    compositeGhost(tFwd, fwdTint, op, xf, true);
                }
            }
        }
    }

    gcDest.end();
    m_onionProj = out;
    m_onionKey = key;
    return m_onionProj;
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

bool KisSpriteLayer::isExactGridTransform(const QTransform &t) const
{
    if (t.type() <= QTransform::TxTranslate) {
        return qAbs(t.dx() - std::round(t.dx())) < 1e-6 && qAbs(t.dy() - std::round(t.dy())) < 1e-6;
    }
    auto isZeroOrUnit = [](qreal v) {
        return qAbs(v) < 1e-6 || qAbs(qAbs(v) - 1.0) < 1e-6;
    };
    const bool ortho = isZeroOrUnit(t.m11()) && isZeroOrUnit(t.m12()) &&
                       isZeroOrUnit(t.m21()) && isZeroOrUnit(t.m22()) &&
                       qAbs(qAbs(t.m11() * t.m22() - t.m12() * t.m21()) - 1.0) < 1e-6;
    return ortho && qAbs(t.dx() - std::round(t.dx())) < 1e-6 && qAbs(t.dy() - std::round(t.dy())) < 1e-6;
}

KisPaintDeviceSP KisSpriteLayer::renderTransform(KisPaintDeviceSP src, const QTransform &fwd, bool exactGrid) const
{
    const KoColorSpace *cs = src->colorSpace();
    KisPaintDeviceSP dst = new KisPaintDevice(cs);
    dst->setDefaultBounds(src->defaultBounds());
    const QRect bounds = src->exactBounds();
    if (bounds.isEmpty()) return dst;

    // Fast path: pure integer translation — CoW tile copy + offset!
    if (fwd.type() <= QTransform::TxTranslate &&
        qAbs(fwd.dx() - std::round(fwd.dx())) < 1e-6 &&
        qAbs(fwd.dy() - std::round(fwd.dy())) < 1e-6) {
        KisPaintDeviceSP moved = new KisPaintDevice(*src);
        moved->moveTo(src->x() + int(std::round(fwd.dx())), src->y() + int(std::round(fwd.dy())));
        return moved;
    }

    bool invertible = false;
    const QTransform inv = fwd.inverted(&invertible);
    if (!invertible) return dst;
    const QRect out = fwd.mapRect(QRectF(bounds)).toAlignedRect();
    if (out.isEmpty()) return dst;
    const int ps = int(cs->pixelSize());

    // Fast exact pixel copy for flips & quarter turns on the integer grid
    if (exactGrid) {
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

    // CUDA fast path for Smooth (Bilinear) arbitrary rotations/scales/peg chains
    if (m_sampling == Smooth) {
        if (KisGpuMergeHook::tryTransformDeviceProjective(src.data(), dst.data(), fwd, out, false)) {
            return dst;
        }
    }

    KisCelSampler::Params params;
    params.kind = m_sampling == Crisp ? KisCelSampler::Cel : KisCelSampler::Bilinear;
    params.antialias = false;
    KisCelSampler sampler(cs, params);
    const QRect srcRect = bounds.adjusted(-sampler.margin(), -sampler.margin(), sampler.margin(), sampler.margin());
    QVector<quint8> srcBytes(srcRect.width() * srcRect.height() * ps);
    src->readBytes(srcBytes.data(), srcRect);
    sampler.setSource(srcBytes.constData(), srcRect);

    const qreal j[4] = {inv.m11(), inv.m21(), inv.m12(), inv.m22()};
    QVector<quint8> outBytes(out.width() * out.height() * ps, 0);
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

KisPaintDeviceSP KisSpriteLayer::renderPosed(KisPaintDeviceSP src, const Pose &pose) const
{
    bool quarter = false;
    const Pose p = gridPose(pose, &quarter);
    const bool wholeMove = p.x == std::round(p.x) && p.y == std::round(p.y);
    const QTransform fwd = poseTransform(p, pivotFor(src->exactBounds()));
    return renderTransform(src, fwd, quarter && wholeMove);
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
    if (m_mode == EditDrawing || !graphListener()) { paintDevice()->setX(x); return; }
    setPoseValue(KisKeyframeChannel::PositionX.id(), paintDevice()->defaultBounds()->currentTime(),
                 x - paintDevice()->x(), nullptr);
}

void KisSpriteLayer::setY(qint32 y)
{
    if (m_mode == EditDrawing || !graphListener()) { paintDevice()->setY(y); return; }
    setPoseValue(KisKeyframeChannel::PositionY.id(), paintDevice()->defaultBounds()->currentTime(),
                 y - paintDevice()->y(), nullptr);
}

// ---- skins --------------------------------------------------------------

void KisSpriteLayer::switchDrawingSet(KisNodeSP newSet)
{
    {
        QMutexLocker ml(&m_mapMutex);
        resolvePending();
        KisImageSP img = safeStrongRef(image());
        const QList<int> oldDrawings = drawings();
        const QString oldUuid = m_setUuid;
        QHash<int, int> ownToOldDrawing;
        for (auto it = m_frameToSetFrameId.begin(); it != m_frameToSetFrameId.end(); ++it) {
            ownToOldDrawing.insert(it.key(), drawingTimeOfSetFrame(it.value()));
        }

        setDrawingSet(newSet);
        const bool newIsGroup = isSymbolGroup();
        const QList<int> newDrawings = drawings();
        QHash<QString, int> byName;
        for (int d : newDrawings) {
            const QString n = drawingName(img, m_setUuid, d);
            if (!n.isEmpty()) byName.insert(n, d);
        }
        for (auto it = ownToOldDrawing.begin(); it != ownToOldDrawing.end(); ++it) {
            const int d = it.value();
            if (d < 0) {
                m_frameToSetFrameId.insert(it.key(), d);
                continue;
            }
            int mappedDrawing = NoDrawing;
            const QString n = drawingName(img, oldUuid, d);
            if (!n.isEmpty() && byName.contains(n)) {
                mappedDrawing = byName.value(n);
            } else {
                const int at = oldDrawings.indexOf(d);
                mappedDrawing = (at >= 0 && at < newDrawings.size()) ? newDrawings[at] : NoDrawing;
            }
            const int newId = (mappedDrawing == NoDrawing) ? NoDrawing
                                                           : (newIsGroup ? mappedDrawing : setFrameIdOf(mappedDrawing));
            m_frameToSetFrameId.insert(it.key(), newId >= 0 ? newId : NoDrawing);
        }
    }
    resyncAll();
}

void KisSpriteLayer::resyncAll()
{
    resolvePending();
    m_poseRevision.fetchAndAddOrdered(1);
    KisImageSP img = safeStrongRef(image());
    if (!img) {
        setDirty();
        notifyDependentSprites(-1);
        return;
    }
    const int evalTime = paintDevice() ? paintDevice()->defaultBounds()->currentTime() : 0;
    const QRect curBounds = amortizedProjectionBoundsAtTime(evalTime);
    QRect dirtyRect = (m_lastPosedBounds | curBounds) & img->bounds();
    if (!curBounds.isEmpty()) {
        m_lastPosedBounds = curBounds;
    }
    if (dirtyRect.isEmpty()) {
        dirtyRect = img->bounds();
    }
    setDirty(dirtyRect);
    img->animationInterface()->invalidateFrames(KisTimeSpan::infinite(0), dirtyRect);
    notifyDependentSprites(-1);
}

void KisSpriteLayer::syncChanged()
{
    KisNodeSP set = drawingSet();
    if (!set) return;
    resolvePending();

    if (KisGroupLayer *grp = qobject_cast<KisGroupLayer *>(set.data())) {
        const quint64 h = groupSequenceHash(grp);
        if (m_lastSetSeq == h) return;
        m_lastSetSeq = h;
        resyncAll();
        return;
    }

    KisPaintDeviceSP setDev = set->paintDevice();
    if (!setDev || !setDev->framesInterface()) return;

    const quint64 seq = quint64(setDev->sequenceNumber());
    if (m_lastSetSeq == seq) return;
    m_lastSetSeq = seq;

    const int activeSetFrame = setDev->framesInterface()->currentFrameId();
    invalidateSetFrame(activeSetFrame);
}

void KisSpriteLayer::invalidateTimes(const QList<int> &times)
{
    KisImageSP img = safeStrongRef(image());
    if (!img) return;
    for (int t : times) {
        QRect dirtyRect = (m_lastPosedBounds | amortizedProjectionBoundsAtTime(t)) & img->bounds();
        if (dirtyRect.isEmpty()) {
            dirtyRect = img->bounds();
        }
        img->animationInterface()->invalidateFrames(KisTimeSpan::calculateNodeIdenticalFrames(this, t), dirtyRect);
    }
}

void KisSpriteLayer::slotImageModified()
{
    syncChanged();
}

KisPaintDeviceSP KisSpriteLayer::materializeForSave() const
{
    QMutexLocker ml(&m_mapMutex);
    resolvePending();
    KisRasterKeyframeChannel *ch = rasterChannel(this);
    KisPaintDeviceSP own = paintDevice();
    if (!ch || !own || m_setUuid.isEmpty()) return KisPaintDeviceSP();

    // Clone own device WITH ALL FRAMES (preserving exact raster keyframe channel & clone frameIDs)
    // and populate each unique referenced frameID from the drawing set (single-layer
    // or multi-layer KisGroupLayer symbol!) so vanilla Krita opens the .kra with
    // full rendered cloned frames intact.
    KisPaintDeviceSP out = new KisPaintDevice(*own, KritaUtils::CopyAllFrames);
    if (!out->framesInterface()) return KisPaintDeviceSP();
    QSet<int> done;
    for (int t : ch->allKeyframeTimes()) {
        KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(t);
        if (!kf || done.contains(kf->frameID())) continue;
        done.insert(kf->frameID());
        const int targetId = m_frameToSetFrameId.value(kf->frameID(), -1);
        if (targetId < 0) continue;
        if (KisPaintDeviceSP px = drawingPixelsBySetFrameId(targetId)) {
            out->framesInterface()->uploadFrame(kf->frameID(), px);
        }
    }
    return out;
}

void KisSpriteLayer::saveSpriteAttributes(QDomElement &element) const
{
    QMutexLocker ml(&m_mapMutex);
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
    if (!m_parentUuid.isEmpty()) {
        element.setAttribute(ATTR_PARENT, m_parentUuid);
        if (m_parentHook >= 1) {
            element.setAttribute(ATTR_PARENT_HOOK, m_parentHook);
        }
    }
    element.setAttribute("x", paintDevice()->x());
    element.setAttribute("y", paintDevice()->y());
}

bool KisSpriteLayer::isSpriteElement(const QDomElement &element)
{
    return element.hasAttribute(ATTR_SET);
}

void KisSpriteLayer::loadSpriteAttributes(const QDomElement &element)
{
    QMutexLocker ml(&m_mapMutex);
    m_setUuid = element.attribute(ATTR_SET);
    m_mode = element.attribute(ATTR_MODE) == "edit" ? EditDrawing : Animate;
    m_sampling = element.attribute(ATTR_SAMPLING) == "smooth" ? Smooth : Crisp;
    const QStringList pivot = element.attribute(ATTR_PIVOT).split(',');
    m_hasPivot = pivot.size() == 2;
    if (m_hasPivot) m_pivot = QPointF(pivot[0].toInt(), pivot[1].toInt());
    m_parentUuid = element.attribute(ATTR_PARENT);
    m_parentPeg = KisNodeWSP();
    m_parentHook = element.hasAttribute(ATTR_PARENT_HOOK)
                       ? qBound(0, element.attribute(ATTR_PARENT_HOOK).toInt(), MaxHookIndex)
                       : 0;
    m_set = KisNodeWSP();
    m_pending.clear();
    for (const QString &pair : element.attribute(ATTR_DRAWINGS).split(',', Qt::SkipEmptyParts)) {
        const QStringList tv = pair.split(':');
        if (tv.size() == 2) m_pending.insert(tv[0].toInt(), tv[1].toInt());
    }
}
