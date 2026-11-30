/*
 *  SPDX-FileCopyrightText: 2026 Krita contributors
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "KisSpriteDrawingMenu.h"

#include <QAction>
#include <QActionGroup>
#include <QIcon>
#include <QInputDialog>
#include <QMenu>
#include <QPixmap>
#include <QProxyStyle>
#include <QStyleFactory>
#include <memory>

#include <klocalizedstring.h>
#include <kis_command_utils.h>

#include "kis_image.h"
#include "kis_processing_applicator.h"

namespace
{
/// Big menu icons, the way File > Open Recent shows file previews
/// (KRecentFilesIconProxyStyle).
class PreviewIconStyle : public QProxyStyle
{
public:
    using QProxyStyle::QProxyStyle;
    int pixelMetric(PixelMetric metric, const QStyleOption *option = nullptr, const QWidget *widget = nullptr) const override
    {
        if (metric == QStyle::PM_SmallIconSize) return 64;
        return QProxyStyle::pixelMetric(metric, option, widget);
    }
};

void usePreviewIcons(QMenu *menu)
{
    // like Open Recent: Fusion underneath, other styles ignore the proxy's icon size
    QString base = menu->style()->objectName();
    if (base != QLatin1String("windows")) base = QStringLiteral("fusion");
    QStyle *style = new PreviewIconStyle(QStyleFactory::create(base));
    style->setParent(menu);
    menu->setStyle(style);
}
}

namespace KisSpriteDrawingMenu
{

QString displayName(KisImageSP image, KisSpriteLayerSP sprite, int drawing)
{
    if (drawing == KisSpriteLayer::NoDrawing) return i18n("No drawing");
    const QString name = KisSpriteLayer::drawingName(image, sprite->drawingSetUuid(), drawing);
    if (!name.isEmpty()) return name;
    return i18n("Drawing %1", sprite->drawings().indexOf(drawing) + 1);
}

void showDrawing(KisImageSP image, KisSpriteLayerSP sprite, int time, int drawing)
{
    KUndo2Command *cmd = new KisCommandUtils::LambdaCommand(
        kundo2_i18n("Show Drawing"),
        [sprite, time, drawing]() mutable -> KUndo2Command * {
            std::unique_ptr<KUndo2Command> c(new KUndo2Command());
            sprite->showDrawing(time, drawing, c.get());
            return c.release();
        });
    KisProcessingApplicator::runSingleCommandStroke(image, cmd, KisStrokeJobData::BARRIER,
                                                    KisStrokeJobData::EXCLUSIVE);
}

void renameDrawing(QWidget *parent, KisImageSP image, KisSpriteLayerSP sprite, int drawing)
{
    bool ok = false;
    const QString name = QInputDialog::getText(parent, i18n("Rename Drawing"),
                                               i18n("Name for drawing at set frame %1:", drawing),
                                               QLineEdit::Normal,
                                               KisSpriteLayer::drawingName(image, sprite->drawingSetUuid(), drawing),
                                               &ok);
    if (ok) KisSpriteLayer::setDrawingName(image, sprite->drawingSetUuid(), drawing, name.trimmed());
}

void populate(QMenu *menu, KisSpriteLayerSP sprite, KisImageSP image, int time)
{
    const QList<int> drawings = sprite->drawings();
    if (drawings.isEmpty()) {
        menu->addAction(i18n("The drawing set is gone"))->setEnabled(false);
        return;
    }
    usePreviewIcons(menu);
    const int shown = sprite->drawingAt(time);
    QActionGroup *group = new QActionGroup(menu);
    QAction *none = menu->addAction(i18n("No Drawing"));
    none->setToolTip(i18n("Show nothing from this frame until the next keyframe"));
    none->setCheckable(true);
    none->setChecked(shown == KisSpriteLayer::NoDrawing);
    group->addAction(none);
    QObject::connect(none, &QAction::triggered, menu, [image, sprite, time]() {
        showDrawing(image, sprite, time, KisSpriteLayer::NoDrawing);
    });
    menu->addSeparator();
    for (int d : drawings) {
        const QString label = i18nc("drawing name (set frame)", "%1  (frame %2)", displayName(image, sprite, d), d);
        QAction *a = menu->addAction(QIcon(QPixmap::fromImage(sprite->drawingThumbnail(d, 96))), label);
        // Krita hides menu icons app-wide (Qt::AA_DontShowIconsInMenus);
        // previews opt back in, like File > Open Recent does
        a->setIconVisibleInMenu(true);
        a->setCheckable(true);
        a->setChecked(d == shown);
        group->addAction(a);
        QObject::connect(a, &QAction::triggered, menu, [image, sprite, time, d]() {
            showDrawing(image, sprite, time, d);
        });
    }
    menu->addSeparator();
    QAction *rename = menu->addAction(i18n("Rename Drawing..."));
    rename->setEnabled(shown >= 0);
    QWidget *parent = menu->parentWidget();
    QObject::connect(rename, &QAction::triggered, menu, [parent, image, sprite, shown]() {
        renameDrawing(parent, image, sprite, shown);
    });
}

}
