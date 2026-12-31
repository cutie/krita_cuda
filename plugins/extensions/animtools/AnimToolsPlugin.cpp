/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "AnimToolsPlugin.h"
#include "AnimScrubber.h"
#include "AnimShiftTrace.h"
#include "AnimTimelineRuler.h"

#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QTimer>
#include <klocalizedstring.h>
#include <kpluginfactory.h>

#include <KisLevelCast.h>
#include <KisSpriteLayer.h>
#include <KisView.h>
#include <KisViewManager.h>
#include <KisXsheetTimingOps.h>
#include <kis_action.h>
#include <kis_action_manager.h>
#include <kis_canvas2.h>
#include <kis_coordinates_converter.h>
#include <kis_group_layer.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_keyframe_channel.h>
#include <kis_node.h>
#include <kis_node_manager.h>
#include <kis_paint_layer.h>
#include <kis_time_span.h>

K_PLUGIN_FACTORY_WITH_JSON(AnimToolsPluginFactory, "kritaanimtools.json",
                           registerPlugin<AnimToolsPlugin>();)

AnimToolsPlugin::AnimToolsPlugin(QObject *parent, const QVariantList &)
    : KisActionPlugin(parent)
{
    m_scrubber = new AnimScrubber(viewManager(), this);
    m_shiftTrace = new AnimShiftTrace(viewManager(), this);
    ensureRuler();

    // Core hold-key actions (connect triggered AND handle in AnimScrubber::eventFilter)
    KisAction *scrubAct = createAction(QStringLiteral("anim_timeline_scrub"));
    connect(scrubAct, &KisAction::triggered, m_scrubber, &AnimScrubber::beginScrub);

    KisAction *flipAct = createAction(QStringLiteral("anim_flip"));
    connect(flipAct, &KisAction::triggered, m_scrubber, &AnimScrubber::startFlip);

    auto bind = [&](const QString &name, auto slot) {
        KisAction *a = createAction(name);
        connect(a, &KisAction::triggered, this, slot);
    };

    bind(QStringLiteral("anim_cycle_scrub_mode_next"), &AnimToolsPlugin::slotCycleScrubNext);
    bind(QStringLiteral("anim_cycle_scrub_mode_prev"), &AnimToolsPlugin::slotCycleScrubPrev);
    bind(QStringLiteral("anim_toggle_onion_skins"), &AnimToolsPlugin::slotToggleOnion);
    bind(QStringLiteral("anim_cycle_onion_prev"), &AnimToolsPlugin::slotToggleOnion);
    bind(QStringLiteral("anim_play_reverse"), &AnimToolsPlugin::slotToggleReversePlay);
    bind(QStringLiteral("anim_play_pingpong"), &AnimToolsPlugin::slotTogglePingPongPlay);
    bind(QStringLiteral("anim_reset_start_end_frames"), &AnimToolsPlugin::slotResetStartEnd);
    bind(QStringLiteral("anim_set_clip_start"), &AnimToolsPlugin::slotSetClipStart);
    bind(QStringLiteral("anim_set_clip_end"), &AnimToolsPlugin::slotSetClipEnd);
    bind(QStringLiteral("anim_first_frame_toggle_locks"), &AnimToolsPlugin::slotFirstFrameToggleLocks);
    bind(QStringLiteral("anim_toggle_clip_range_lock"), &AnimToolsPlugin::slotToggleClipLock);
    bind(QStringLiteral("anim_add_frame"), &AnimToolsPlugin::slotAddFrame);
    bind(QStringLiteral("anim_duplicate_frame"), &AnimToolsPlugin::slotDuplicateFrame);
    bind(QStringLiteral("anim_toggle_frame_lock"), &AnimToolsPlugin::slotToggleFrameLock);
    bind(QStringLiteral("anim_toggle_timeline_ruler"), &AnimToolsPlugin::slotToggleRuler);
    bind(QStringLiteral("anim_scrub_step_back"), &AnimToolsPlugin::slotStepBack);
    bind(QStringLiteral("anim_scrub_step_forward"), &AnimToolsPlugin::slotStepForward);

    bind(QStringLiteral("anim_shift_trace_toggle"), &AnimToolsPlugin::slotShiftTraceToggle);
    bind(QStringLiteral("anim_shift_trace_edit"), &AnimToolsPlugin::slotShiftTraceEdit);
    bind(QStringLiteral("anim_shift_trace_reset"), &AnimToolsPlugin::slotShiftTraceReset);
    bind(QStringLiteral("anim_shift_trace_flip_prev"), &AnimToolsPlugin::slotShiftTraceFlipPrev);
    bind(QStringLiteral("anim_shift_trace_flip_next"), &AnimToolsPlugin::slotShiftTraceFlipNext);

    connect(createAction(QStringLiteral("anim_xsheet_step_1")), &KisAction::triggered, this, [this]() { slotXsheetStep(1); });
    connect(createAction(QStringLiteral("anim_xsheet_step_2")), &KisAction::triggered, this, [this]() { slotXsheetStep(2); });
    connect(createAction(QStringLiteral("anim_xsheet_step_3")), &KisAction::triggered, this, [this]() { slotXsheetStep(3); });
    bind(QStringLiteral("anim_xsheet_reverse"), &AnimToolsPlugin::slotXsheetReverse);
    bind(QStringLiteral("anim_xsheet_swing"), &AnimToolsPlugin::slotXsheetSwing);
    bind(QStringLiteral("anim_xsheet_cycle"), &AnimToolsPlugin::slotXsheetCycle);

    bind(QStringLiteral("anim_exit_level_view"), &AnimToolsPlugin::slotExitLevelView);
    bind(QStringLiteral("anim_toggle_level_view"), &AnimToolsPlugin::slotToggleLevelView);

    connect(KisLevelViewController::instance(), &KisLevelViewController::sigLevelViewChanged,
            this, [this](bool, KisNodeSP, int) { refreshLevelViewBanner(); });

    for (int i = 1; i <= 9; ++i) {
        KisAction *a = createAction(QStringLiteral("anim_go_to_keyframe_%1").arg(i));
        connect(a, &KisAction::triggered, this, [this, i]() { jumpToKeyframeIndex(i); });
    }

    if (viewManager()) {
        connect(viewManager(), &KisViewManager::viewChanged,
                this, &AnimToolsPlugin::slotViewChanged);
        if (viewManager()->nodeManager()) {
            connect(viewManager()->nodeManager(), &KisNodeManager::sigNodeActivated,
                    this, &AnimToolsPlugin::slotActiveNodeChanged);
        }
    }

    QTimer::singleShot(500, this, &AnimToolsPlugin::slotViewChanged);
}

