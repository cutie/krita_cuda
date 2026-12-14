/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CUTOUT_POPOVER_H
#define CUTOUT_POPOVER_H

#include "CutoutModel.h"

#include <QFrame>
#include <QJsonObject>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QWidget;

class CutoutPopover : public QFrame
{
    Q_OBJECT
public:
    explicit CutoutPopover(QWidget *parent = nullptr);
    ~CutoutPopover() override = default;

    void showForBox(const CutoutBox &box, const QString &serverBaseUrl, const QPoint &globalPos);
    qint64 currentBoxId() const { return m_box.id; }

Q_SIGNALS:
    void zoomRequested(const CutoutBox &box);
    void selectRequested(const CutoutBox &box);
    void extractRequested(const CutoutBox &box);
    void adminActionRequested(const QString &action, const QJsonObject &args);
    void linkCopied(const QString &url);

protected:
    void keyPressEvent(QKeyEvent *event) override;

private:
    void rebuildUi();
    void setConfirmMode(const QString &mode);

    CutoutBox m_box;
    QString m_serverBaseUrl;
    QString m_confirmMode; // "", "refund", "retire", "unaward"
    bool m_purgeExpanded = false;

    QLabel *m_headerLabel = nullptr;
    QLineEdit *m_noteEdit = nullptr;
    QWidget *m_openRow = nullptr;
    QWidget *m_wonRow = nullptr;
    QWidget *m_confirmBox = nullptr;
    QLabel *m_confirmLabel = nullptr;
    QPushButton *m_confirmOkBtn = nullptr;

    QPushButton *m_bench1Btn = nullptr;
    QPushButton *m_bench5Btn = nullptr;
    QPushButton *m_unbenchBtn = nullptr;
    QPushButton *m_refundBtn = nullptr;
    QPushButton *m_retireBtn = nullptr;
    QPushButton *m_doneBtn = nullptr;
    QPushButton *m_unawardBtn = nullptr;

    QPushButton *m_purgeToggleBtn = nullptr;
    QWidget *m_purgePanel = nullptr;
    QCheckBox *m_purgeRefundCb = nullptr;
    QCheckBox *m_purgeBanAreaCb = nullptr;
    QCheckBox *m_purgeBanCreatorCb = nullptr;
    QLineEdit *m_purgeReasonEdit = nullptr;
    QPushButton *m_purgeExecBtn = nullptr;
};

#endif // CUTOUT_POPOVER_H
