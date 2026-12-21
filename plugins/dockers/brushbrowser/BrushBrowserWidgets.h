/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BRUSH_BROWSER_WIDGETS_H
#define BRUSH_BROWSER_WIDGETS_H

#include <QAbstractListModel>
#include <QListView>
#include <QMetaType>
#include <QPoint>
#include <QPushButton>
#include <QRect>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QTreeWidget>
#include <QVector>
#include <QWidget>
#include <functional>

class QHBoxLayout;
class QMimeData;
class QPixmap;

struct BrowserEntry {
    QString nodeId;
    bool isFolder = false;
    QString label;
    QString presetName;
    int itemCount = 0;
    QString subtitle;
    bool missing = false;
    QString iconId;
    QVector<int> hotkeySlots;
};
Q_DECLARE_METATYPE(BrowserEntry)

struct BrushDragPayload {
    QString sourceFolder;
    QStringList nodeIds;
    QStringList virtualPresetNames; // presets with no nodeId (All/Unfiled/Hotkey slot)
    QStringList allPresetNames;     // every preset in selection order (for dropping onto hotkey slots)
    QStringList allPresetNodeIds;   // parallel to allPresetNames (empty if virtual)
    int sourceSlot = -1;            // >= 0 when dragged from HotkeyGridWidget
};

namespace BrushDragMime {
constexpr const char *kMimeType = "application/x-krita-brush-browser-nodes";
QByteArray encode(const BrushDragPayload &payload);
bool decode(const QMimeData *mime, BrushDragPayload *out);
} // namespace BrushDragMime

enum BrushModelRoles {
    RoleEntry = Qt::UserRole + 1,
    RoleNodeId = Qt::UserRole + 2,
    RolePresetName = Qt::UserRole + 3,
    RoleIsFolder = Qt::UserRole + 4,
    RoleCount = Qt::UserRole + 5,
    RoleSubtitle = Qt::UserRole + 6,
    RoleMissing = Qt::UserRole + 7,
    RoleIconId = Qt::UserRole + 8,
};

enum TreeItemRoles {
    TreeRoleKind = Qt::UserRole + 10, // "place" | "folder"
    TreeRoleId = Qt::UserRole + 11,
};

class BrushListModel : public QAbstractListModel
{
    Q_OBJECT
public:
    explicit BrushListModel(QObject *parent = nullptr);

    void setEntries(const QVector<BrowserEntry> &entries, const QString &sourceFolder);
    const QVector<BrowserEntry> &entries() const { return m_entries; }
    const BrowserEntry *entryAt(int row) const;

    int rowOfNode(const QString &nodeId) const;
    int rowOfPreset(const QString &presetName) const;

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;
    Qt::DropActions supportedDragActions() const override;
    Qt::DropActions supportedDropActions() const override;
    QStringList mimeTypes() const override;
    QMimeData *mimeData(const QModelIndexList &indexes) const override;

private:
    QVector<BrowserEntry> m_entries;
    QString m_sourceFolder;
};

class BrushItemDelegate : public QStyledItemDelegate
{
    Q_OBJECT
public:
    using PixmapProvider = std::function<QPixmap(const QString &, int)>;

    explicit BrushItemDelegate(PixmapProvider provider, QObject *parent = nullptr);

    QSize tileSize() const;
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;

    int iconSize = 72;
    bool listMode = false;
    bool showHotkeyBadges = true;
    QString activePresetName;
    QString activeNodeId;
    QSet<QString> cutNodeIds;
    int dropHoverRow = -1;

private:
    void paintIconTile(QPainter *painter, const QStyleOptionViewItem &option, const QRect &bgRect,
                       const BrowserEntry &entry, bool isActiveBrush, bool isDropHover) const;
    void paintListRow(QPainter *painter, const QStyleOptionViewItem &option, const QRect &bgRect,
                      const BrowserEntry &entry, bool isActiveBrush, bool isDropHover) const;
    void drawPresetThumb(QPainter *painter, const QRect &iconRect, const QPixmap &pm,
                         bool isActiveBrush, bool missing, const QString &iconId,
                         const QVector<int> &hotkeySlots, bool drawBadgeOnThumb) const;
    static void drawHotkeyBadge(QPainter *painter, const QRect &rect, const QVector<int> &slotsList);
    static QString elideTwoLines(const QString &text, const QFontMetrics &fm, int width);