AnimToolsPlugin::~AnimToolsPlugin()
{
    if (m_bannerCanvasWidget) {
        m_bannerCanvasWidget->removeEventFilter(this);
    }
    if (m_levelBanner) {
        delete m_levelBanner.data();
    }
    if (m_ruler) {
        delete m_ruler.data();
    }
}

AnimTimelineRuler *AnimToolsPlugin::ensureRuler()
{
    if (!m_ruler) {
        m_ruler = new AnimTimelineRuler(viewManager(), m_scrubber);
        connect(m_ruler, &AnimTimelineRuler::requestSetClipStart, this, &AnimToolsPlugin::slotSetClipStart);
        connect(m_ruler, &AnimTimelineRuler::requestSetClipEnd, this, &AnimToolsPlugin::slotSetClipEnd);
        connect(m_ruler, &AnimTimelineRuler::requestToggleOnion, this, &AnimToolsPlugin::slotToggleOnion);
        connect(m_ruler, &AnimTimelineRuler::requestToggleClipLock, this, &AnimToolsPlugin::slotToggleClipLock);
        connect(m_ruler, &AnimTimelineRuler::requestTogglePlay, this, [this]() {
            m_scrubber->stopTransport();
            if (viewManager() && viewManager()->actionManager()) {
                if (KisAction *a = viewManager()->actionManager()->actionByName(QStringLiteral("toggle_playback"))) {
                    a->trigger();
                }
            }
        });
    }
    return m_ruler.data();
}

