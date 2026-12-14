// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QPainter>
#include <QPainterPath>
#include "game_card.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/game_list/game_list_p.h"

GameCard::GameCard(QObject* parent) : QStyledItemDelegate{parent} {
    setObjectName("GameCard");
}

void GameCard::paint(QPainter* painter, const QStyleOptionViewItem& option,
                     const QModelIndex& index) const {
    if (!index.isValid())
        return;

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing);
    painter->setRenderHint(QPainter::SmoothPixmapTransform);

    constexpr int tileCornerRadius = 14;
    constexpr int frameInset = 4;
    constexpr int frameRadius = 22;
    constexpr int NameGap = 4;
    constexpr int NameHeight = 20;

    const QRect cardRect = getCardRect(option, index);
    const bool show_name = UISettings::values.show_game_name.GetValue();
    const int icon_size = m_iconSize > 0 ? m_iconSize : 128;

    QPalette palette = option.palette;
    const QColor textColor = palette.text().color();
    const QColor accentColor = palette.highlight().color();

    QPixmap icon_pixmap = index.data(Qt::DecorationRole).value<QPixmap>();
    const QVariant has_icon = index.data(GameListItemPath::HasIconRole);
    const bool missing_art = has_icon.isValid() && !has_icon.toBool();
    QSize scaled = icon_size > 0 ? QSize(icon_size, icon_size) : icon_pixmap.size();
    if (!icon_pixmap.isNull()) {
        scaled = icon_pixmap.size();
        scaled.scale(icon_size, icon_size, Qt::KeepAspectRatio);
    }

    const int content_height = scaled.height() + (show_name ? NameGap + NameHeight : 0);
    const int content_top = cardRect.top() + std::max(0, (cardRect.height() - content_height) / 2);

    const QRect iconRect(cardRect.center().x() - scaled.width() / 2, content_top, scaled.width(),
                         scaled.height());
    const QRectF frameRect =
        QRectF(iconRect).adjusted(-frameInset, -frameInset, frameInset, frameInset);
    const qreal frameCornerRadius = std::min<qreal>(frameRadius, frameRect.height() / 4.0);

    if (option.state & QStyle::State_Selected) {
        QColor glow = accentColor;
        painter->setBrush(Qt::NoBrush);
        for (int spread = 6; spread >= 1; --spread) {
            glow.setAlpha(0x40 / spread);
            painter->setPen(QPen(glow, 2));
            painter->drawRoundedRect(frameRect.adjusted(-spread, -spread, spread, spread),
                                     frameCornerRadius + spread, frameCornerRadius + spread);
        }
        QColor matte = textColor;
        matte.setAlpha(0xf2);
        painter->setBrush(matte);
        painter->setPen(QPen(accentColor, 3));
        painter->drawRoundedRect(frameRect.adjusted(-1.5, -1.5, 1.5, 1.5), frameCornerRadius,
                                 frameCornerRadius);
    } else if (option.state & (QStyle::State_MouseOver | QStyle::State_HasFocus)) {
        QColor shade = textColor;
        shade.setAlpha(0x1a);
        painter->setBrush(shade);
        painter->setPen((option.state & QStyle::State_HasFocus) ? QPen(accentColor, 1)
                                                                : QPen(Qt::NoPen));
        painter->drawRoundedRect(frameRect, frameCornerRadius, frameCornerRadius);
    }

    if (!missing_art && !icon_pixmap.isNull()) {
        const qreal radius = std::min<qreal>(tileCornerRadius, scaled.height() / 4.0);

        painter->save();
        QPainterPath clip_path;
        clip_path.addRoundedRect(QRectF(iconRect), radius, radius);
        painter->setClipPath(clip_path);
        painter->drawPixmap(iconRect, icon_pixmap);
        painter->restore();
    } else {
        QColor placeholder = textColor;
        placeholder.setAlpha(0x16);
        QColor placeholderBorder = textColor;
        placeholderBorder.setAlpha(0x24);
        painter->setBrush(placeholder);
        painter->setPen(QPen(placeholderBorder, 1));
        painter->drawRoundedRect(QRectF(iconRect).adjusted(0.5, 0.5, -0.5, -0.5), tileCornerRadius,
                                 tileCornerRadius);

        QIcon glyph = QIcon::fromTheme(QStringLiteral("input-gaming"));
        if (glyph.isNull()) {
            glyph = QIcon::fromTheme(QStringLiteral("applications-games"));
        }
        if (!glyph.isNull()) {
            const int glyph_size = std::max(12, qRound(iconRect.height() * 0.3));
            const QPixmap glyph_pixmap = glyph.pixmap(glyph_size, glyph_size);
            if (!glyph_pixmap.isNull()) {
                painter->setOpacity(0.45);
                painter->drawPixmap(iconRect.center().x() - glyph_pixmap.width() / 2,
                                    iconRect.center().y() - glyph_pixmap.height() / 2,
                                    glyph_pixmap);
                painter->setOpacity(1.0);
            }
        }
    }

    if (show_name) {
        const QString title =
            index.data(Qt::DisplayRole).toString().split(QLatin1Char('\n')).first();

        QColor nameColor = textColor;
        nameColor.setAlpha(0x9e);

        QFont font = option.font;
        font.setBold(false);
        font.setWeight(QFont::Medium);
        font.setPixelSize(12);

        const int name_width = icon_size + 8;
        const QRect textRect(cardRect.center().x() - name_width / 2, iconRect.bottom() + NameGap,
                             name_width, NameHeight);

        painter->setPen(nameColor);
        painter->setFont(font);
        painter->drawText(
            textRect, Qt::AlignHCenter | Qt::AlignVCenter,
            painter->fontMetrics().elidedText(title, Qt::ElideRight, textRect.width()));
    }

    painter->restore();
}

QRect GameCard::getCardRect(const QStyleOptionViewItem& option, const QModelIndex&) const {
    const int cell_width = option.rect.width();

    const int card_width = cell_width - m_padding;

    int card_left, card_top, card_height;

    if (m_columns >= 1) {
        const int content_width = std::min(cell_width - cardMargin * 2, m_iconSize + 28);
        card_left = option.rect.left() + (cell_width - content_width) / 2;
        card_top = option.rect.top() + cardMargin;
        card_height = option.rect.height() - cardMargin * 2;

        return QRect(card_left, card_top, content_width, card_height);
    }

    card_left = option.rect.left() + cardMargin + 4;

    const int content_height = m_contentSize.height() - cardMargin;
    const int cell_height = option.rect.height();

    card_height = std::min(content_height, cell_height - cardMargin * 2) - 1;
    card_top = option.rect.top() + (cell_height - card_height) / 2;

    return QRect(card_left, card_top, card_width - cardMargin, card_height);
}

bool GameCard::hitTest(const QPoint& point, const QModelIndex& index, const QWidget* widget,
                       const QRect& cellRect) const {
    QStyleOptionViewItem option;
    option.initFrom(widget);
    option.rect = cellRect;
    return getCardRect(option, index).contains(point);
}

QSize GameCard::sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const {
    return m_size;
}

void GameCard::setSize(const QSize& newSize, const QSize& contentSize, const int padding,
                       const int columns, const int iconSize) {
    m_size = newSize;
    m_contentSize = contentSize;
    m_padding = padding;
    m_columns = columns;
    m_iconSize = iconSize;
}
