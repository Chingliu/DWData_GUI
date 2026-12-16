// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "dva/ui/PlotSpecDigest.h"

#include "dva/domain/PlotSpecCanonical.h"

#include <QCryptographicHash>
#include <QString>

namespace dva {
namespace ui {

std::string spec_canonical_text(const domain::PlotSpecHeader &header)
{
    return domain::canonical_spec_text(header);
}

std::string spec_digest(const domain::PlotSpecHeader &header)
{
    const std::string text = domain::canonical_spec_text(header);
    const QByteArray hash = QCryptographicHash::hash(
            QByteArray(text.data(), static_cast<int>(text.size())), QCryptographicHash::Sha256);
    return QString::fromLatin1(hash.toHex()).toStdString();
}

} // namespace ui
} // namespace dva