void AnimToolsPlugin::slotViewChanged()
{
    if (!viewManager()) return;
    KisImage *img = viewManager()->image().data();
    if (img) {
        ensureRuler()->attachToImage(img);
    } else if (m_ruler) {
        m_ruler->attachToImage(nullptr);
    }
    applyFrameLockState(viewManager()->activeNode());
    if (m_shiftTrace) {
        m_shiftTrace->refreshHud();
    }
    refreshLevelViewBanner();
}

void AnimToolsPlugin::slotActiveNodeChanged(KisNodeSP node)
{
    applyFrameLockState(node);
    if (m_ruler) {
        m_ruler->refreshNow();
    }
}

void AnimToolsPlugin::applyFrameLockState(KisNodeSP node)
{
    const bool locked = node && m_lockedLayers.contains(node->uuid());
    if (m_ruler) {
        m_ruler->setFrameLocked(locked);
    }

    if (!viewManager() || !viewManager()->actionManager()) return;
    KisActionManager *am = viewManager()->actionManager();
    static const QStringList kGatedActions = {
        QStringLiteral("add_blank_frame"),
        QStringLiteral("add_duplicate_frame"),
        QStringLiteral("remove_frames"),
        QStringLiteral("remove_frames_and_pull"),
        QStringLiteral("cut_columns_to_clipboard")
    };
    for (const QString &name : kGatedActions) {
        if (KisAction *a = am->actionByName(name)) {
            a->setEnabled(!locked);
        }
    }
}

void AnimToolsPlugin::slotCycleScrubNext()
{
    m_scrubber->cycleScrubMode(1);
}

void AnimToolsPlugin::slotCycleScrubPrev()
{
    m_scrubber->cycleScrubMode(-1);
}

void AnimToolsPlugin::slotToggleOnion()
{
    if (!viewManager() || !viewManager()->actionManager()) return;
    if (KisAction *a = viewManager()->actionManager()->actionByName(QStringLiteral("toggle_onion_skin"))) {
        a->trigger();
    }
    if (KisPaintLayer *pl = dynamic_cast<KisPaintLayer *>(viewManager()->activeNode().data())) {
        if (m_ruler) {
            m_ruler->setOnionBadge(pl->onionSkinEnabled() ? QStringLiteral("ONION") : QString());
        }
    }
}

void AnimToolsPlugin::slotToggleReversePlay()
{
    m_scrubber->toggleReversePlay();
}

void AnimToolsPlugin::slotTogglePingPongPlay()
{
    m_scrubber->togglePingPongPlay();
}

void AnimToolsPlugin::slotResetStartEnd()
{
    if (!viewManager() || !viewManager()->image() || !viewManager()->image()->animationInterface()) return;
    KisImage *img = viewManager()->image().data();
    const int lastKey = std::max(1, AnimScrubber::lastKeyframeAcrossAllLayers(img));
    img->animationInterface()->setDocumentRange(KisTimeSpan::fromTimeToTime(0, lastKey));
    m_scrubber->setClipRangeLocked(false);
    if (m_ruler) m_ruler->refreshNow();
}

void AnimToolsPlugin::slotSetClipStart()
{
    if (!viewManager() || !viewManager()->image() || !viewManager()->image()->animationInterface()) return;
    KisImageAnimationInterface *anim = viewManager()->image()->animationInterface();
    const int cur = anim->currentUITime();
    int start = 0, end = 0;
    AnimScrubber::playbackSpan(viewManager()->image().data(), start, end);
    if (end < cur) end = cur;
    anim->setDocumentRange(KisTimeSpan::fromTimeToTime(cur, end));
    m_scrubber->setClipRangeLocked(true);
    if (m_ruler) m_ruler->refreshNow();
}

void AnimToolsPlugin::slotSetClipEnd()
{
    if (!viewManager() || !viewManager()->image() || !viewManager()->image()->animationInterface()) return;
    KisImageAnimationInterface *anim = viewManager()->image()->animationInterface();
    const int cur = anim->currentUITime();
    int start = 0, end = 0;
    AnimScrubber::playbackSpan(viewManager()->image().data(), start, end);
    if (start > cur) start = cur;
    anim->setDocumentRange(KisTimeSpan::fromTimeToTime(start, cur));
    m_scrubber->setClipRangeLocked(true);
    if (m_ruler) m_ruler->refreshNow();
}

