// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 生成用户头像（P7-B3）。理由见头注释。

#include "UserAvatar.h"

#include <QColor>
#include <QFont>
#include <QPainter>
#include <QPixmap>

namespace dva {
namespace ui {
namespace shell {

QPixmap user_avatar(const QString &username, int size)
{
    QPixmap pix(size, size);
    pix.fill(Qt::transparent);

    // FNV-1a：够散、够短、不引依赖。同一个用户名永远同一个色相。
    uint hash = 2166136261u;
    for (const QChar c : username) {
        hash = (hash ^ static_cast<uint>(c.unicode())) * 16777619u;
    }
    const int hue = static_cast<int>(hash % 360u);

    QPainter painter(&pix);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor::fromHsv(hue, 120, 190));
    painter.drawEllipse(0, 0, size, size);

    const QString initial = username.isEmpty() ? QStringLiteral("?") : username.left(1).toUpper();
    QFont font = painter.font();
    font.setPixelSize(size * 11 / 24); // 48 → 22px
    font.setBold(true);
    painter.setFont(font);
    painter.setPen(QColor(Qt::white));
    painter.drawText(pix.rect(), Qt::AlignCenter, initial);
    return pix;
}

} // namespace shell
} // namespace ui
} // namespace dva
