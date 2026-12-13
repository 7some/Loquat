// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QColor>
#include <QGuiApplication>
#include <QIcon>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QString>

namespace QtCommon::Icons {

inline QColor ResolvedColor(const QColor& color) {
    if (color.isValid()) {
        return color;
    }
    return QGuiApplication::palette().color(QPalette::Text);
}

inline QPixmap Pixmap(const QString& name, int size, const QColor& color = {}) {
    if (size <= 0) {
        return {};
    }

    const qreal dpr = qApp ? qApp->devicePixelRatio() : 1.0;
    QPixmap pixmap(qRound(size * dpr), qRound(size * dpr));
    pixmap.setDevicePixelRatio(dpr);
    pixmap.fill(Qt::transparent);

    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(size / 24.0, size / 24.0);

    const QColor ink = ResolvedColor(color);
    const QPen pen(ink, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);

    if (name == QStringLiteral("layout-list")) {
        painter.setPen(pen);
        for (int i = 0; i < 3; ++i) {
            const qreal y = 6.0 + i * 6.0;
            painter.setBrush(ink);
            painter.setPen(Qt::NoPen);
            painter.drawRoundedRect(QRectF(3.0, y - 2.0, 5.0, 4.0), 1.0, 1.0);
            painter.setPen(pen);
            painter.setBrush(Qt::NoBrush);
            painter.drawLine(QPointF(11.0, y), QPointF(21.0, y));
        }
    } else if (name == QStringLiteral("layout-grid")) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(ink);
        for (int row = 0; row < 2; ++row) {
            for (int column = 0; column < 2; ++column) {
                painter.drawRoundedRect(
                    QRectF(4.0 + column * 9.0, 4.0 + row * 9.0, 7.0, 7.0), 1.5, 1.5);
            }
        }
    } else if (name == QStringLiteral("gallery-horizontal-end")) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(ink);
        painter.drawRoundedRect(QRectF(9.0, 3.0, 6.0, 18.0), 1.5, 1.5);
        painter.drawRoundedRect(QRectF(3.0, 7.0, 4.0, 10.0), 1.0, 1.0);
        painter.drawRoundedRect(QRectF(17.0, 7.0, 4.0, 10.0), 1.0, 1.0);
    } else if (name == QStringLiteral("chevron-down")) {
        QPainterPath path;
        path.moveTo(6.0, 9.0);
        path.lineTo(12.0, 15.0);
        path.lineTo(18.0, 9.0);
        painter.setPen(pen);
        painter.drawPath(path);
    } else if (name == QStringLiteral("chevron-right")) {
        QPainterPath path;
        path.moveTo(9.0, 6.0);
        path.lineTo(15.0, 12.0);
        path.lineTo(9.0, 18.0);
        painter.setPen(pen);
        painter.drawPath(path);
    } else if (name == QStringLiteral("arrow-up-narrow-wide")) {
        painter.setPen(pen);
        painter.drawLine(QPointF(12.0, 19.0), QPointF(12.0, 5.0));
        painter.drawLine(QPointF(7.0, 10.0), QPointF(12.0, 5.0));
        painter.drawLine(QPointF(17.0, 10.0), QPointF(12.0, 5.0));
    } else if (name == QStringLiteral("arrow-down-wide-narrow")) {
        painter.setPen(pen);
        painter.drawLine(QPointF(12.0, 5.0), QPointF(12.0, 19.0));
        painter.drawLine(QPointF(7.0, 14.0), QPointF(12.0, 19.0));
        painter.drawLine(QPointF(17.0, 14.0), QPointF(12.0, 19.0));
    } else if (name == QStringLiteral("search")) {
        painter.setPen(pen);
        painter.drawEllipse(QRectF(4.0, 4.0, 12.0, 12.0));
        painter.drawLine(QPointF(15.0, 15.0), QPointF(20.0, 20.0));
    } else if (name == QStringLiteral("customize")) {
        painter.setPen(pen);
        for (int i = 0; i < 3; ++i) {
            const qreal y = 7.0 + i * 5.0;
            painter.drawLine(QPointF(3.0, y), QPointF(21.0, y));
            painter.setPen(Qt::NoPen);
            painter.setBrush(ink);
            painter.drawEllipse(QPointF(9.0 + i * 3.0, y), 2.0, 2.0);
            painter.setPen(pen);
            painter.setBrush(Qt::NoBrush);
        }
    } else if (name == QStringLiteral("library")) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(ink);
        for (int column = 0; column < 3; ++column) {
            painter.drawRoundedRect(QRectF(4.0 + column * 6.0, 4.0, 4.0, 16.0), 1.0, 1.0);
        }
    } else {
        painter.setPen(pen);
        painter.drawEllipse(QRectF(5.0, 5.0, 14.0, 14.0));
    }

    return pixmap;
}

inline QIcon Get(const QString& name, const QColor& color = {}) {
    QIcon icon;
    for (const int size : {16, 20, 24, 32, 48}) {
        icon.addPixmap(Pixmap(name, size, color));
    }
    return icon;
}

}
