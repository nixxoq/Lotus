#pragma once

#include <QUrl>
#include <optional>

namespace sync {

struct InviteLink {
    QUrl origin;
    QString token;
};

std::optional<QUrl> sharingOrigin(const QUrl &url);
std::optional<InviteLink> parseInviteLink(const QString &text);

} // namespace sync