void AnimToolsPlugin::slotFirstFrameToggleLocks()
{
    if (!viewManager() || !viewManager()->image() || !viewManager()->image()->animationInterface()) return;
    KisImage *img = viewManager()->image().data();
    KisImageAnimationInterface *anim = img->animationInterface();

    if (m_scrubber->isClipRangeLocked()) {
        AnimScrubber::playbackSpan(img, m_savedClipStart, m_savedClipEnd);
        m_hasSavedClipRange = true;
        const int lastKey = std::max(1, AnimScrubber::lastKeyframeAcrossAllLayers(img));
        anim->setDocumentRange(KisTimeSpan::fromTimeToTime(0, lastKey));
        m_scrubber->setClipRangeLocked(false);
        m_scrubber->seekToFrame(0);
    } else if (m_hasSavedClipRange && m_savedClipEnd >= m_savedClipStart) {
        anim->setDocumentRange(KisTimeSpan::fromTimeToTime(m_savedClipStart, m_savedClipEnd));
        m_scrubber->setClipRangeLocked(true);
        m_scrubber->seekToFrame(m_savedClipStart);
    } else {
        int start = 0, end = 0;
        AnimScrubber::playbackSpan(img, start, end);
        m_scrubber->seekToFrame(start);
    }
    if (m_ruler) m_ruler->refreshNow();
}

void AnimToolsPlugin::slotToggleClipLock()
{
    m_scrubber->toggleClipRangeLocked();
}

void AnimToolsPlugin::slotAddFrame()
{
    if (!viewManager() || !viewManager()->actionManager()) return;
    if (KisNodeSP node = viewManager()->activeNode()) {
        if (m_lockedLayers.contains(node->uuid())) return;
    }
    if (KisAction *a = viewManager()->actionManager()->actionByName(QStringLiteral("add_blank_frame"))) {
        a->trigger();
    }
    if (m_ruler) m_ruler->refreshNow();
}

void AnimToolsPlugin::slotDuplicateFrame()
{
    if (!viewManager() || !viewManager()->actionManager()) return;
    KisNodeSP node = viewManager()->activeNode();
    if (!node || m_lockedLayers.contains(node->uuid())) return;
    // Refuse to silently convert a non-animated layer into an animated one
    if (!node->isAnimated()) return;
    if (KisAction *a = viewManager()->actionManager()->actionByName(QStringLiteral("add_duplicate_frame"))) {
        a->trigger();
    }
    if (m_ruler) m_ruler->refreshNow();
}

void AnimToolsPlugin::slotToggleFrameLock()
{
    if (!viewManager()) return;
    KisNodeSP node = viewManager()->activeNode();
    if (!node) return;
    const QUuid id = node->uuid();
    if (m_lockedLayers.contains(id)) {
        m_lockedLayers.remove(id);
    } else {
        m_lockedLayers.insert(id);
    }
    applyFrameLockState(node);
}

void AnimToolsPlugin::slotToggleRuler()
{
    ensureRuler()->toggleRuler();
}

void AnimToolsPlugin::slotStepBack()
{
    m_scrubber->stepFrame(-1);
}

void AnimToolsPlugin::slotStepForward()
{
    m_scrubber->stepFrame(1);
}

void AnimToolsPlugin::jumpToKeyframeIndex(int oneBasedIndex)
{
    const QVector<int> keys = AnimScrubber::activeLayerKeyframes(viewManager());
    if (oneBasedIndex >= 1 && oneBasedIndex <= keys.size()) {
        m_scrubber->seekToFrame(keys[oneBasedIndex - 1]);
    }
}

void AnimToolsPlugin::slotShiftTraceToggle()
{
    if (m_shiftTrace) m_shiftTrace->toggleEnabled();
}

void AnimToolsPlugin::slotShiftTraceEdit()
{
    if (m_shiftTrace) m_shiftTrace->toggleEditMode();
}

void AnimToolsPlugin::slotShiftTraceReset()
{
    if (m_shiftTrace) m_shiftTrace->resetAll();
}

void AnimToolsPlugin::slotShiftTraceFlipPrev()
{
    if (m_shiftTrace) m_shiftTrace->toggleFlipPrev();
}

