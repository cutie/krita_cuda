/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "AnimScrubber.h"

#include <QApplication>
#include <QCursor>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QWidget>
#include <algorithm>
#include <cmath>

#include <KConfigGroup>
#include <KSharedConfig>

#include <KisViewManager.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_canvas2.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_onion_skin_compositor.h>
#include <kis_canvas2.h>
#include <kis_keyframe_channel.h>
#include <kis_node.h>
#include <kis_time_span.h>

namespace {

QString readAnimSetting(const QString &key, const QString &def)
{
    KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
    const QString k1 = QStringLiteral("gumdrops_anim_") + key;
    if (grp.hasKey(k1)) return grp.readEntry(k1, def);
    const QString k2 = QStringLiteral("sketchbookmode_") + key;
    if (grp.hasKey(k2)) return grp.readEntry(k2, def);
    return def;
}

void writeAnimSetting(const QString &key, const QString &val)
{
    KConfigGroup grp = KSharedConfig::openConfig()->group(QString());
    grp.writeEntry(QStringLiteral("gumdrops_anim_") + key, val);
}

void collectLastKeyframe(KisNodeSP node, int &maxFrame)
{
    if (!node) return;
    if (KisKeyframeChannel *ch = node->getKeyframeChannel(KisKeyframeChannel::Raster.id(), false)) {
        const QSet<int> times = ch->allKeyframeTimes();
        for (int t : times) {
            if (t > maxFrame) maxFrame = t;
        }
    }
    KisNodeSP child = node->firstChild();
    while (child) {
        collectLastKeyframe(child, maxFrame);
        child = child->nextSibling();
    }
}

} // namespace

AnimScrubber::AnimScrubber(KisViewManager *vm, QObject *parent)
    : QObject(parent)
    , m_vm(vm)
{
    loadSettings();

    m_scrubReleaseTimer.setSingleShot(true);
    m_scrubReleaseTimer.setInterval(70);
    connect(&m_scrubReleaseTimer, &QTimer::timeout, this, &AnimScrubber::slotScrubReleaseTimeout);

    connect(&m_transportTimer, &QTimer::timeout, this, &AnimScrubber::slotTransportTick);

    m_flipTimer.setInterval(110);
    connect(&m_flipTimer, &QTimer::timeout, this, &AnimScrubber::slotFlipTick);

    if (qApp) {
        qApp->installEventFilter(this);
    }
}

AnimScrubber::~AnimScrubber()
{
    if (qApp) {
        qApp->removeEventFilter(this);
    }
    stopTransport();
    stopFlip();
}

void AnimScrubber::loadSettings()
{
    m_mode = static_cast<AnimScrubMode>(
        std::clamp(readAnimSetting(QStringLiteral("default_mode"), QStringLiteral("0")).toInt(), 0, 3));
    m_fineEnabled = (readAnimSetting(QStringLiteral("fine_control_enabled"), QStringLiteral("1")) == QLatin1String("1"));
    m_fineInvert = (readAnimSetting(QStringLiteral("fine_control_invert"), QStringLiteral("1")) == QLatin1String("1"));
    m_fineModifier = std::clamp(readAnimSetting(QStringLiteral("fine_control_modifier"), QStringLiteral("1")).toInt(), 0, 2);
    const int multPct = std::clamp(readAnimSetting(QStringLiteral("fine_control_mult"), QStringLiteral("30")).toInt(), 5, 100);
    m_fineMult = multPct / 100.0;
    const int drag = std::clamp(readAnimSetting(QStringLiteral("scrub_drag"), QStringLiteral("50")).toInt(), 10, 200);
    m_pxPerFrame = std::max(6, drag / 3);
    m_adCooldownMs = std::clamp(readAnimSetting(QStringLiteral("ad_cooldown_ms"), QStringLiteral("150")).toInt(), 30, 1500);
}

QString AnimScrubber::scrubModeName() const
{
    switch (m_mode) {
    case AnimScrubMode::Normal:      return QStringLiteral("Normal");
    case AnimScrubMode::Block:       return QStringLiteral("Block");
    case AnimScrubMode::SingleFrame: return QStringLiteral("Single");
    case AnimScrubMode::Keyframe:    return QStringLiteral("Keyframe");
    }
    return QStringLiteral("Normal");
}

void AnimScrubber::cycleScrubMode(int delta)
{
    const int cur = std::clamp(readAnimSetting(QStringLiteral("default_mode"), QStringLiteral("0")).toInt(), 0, 3);
    const int next = (cur + delta + 4) % 4;
    m_mode = static_cast<AnimScrubMode>(next);
    writeAnimSetting(QStringLiteral("default_mode"), QString::number(next));
    Q_EMIT scrubModeChanged(m_mode);
}

