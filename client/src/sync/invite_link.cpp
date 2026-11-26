#include "sync/invite_link.hpp"

#include <QHostAddress>
#include <QRegularExpression>
#include <QUrlQuery>

namespace kb_sync {

std::optional<QUrl> sharingOrigin(const QUrl &url) {
    if (!url.isValid() || url.host().isEmpty() || url.authority().contains(u'@') || url.hasQuery() ||
        url.hasFragment() || (!url.path().isEmpty() && url.path() != u"/")) return std::nullopt;
    if (url.scheme() != u"https" && (url.scheme() != u"http" ||
        (!QHostAddress(url.host()).isLoopback() && url.host() != u"localhost"))) return std::nullopt;
    auto origin = url.adjusted(QUrl::RemovePath);
    if ((url.scheme() == u"http" && url.port() == 80) || (url.scheme() == u"https" && url.port() == 443))
        origin.setPort(-1);
    return origin;
}

std::optional<InviteLink> parseInviteLink(const QString &text) {
    if (text.size() > 2048) return std::nullopt;
    const QUrl url(text.trimmed(), QUrl::StrictMode);
    const auto token = url.fragment(QUrl::FullyDecoded);
    static const QRegularExpression opaque(QStringLiteral("\\A[A-Za-z0-9_-]{43}\\z"));
    if (!url.isValid() || !opaque.match(token).hasMatch()) return std::nullopt;
    std::optional<QUrl> origin;
    if (url.scheme() == u"localfirstkb") {
        const auto args = QUrlQuery(url).queryItems(QUrl::FullyDecoded);
        if (url.authority() != u"join" || !url.path().isEmpty() || args.size() != 1 || args.first().first != u"server")
            return std::nullopt;
        origin = sharingOrigin(QUrl(args.first().second, QUrl::StrictMode));
    } else if (url.path() == u"/join" && !url.hasQuery()) {
        origin = sharingOrigin(url.adjusted(QUrl::RemovePath | QUrl::RemoveFragment));
    }
    if (!origin) return std::nullopt;
    return InviteLink{*origin, token};
}

} // namespace kb_sync