void AnimToolsPlugin::slotShiftTraceFlipNext()
{
    if (m_shiftTrace) m_shiftTrace->toggleFlipNext();
}

bool AnimToolsPlugin::activeClipRange(int &outStart, int &outEnd) const
{
    if (!viewManager() || !viewManager()->image()) return false;
    AnimScrubber::playbackSpan(viewManager()->image().data(), outStart, outEnd);
    return outEnd >= outStart;
}

void AnimToolsPlugin::slotXsheetStep(int step)
{
    int s = 0, e = 0;
    if (!activeClipRange(s, e)) return;
    KisNodeSP node = viewManager()->activeNode();
    if (!node || m_lockedLayers.contains(node->uuid())) return;
    KisXsheetTimingOps::runReframeOnStep(viewManager()->image(), node, s, e, step);
    if (m_ruler) m_ruler->refreshNow();
}

void AnimToolsPlugin::slotXsheetReverse()
{
    int s = 0, e = 0;
    if (!activeClipRange(s, e)) return;
    KisNodeSP node = viewManager()->activeNode();
    if (!node || m_lockedLayers.contains(node->uuid())) return;
    KisXsheetTimingOps::runReverseFrames(viewManager()->image(), node, s, e);
    if (m_ruler) m_ruler->refreshNow();
}

void AnimToolsPlugin::slotXsheetSwing()
{
    int s = 0, e = 0;
    if (!activeClipRange(s, e)) return;
    KisNodeSP node = viewManager()->activeNode();
    if (!node || m_lockedLayers.contains(node->uuid())) return;
    KisXsheetTimingOps::runSwingFrames(viewManager()->image(), node, s, e);
    if (m_ruler) m_ruler->refreshNow();
}

void AnimToolsPlugin::slotXsheetCycle()
{
    int s = 0, e = 0;
    if (!activeClipRange(s, e)) return;
    KisNodeSP node = viewManager()->activeNode();
    if (!node || m_lockedLayers.contains(node->uuid())) return;
    KisXsheetTimingOps::runCycleFrames(viewManager()->image(), node, s, e, 1);
    if (m_ruler) m_ruler->refreshNow();
}

void AnimToolsPlugin::slotExitLevelView()
{
    if (!viewManager() || !viewManager()->image()) return;
    if (KisLevelViewController::instance()->isInLevelView(viewManager()->image())) {
        KisLevelViewController::instance()->exitLevelView(viewManager(), true);
    }
}

void AnimToolsPlugin::slotToggleLevelView()
{
    if (!viewManager() || !viewManager()->image()) return;
    KisImageSP img = viewManager()->image();
    auto *ctrl = KisLevelViewController::instance();
    if (ctrl->isInLevelView(img)) {
        ctrl->exitLevelView(viewManager(), true);
        return;
    }
    KisNodeSP active = viewManager()->activeNode();
    if (!active) return;

    // 1. Exposed Level or Sub-Xsheet column: step straight into it
    if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(active.data())) {
        if (KisNodeSP set = sp->drawingSet()) {
            const int curTime = img->animationInterface() ? img->animationInterface()->currentUITime() : 0;
            const int d = sp->drawingAt(curTime);
            ctrl->enterLevelView(viewManager(), set, qMax(0, d));
            return;
        }
    }

    // 2. Normal scene Group Layer: collapse it into a Sub-Xsheet and step inside it!
    if (qobject_cast<KisGroupLayer *>(active.data()) &&
        active != img->root() &&
        !KisLevelCast::isLevelsRoot(active.data()) &&
        !KisLevelCast::isInsideLevelsRoot(active.data())) {
        const QString grpName = active->name().trimmed().isEmpty() ? i18n("Sub-Xsheet") : active->name();
        if (KisNodeSP exposed = KisLevelCast::collapseToSubXsheet(img, {active}, grpName)) {
            if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(exposed.data())) {
                if (KisNodeSP sub = sp->drawingSet()) {
                    KisViewManager *vm = viewManager();
                    QTimer::singleShot(0, this, [vm, sub]() {
                        KisLevelViewController::instance()->enterLevelView(vm, sub, 0);
                    });
                }
            }
        }
    }
}