void AnimScrubber::setClipRangeLocked(bool locked)
{
    if (m_clipLocked == locked) return;
    m_clipLocked = locked;
    Q_EMIT clipLockChanged(m_clipLocked);
}

void AnimScrubber::toggleClipRangeLocked()
{
    setClipRangeLocked(!m_clipLocked);
}

QVector<int> AnimScrubber::activeLayerKeyframes(KisViewManager *vm)
{
    QVector<int> out;
    if (!vm || !vm->activeNode()) return out;
    KisKeyframeChannel *ch = vm->activeNode()->getKeyframeChannel(KisKeyframeChannel::Raster.id(), false);
    if (!ch) return out;
    const QSet<int> times = ch->allKeyframeTimes();
    out.reserve(times.size());
    for (int t : times) out.append(t);
    std::sort(out.begin(), out.end());
    return out;
}

int AnimScrubber::lastKeyframeAcrossAllLayers(KisImage *img)
{
    if (!img || !img->root()) return 0;
    int maxF = 0;
    collectLastKeyframe(img->root(), maxF);
    return maxF;
}

void AnimScrubber::playbackSpan(KisImage *img, int &outStart, int &outEnd)
{
    outStart = 0;
    outEnd = 0;
    if (!img || !img->animationInterface()) return;
    const KisTimeSpan active = img->animationInterface()->activePlaybackRange();
    if (active.isValid() && !active.isInfinite() && active.end() > active.start()) {
        outStart = active.start();
        outEnd = active.end();
        return;
    }
    const KisTimeSpan doc = img->animationInterface()->documentPlaybackRange();
    if (doc.isValid() && !doc.isInfinite()) {
        outStart = doc.start();
        outEnd = doc.end();
    }
}

bool AnimScrubber::isDocumentAnimated() const
{
    if (!m_vm || !m_vm->image() || !m_vm->image()->animationInterface()) return false;
    return m_vm->image()->animationInterface()->hasAnimation();
}

void AnimScrubber::effectiveRange(int &outStart, int &outEnd) const
{
    outStart = 0;
    outEnd = 0;
    if (!m_vm || !m_vm->image()) return;
    KisImage *img = m_vm->image().data();
    if (m_clipLocked) {
        playbackSpan(img, outStart, outEnd);
        return;
    }
    int ps = 0, pe = 0;
    playbackSpan(img, ps, pe);
    const int lastKey = lastKeyframeAcrossAllLayers(img);
    outStart = 0;
    outEnd = (lastKey > 0) ? lastKey : pe;
}

void AnimScrubber::seekToFrame(int frame)
{
    if (!m_vm || !m_vm->image() || !m_vm->image()->animationInterface()) return;
    KisImageAnimationInterface *anim = m_vm->image()->animationInterface();
    if (frame < 0) frame = 0;

    if (m_clipLocked) {
        int start = 0, end = 0;
        playbackSpan(m_vm->image().data(), start, end);
        if (end > start) {
            if (m_mode == AnimScrubMode::Block) {
                frame = std::clamp(frame, start, end);
            } else {
                const int span = end - start + 1;
                frame = start + (((frame - start) % span) + span) % span;
            }
        }
    }

    if (anim->currentUITime() != frame) {
        anim->switchCurrentTimeAsync(frame, KisImageAnimationInterface::STAO_NONE);
    }
}

