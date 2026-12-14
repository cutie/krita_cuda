/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "CutoutPopover.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScreen>
#include <QUrl>
#include <QVBoxLayout>

namespace {

QPoint clampPopupToScreen(const QPoint &pt, const QSize &sz)
{
    QScreen *scr = QApplication::screenAt(pt);
    if (!scr) scr = QApplication::primaryScreen();
    if (!scr) return pt;
    const QRect g = scr->availableGeometry();
    return QPoint(
        qBound(g.left() + 8, pt.x(), g.right() - sz.width() - 8),
        qBound(g.top() + 8, pt.y(), g.bottom() - sz.height() - 8));
}

} // namespace

CutoutPopover::CutoutPopover(QWidget *parent)
    : QFrame(parent, Qt::Popup | Qt::FramelessWindowHint)
{
    setObjectName(QStringLiteral("cutoutPopover"));
    setFixedWidth(360);
    setStyleSheet(QStringLiteral(
        "#cutoutPopover { background: #18181b; border: 1px solid #3f3f46; border-radius: 10px; color: #e4e4e7; }"
        "QLabel { color: #e4e4e7; font-size: 12px; }"
        "QLabel#sectionLbl { color: #a1a1aa; font-size: 10px; font-weight: 700; text-transform: uppercase; }"
        "QLineEdit { background: #27272a; border: 1px solid #3f3f46; border-radius: 5px; padding: 4px 7px; color: #e4e4e7; font-size: 12px; }"
        "QLineEdit:focus { border-color: #22d3ee; }"
        "QPushButton { background: #27272a; border: 1px solid #3f3f46; border-radius: 5px; padding: 4px 8px; color: #e4e4e7; font-size: 11px; }"
        "QPushButton:hover { background: #3f3f46; }"
        "QPushButton#primaryBtn { background: #0891b2; border-color: #0891b2; color: #ffffff; font-weight: 600; }"
        "QPushButton#primaryBtn:hover { background: #06b6d4; }"
        "QPushButton#warnBtn { background: #451a03; border-color: #b45309; color: #fcd34d; }"
        "QPushButton#warnBtn:hover { background: #78350f; }"
        "QPushButton#dangerBtn { background: #450a0a; border-color: #b91c1c; color: #fca5a5; }"
        "QPushButton#dangerBtn:hover { background: #7f1d1d; }"
        "QCheckBox { color: #e4e4e7; font-size: 11px; spacing: 6px; }"
    ));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(12, 10, 12, 12);
    root->setSpacing(8);

    // Header
    auto *headRow = new QHBoxLayout();
    headRow->setSpacing(6);
    m_headerLabel = new QLabel(this);
    m_headerLabel->setTextFormat(Qt::RichText);
    headRow->addWidget(m_headerLabel, 1);

    auto *copyBtn = new QPushButton(QStringLiteral("Link"), this);
    copyBtn->setToolTip(QStringLiteral("Copy direct cutout URL to clipboard"));
    connect(copyBtn, &QPushButton::clicked, this, [this]() {
        const QString boxParam = m_box.shortid.isEmpty() ? QString::number(m_box.id) : m_box.shortid;
        const QString url = QStringLiteral("%1/g/%2?box=%3")
            .arg(m_serverBaseUrl,
                 QString::fromUtf8(QUrl::toPercentEncoding(m_box.sourceShortid)),
                 QString::fromUtf8(QUrl::toPercentEncoding(boxParam)));
        if (QClipboard *cb = QApplication::clipboard()) {
            cb->setText(url);
        }
        Q_EMIT linkCopied(url);
    });
    headRow->addWidget(copyBtn);

    auto *closeBtn = new QPushButton(QStringLiteral("✕"), this);
    closeBtn->setFixedWidth(26);
    connect(closeBtn, &QPushButton::clicked, this, &QWidget::hide);
    headRow->addWidget(closeBtn);
    root->addLayout(headRow);

    // Canvas actions (Krita-native)
    auto *canvasLbl = new QLabel(QStringLiteral("Canvas"), this);
    canvasLbl->setObjectName(QStringLiteral("sectionLbl"));
    root->addWidget(canvasLbl);

    auto *canvasRow = new QHBoxLayout();
    canvasRow->setSpacing(6);
    auto *zoomBtn = new QPushButton(QStringLiteral("Zoom to Box"), this);
    connect(zoomBtn, &QPushButton::clicked, this, [this]() {
        Q_EMIT zoomRequested(m_box);
        hide();
    });
    auto *selBtn = new QPushButton(QStringLiteral("Select"), this);
    connect(selBtn, &QPushButton::clicked, this, [this]() {
        Q_EMIT selectRequested(m_box);
        hide();
    });
    auto *extractBtn = new QPushButton(QStringLiteral("Extract → New Doc"), this);
    extractBtn->setObjectName(QStringLiteral("primaryBtn"));
    connect(extractBtn, &QPushButton::clicked, this, [this]() {
        Q_EMIT extractRequested(m_box);
        hide();
    });
    canvasRow->addWidget(zoomBtn);
    canvasRow->addWidget(selBtn);
    canvasRow->addWidget(extractBtn, 1);
    root->addLayout(canvasRow);

    // Artist note
    auto *noteLbl = new QLabel(QStringLiteral("Artist Note"), this);
    noteLbl->setObjectName(QStringLiteral("sectionLbl"));
    root->addWidget(noteLbl);

    auto *noteRow = new QHBoxLayout();
    noteRow->setSpacing(6);
    m_noteEdit = new QLineEdit(this);
    m_noteEdit->setMaxLength(280);
    m_noteEdit->setPlaceholderText(QStringLiteral("Where you'd take this cutout (empty clears)"));
    auto *saveNoteBtn = new QPushButton(QStringLiteral("Save"), this);
    saveNoteBtn->setObjectName(QStringLiteral("primaryBtn"));
    auto commitNote = [this]() {
        QJsonObject args;
        args.insert(QStringLiteral("box_id"), double(m_box.id));
        args.insert(QStringLiteral("note"), m_noteEdit->text().trimmed());
        Q_EMIT adminActionRequested(QStringLiteral("region_set_note"), args);
        hide();
    };
    connect(saveNoteBtn, &QPushButton::clicked, this, commitNote);
    connect(m_noteEdit, &QLineEdit::returnPressed, this, commitNote);
    noteRow->addWidget(m_noteEdit, 1);
    noteRow->addWidget(saveNoteBtn);
    root->addLayout(noteRow);

    // Moderation section
    auto *modLbl = new QLabel(QStringLiteral("Moderation"), this);
    modLbl->setObjectName(QStringLiteral("sectionLbl"));
    root->addWidget(modLbl);

    // OPEN actions
    m_openRow = new QWidget(this);
    auto *openLay = new QHBoxLayout(m_openRow);
    openLay->setContentsMargins(0, 0, 0, 0);
    openLay->setSpacing(5);

    m_bench1Btn = new QPushButton(QStringLiteral("Skip 1r"), m_openRow);
    connect(m_bench1Btn, &QPushButton::clicked, this, [this]() {
        QJsonObject args;
        args.insert(QStringLiteral("box_id"), double(m_box.id));
        args.insert(QStringLiteral("rounds"), 1);
        Q_EMIT adminActionRequested(QStringLiteral("region_bench"), args);
        hide();
    });
    m_bench5Btn = new QPushButton(QStringLiteral("Bench 5r"), m_openRow);
    connect(m_bench5Btn, &QPushButton::clicked, this, [this]() {
        QJsonObject args;
        args.insert(QStringLiteral("box_id"), double(m_box.id));
        args.insert(QStringLiteral("rounds"), 5);
        Q_EMIT adminActionRequested(QStringLiteral("region_bench"), args);
        hide();
    });
    m_unbenchBtn = new QPushButton(QStringLiteral("Unbench"), m_openRow);
    m_unbenchBtn->setObjectName(QStringLiteral("primaryBtn"));
    connect(m_unbenchBtn, &QPushButton::clicked, this, [this]() {
        QJsonObject args;
        args.insert(QStringLiteral("box_id"), double(m_box.id));
        args.insert(QStringLiteral("rounds"), 0);
        Q_EMIT adminActionRequested(QStringLiteral("region_bench"), args);
        hide();
    });
    m_refundBtn = new QPushButton(QStringLiteral("Refund"), m_openRow);
    m_refundBtn->setObjectName(QStringLiteral("warnBtn"));
    connect(m_refundBtn, &QPushButton::clicked, this, [this]() {
        setConfirmMode(m_confirmMode == QLatin1String("refund") ? QString() : QStringLiteral("refund"));
    });
    m_retireBtn = new QPushButton(QStringLiteral("Retire"), m_openRow);
    m_retireBtn->setObjectName(QStringLiteral("dangerBtn"));
    connect(m_retireBtn, &QPushButton::clicked, this, [this]() {
        setConfirmMode(m_confirmMode == QLatin1String("retire") ? QString() : QStringLiteral("retire"));
    });

    openLay->addWidget(m_bench1Btn);
    openLay->addWidget(m_bench5Btn);
    openLay->addWidget(m_unbenchBtn);
    openLay->addWidget(m_refundBtn);
    openLay->addWidget(m_retireBtn);
    openLay->addStretch();
    root->addWidget(m_openRow);

    // WON actions
    m_wonRow = new QWidget(this);
    auto *wonLay = new QHBoxLayout(m_wonRow);
    wonLay->setContentsMargins(0, 0, 0, 0);
    wonLay->setSpacing(6);

    m_doneBtn = new QPushButton(m_wonRow);
    connect(m_doneBtn, &QPushButton::clicked, this, [this]() {
        QJsonObject args;
        args.insert(QStringLiteral("box_id"), double(m_box.id));
        args.insert(QStringLiteral("done"), !m_box.done);
        Q_EMIT adminActionRequested(QStringLiteral("region_set_done"), args);
        hide();
    });
    m_unawardBtn = new QPushButton(QStringLiteral("Undo hand award"), m_wonRow);
    m_unawardBtn->setObjectName(QStringLiteral("warnBtn"));
    connect(m_unawardBtn, &QPushButton::clicked, this, [this]() {
        setConfirmMode(m_confirmMode == QLatin1String("unaward") ? QString() : QStringLiteral("unaward"));
    });
    wonLay->addWidget(m_doneBtn);
    wonLay->addWidget(m_unawardBtn);
    wonLay->addStretch();
    root->addWidget(m_wonRow);

    // Inline confirmation strip
    m_confirmBox = new QWidget(this);
    auto *confLay = new QVBoxLayout(m_confirmBox);
    confLay->setContentsMargins(6, 6, 6, 6);
    confLay->setSpacing(6);
    m_confirmLabel = new QLabel(m_confirmBox);
    m_confirmLabel->setWordWrap(true);
    auto *confBtnRow = new QHBoxLayout();
    m_confirmOkBtn = new QPushButton(m_confirmBox);
    m_confirmOkBtn->setObjectName(QStringLiteral("dangerBtn"));
    auto *confCancelBtn = new QPushButton(QStringLiteral("Cancel"), m_confirmBox);
    connect(confCancelBtn, &QPushButton::clicked, this, [this]() { setConfirmMode({}); });
    connect(m_confirmOkBtn, &QPushButton::clicked, this, [this]() {
        QJsonObject args;
        args.insert(QStringLiteral("box_id"), double(m_box.id));
        if (m_confirmMode == QLatin1String("refund")) {
            Q_EMIT adminActionRequested(QStringLiteral("region_refund"), args);
        } else if (m_confirmMode == QLatin1String("retire")) {
            Q_EMIT adminActionRequested(QStringLiteral("region_retire"), args);
        } else if (m_confirmMode == QLatin1String("unaward")) {
            Q_EMIT adminActionRequested(QStringLiteral("region_unaward"), args);
        }
        hide();
    });
    confBtnRow->addWidget(m_confirmOkBtn);
    confBtnRow->addWidget(confCancelBtn);
    confBtnRow->addStretch();
    confLay->addWidget(m_confirmLabel);
    confLay->addLayout(confBtnRow);
    m_confirmBox->setVisible(false);
    root->addWidget(m_confirmBox);

    // Collapsible Purge / Ban section
    m_purgeToggleBtn = new QPushButton(QStringLiteral("▸ Purge / Ban cutout…"), this);
    m_purgeToggleBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; border: none; color: #fca5a5; text-align: left; font-weight: 600; padding: 2px 0; }"
        "QPushButton:hover { color: #fecaca; background: transparent; }"));
    connect(m_purgeToggleBtn, &QPushButton::clicked, this, [this]() {
        m_purgeExpanded = !m_purgeExpanded;
        m_purgePanel->setVisible(m_purgeExpanded);
        m_purgeToggleBtn->setText(m_purgeExpanded
            ? QStringLiteral("▾ Purge / Ban cutout…")
            : QStringLiteral("▸ Purge / Ban cutout…"));
        adjustSize();
    });
    root->addWidget(m_purgeToggleBtn);

    m_purgePanel = new QWidget(this);
    auto *purgeLay = new QVBoxLayout(m_purgePanel);
    purgeLay->setContentsMargins(6, 4, 6, 4);
    purgeLay->setSpacing(5);

    m_purgeRefundCb = new QCheckBox(QStringLiteral("Refund all backers"), m_purgePanel);
    m_purgeBanAreaCb = new QCheckBox(QStringLiteral("Ban this region on canvas"), m_purgePanel);
    m_purgeBanCreatorCb = new QCheckBox(QStringLiteral("Ban creator from cutouts"), m_purgePanel);
    m_purgeReasonEdit = new QLineEdit(m_purgePanel);
    m_purgeReasonEdit->setMaxLength(200);
    m_purgeReasonEdit->setPlaceholderText(QStringLiteral("Reason (optional, saved on ban)"));

    m_purgeExecBtn = new QPushButton(QStringLiteral("Permanently purge cutout"), m_purgePanel);
    m_purgeExecBtn->setObjectName(QStringLiteral("dangerBtn"));
    connect(m_purgeExecBtn, &QPushButton::clicked, this, [this]() {
        QJsonObject args;
        args.insert(QStringLiteral("box_id"), double(m_box.id));
        args.insert(QStringLiteral("refund_backers"), m_purgeRefundCb->isVisible() && m_purgeRefundCb->isChecked());
        args.insert(QStringLiteral("ban_area"), m_purgeBanAreaCb->isChecked());
        args.insert(QStringLiteral("ban_creator"), m_purgeBanCreatorCb->isChecked());
        args.insert(QStringLiteral("reason"), m_purgeReasonEdit->text().trimmed());
        Q_EMIT adminActionRequested(QStringLiteral("region_purge"), args);
        hide();
    });

    purgeLay->addWidget(m_purgeRefundCb);
    purgeLay->addWidget(m_purgeBanAreaCb);
    purgeLay->addWidget(m_purgeBanCreatorCb);
    purgeLay->addWidget(m_purgeReasonEdit);
    purgeLay->addWidget(m_purgeExecBtn);
    m_purgePanel->setVisible(false);
    root->addWidget(m_purgePanel);
}

