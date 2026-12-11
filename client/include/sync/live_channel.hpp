#pragma once

#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>

namespace lotus_sync {

class LiveChannel final : public QObject {
    Q_OBJECT

public:
    LiveChannel(const QUrl &base, const QString &vault, const QString &token);
    void setServerGeneration(const QString &generation, bool ready);
    void setDocuments(const QSet<QString> &ids);
    bool isReady() const;
    void sendPresence(const QString &document, const QByteArray &anchor, const QByteArray &head);
    void leavePresence();

signals:
    void statusChanged(const QString &status);
    void subscribed(const QSet<QString> &documents);
    void deltaCommitted(const QString &document);
    void peerPresence(const QString &document, const QString &participant, const QString &name,
                      const QByteArray &anchor, const QByteArray &head);
    void peerLeft(const QString &document, const QString &participant);
    void disconnected();
    void accessRevoked();

private:
    void open();
    void sendSubscription();
    void send(const QJsonObject &message);
    void receive(const QString &text);
    void delayReconnect();

    QWebSocket m_socket;
    QTimer m_retry;
    QTimer m_deadline;
    QUrl m_url;
    QString m_token;
    QString m_generation;
    QSet<QString> m_requested;
    QSet<QString> m_subscribed;
    QSet<QString> m_inFlight;
    bool m_waiting{false};
    bool m_ready{false};
    bool m_revoked{false};
    bool m_generation_ready{false};
    bool m_valid_endpoint{false};
    int m_backoff{500};
};

} // namespace lotus_sync