    PixmapProvider m_provider;
};

class BrushListView : public QListView
{
    Q_OBJECT
public:
    explicit BrushListView(BrushItemDelegate *delegate, QWidget *parent = nullptr);

    void applyViewMode(bool listMode, int iconSize);
    bool allowReorder = true;

Q_SIGNALS:
    void presetClicked(const QString &presetName, const QString &nodeId);
    void presetDoubleClicked(const QString &presetName);
    void folderActivated(const QString &folderId);
    void droppedOnFolder(const QString &targetFolderId, const BrushDragPayload &payload, bool isCopy);
    void droppedAtIndex(int insertIndex, const BrushDragPayload &payload, bool isCopy);
    void zoomDelta(int delta);

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void startDrag(Qt::DropActions supportedActions) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dragLeaveEvent(QDragLeaveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

private:
    struct DropTarget {
        int folderRow = -1;
        int insertIndex = -1;
        QRect indicatorRect;
    };

    void clearDropVisuals();
    DropTarget computeDropTarget(const QPoint &pos) const;
    static void acceptDropAction(QDropEvent *event);

    BrushItemDelegate *m_delegate = nullptr;
    int m_dropInsertIndex = -1;
    QRect m_dropIndicatorRect;
    int m_dropTargetFolderRow = -1;
    QPoint m_pressPos;
    bool m_hasPressPos = false;
    Qt::KeyboardModifiers m_pressModifiers = Qt::NoModifier;
    QModelIndex m_pressIndex;
    bool m_dragStarted = false;
};

class BreadcrumbButton : public QPushButton
{
    Q_OBJECT
public:
    BreadcrumbButton(const QString &folderId, const QString &label, bool current, QWidget *parent = nullptr);

Q_SIGNALS:
    void folderClicked(const QString &folderId);
    void droppedOnFolder(const QString &targetFolderId, const BrushDragPayload &payload, bool isCopy);

protected:
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragLeaveEvent(QDragLeaveEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    void updateStyle();

    QString m_folderId;
    bool m_current = false;
    bool m_dragHover = false;
};

class BreadcrumbBar : public QWidget
{
    Q_OBJECT
public:
    explicit BreadcrumbBar(QWidget *parent = nullptr);
    void setCrumbs(const QVector<QPair<QString, QString>> &crumbs);

Q_SIGNALS:
    void folderClicked(const QString &folderId);
    void droppedOnFolder(const QString &targetFolderId, const BrushDragPayload &payload, bool isCopy);

private:
    QHBoxLayout *m_layout = nullptr;
};

class FolderTreeWidget : public QTreeWidget
{
    Q_OBJECT
public:
    explicit FolderTreeWidget(QWidget *parent = nullptr);

    void selectLocation(const QString &locId);
    QSet<QString> expandedFolderIds() const;

Q_SIGNALS:
    void locationSelected(const QString &locId);
    void droppedOnFolder(const QString &targetFolderId, const BrushDragPayload &payload, bool isCopy);

protected:
    void startDrag(Qt::DropActions supportedActions) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dragLeaveEvent(QDragLeaveEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private Q_SLOTS:
    void onItemClicked(QTreeWidgetItem *item, int col);
    void expandHoveredItem();

private:
    QTreeWidgetItem *findItemById(const QString &locId) const;

    QTreeWidgetItem *m_hoverItem = nullptr;
    QTimer m_expandTimer;
};

#endif // BRUSH_BROWSER_WIDGETS_H