void AnimScrubber::stepFrame(int delta)
{
    if (!m_vm || !m_vm->image() || !m_vm->image()->animationInterface() || delta == 0) return;
    // Always stay synced with Xsheet Docker's stepping-mode selector
    m_mode = static_cast<AnimScrubMode>(
        std::clamp(readAnimSetting(QStringLiteral("default_mode"), QStringLiteral("0")).toInt(), 0, 3));
    KisImageAnimationInterface *anim = m_vm->image()->animationInterface();
    const int cur = anim->currentUITime();
    int start = 0, end = 0;
    effectiveRange(start, end);

    if (m_mode == AnimScrubMode::Keyframe) {
        const QVector<int> keys = activeLayerKeyframes(m_vm);
        if (!keys.isEmpty()) {
            if (delta > 0) {
                for (int k : keys) {
                    if (m_clipLocked && (k < start || k > end)) continue;
                    if (k > cur) { seekToFrame(k); return; }
                }
                if (m_clipLocked) {
                    for (int k : keys) {
                        if (k >= start && k <= end) { seekToFrame(k); return; }
                    }
                }
            } else {
                for (int i = keys.size() - 1; i >= 0; --i) {
                    const int k = keys[i];
                    if (m_clipLocked && (k < start || k > end)) continue;
                    if (k < cur) { seekToFrame(k); return; }
                }
                if (m_clipLocked) {
                    for (int i = keys.size() - 1; i >= 0; --i) {
                        if (keys[i] >= start && keys[i] <= end) { seekToFrame(keys[i]); return; }
                    }
                }
            }
            return;
        }
    }

    if (m_mode == AnimScrubMode::Block) {
        int target = cur + delta;
        if (end > start) {
            target = std::clamp(target, start, end);
        } else {
            target = std::max(0, target);
        }
        if (anim->currentUITime() != target) {
            anim->switchCurrentTimeAsync(target, KisImageAnimationInterface::STAO_NONE);
        }
        return;
    }

    // Normal & SingleFrame: wrap within effective range
    if (end > start) {
        const int span = end - start + 1;
        const int pos = std::clamp(cur, start, end);
        const int next = start + (((pos - start + delta) % span) + span) % span;
        if (anim->currentUITime() != next) {
            anim->switchCurrentTimeAsync(next, KisImageAnimationInterface::STAO_NONE);
        }
        return;
    }

    seekToFrame(cur + delta);
}

void AnimScrubber::toggleReversePlay()
{
    toggleTransport(false);
}

void AnimScrubber::togglePingPongPlay()
{
    toggleTransport(true);
}

void AnimScrubber::stopTransport()
{
    m_transportTimer.stop();
}

void AnimScrubber::toggleTransport(bool pingPong)
{
    if (m_transportTimer.isActive()) {
        const bool same = (m_transportPingPong == pingPong);
        m_transportTimer.stop();
        if (same) return;
    }

    if (!isDocumentAnimated()) return;
    int start = 0, end = 0;
    playbackSpan(m_vm->image().data(), start, end);
    if (end <= start) return;

    if (m_vm->actionManager()) {
        if (KisAction *stopAct = m_vm->actionManager()->actionByName(QStringLiteral("stop_playback"))) {
            stopAct->trigger();
        }
    }

    m_transportPingPong = pingPong;
    m_transportDir = -1;
    const int fps = std::max(1, m_vm->image()->animationInterface()->framerate());
    m_transportTimer.start(std::max(1, 1000 / fps));
}

void AnimScrubber::slotTransportTick()
{
    if (!isDocumentAnimated()) {
        m_transportTimer.stop();
        return;
    }
    int start = 0, end = 0;
    playbackSpan(m_vm->image().data(), start, end);
    if (end <= start) {
        m_transportTimer.stop();
        return;
    }
    KisImageAnimationInterface *anim = m_vm->image()->animationInterface();
    const int cur = anim->currentUITime();
    int next = cur + m_transportDir;

    if (m_transportPingPong) {
        if (next < start) {
            m_transportDir = 1;
            next = std::min(end, start + 1);
        } else if (next > end) {
            m_transportDir = -1;
            next = std::max(start, end - 1);
        }
    } else {
        if (next < start) next = end;
        else if (next > end) next = start;
    }

    anim->switchCurrentTimeAsync(next, KisImageAnimationInterface::STAO_NONE);
}

void AnimScrubber::startFlip()
{
    if (m_flipping || !isDocumentAnimated()) return;
    KisImageAnimationInterface *anim = m_vm->image()->animationInterface();
    m_flipReturnFrame = anim->currentUITime();

    const QVector<int> keys = activeLayerKeyframes(m_vm);
    m_flipFrames.clear();
    for (int i = keys.size() - 1; i >= 0 && m_flipFrames.size() < 4; --i) {
        if (keys[i] <= m_flipReturnFrame) {
            m_flipFrames.prepend(keys[i]);
        }
    }
    if (m_flipFrames.size() < 2) return;

    m_flipping = true;
    m_flipIdx = 0;
    anim->switchCurrentTimeAsync(m_flipFrames[0], KisImageAnimationInterface::STAO_NONE);
    m_flipTimer.start();
}

void AnimScrubber::stopFlip()
{
    if (!m_flipping) return;
    m_flipping = false;
    m_flipTimer.stop();
    if (m_vm && m_vm->image() && m_vm->image()->animationInterface()) {
        m_vm->image()->animationInterface()->switchCurrentTimeAsync(
            m_flipReturnFrame, KisImageAnimationInterface::STAO_NONE);
    }
}

