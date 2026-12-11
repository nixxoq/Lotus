#include "sync/live_channel.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkRequest>
#include <QSignalBlocker>
#include <QUuid>
#include <algorithm>

namespace lotus_sync {
namespace {
bool isUuid(const QString &value) {
    return value.size() == 36 && !QUuid(value).isNull();
}
}

LiveChannel::LiveChannel(const QUrl &base, const QString &vault, const QString &token)
    : m_url(base), m_token(token) {
    m_url.setScheme(base.scheme() == QStringLiteral("https") ? QStringLiteral("wss") : QStringLiteral("ws"));
    m_url.setPath(QStringLiteral("/api/v1/vaults/%1/live").arg(vault));
    m_url.setQuery(QString());
    m_url.setFragment(QString());
    m_url.setUserInfo(QString());
    m_socket.setMaxAllowedIncomingFrameSize(8192);
    m_socket.setMaxAllowedIncomingMessageSize(8192);
    m_retry.setSingleShot(true);
    m_deadline.setSingleShot(true);
    connect(&m_retry, &QTimer::timeout, this, &LiveChannel::open);
    connect(&m_deadline, &QTimer::timeout, this, [this] {
        m_socket.abort();
        delayReconnect();
    });
    connect(&m_socket, &QWebSocket::connected, this, &LiveChannel::sendSubscription);
    connect(&m_socket, &QWebSocket::textMessageReceived, this, &LiveChannel::receive);
    connect(&m_socket, &QWebSocket::disconnected, this, &LiveChannel::delayReconnect);
    connect(&m_socket, &QWebSocket::errorOccurred, this, [this] {
        if (m_socket.state() == QAbstractSocket::UnconnectedState) delayReconnect();
    });
    m_valid_endpoint = base.isValid() && !base.host().isEmpty() && base.userInfo().isEmpty() && isUuid(vault)
        && (base.scheme() == QStringLiteral("http") || base.scheme() == QStringLiteral("https"));
    if (!m_valid_endpoint) {
        QTimer::singleShot(0, this, [this] { emit statusChanged(tr("Live unavailable · Invalid server URL")); });
    }
}

void LiveChannel::setServerGeneration(const QString &generation, bool ready) {
    if (!m_valid_endpoint || m_revoked || (m_generation == generation && m_generation_ready == ready)) return;
    m_generation = generation;
    m_generation_ready = ready;
    m_retry.stop();
    m_deadline.stop();
    m_backoff = 500;
    m_ready = false;
    m_waiting = false;
    m_subscribed.clear();
    m_inFlight.clear();
    {
        const QSignalBlocker blocker(&m_socket);
        m_socket.abort();
    }
    emit disconnected();
    if (ready) m_retry.start(0);
    else emit statusChanged(tr("Live reconnecting · Server recovery"));
}

void LiveChannel::open() {
    if (!m_generation_ready) return;
    emit statusChanged(tr("Live connecting"));
    QNetworkRequest request(m_url);
    request.setRawHeader("Authorization", "Bearer " + m_token.toUtf8());
    if (!m_generation.isEmpty()) request.setRawHeader("X-Lotus-Generation", m_generation.toLatin1());
    m_deadline.start(5000);
    m_socket.open(request);
}

void LiveChannel::delayReconnect() {
    if (m_revoked || !m_generation_ready) return;
    m_deadline.stop();
    m_ready = false;
    m_waiting = false;
    m_subscribed.clear();
    m_inFlight.clear();
    if (m_socket.closeCode() == QWebSocketProtocol::CloseCodePolicyViolated &&
        m_socket.closeReason() == u"vault_access_revoked") {
        m_revoked = true;
        m_retry.stop();
        emit accessRevoked();
        return;
    }
    emit disconnected();
    emit statusChanged(tr("Live unavailable · HTTP sync"));
    if (!m_retry.isActive()) {
        m_retry.start(m_backoff);
        m_backoff = std::min(m_backoff * 2, 30000);
    }
}

bool LiveChannel::isReady() const { return m_ready && m_socket.state() == QAbstractSocket::ConnectedState; }

void LiveChannel::setDocuments(const QSet<QString> &ids) {
    if (m_requested == ids) return;
    m_requested = ids;
    if (m_socket.state() == QAbstractSocket::ConnectedState && !m_waiting) sendSubscription();
}

void LiveChannel::sendSubscription() {
    QJsonArray ids;
    for (const auto &id : m_requested) ids.append(id);
    m_inFlight = m_requested;
    m_waiting = true;
    send({{"type", "subscribe"}, {"document_ids", ids}});
    m_deadline.start(5000);
}

void LiveChannel::send(const QJsonObject &message) {
    if (m_socket.state() != QAbstractSocket::ConnectedState) return;
    if (m_socket.bytesToWrite() > 64 * 1024) {
        m_socket.abort();
        return;
    }
    m_socket.sendTextMessage(QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact)));
}

void LiveChannel::sendPresence(const QString &document, const QByteArray &anchor, const QByteArray &head) {
    if (!isReady() || !m_subscribed.contains(document) || !m_requested.contains(document)
        || anchor.isEmpty() || anchor.size() > 256 || head.isEmpty() || head.size() > 256) return;
    send({{"type", "presence"}, {"document_id", document},
          {"anchor", QString::fromLatin1(anchor.toBase64())}, {"head", QString::fromLatin1(head.toBase64())}});
}

void LiveChannel::leavePresence() {
    if (isReady()) send({{"type", "presence_leave"}});
}

void LiveChannel::receive(const QString &text) {
    const auto object = QJsonDocument::fromJson(text.toUtf8()).object();
    const auto type = object.value("type").toString();
    if (type == QStringLiteral("subscribed")) {
        if (!m_waiting) return;
        QSet<QString> accepted;
        for (const auto &id : object.value("document_ids").toArray())
            if (m_inFlight.contains(id.toString())) accepted.insert(id.toString());
        m_deadline.stop();
        m_waiting = false;
        m_ready = true;
        m_backoff = 500;
        m_subscribed = accepted;
        emit statusChanged(tr("Live connected"));
        emit subscribed(accepted & m_requested);
        if (m_inFlight != m_requested && !m_waiting) sendSubscription();
        return;
    }
    const auto document = object.value("document_id").toString();
    if (!isReady() || !m_requested.contains(document) || !m_subscribed.contains(document)) return;
    if (type == QStringLiteral("delta")) {
        emit deltaCommitted(document);
        return;
    }
    const auto participant = object.value("participant_id").toString();
    if (!isUuid(participant)) return;
    if (type == QStringLiteral("presence_left")) {
        emit peerLeft(document, participant);
    } else if (type == QStringLiteral("presence")) {
        const auto name = object.value("name").toString();
        const auto anchor = QByteArray::fromBase64(object.value("anchor").toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        const auto head = QByteArray::fromBase64(object.value("head").toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        if (!name.isEmpty() && name.size() <= 128 && !anchor.isEmpty() && anchor.size() <= 256 && !head.isEmpty() && head.size() <= 256)
            emit peerPresence(document, participant, name, anchor, head);
    }
}

} // namespace lotus_sync
