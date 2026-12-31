/*
 *  SPDX-FileCopyrightText: 2015 Jouni Pentikäinen <joupent@gmail.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "kis_onion_skin_compositor.h"

#include <QMutex>
#include <QMutexLocker>
#include <atomic>

#include "kis_paint_device.h"
#include "kis_painter.h"
#include "KoColor.h"
#include "KoColorSpace.h"
#include "KoCompositeOpRegistry.h"
#include "KoColorSpaceConstants.h"
#include "kis_image_config.h"
#include "kis_raster_keyframe_channel.h"
#include "KisGpuMergeHook.h"
#include "kis_perspectivetransform_worker.h"

Q_GLOBAL_STATIC(KisOnionSkinCompositor, s_instance)
static std::atomic<bool> s_gpuOverlayEnabled{false};

bool KisOnionSkinCompositor::gpuOverlayEnabled()
{
    return s_gpuOverlayEnabled.load(std::memory_order_acquire);
}

void KisOnionSkinCompositor::setGpuOverlayEnabled(bool enabled)
{
    s_gpuOverlayEnabled.store(enabled, std::memory_order_release);
}

struct KisOnionSkinCompositor::Private
{
    int numberOfSkins = 0;
    int tintFactor = 0;
    QColor backwardTintColor;
    QColor forwardTintColor;
    QVector<int> backwardOpacities;
    QVector<int> forwardOpacities;
    int configSeqNo = 0;
    bool wrapAround = false;
    std::atomic<bool> liveOnionActive{false};
    std::atomic<float> liveOnionStrength{1.0f};
    std::atomic<float> liveOnionBias{0.0f};
    QSet<int> colorLabelFilter;

    // OpenToonz-style Shift & Trace state (transient, never persisted to .kra)
    mutable QMutex shiftTraceMutex;
    bool shiftTraceEnabled = false;
    bool shiftTraceDirtyExtent = false;
    QTransform ghostTransform[2];
    QTransform prevGhostTransform[2];
    KisOnionSkinCompositor::ShiftTraceFlipMode shiftTraceFlipMode = KisOnionSkinCompositor::ShiftTraceFlipMode::None;

    // Persistent ghost frame device cache so KisGpuImageOps::transformDeviceProjective
    // hits its VRAM texture cache (keyed by device ptr + seqNo) with 0 PCIe uploads while dragging!
    struct CachedGhostFrame {
        const KisPaintDevice *srcDev = nullptr;
        int frameId = -1;
        int srcSeq = -1;
        KisPaintDeviceSP device;
    };
    QMutex ghostCacheMutex;
    CachedGhostFrame cachedGhost[2];

    KisPaintDeviceSP getOrUpdateGhostFrame(int slot,
                                           const KisPaintDeviceSP &sourceDevice,
                                           KisRasterKeyframeSP keyframe)
    {
        QMutexLocker locker(&ghostCacheMutex);
        CachedGhostFrame &entry = cachedGhost[slot];
        const int fid = keyframe->frameID();
        const int seq = sourceDevice->sequenceNumber();
        if (!entry.device ||
            *entry.device->colorSpace() != *sourceDevice->colorSpace() ||
            entry.srcDev != sourceDevice.data() ||
            entry.frameId != fid ||
            entry.srcSeq != seq) {
            if (!entry.device || *entry.device->colorSpace() != *sourceDevice->colorSpace()) {
                entry.device = new KisPaintDevice(sourceDevice->colorSpace());
            } else {
                entry.device->clear();
            }
            keyframe->writeFrameToDevice(entry.device);
            entry.srcDev = sourceDevice.data();
            entry.frameId = fid;
            entry.srcSeq = seq;
        }
        return entry.device;
    }

    struct ShiftTraceSnapshot {
        bool enabled = false;
        bool dirtyExtent = false;
        QTransform ghost[2];
        QTransform prevGhost[2];
        KisOnionSkinCompositor::ShiftTraceFlipMode flipMode = KisOnionSkinCompositor::ShiftTraceFlipMode::None;
    };

    ShiftTraceSnapshot snapshotShiftTrace() const
    {
        QMutexLocker locker(&shiftTraceMutex);
        ShiftTraceSnapshot snap;
        snap.enabled = shiftTraceEnabled;
        snap.dirtyExtent = shiftTraceDirtyExtent;
        snap.ghost[0] = ghostTransform[0];
        snap.ghost[1] = ghostTransform[1];
        snap.prevGhost[0] = prevGhostTransform[0];
        snap.prevGhost[1] = prevGhostTransform[1];
        snap.flipMode = shiftTraceFlipMode;
        return snap;
    }

    static QRect mapRectSafe(const QTransform &t, const QRect &r)
    {
        if (r.isEmpty() || t.isIdentity()) return r;
        return t.mapRect(QRectF(r)).toAlignedRect().adjusted(-2, -2, 2, 2);
    }

    int skinOpacity(int offset)
    {
        const QVector<int> &bo = backwardOpacities;
        const QVector<int> &fo = forwardOpacities;

        return offset > 0 ? fo[qAbs(offset) - 1] : bo[qAbs(offset) - 1];
    }

    KisPaintDeviceSP setUpTintDevice(const QColor &tintColor, const KoColorSpace *colorSpace)
    {
        KisPaintDeviceSP tintDevice = new KisPaintDevice(colorSpace);
        KoColor color = KoColor(tintColor, colorSpace);
        tintDevice->setDefaultPixel(color);
        return tintDevice;
    }


    KisRasterKeyframeSP getNextFrameToComposite(KisKeyframeChannel *channel, int &outFrame, bool backwards) // TODO: Double-check this function... outFrame might be weird?
    {
        while (!channel->keyframeAt(outFrame).isNull()) {
            outFrame = backwards ? channel->previousKeyframeTime(outFrame) : channel->nextKeyframeTime(outFrame);
            if (colorLabelFilter.isEmpty()) {
                return channel->keyframeAt<KisRasterKeyframe>(outFrame);
            } else if (channel->keyframeAt<KisRasterKeyframe>(outFrame)) {
                if (colorLabelFilter.contains(channel->keyframeAt(outFrame)->colorLabel())) {
                    return channel->keyframeAt<KisRasterKeyframe>(outFrame);
                }
            }
        }
        return channel->keyframeAt<KisRasterKeyframe>(outFrame);
    }

    void tryCompositeFrame(const KisPaintDeviceSP &sourceDevice,
                           KisRasterKeyframeSP keyframe,
                           KisPainter &gcFrame,
                           KisPainter &gcDest,
                           KisPaintDeviceSP tintSource,
                           int opacity,
                           const QRect &rect,
                           int ghostSlot = -1,
                           const QTransform &ghostTransform = QTransform(),
                           bool applyTint = true)
    {
        if (keyframe.isNull() || opacity == OPACITY_TRANSPARENT_U8) return;

        if (ghostTransform.isIdentity()) {
            keyframe->writeFrameToDevice(gcFrame.device());
        } else {
            KisPaintDeviceSP rawFrame = (ghostSlot >= 0 && ghostSlot <= 1)
                ? getOrUpdateGhostFrame(ghostSlot, sourceDevice, keyframe)
                : [&]() {
                    KisPaintDeviceSP tmp = new KisPaintDevice(gcFrame.device()->colorSpace());
                    keyframe->writeFrameToDevice(tmp);
                    return tmp;
                }();
            gcFrame.device()->clear();

            const bool gpuDone = KisGpuMergeHook::tryTransformDeviceProjective(
                rawFrame.data(),
                gcFrame.device().data(),
                ghostTransform,
                rect,
                false);
            if (!gpuDone) {
                KisPerspectiveTransformWorker worker(rawFrame, ghostTransform, false, nullptr);
                worker.runPartialDst(rawFrame, gcFrame.device(), rect);
            }
        }

        if (applyTint && tintSource) {
            gcFrame.bitBlt(rect.topLeft(), tintSource, rect);
        }

        gcDest.setOpacityU8(opacity);
        gcDest.bitBlt(rect.topLeft(), gcFrame.device(), rect);
    }

    void refreshConfig()
    {
        KisImageConfig config(true);

        numberOfSkins = config.numberOfOnionSkins();
        tintFactor = config.onionSkinTintFactor();
        wrapAround = config.onionSkinWrapAround();
        backwardTintColor = config.onionSkinTintColorBackward();
        forwardTintColor = config.onionSkinTintColorForward();

        backwardOpacities.resize(numberOfSkins);
        forwardOpacities.resize(numberOfSkins);

        const int mainState = (int) config.onionSkinState(0);
        const qreal scaleFactor = mainState * config.onionSkinOpacity(0) / 255.0;

        for (int i = 0; i < numberOfSkins; i++) {
            int backwardState = (int) config.onionSkinState(-(i + 1));
            int forwardState = (int) config.onionSkinState(i + 1);

            backwardOpacities[i] = scaleFactor * backwardState * config.onionSkinOpacity(-(i + 1));
            forwardOpacities[i] = scaleFactor * forwardState * config.onionSkinOpacity(i + 1);
        }

        configSeqNo++;
    }

    QRect updateExtentOnFrameChange(KisRasterKeyframeChannel *channel,
                                    int prevActiveTime, int prevIgnoredTime,
                                    int nowActiveTime, int nowIgnoredTime);

};

KisOnionSkinCompositor *KisOnionSkinCompositor::instance()
{
    return s_instance;
}

KisOnionSkinCompositor::KisOnionSkinCompositor()
    : m_d(new Private)
{
    m_d->refreshConfig();
}

KisOnionSkinCompositor::~KisOnionSkinCompositor()
{}

int KisOnionSkinCompositor::configSeqNo() const
{
    return m_d->configSeqNo;
}

bool KisOnionSkinCompositor::wrapAround() const
{
    return m_d->wrapAround;
}

void KisOnionSkinCompositor::setLiveOnionGesture(bool active, float strengthScale, float bias)
{
    m_d->liveOnionStrength.store(qBound(0.0f, strengthScale, 2.5f), std::memory_order_release);
    m_d->liveOnionBias.store(qBound(-1.0f, bias, 1.0f), std::memory_order_release);
    m_d->liveOnionActive.store(active, std::memory_order_release);
}

bool KisOnionSkinCompositor::liveOnionGestureActive() const
{
    return m_d->liveOnionActive.load(std::memory_order_acquire);
}

float KisOnionSkinCompositor::liveOnionStrength() const
{
    return m_d->liveOnionStrength.load(std::memory_order_acquire);
}

float KisOnionSkinCompositor::liveOnionBias() const
{
    return m_d->liveOnionBias.load(std::memory_order_acquire);
}

void KisOnionSkinCompositor::setColorLabelFilter(QSet<int> colors)
{
    m_d->colorLabelFilter = colors;
}

QSet<int> KisOnionSkinCompositor::colorLabelFilter()
{
    return m_d->colorLabelFilter;
}

bool KisOnionSkinCompositor::shiftTraceEnabled() const
{
    QMutexLocker locker(&m_d->shiftTraceMutex);
    return m_d->shiftTraceEnabled;
}

void KisOnionSkinCompositor::setShiftTraceEnabled(bool enabled)
{
    {
        QMutexLocker locker(&m_d->shiftTraceMutex);
        if (m_d->shiftTraceEnabled == enabled) return;
        m_d->prevGhostTransform[0] = m_d->ghostTransform[0];
        m_d->prevGhostTransform[1] = m_d->ghostTransform[1];
        m_d->shiftTraceEnabled = enabled;
        m_d->shiftTraceDirtyExtent = true;
        if (!enabled) {
            m_d->shiftTraceFlipMode = ShiftTraceFlipMode::None;
        }
        m_d->configSeqNo++;
    }
    Q_EMIT sigOnionSkinChanged();
}

QTransform KisOnionSkinCompositor::shiftTraceGhostTransform(int ghostIndex) const
{
    if (ghostIndex < 0 || ghostIndex > 1) return QTransform();
    QMutexLocker locker(&m_d->shiftTraceMutex);
    return m_d->ghostTransform[ghostIndex];
}

void KisOnionSkinCompositor::setShiftTraceGhostTransform(int ghostIndex, const QTransform &transform)
{
    if (ghostIndex < 0 || ghostIndex > 1) return;
    {
        QMutexLocker locker(&m_d->shiftTraceMutex);
        if (m_d->ghostTransform[ghostIndex] == transform && m_d->shiftTraceEnabled) return;
        m_d->prevGhostTransform[ghostIndex] = m_d->ghostTransform[ghostIndex];
        m_d->ghostTransform[ghostIndex] = transform;
        m_d->shiftTraceDirtyExtent = true;
        if (!transform.isIdentity()) {
            m_d->shiftTraceEnabled = true;
        }
        m_d->configSeqNo++;
    }
    Q_EMIT sigOnionSkinChanged();
}

void KisOnionSkinCompositor::resetShiftTrace()
{
    {
        QMutexLocker locker(&m_d->shiftTraceMutex);
        m_d->prevGhostTransform[0] = m_d->ghostTransform[0];
        m_d->prevGhostTransform[1] = m_d->ghostTransform[1];
        m_d->ghostTransform[0] = QTransform();
        m_d->ghostTransform[1] = QTransform();
        m_d->shiftTraceFlipMode = ShiftTraceFlipMode::None;
        m_d->shiftTraceDirtyExtent = true;
        m_d->configSeqNo++;
    }
    Q_EMIT sigOnionSkinChanged();
}

bool KisOnionSkinCompositor::hasShiftTraceOffsets() const
{
    QMutexLocker locker(&m_d->shiftTraceMutex);
    return !m_d->ghostTransform[0].isIdentity() || !m_d->ghostTransform[1].isIdentity();
}

KisOnionSkinCompositor::ShiftTraceFlipMode KisOnionSkinCompositor::shiftTraceFlipMode() const
{
    QMutexLocker locker(&m_d->shiftTraceMutex);
    return m_d->shiftTraceFlipMode;
}

void KisOnionSkinCompositor::setShiftTraceFlipMode(ShiftTraceFlipMode mode)
{
    {
        QMutexLocker locker(&m_d->shiftTraceMutex);
        if (m_d->shiftTraceFlipMode == mode) return;
        m_d->prevGhostTransform[0] = m_d->ghostTransform[0];
        m_d->prevGhostTransform[1] = m_d->ghostTransform[1];
        m_d->shiftTraceFlipMode = mode;
        m_d->configSeqNo++;
    }
    Q_EMIT sigOnionSkinChanged();
}

void KisOnionSkinCompositor::composite(const KisPaintDeviceSP sourceDevice, KisPaintDeviceSP targetDevice, const QRect& rect)
{
    KisRasterKeyframeChannel *keyframes = sourceDevice->keyframeChannel();

    KisPaintDeviceSP frameDevice = new KisPaintDevice(sourceDevice->colorSpace());
    KisPainter gcFrame(frameDevice);
    QBitArray channelFlags = sourceDevice->colorSpace()->channelFlags(true, false);
    gcFrame.setChannelFlags(channelFlags);
    gcFrame.setOpacityU8(m_d->tintFactor);

    KisPaintDeviceSP backwardTintDevice = m_d->setUpTintDevice(m_d->backwardTintColor, sourceDevice->colorSpace());
    KisPaintDeviceSP forwardTintDevice = m_d->setUpTintDevice(m_d->forwardTintColor, sourceDevice->colorSpace());

    KisPainter gcDest(targetDevice);
    gcDest.setCompositeOpId(sourceDevice->colorSpace()->compositeOp(COMPOSITE_BEHIND));

    int keyframeTimeBck;
    int keyframeTimeFwd;

    int time = sourceDevice->defaultBounds()->currentTime();

    if (!keyframes) { // it happens when you try to show onion skins on non-animated layer with opacity keyframes
        return;
    }

    const Private::ShiftTraceSnapshot st = m_d->snapshotShiftTrace();

    keyframeTimeBck = keyframeTimeFwd = keyframes->activeKeyframeTime(time);

    // Shift & Trace solo ghost flip preview (F1/F3 equivalent)
    if (st.enabled && st.flipMode != ShiftTraceFlipMode::None) {
        if (st.flipMode == ShiftTraceFlipMode::PrevGhost) {
            KisRasterKeyframeSP backKeyframe = m_d->getNextFrameToComposite(keyframes, keyframeTimeBck, true);
            if (!backKeyframe.isNull()) {
                m_d->tryCompositeFrame(sourceDevice, backKeyframe, gcFrame, gcDest, nullptr, OPACITY_OPAQUE_U8, rect, 0, st.ghost[0], false);
            }
        } else if (st.flipMode == ShiftTraceFlipMode::NextGhost) {
            KisRasterKeyframeSP forwardKeyframe = m_d->getNextFrameToComposite(keyframes, keyframeTimeFwd, false);
            if (!forwardKeyframe.isNull()) {
                m_d->tryCompositeFrame(sourceDevice, forwardKeyframe, gcFrame, gcDest, nullptr, OPACITY_OPAQUE_U8, rect, 1, st.ghost[1], false);
            }
        }
        return;
    }

    for (int offset = 1; offset <= m_d->numberOfSkins; offset++) {
        KisRasterKeyframeSP backKeyframe = m_d->getNextFrameToComposite(keyframes, keyframeTimeBck, true);
        KisRasterKeyframeSP forwardKeyframe = m_d->getNextFrameToComposite(keyframes, keyframeTimeFwd, false);

        if (!backKeyframe.isNull()) {
            const bool useST = st.enabled && offset == 1;
            const QTransform t = useST ? st.ghost[0] : QTransform();
            m_d->tryCompositeFrame(sourceDevice, backKeyframe, gcFrame, gcDest, backwardTintDevice, m_d->skinOpacity(-offset), rect, useST ? 0 : -1, t);
        }

        if (!forwardKeyframe.isNull()) {
            const bool useST = st.enabled && offset == 1;
            const QTransform t = useST ? st.ghost[1] : QTransform();
            m_d->tryCompositeFrame(sourceDevice, forwardKeyframe, gcFrame, gcDest, forwardTintDevice, m_d->skinOpacity(offset), rect, useST ? 1 : -1, t);
        }
    }

}

QRect KisOnionSkinCompositor::calculateFullExtent(const KisPaintDeviceSP device)
{
    QRect rect;

    KisRasterKeyframeChannel *channel = device->keyframeChannel();
    if (!channel) return rect;

    const Private::ShiftTraceSnapshot st = m_d->snapshotShiftTrace();

    int currentKeyTime = channel->firstKeyframeTime();

    while (channel->keyframeAt(currentKeyTime)) {
        const QRect fr = channel->frameExtents(channel->keyframeAt(currentKeyTime));
        rect |= fr;
        if (!st.ghost[0].isIdentity()) rect |= Private::mapRectSafe(st.ghost[0], fr);
        if (!st.ghost[1].isIdentity()) rect |= Private::mapRectSafe(st.ghost[1], fr);
        if (!st.prevGhost[0].isIdentity()) rect |= Private::mapRectSafe(st.prevGhost[0], fr);
        if (!st.prevGhost[1].isIdentity()) rect |= Private::mapRectSafe(st.prevGhost[1], fr);
        currentKeyTime = channel->nextKeyframeTime(currentKeyTime);
    }

    if (st.enabled || st.dirtyExtent) {
        rect |= device->defaultBounds()->bounds();
        if (!st.enabled && st.dirtyExtent) {
            QMutexLocker locker(&m_d->shiftTraceMutex);
            m_d->shiftTraceDirtyExtent = false;
        }
    }

    return rect;
}

QRect KisOnionSkinCompositor::calculateExtent(const KisPaintDeviceSP device, int time)
{
    QRect rect;
    int keyframeTimeBack;
    int keyframeTimeFwd;

    KisRasterKeyframeChannel *channel = device->keyframeChannel(); //TODO: take in channel instead of device...?

    if (!channel) { // it happens when you try to show onion skins on non-animated layer with opacity keyframes
        return rect;
    }

    const Private::ShiftTraceSnapshot st = m_d->snapshotShiftTrace();

    keyframeTimeBack = keyframeTimeFwd = time;

    for (int offset = 1; offset <= m_d->numberOfSkins; offset++) {
        if (channel->keyframeAt(keyframeTimeBack)) {
            keyframeTimeBack = channel->previousKeyframeTime(keyframeTimeBack);

            if (channel->keyframeAt(keyframeTimeBack)) {
                const QRect fr = channel->frameExtents(channel->keyframeAt(keyframeTimeBack));
                rect |= (st.enabled && offset == 1) ? Private::mapRectSafe(st.ghost[0], fr) : fr;
            }
        }

        if (channel->keyframeAt(keyframeTimeFwd)) {
            keyframeTimeFwd = channel->nextKeyframeTime(keyframeTimeFwd);

            if (channel->keyframeAt(keyframeTimeFwd)) {
                const QRect fr = channel->frameExtents(channel->keyframeAt(keyframeTimeFwd));
                rect |= (st.enabled && offset == 1) ? Private::mapRectSafe(st.ghost[1], fr) : fr;
            }
        }
    }

    return rect;
}

QRect KisOnionSkinCompositor::calculateExtent(const KisPaintDeviceSP device)
{
    KisRasterKeyframeChannel *channel = device->keyframeChannel(); //TODO: take in channel instead of device...?

    if (!channel) { // it happens when you try to show onion skins on non-animated layer with opacity keyframes
        return QRect();
    }

    return calculateExtent(device, channel->activeKeyframeTime());
}


QRect KisOnionSkinCompositor::Private::updateExtentOnFrameChange(KisRasterKeyframeChannel *channel,
                                                                 int prevActiveTime, int prevIgnoredTime,
                                                                 int nowActiveTime, int nowIgnoredTime)
{
    QRect rect;

    std::vector<int> skinsBefore;
    std::vector<int> skinsAfter;

    auto fetchSkins = [this] (KisRasterKeyframeChannel *channel, const int activeTime, int ignoredFrame) {
        std::vector<int> skinsLeft;
        std::vector<int> skinsRight;

        int keyframeTimeBck = activeTime;
        int keyframeTimeFwd = activeTime;

        auto addNextFrame = [channel, this, ignoredFrame] (int offset, int &startTime, std::vector<int> &skins, bool backwards) {
            KisRasterKeyframeSP keyframe;
            do {
                keyframe = getNextFrameToComposite(channel, startTime, backwards);
            } while (keyframe && startTime == ignoredFrame);

            if (keyframe && skinOpacity(-offset) != OPACITY_TRANSPARENT_U8) {
                skins.push_back(startTime);
            }
        };

        for (int offset = 1; offset <= numberOfSkins; offset++) {
            addNextFrame(offset, keyframeTimeBck, skinsLeft, true);
            addNextFrame(offset, keyframeTimeFwd, skinsRight, false);
        }

        std::reverse(skinsLeft.begin(), skinsLeft.end());
        skinsLeft.reserve(skinsLeft.size() + skinsRight.size());
        std::copy(skinsRight.begin(), skinsRight.end(), std::back_inserter(skinsLeft));

        return skinsLeft;
    };

    skinsBefore = fetchSkins(channel, prevActiveTime, prevIgnoredTime);
    skinsAfter = fetchSkins(channel, nowActiveTime, nowIgnoredTime);

    std::vector<int> changedSkins;

    std::set_symmetric_difference(skinsBefore.begin(), skinsBefore.end(),
                                  skinsAfter.begin(), skinsAfter.end(),
                                  std::back_inserter(changedSkins));

//    ENTER_FUNCTION() << ppVar(skinsBefore);
//    ENTER_FUNCTION() << ppVar(skinsAfter);
//    ENTER_FUNCTION() << ppVar(changedSkins);

    for (auto it = changedSkins.begin(); it != changedSkins.end(); ++it) {
        KIS_SAFE_ASSERT_RECOVER(channel->keyframeAt(*it)) { continue; }
        rect |= channel->frameExtents(channel->keyframeAt(*it));
    }

    return rect;
}

QRect KisOnionSkinCompositor::updateExtentOnAddition(const KisPaintDeviceSP device, int addedTime)
{
    QRect rect;

    KisRasterKeyframeChannel *channel = device->keyframeChannel(); //TODO: take in channel instead of device...?

    if (!channel) { // it happens when you try to show onion skins on non-animated layer with opacity keyframes
        return rect;
    }

    int currentActiveTime = channel->activeKeyframeTime();
    int prevActiveTime = -1;

    if (currentActiveTime == addedTime) {
        prevActiveTime = channel->previousKeyframeTime(currentActiveTime);
    } else {
        prevActiveTime = currentActiveTime;
    }

    rect = m_d->updateExtentOnFrameChange(channel,
                                          prevActiveTime, addedTime,
                                          currentActiveTime, -1);

    return rect;
}

void KisOnionSkinCompositor::configChanged()
{
    m_d->refreshConfig();
    Q_EMIT sigOnionSkinChanged();
}