void CutoutPopover::showForBox(const CutoutBox &box, const QString &serverBaseUrl, const QPoint &globalPos)
{
    m_box = box;
    m_serverBaseUrl = serverBaseUrl;
    m_confirmMode.clear();
    m_purgeExpanded = false;
    rebuildUi();
    adjustSize();
    move(clampPopupToScreen(globalPos + QPoint(12, 12), sizeHint()));
    show();
    raise();
    activateWindow();
}

void CutoutPopover::rebuildUi()
{
    const QString statusColor = m_box.isOpen() ? QStringLiteral("#67e8f9") : QStringLiteral("#fcd34d");
    QString hdr = QStringLiteral("<b>Cutout #%1</b>").arg(m_box.id);
    if (!m_box.shortid.isEmpty()) {
        hdr += QStringLiteral(" <span style='color:#67e8f9'>%1</span>").arg(m_box.shortid.toHtmlEscaped());
    }
    hdr += QStringLiteral(" · <span style='color:%1'><b>%2</b></span> · <b>%3w</b>")
        .arg(statusColor, m_box.status.toHtmlEscaped())
        .arg(m_box.wumpasDisplay());
    if (m_box.benchRounds > 0) {
        hdr += QStringLiteral(" <span style='color:#fbbf24'>(benched %1r)</span>").arg(m_box.benchRounds);
    }
    m_headerLabel->setText(hdr);

    m_noteEdit->setText(m_box.note);

    m_openRow->setVisible(m_box.isOpen());
    if (m_box.isOpen()) {
        m_bench1Btn->setVisible(m_box.benchRounds == 0);
        m_bench5Btn->setVisible(m_box.benchRounds < 5);
        m_unbenchBtn->setVisible(m_box.benchRounds > 0);
        m_refundBtn->setVisible(m_box.wumpas > 0);
        m_refundBtn->setText(QStringLiteral("Refund %1w").arg(m_box.wumpasDisplay()));
    }

    m_wonRow->setVisible(m_box.isWon());
    if (m_box.isWon()) {
        m_doneBtn->setText(m_box.done ? QStringLiteral("Reopen") : QStringLiteral("✓ Mark done"));
        m_unawardBtn->setVisible(!m_box.housePick);
    }

    m_confirmBox->setVisible(false);
    m_purgePanel->setVisible(false);
    m_purgeToggleBtn->setText(QStringLiteral("▸ Purge / Ban cutout…"));
    m_purgeRefundCb->setVisible(m_box.wumpas > 0);
    m_purgeRefundCb->setChecked(m_box.isOpen() && m_box.wumpas > 0);
    m_purgeRefundCb->setText(QStringLiteral("Refund all backers (%1w)").arg(m_box.wumpasDisplay()));
    m_purgeBanAreaCb->setChecked(false);
    m_purgeBanCreatorCb->setChecked(false);
    m_purgeReasonEdit->clear();
    m_purgeExecBtn->setText(QStringLiteral("Permanently purge #%1").arg(m_box.id));
}

void CutoutPopover::setConfirmMode(const QString &mode)
{
    m_confirmMode = mode;
    if (mode.isEmpty()) {
        m_confirmBox->setVisible(false);
        adjustSize();
        return;
    }
    if (mode == QLatin1String("refund")) {
        m_confirmLabel->setText(QStringLiteral("Refund all backers (%1w)? Box stays on the board at 0w.").arg(m_box.wumpasDisplay()));
        m_confirmOkBtn->setText(QStringLiteral("Confirm refund"));
    } else if (mode == QLatin1String("retire")) {
        m_confirmLabel->setText(QStringLiteral("Delete cutout #%1 permanently? Stakes stay burned.").arg(m_box.id));
        m_confirmOkBtn->setText(QStringLiteral("Confirm delete"));
    } else if (mode == QLatin1String("unaward")) {
        m_confirmLabel->setText(QStringLiteral("Put cutout #%1 back on the wheel? Result & lineage links come off.").arg(m_box.id));
        m_confirmOkBtn->setText(QStringLiteral("Back on wheel"));
    }
    m_confirmBox->setVisible(true);
    adjustSize();
}

void CutoutPopover::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Escape) {
        hide();
        event->accept();
        return;
    }
    QFrame::keyPressEvent(event);
}