void AnimScrubber::slotFlipTick()
{
    if (!m_flipping || m_flipFrames.isEmpty() || !isDocumentAnimated()) {
        stopFlip();
        return;
    }
    m_flipIdx = (m_flipIdx + 1) % m_flipFrames.size();
    m_vm->image()->animationInterface()->switchCurrentTimeAsync(
        m_flipFrames[m_flipIdx], KisImageAnimationInterface::STAO_NONE);
}

bool AnimScrubber::matchesActionKey(const QEvent *ev, const QString &actionName) const
{
    if (!m_vm || !m_vm->actionManager()) return false;
    KisAction *a = m_vm->actionManager()->actionByName(actionName);
    if (!a) return false;
    const auto *ke = static_cast<const QKeyEvent *>(ev);
    const QList<QKeySequence> seqs = a->shortcuts();
    for (const QKeySequence &s : seqs) {
        if (s.count() == 1 && s[0].key() == ke->key()) {
            return true;
        }
    }
    return false;
}

void AnimScrubber::beginScrub()
{
    if (!isDocumentAnimated()) return;
    m_scrubReleaseTimer.stop();
    if (m_scrubbing) return;
    stopTransport();
    m_scrubbing = true;
    m_accumPx = 0.0;
    m_lastCursor = QCursor::pos();
    m_scrubStartCursor = m_lastCursor;
    m_liveOnionStrength = 1.0f;
    m_liveOnionBias = 0.0f;
    m_hasTiltAnchor = false;
    m_tiltAnchor = 0.0;
    m_tiltRangeDeg = std::clamp(readAnimSetting(QStringLiteral("tilt_range"), QStringLiteral("25")).toDouble(), 2.0, 60.0);
    m_tiltThresholdDeg = std::clamp(readAnimSetting(QStringLiteral("tilt_threshold"), QStringLiteral("3")).toDouble(), 0.0, 15.0);
}

void AnimScrubber::endScrub()
{
    m_scrubbing = false;
    m_accumPx = 0.0;
    m_hasTiltAnchor = false;
    if (KisOnionSkinCompositor::instance()->liveOnionGestureActive()) {
        KisOnionSkinCompositor::instance()->setLiveOnionGesture(false, 1.0f, 0.0f);
        if (m_vm && m_vm->canvasBase()) {
            m_vm->canvasBase()->updateCanvas();
        }
    }
}

void AnimScrubber::slotScrubReleaseTimeout()
{
    endScrub();
}

void AnimScrubber::handleScrubMove(const QPoint &globalPos)
{
    // Ignore cursor jitter briefly right after an A/D step
    if (m_lastStepTimer.isValid() && m_lastStepTimer.elapsed() < m_adCooldownMs) {
        m_lastCursor = globalPos;
        m_accumPx = 0.0;
        return;
    }

    const int dx = globalPos.x() - m_lastCursor.x();
    m_lastCursor = globalPos;
    if (dx == 0) return;

    double speed = 1.0;
    if (m_fineEnabled) {
        const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
        bool modHeld = false;
        if (m_fineModifier == 0) modHeld = bool(mods & Qt::ShiftModifier);
        else if (m_fineModifier == 1) modHeld = bool(mods & Qt::ControlModifier);
        else modHeld = bool(mods & Qt::AltModifier);
        const bool fine = m_fineInvert ? !modHeld : modHeld;
        if (fine) speed = m_fineMult;
    }

    m_accumPx += dx * speed;
    const double stepPx = std::max(4.0, double(m_pxPerFrame));
    if (std::abs(m_accumPx) >= stepPx) {
        const int frames = int(m_accumPx / stepPx);
        m_accumPx -= frames * stepPx;
        stepFrame(frames);
    }
}

