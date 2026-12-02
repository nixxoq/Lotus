#pragma once

#include "sync/sync_engine.hpp"

#include <QCryptographicHash>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QMetaObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QUrl>
#include <QUrlQuery>
#include <functional>
#include <memory>
#include <mutex>

namespace lotus_sync::test {

class LoopbackSyncServer {
public:
    struct PullReply {
        int status{200};
        QString error;
        QList<DeltaRecord> deltas;
        bool has_more{false};
        QByteArray bootstrap_snapshot;
        int64_t bootstrap_through{0};
        bool disconnect{false};
    };

    using PullHandler = std::function<PullReply(const QString &documentId, int64_t afterId)>;

    LoopbackSyncServer() : m_state(std::make_shared<State>()) {
        m_thread.setObjectName(QStringLiteral("LoopbackSyncServer"));
        m_worker = new Worker(m_state);
        m_worker->moveToThread(&m_thread);
        QObject::connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
        m_thread.start();

        quint16 port = 0;
        QMetaObject::invokeMethod(m_worker, [w = m_worker, &port] {
            port = w->start();
        }, Qt::BlockingQueuedConnection);
        m_port = port;
    }

    ~LoopbackSyncServer() {
        m_thread.quit();
        m_thread.wait();
    }

    LoopbackSyncServer(const LoopbackSyncServer &) = delete;
    LoopbackSyncServer &operator=(const LoopbackSyncServer &) = delete;

    [[nodiscard]] QUrl url() const {
        return QUrl(QStringLiteral("http://127.0.0.1:%1").arg(m_port));
    }

    void addRemoteDelta(const QString &documentId, quint64 clientId, qint64 clock,
                        const QByteArray &deltaBytes, int64_t deltaId = 0) {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        const int64_t id = deltaId > 0 ? deltaId : ++m_state->nextDeltaId;
        if (id > m_state->nextDeltaId) m_state->nextDeltaId = id;
        m_state->deltas[documentId].append({id, clientId, clock, deltaBytes, 1700000000});
    }

    void setPullHandler(PullHandler handler) {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->pullHandler = std::move(handler);
    }

    [[nodiscard]] QList<int64_t> pullCursors() const {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->cursors;
    }

private:
    struct State {
        mutable std::mutex mutex;
        int64_t nextDeltaId{100};
        QMap<QString, QList<DeltaRecord>> deltas;
        QMap<QString, QByteArray> snapshots;
        QList<int64_t> cursors;
        PullHandler pullHandler;
    };

    class Worker final : public QObject {
    public:
        explicit Worker(std::shared_ptr<State> state) : m_state(std::move(state)) {}

        quint16 start() {
            m_server = new QTcpServer(this);
            QObject::connect(m_server, &QTcpServer::newConnection, this, [this] {
                while (auto *socket = m_server->nextPendingConnection()) {
                    auto buffer = std::make_shared<QByteArray>();
                    auto handled = std::make_shared<bool>(false);
                    QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                    QObject::connect(socket, &QTcpSocket::readyRead, this, [this, socket, buffer, handled] {
                        if (*handled) return;
                        buffer->append(socket->readAll());
                        const auto headerEnd = buffer->indexOf("\r\n\r\n");
                        if (headerEnd < 0) return;
                        qsizetype contentLength = 0;
                        for (const auto &line : buffer->left(headerEnd).split('\n')) {
                            if (line.toLower().startsWith("content-length:")) {
                                contentLength = line.mid(line.indexOf(':') + 1).trimmed().toLongLong();
                            }
                        }
                        if (buffer->size() < headerEnd + 4 + contentLength) return;
                        *handled = true;
                        handleRequest(socket, *buffer);
                    });
                }
            });
            m_server->listen(QHostAddress::LocalHost, 0);
            return m_server->serverPort();
        }

