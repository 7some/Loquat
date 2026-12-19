// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QPersistentModelIndex>
#include <QTreeView>

#include "yuzu/game/common.h"

class GameListModel;

class GameTree : public QTreeView {
    Q_OBJECT

public:
    explicit GameTree(QWidget* parent = nullptr);

    void SetModel(GameListModel* model);

    QString GetLastFilterResultItem() const;
    int FilterClosedResultCount(GameListModel* model);
    void ApplyFilter(const QString& edit_filter_text, GameListModel* model,
                     Yuzu::PlatformFilter platform = Yuzu::PlatformFilter::All);

    void SaveInterfaceLayout();
    void LoadInterfaceLayout();

    void UpdateColumnVisibility(GameListModel* model);
    void UpdateIconSize();

signals:
    void ItemExpandedChanged(const QModelIndex& item);
    void FilterResultReady(int visible, int total);

protected:
    void drawRow(QPainter* painter, const QStyleOptionViewItem& option,
                 const QModelIndex& index) const override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void leaveEvent(QEvent* event) override;
    bool viewportEvent(QEvent* event) override;

private slots:
    void OnItemExpanded(const QModelIndex& item);

private:
    void DrawSectionRow(QPainter* painter, const QRect& rect, const QModelIndex& index) const;
    bool IsSectionRow(const QModelIndex& index) const;
    int LastVisibleColumn() const;
    QRect CardCellRect(const QModelIndex& index) const;
    QModelIndex PathAt(const QPoint& pos) const;
    void SetHoveredPath(const QModelIndex& index);

    QPersistentModelIndex hovered_path;
};