bool AnimToolsPlugin::eventFilter(QObject *obj, QEvent *ev)
{
    if (obj == m_bannerCanvasWidget.data()) {
        if (ev->type() == QEvent::Resize) {
            positionLevelViewBanner();
            if (m_refBgOverlay) {
                m_refBgOverlay->setGeometry(m_bannerCanvasWidget->rect());
                m_refBgOverlay->update();
            }
        } else if (m_refBgEnabled && m_refBgOverlay && m_refBgOverlay->isVisible() &&
                   (ev->type() == QEvent::Paint || ev->type() == QEvent::Wheel ||
                    ev->type() == QEvent::MouseMove || ev->type() == QEvent::TabletMove)) {
            m_refBgOverlay->update();
        }
    }
    return KisActionPlugin::eventFilter(obj, ev);
}

namespace {
class RefBgOverlayWidget : public QWidget
{
public:
    RefBgOverlayWidget(KisViewManager *vm, QWidget *parent)
        : QWidget(parent), m_vm(vm)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setAttribute(Qt::WA_TranslucentBackground, true);
        setAttribute(Qt::WA_NoSystemBackground, true);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        if (!m_vm || !m_vm->image() || !m_vm->canvasBase()) return;
        const QImage snap = KisLevelViewController::instance()->parentSnapshot(m_vm->image());
        if (snap.isNull()) return;
        const KisCoordinatesConverter *conv = m_vm->canvasBase()->coordinatesConverter();
        if (!conv) return;

        QPainter p(this);
        p.setOpacity(0.30);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        p.setTransform(conv->imageToWidgetTransform());
        p.drawImage(m_vm->image()->bounds(), snap);
    }

private:
    QPointer<KisViewManager> m_vm;
};
} // namespace

void AnimToolsPlugin::positionLevelViewBanner()
{
    if (!m_levelBanner) return;
    QWidget *host = m_levelBanner->parentWidget();
    if (!host) return;
    m_levelBanner->adjustSize();
    const int x = qMax(8, (host->width() - m_levelBanner->width()) / 2);
    m_levelBanner->move(x, 12);
    m_levelBanner->raise();
}