bool AnimScrubber::eventFilter(QObject * /*obj*/, QEvent *ev)
{
    const QEvent::Type t = ev->type();

    // Fast path: reject non-input events in ~2 ns
    const bool isKey = (t == QEvent::KeyPress || t == QEvent::KeyRelease || t == QEvent::ShortcutOverride);
    const bool isMove = (t == QEvent::MouseMove || t == QEvent::TabletMove);
    if (!isKey && !isMove) {
        return false;
    }

    if (isMove) {
        if (m_scrubbing) {
            const QPoint gp = QCursor::pos();
            // Vertical drag adjusts live GL onion-skin strength (UP = stronger, DOWN = weaker)
            const int totalDy = m_scrubStartCursor.y() - gp.y();
            bool onionChanged = false;
            const float nextStrength = qBound(0.0f, 1.0f + float(totalDy) / 180.0f, 2.5f);
            if (qAbs(nextStrength - m_liveOnionStrength) >= 0.01f) {
                m_liveOnionStrength = nextStrength;
                onionChanged = true;
            }
            // Pen xTilt shifts past/future onion-skin balance (-1 = past, +1 = future)
            if (t == QEvent::TabletMove) {
                auto *te = static_cast<QTabletEvent *>(ev);
                const double xt = te->xTilt();
                if (!m_hasTiltAnchor) {
                    m_hasTiltAnchor = true;
                    m_tiltAnchor = xt;
                } else {
                    const double rawDelta = xt - m_tiltAnchor;
                    const double delta = (std::abs(rawDelta) < m_tiltThresholdDeg) ? 0.0 : rawDelta;
                    const float nextBias = (m_tiltRangeDeg > 0.0)
                        ? qBound(-1.0f, float(delta / m_tiltRangeDeg), 1.0f)
                        : 0.0f;
                    if (qAbs(nextBias - m_liveOnionBias) >= 0.02f) {
                        m_liveOnionBias = nextBias;
                        onionChanged = true;
                    }
                }
            }
            if (onionChanged) {
                KisOnionSkinCompositor::instance()->setLiveOnionGesture(true, m_liveOnionStrength, m_liveOnionBias);
                if (m_vm && m_vm->canvasBase()) {
                    m_vm->canvasBase()->updateCanvas();
                }
            }
            handleScrubMove(gp);
            return true;
        }
        return false;
    }

    // Key events: only intercept when active document is animated & cursor is over canvas
    if (!m_scrubbing && !m_flipping) {
        if (t != QEvent::KeyPress && t != QEvent::ShortcutOverride) return false;
        if (!isDocumentAnimated()) return false;
        QWidget *cw = (m_vm && m_vm->canvasBase()) ? m_vm->canvasBase()->canvasWidget() : nullptr;
        if (!cw || !cw->isVisible()) return false;
        if (!cw->rect().contains(cw->mapFromGlobal(QCursor::pos()))) return false;
    }

    auto *ke = static_cast<QKeyEvent *>(ev);

    if (matchesActionKey(ev, QStringLiteral("anim_timeline_scrub"))) {
        if (t == QEvent::KeyPress || t == QEvent::ShortcutOverride) {
            m_scrubReleaseTimer.stop();
            if (!m_scrubbing) beginScrub();
            ev->accept();
            return true;
        }
        if (t == QEvent::KeyRelease && !ke->isAutoRepeat()) {
            m_scrubReleaseTimer.start();
            return false;
        }
    }

    if (matchesActionKey(ev, QStringLiteral("anim_flip"))) {
        if ((t == QEvent::KeyPress || t == QEvent::ShortcutOverride) && !ke->isAutoRepeat()) {
            startFlip();
            ev->accept();
            return true;
        }
        if (t == QEvent::KeyRelease && !ke->isAutoRepeat()) {
            stopFlip();
            return false;
        }
    }

    // A / D step-frame while scrubbing (intercept ShortcutOverride too so D doesn't trigger HoverPan)
    if (m_scrubbing && (t == QEvent::ShortcutOverride || t == QEvent::KeyPress)) {
        const bool back = matchesActionKey(ev, QStringLiteral("anim_scrub_step_back")) || ke->key() == Qt::Key_A;
        const bool fwd  = matchesActionKey(ev, QStringLiteral("anim_scrub_step_forward")) || ke->key() == Qt::Key_D;
        if (back || fwd) {
            ev->accept();
            m_scrubReleaseTimer.stop();
            if (t == QEvent::ShortcutOverride) {
                m_mode = static_cast<AnimScrubMode>(
                    std::clamp(readAnimSetting(QStringLiteral("default_mode"), QStringLiteral("0")).toInt(), 0, 3));
                // SingleFrame steps once per tap (no hold-repeat);
                // Normal, Block, and Keyframe repeat while held, pacing repeats
                // so the in-flight frame actually finishes rendering instead of
                // being starved/cancelled on every X11 key-repeat tick.
                const bool isRepeat = ke->isAutoRepeat();
                bool frameReady = true;
                if (isRepeat && m_vm && m_vm->image()) {
                    KisImageSP img = m_vm->image();
                    frameReady = img->isIdle(true);
                }
                if ((!isRepeat || (m_mode != AnimScrubMode::SingleFrame && frameReady))) {
                    m_lastStepTimer.start();
                    m_accumPx = 0.0;
                    m_lastCursor = QCursor::pos();
                    stepFrame(fwd ? 1 : -1);
                }
            }
            return true;
        }
    }

    return false;
}