    private:
        static void writeResponse(QTcpSocket *socket, int status, const QByteArray &contentType, const QByteArray &body) {
            socket->write("HTTP/1.1 " + QByteArray::number(status) + " Response\r\n"
                          "Content-Type: " + contentType + "\r\n"
                          "Connection: close\r\n"
                          "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
            socket->flush();
            socket->disconnectFromHost();
        }

        void handleRequest(QTcpSocket *socket, const QByteArray &raw) {
            const auto firstLineEnd = raw.indexOf("\r\n");
            const auto parts = raw.left(firstLineEnd).split(' ');
            if (parts.size() < 2) {
                socket->abort();
                return;
            }
            const QUrl target(QString::fromUtf8(parts.at(1)));
            const QString path = target.path();
            const QUrlQuery query(target);

            constexpr QStringView kDeltasPrefix = u"/api/v1/sync/deltas/";
            constexpr QStringView kSnapshotChunksPrefix = u"/api/v1/sync/snapshot-chunks/";

            if (path.startsWith(kSnapshotChunksPrefix)) {
                const QString rest = path.mid(kSnapshotChunksPrefix.size());
                const QString docId = rest.section(u'/', 0, 0);
                const qint64 offset = query.queryItemValue(QStringLiteral("offset")).toLongLong();
                QByteArray snapshot;
                {
                    std::lock_guard<std::mutex> lock(m_state->mutex);
                    snapshot = m_state->snapshots.value(docId);
                }
                constexpr qint64 kChunkBytes = 256 * 1024;
                if (offset < 0 || offset >= snapshot.size()) {
                    writeResponse(socket, 404, "application/json", R"({"error":"NOT_FOUND"})");
                    return;
                }
                const auto chunk = snapshot.mid(qsizetype(offset),
                    qsizetype(std::min<qint64>(kChunkBytes, snapshot.size() - offset)));
                writeResponse(socket, 200, "application/octet-stream", chunk);
                return;
            }

            if (path.startsWith(kDeltasPrefix)) {
                const QString docId = path.mid(kDeltasPrefix.size());
                const int64_t afterId = query.queryItemValue(QStringLiteral("after_id")).toLongLong();
                const int limit = query.queryItemValue(QStringLiteral("limit")).toInt();

                PullReply reply;
                {
                    std::lock_guard<std::mutex> lock(m_state->mutex);
                    m_state->cursors.append(afterId);
                    if (m_state->pullHandler) {
                        reply = m_state->pullHandler(docId, afterId);
                    } else {
                        const int maxCount = limit > 0 ? limit : 100;
                        for (const auto &d : m_state->deltas.value(docId)) {
                            if (d.delta_id > afterId) {
                                if (reply.deltas.size() < maxCount) {
                                    reply.deltas.append(d);
                                } else {
                                    reply.has_more = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (!reply.bootstrap_snapshot.isEmpty()) {
                        m_state->snapshots.insert(docId, reply.bootstrap_snapshot);
                    }
                }

                if (reply.disconnect) {
                    socket->abort();
                    return;
                }
                if (reply.status != 200) {
                    const QJsonObject err{{QStringLiteral("error"), reply.error}};
                    writeResponse(socket, reply.status, "application/json", QJsonDocument(err).toJson(QJsonDocument::Compact));
                    return;
                }

                QJsonArray records;
                for (const auto &d : reply.deltas) {
                    records.append(QJsonObject{
                        {QStringLiteral("id"), qint64(d.delta_id)},
                        {QStringLiteral("client_id"), qint64(d.client_id)},
                        {QStringLiteral("clock"), qint64(d.clock)},
                        {QStringLiteral("delta_base64"), QString::fromLatin1(d.delta_bytes.toBase64())},
                        {QStringLiteral("created_at"), qint64(d.created_at)}
                    });
                }

                QJsonObject root{
                    {QStringLiteral("document_id"), docId},
                    {QStringLiteral("has_more"), reply.has_more},
                    {QStringLiteral("deltas"), records},
                    {QStringLiteral("latest_snapshot"), QJsonValue::Null}
                };
                if (!reply.bootstrap_snapshot.isEmpty()) {
                    const QString sha = QString::fromLatin1(
                        QCryptographicHash::hash(reply.bootstrap_snapshot, QCryptographicHash::Sha256).toHex());
                    root.insert(QStringLiteral("bootstrap_snapshot"), QJsonObject{
                        {QStringLiteral("id"), 1},
                        {QStringLiteral("through_delta_id"), qint64(reply.bootstrap_through)},
                        {QStringLiteral("total_size"), qint64(reply.bootstrap_snapshot.size())},
                        {QStringLiteral("sha256"), sha}
                    });
                }
                writeResponse(socket, 200, "application/json", QJsonDocument(root).toJson(QJsonDocument::Compact));
                return;
            }

            writeResponse(socket, 404, "application/json", R"({"error":"NOT_FOUND"})");
        }

        std::shared_ptr<State> m_state;
        QTcpServer *m_server{nullptr};
    };

    std::shared_ptr<State> m_state;
    QThread m_thread;
    Worker *m_worker{nullptr};
    quint16 m_port{0};
};

} // namespace lotus_sync::test