void AnimToolsPlugin::refreshLevelViewBanner()
{
    if (m_refreshingBanner) return;
    m_refreshingBanner = true;

    KisImageSP img = viewManager() ? KisImageSP(viewManager()->image()) : KisImageSP();
    KisCanvas2 *canvas = viewManager() ? viewManager()->canvasBase() : nullptr;
    QWidget *cw = canvas ? canvas->canvasWidget() : nullptr;
    auto *ctrl = KisLevelViewController::instance();

    if (!img || !cw || !ctrl->isInLevelView(img)) {
        if (m_levelBanner) m_levelBanner->hide();
        if (m_refBgOverlay) m_refBgOverlay->hide();
        m_refreshingBanner = false;
        return;
    }

    if (m_bannerCanvasWidget != cw) {
        if (m_bannerCanvasWidget) m_bannerCanvasWidget->removeEventFilter(this);
        m_bannerCanvasWidget = cw;
        m_bannerCanvasWidget->installEventFilter(this);
    }

    if (!m_refBgOverlay) {
        m_refBgOverlay = new RefBgOverlayWidget(viewManager(), cw);
    } else if (m_refBgOverlay->parentWidget() != cw) {
        m_refBgOverlay->setParent(cw);
    }
    m_refBgOverlay->setGeometry(cw->rect());
    if (m_refBgEnabled) {
        m_refBgOverlay->show();
        m_refBgOverlay->update();
    } else {
        m_refBgOverlay->hide();
    }

    // Parent the interactive banner to the non-GL viewport sibling above the
    // OpenGL canvas so mouse and stylus clicks reach the buttons directly
    // instead of going through KisOpenGLCanvas2 / KisInputManager.
    QWidget *bannerHost = cw->parentWidget() ? cw->parentWidget() : cw;

    if (!m_levelBanner) {
        m_levelBanner = new QWidget(bannerHost);
        m_levelBanner->setAttribute(Qt::WA_StyledBackground, true);
        m_levelBanner->setFocusPolicy(Qt::NoFocus);
        auto *lay = new QHBoxLayout(m_levelBanner);
        lay->setContentsMargins(12, 6, 8, 6);
        lay->setSpacing(10);
        m_levelBannerLabel = new QLabel(m_levelBanner);
        m_levelBannerLabel->setStyleSheet(QStringLiteral(
            "QLabel { background: transparent; border: none; color: #ffffff; font-weight: bold; font-size: 12px; }"));
        m_levelRefBgBtn = new QPushButton(i18n("Ref BG"), m_levelBanner);
        m_levelRefBgBtn->setCheckable(true);
        m_levelRefBgBtn->setChecked(m_refBgEnabled);
        m_levelRefBgBtn->setFocusPolicy(Qt::NoFocus);
        m_levelRefBgBtn->setCursor(Qt::PointingHandCursor);
        m_levelRefBgBtn->setToolTip(i18n("Toggle dimmed parent scene reference snapshot behind the Sub-Xsheet (Edit in Place)"));
        m_levelRefBgBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background: rgba(255,255,255,22); color: #ffffff; border: 1px solid rgba(255,255,255,75);"
            " border-radius: 4px; padding: 3px 9px; font-weight: bold; }"
            "QPushButton:checked { background: rgba(110,235,140,120); color: #11161d; border-color: rgba(110,235,140,220); }"
            "QPushButton:hover { background: rgba(255,255,255,55); }"));
        connect(m_levelRefBgBtn, &QPushButton::toggled, this, [this](bool on) {
            m_refBgEnabled = on;
            if (m_refBgOverlay) {
                if (on) { m_refBgOverlay->show(); m_refBgOverlay->update(); }
                else { m_refBgOverlay->hide(); }
            }
            if (m_levelBanner) m_levelBanner->raise();
        });
        m_levelBackBtn = new QPushButton(i18n("Back to Scene (Shift+Esc)"), m_levelBanner);
        m_levelBackBtn->setFocusPolicy(Qt::NoFocus);
        m_levelBackBtn->setCursor(Qt::PointingHandCursor);
        m_levelBackBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background: rgba(255,255,255,35); color: #ffffff; border: 1px solid rgba(255,255,255,95);"
            " border-radius: 4px; padding: 3px 10px; font-weight: bold; }"
            "QPushButton:hover { background: rgba(255,255,255,65); }"));
        connect(m_levelBackBtn, &QPushButton::clicked, this, &AnimToolsPlugin::slotExitLevelView);
        lay->addWidget(m_levelBannerLabel);
        lay->addWidget(m_levelRefBgBtn);
        lay->addWidget(m_levelBackBtn);
        m_lastBannerStyle = -1;
    } else if (m_levelBanner->parentWidget() != bannerHost) {
        m_levelBanner->setParent(bannerHost);
    }

    KisNodeSP lvl = ctrl->activeLevel(img);
    const bool isSub = lvl && KisLevelCast::isSymbolLevel(lvl.data());
    const int styleKind = isSub ? 1 : 0;
    const int t = img->animationInterface() ? img->animationInterface()->currentUITime() : 0;
    const QString lbl = lvl ? KisLevelCast::drawingLabel(img, lvl, t) : QString();

    if (m_lastBannerStyle != styleKind) {
        m_lastBannerStyle = styleKind;
        m_levelBanner->setStyleSheet(isSub
            ? QStringLiteral("QWidget { background: rgba(78, 40, 112, 232); border: 2px solid rgb(202, 138, 248); border-radius: 7px; }")
            : QStringLiteral("QWidget { background: rgba(26, 78, 118, 232); border: 2px solid rgb(108, 198, 255); border-radius: 7px; }"));
    }
    m_levelBannerLabel->setText(isSub
        ? i18n("SUB-XSHEET: %1  ·  %2", lvl ? lvl->name() : QString(), lbl)
        : i18n("LEVEL VIEW: %1  ·  %2", lvl ? lvl->name() : QString(), lbl));

    positionLevelViewBanner();
    m_levelBanner->show();
    m_refreshingBanner = false;
}

#include "AnimToolsPlugin.moc"
