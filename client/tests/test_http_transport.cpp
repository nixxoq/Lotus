#include "sync/http_transport.hpp"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QTimer>
#include <QUrlQuery>
#include <functional>

#include <limits>

using namespace lotus_sync;

namespace {
const QString documentId = QStringLiteral("2a2f4143-a450-47d4-81ea-85052cf01d21");
const QString vaultId = QStringLiteral("3a2f4143-a450-47d4-81ea-85052cf01d21");
const QByteArray oldGeneration = "4a2f4143-a450-47d4-81ea-85052cf01d21";
const QByteArray newGeneration = "5a2f4143-a450-47d4-81ea-85052cf01d21";

bool legacyDiscovery(QTcpSocket *socket, const QByteArray &request) {
    if (!request.startsWith("GET /api/v1/server-state HTTP/")) return false;
    socket->write("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
    socket->disconnectFromHost();
    return true;
}

// Uses real loopback HTTP while the transport runs its nested Qt event loop.
class HttpFixture : public QTcpServer {
public:
    HttpFixture(int status, QByteArray body, bool respond = true)
        : m_status(status), m_body(std::move(body)), m_respond(respond) {
        connect(this, &QTcpServer::newConnection, this, [this] {
            auto *socket = nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                m_request += socket->readAll();
                const auto headerEnd = m_request.indexOf("\r\n\r\n");
                if (headerEnd < 0 || m_answered) return;
                int contentLength = 0;
                for (const auto &header : m_request.left(headerEnd).split('\n')) {
                    if (header.toLower().startsWith("content-length:"))
                        contentLength = header.mid(header.indexOf(':') + 1).trimmed().toInt();
                }
                if (m_request.size() < headerEnd + 4 + contentLength) return;
                if (legacyDiscovery(socket, m_request)) {
                    m_request.clear();
                    return;
                }
                m_answered = true;
                if (!m_respond) return;
                socket->write("HTTP/1.1 " + QByteArray::number(m_status) + " Response\r\n"
                              "Content-Type: application/json\r\nConnection: close\r\nContent-Length: "
                              + QByteArray::number(m_body.size()) + "\r\n\r\n" + m_body);
                socket->disconnectFromHost();
            });
        });
        listen(QHostAddress::LocalHost, 0);
    }

    QUrl url() const {
        return QUrl(QStringLiteral("http://127.0.0.1:%1").arg(serverPort()));
    }
    QJsonObject requestBody() const {
        return QJsonDocument::fromJson(m_request.mid(m_request.indexOf("\r\n\r\n") + 4)).object();
    }
    QByteArray requestLine() const { return m_request.left(m_request.indexOf("\r\n")); }

private:
    int m_status;
    QByteArray m_body;
    bool m_respond;
    bool m_answered{false};
    QByteArray m_request;
};

class ChunkFixture : public QTcpServer {
public:
    using Handler = std::function<QPair<int, QByteArray>(const QByteArray &, const QJsonObject &)>;
    explicit ChunkFixture(Handler handler) : m_handler(std::move(handler)) {
        connect(this, &QTcpServer::newConnection, this, [this] {
            auto *socket = nextPendingConnection();
            auto bytes = std::make_shared<QByteArray>();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, this, [this, socket, bytes] {
                bytes->append(socket->readAll());
                const auto headerEnd = bytes->indexOf("\r\n\r\n");
                if (headerEnd < 0 || socket->property("answered").toBool()) return;
                qsizetype length = 0;
                for (const auto &header : bytes->left(headerEnd).split('\n'))
                    if (header.toLower().startsWith("content-length:"))
                        length = header.mid(header.indexOf(':') + 1).trimmed().toLongLong();
                if (bytes->size() < headerEnd + 4 + length) return;
                socket->setProperty("answered", true);
                if (legacyDiscovery(socket, *bytes)) return;
                ++requests;
                const auto response = m_handler(bytes->left(bytes->indexOf("\r\n")),
                    QJsonDocument::fromJson(bytes->mid(headerEnd + 4)).object());
                if (response.first == 0) { socket->disconnectFromHost(); return; }
                socket->write("HTTP/1.1 " + QByteArray::number(response.first) + " Response\r\n"
                    "Content-Type: application/json\r\nConnection: close\r\nContent-Length: "
                    + QByteArray::number(response.second.size()) + "\r\n\r\n" + response.second);
                socket->disconnectFromHost();
            });
        });
        listen(QHostAddress::LocalHost, 0);
    }
    QUrl url() const { return QUrl(QStringLiteral("http://127.0.0.1:%1").arg(serverPort())); }
    int requests{0};
private:
    Handler m_handler;
};

class AttachmentFixture : public QTcpServer {
public:
    using Handler = std::function<QByteArray(const QByteArray &)>;
    explicit AttachmentFixture(Handler handler, bool legacy = true) : m_handler(std::move(handler)) {
        connect(this, &QTcpServer::newConnection, this, [this, legacy] {
            auto *socket = nextPendingConnection();
            auto bytes = std::make_shared<QByteArray>();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, this, [this, socket, bytes, legacy] {
                bytes->append(socket->readAll());
                const auto end = bytes->indexOf("\r\n\r\n");
                if (end < 0 || socket->property("answered").toBool()) return;
                qint64 length = 0;
                for (const auto &header : bytes->left(end).split('\n'))
                    if (header.toLower().startsWith("content-length:"))
                        length = header.mid(header.indexOf(':') + 1).trimmed().toLongLong();
                if (bytes->size() < end + 4 + length) return;
                socket->setProperty("answered", true);
                if (legacy && legacyDiscovery(socket, *bytes)) return;
                ++requests;
                const auto response = m_handler(*bytes);
                socket->write(response);
                socket->disconnectFromHost();
            });
        });
        listen(QHostAddress::LocalHost, 0);
    }
    QUrl url() const { return QUrl(QStringLiteral("http://127.0.0.1:%1").arg(serverPort())); }
    int requests{0};
private:
    Handler m_handler;
};

QJsonObject attachment(const QString &state = QStringLiteral("published"), qint64 size = 3, qint64 offset = 3) {
    return {{"id", documentId}, {"vault_id", vaultId}, {"path", QStringLiteral("assets/Звук 😀.bin")},
        {"total_size", size}, {"next_offset", offset}, {"state", state},
        {"sha256", QString(64, u'a')}, {"created_at", 1700000000}};
}

QByteArray attachmentResponse(int status, const QByteArray &body, const QByteArray &headers = "Content-Type: application/json\r\n") {
    return "HTTP/1.1 " + QByteArray::number(status) + " Response\r\nConnection: close\r\nContent-Length: "
        + QByteArray::number(body.size()) + "\r\n" + headers + "\r\n" + body;
}

QByteArray attachmentHeaders(quint64 offset, quint64 next, quint64 size) {
    return "Content-Type: application/octet-stream\r\nX-Attachment-Offset: " + QByteArray::number(offset)
        + "\r\nX-Attachment-Next-Offset: " + QByteArray::number(next)
        + "\r\nX-Attachment-Size: " + QByteArray::number(size)
        + "\r\nX-Attachment-Sha256: " + QByteArray(64, 'a') + "\r\n";
}

QJsonObject delta(qint64 id, const QString &payload = QStringLiteral("AQI=")) {
    return {{QStringLiteral("id"), id}, {QStringLiteral("client_id"), 12},
            {QStringLiteral("clock"), 1}, {QStringLiteral("delta_base64"), payload},
            {QStringLiteral("created_at"), 1700000000}};
}

QByteArray pullBody(const QJsonArray &deltas, bool hasMore = false) {
    return QJsonDocument(QJsonObject{{QStringLiteral("document_id"), documentId},
                                    {QStringLiteral("deltas"), deltas},
                                    {QStringLiteral("has_more"), hasMore},
                                    {QStringLiteral("latest_snapshot"), QJsonValue::Null}})
        .toJson(QJsonDocument::Compact);
}

QJsonObject document(const QString &path = QStringLiteral("note.md"), qint64 version = 1,
                     bool deleted = false) {
    return {{"id", documentId}, {"vault_id", vaultId}, {"path", path},
            {"clock_vector_base64", QJsonValue::Null}, {"created_at", 1700000000},
            {"updated_at", 1700000001}, {"version", version}, {"deleted", deleted}};
}
}

class TestHttpTransport : public QObject {
    Q_OBJECT
private slots:
    void restoredServerRejectsAWellFormedReplyWithTheWrongGeneration() {
        QByteArray current = oldGeneration;
        QList<QByteArray> pushes;
        AttachmentFixture server([&](const QByteArray &request) {
            const auto header = "X-Lotus-Generation: " + current + "\r\n";
            if (request.startsWith("GET /api/v1/server-state HTTP/")) {
                const QJsonObject state{{"generation", QString::fromLatin1(current)},
                                        {"restore_protocol", 1}, {"restored", current == newGeneration}};
                return attachmentResponse(200, QJsonDocument(state).toJson(), header);
            }
            pushes.append(request);
            const QJsonObject reply{{"status", "ok"}, {"document_id", documentId}, {"delta_id", 19}};
            return attachmentResponse(201, QJsonDocument(reply).toJson(), header);
        }, false);
        HttpSyncTransport transport(server.url());
        const auto oldState = transport.serverState();
        QCOMPARE(oldState.generation.toUtf8(), oldGeneration);
        QVERIFY(!oldState.restored);
        transport.pinServerGeneration(oldState.generation);
        current = newGeneration;
        const auto stale = transport.pushDelta("token", documentId, 7, 0, QByteArray::fromHex("0000"));
        QCOMPARE(stale.error_message, QStringLiteral("SERVER_RESTORED"));
        QCOMPARE(stale.http_status, 409);
        QVERIFY(!stale.success);
        QVERIFY(pushes.last().toLower().contains("x-lotus-generation: " + oldGeneration));

        const auto recoveredState = transport.serverState();
        QCOMPARE(recoveredState.generation.toUtf8(), newGeneration);
        QVERIFY(recoveredState.restored);
        transport.pinServerGeneration(recoveredState.generation);
        const auto accepted = transport.pushDelta("token", documentId, 7, 0, QByteArray::fromHex("0000"));
        QVERIFY2(accepted.success, qPrintable(accepted.error_message));
        QVERIFY(pushes.last().toLower().contains("x-lotus-generation: " + newGeneration));
    }

    void registrationShowsServerValidationMessage() {
        HttpFixture server(400, R"({"error":"BAD_REQUEST","message":"Password must be between 8 and 256 characters long","status":400})");
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url());
        const auto result = transport.registerUser("test1", "1234567");
        QVERIFY(!result.success);
        QCOMPARE(result.http_status, 400);
        QCOMPARE(result.error_message, QStringLiteral("Password must be between 8 and 256 characters long"));
    }


    void attachmentBinaryUploadAndLostReplyRetry() {
        const QByteArray binary = QByteArray::fromHex("00ff0a");
        QList<QByteArray> requests;
        AttachmentFixture server([&](const QByteArray &wire) {
            requests.append(wire);
            if (requests.size() == 1) return QByteArray("HTTP/1.1 200 OK\r\nContent-Length: 200\r\nConnection: close\r\n\r\n{}");
            return attachmentResponse(200, QJsonDocument(attachment()).toJson());
        });
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url());
        QVERIFY(!transport.uploadAttachmentChunk("secret", vaultId, documentId, 0, binary).success);
        const auto retried = transport.uploadAttachmentChunk("secret", vaultId, documentId, 0, binary);
        QVERIFY2(retried.success, qPrintable(retried.error_message));
        QCOMPARE(retried.info.next_offset, quint64(binary.size()));
        QCOMPARE(requests.size(), 2);
        for (const auto &wire : requests) {
            QVERIFY(wire.startsWith("PUT /api/v1/vaults/" + vaultId.toUtf8() + "/attachments/" + documentId.toUtf8() + "/chunks?offset=0 HTTP/1.1\r\n"));
            QVERIFY(wire.contains("Content-Type: application/octet-stream\r\n"));
            QVERIFY(wire.contains("Authorization: Bearer secret\r\n"));
            QCOMPARE(wire.mid(wire.indexOf("\r\n\r\n") + 4), binary);
        }
    }
    void malformedAttachmentMetadata_data() {
        QTest::addColumn<QByteArray>("body");
        QTest::newRow("invalid-json") << QByteArray("no");
        const auto add = [](const char *name, const char *key, const QJsonValue &value) {
            auto root = attachment("uploading", 1024 * 1024 + 1, 0);
            root[key] = value;
            QTest::newRow(name) << QJsonDocument(root).toJson();
        };
        add("wrong-vault", "vault_id", documentId);
        add("wrong-id", "id", vaultId);
        add("wrong-path", "path", "assets/other.bin");
        add("traversal", "path", "../escape");
        add("metadata-path", "path", ".KB/secret");
        add("lotus-metadata-path", "path", ".LOTUS/secret");
        add("nested-legacy-metadata", "path", "nested/.kb/secret");
        add("nested-lotus-metadata", "path", "nested/.lotus/secret");
        add("reserved-path", "path", "assets/CON.bin");
        add("wrong-size", "total_size", 8);
        add("oversize", "total_size", 256 * 1024 * 1024 + 1);
        add("fraction-size", "total_size", 1.5);
        add("wrong-hash", "sha256", QString(64, u'b'));
        add("uppercase-hash", "sha256", QString(64, u'A'));
        add("unaligned-offset", "next_offset", 1);
        add("past-end", "next_offset", 1024 * 1024 + 2);
        add("unknown-state", "state", "done");
        add("wrong-state-for-status", "state", "published");
        add("invalid-created", "created_at", "yesterday");
    }
    void malformedAttachmentMetadata() {
        QFETCH(QByteArray, body);
        HttpFixture server(202, body);
        HttpSyncTransport transport(server.url());
        const auto result = transport.startAttachment("token", vaultId, documentId,
            attachment()["path"].toString(), 1024 * 1024 + 1, QString(64, u'a'));
        QVERIFY(!result.success);
        QVERIFY(result.info.id.isEmpty());
        QCOMPARE(result.http_status, 202);
    }
    void attachmentStartAndCancelledMetadata() {
        const auto staged = attachment("uploading", 1024 * 1024 + 1, 1024 * 1024);
        HttpFixture server(202, QJsonDocument(staged).toJson());
        HttpSyncTransport transport(server.url());
        const auto started = transport.startAttachment("token", vaultId, documentId,
            staged["path"].toString(), 1024 * 1024 + 1, QString(64, u'a'));
        QVERIFY2(started.success, qPrintable(started.error_message));
        QCOMPARE(started.info.next_offset, quint64(1024 * 1024));
        QCOMPARE(server.requestBody()["total_size"].toInteger(), qint64(1024 * 1024 + 1));
        auto cancelled = staged;
        cancelled["state"] = "cancelled";
        HttpFixture cancelledServer(200, QJsonDocument(cancelled).toJson());
        transport.setBaseUrl(cancelledServer.url());
        const auto metadata = transport.attachmentMetadata("token", vaultId, documentId);
        QVERIFY2(metadata.success, qPrintable(metadata.error_message));
        QCOMPARE(metadata.info.state, QStringLiteral("cancelled"));
    }
    void attachmentCatalogPagination_data() {
        QTest::addColumn<QString>("fault");
        QTest::newRow("valid") << QString();
        QTest::newRow("duplicate-id") << QStringLiteral("id");
        QTest::newRow("duplicate-unicode-path") << QStringLiteral("path");
        QTest::newRow("cross-vault") << QStringLiteral("vault");
        QTest::newRow("unpublished") << QStringLiteral("state");
        QTest::newRow("empty-more") << QStringLiteral("empty");
        QTest::newRow("parent-file-collision") << QStringLiteral("parent");
        QTest::newRow("child-file-collision") << QStringLiteral("child");
    }
    void attachmentCatalogPagination() {
        QFETCH(QString, fault);
        int page = 0;
        bool queryValid = true;
        AttachmentFixture server([&](const QByteArray &wire) {
            ++page;
            auto info = attachment();
            if (page == 2) {
                queryValid &= wire.startsWith("GET /api/v1/vaults/" + vaultId.toUtf8() + "/attachments?limit=100&after_id=" + documentId.toUtf8() + " HTTP/1.1");
                if (fault != "id") info["id"] = vaultId;
                if (fault != "path") info["path"] = "assets/second.bin";
                else info["path"] = info["path"].toString().normalized(QString::NormalizationForm_D).toUpper();
                if (fault == "parent") info["path"] = attachment()["path"].toString() + "/nested.bin";
                if (fault == "child") info["path"] = "assets";
                if (fault == "vault") info["vault_id"] = documentId;
                if (fault == "state") { info["state"] = "uploading"; info["next_offset"] = 0; }
            }
            return attachmentResponse(200, QJsonDocument(QJsonObject{{"attachments", page == 2 && fault == "empty" ? QJsonArray{} : QJsonArray{info}},
                {"has_more", page == 1 || fault == "empty"}}).toJson());
        });
        HttpSyncTransport transport(server.url());
        const auto result = transport.listAttachments("token", vaultId);
        QCOMPARE(result.success, fault.isEmpty());
        QVERIFY(queryValid);
        QCOMPARE(server.requests, 2);
        QCOMPARE(result.attachments.size(), fault.isEmpty() ? 2 : 0);
    }
    void attachmentDownloadHeaderValidation_data() {
        QTest::addColumn<QByteArray>("headers");
        QTest::addColumn<QByteArray>("body");
        QTest::addColumn<bool>("valid");
        const auto normal = attachmentHeaders(0, 3, 3);
        QTest::newRow("binary") << normal << QByteArray::fromHex("00ff0a") << true;
        auto wrong = normal;
        wrong.replace("Offset: 0", "Offset: 1");
        QTest::newRow("wrong-offset") << wrong << QByteArray("abc") << false;
        wrong = normal;
        wrong.replace("Next-Offset: 3", "Next-Offset: 4");
        QTest::newRow("wrong-next") << wrong << QByteArray("abc") << false;
        wrong = normal;
        wrong.replace("Size: 3", "Size: 4");
        QTest::newRow("short-chunk") << wrong << QByteArray("abc") << false;
        wrong = normal;
        wrong.replace("Size: 3", "Size: 3.0");
        QTest::newRow("fractional-size") << wrong << QByteArray("abc") << false;
        wrong = normal;
        wrong.replace(QByteArray(64, 'a'), QByteArray(64, 'g'));
        QTest::newRow("bad-hash") << wrong << QByteArray("abc") << false;
        QTest::newRow("duplicate-offset") << normal + "X-Attachment-Offset: 0\r\n" << QByteArray("abc") << false;
        QTest::newRow("missing-headers") << QByteArray() << QByteArray("abc") << false;
        QTest::newRow("oversized-body") << attachmentHeaders(0, 1024 * 1024 + 1, 1024 * 1024 + 1)
            << QByteArray(1024 * 1024 + 1, 'x') << false;
    }
    void attachmentDownloadHeaderValidation() {
        QFETCH(QByteArray, headers);
        QFETCH(QByteArray, body);
        QFETCH(bool, valid);
        AttachmentFixture server([&](const QByteArray &) { return attachmentResponse(200, body, headers); });
        HttpSyncTransport transport(server.url());
        const auto result = transport.downloadAttachmentChunk("token", vaultId, documentId, 0);
        QCOMPARE(result.success, valid);
        if (valid) { QCOMPARE(result.data, body); QCOMPARE(result.next_offset, quint64(3)); }
        else QVERIFY(result.data.isEmpty());
    }
    void attachmentMetadataResponseBound() {
        HttpFixture server(200, QByteArray(256 * 1024 + 1, ' '));
        HttpSyncTransport transport(server.url());
        const auto result = transport.attachmentMetadata("token", vaultId, documentId);
        QVERIFY(!result.success);
        QVERIFY(result.info.id.isEmpty());
        QCOMPARE(result.error_message, QStringLiteral("Response exceeds size limit"));
    }
    void attachmentStreamingResponseCannotExceedChunkBound() {
        AttachmentFixture server([](const QByteArray &) {
            const QByteArray bytes(1024 * 1024 + 1, 'x');
            return QByteArray("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n")
                + attachmentHeaders(0, 1024 * 1024, 2 * 1024 * 1024) + "\r\n"
                + QByteArray::number(bytes.size(), 16) + "\r\n" + bytes + "\r\n0\r\n\r\n";
        });
        HttpSyncTransport transport(server.url());
        const auto result = transport.downloadAttachmentChunk("token", vaultId, documentId, 0);
        QVERIFY(!result.success);
        QVERIFY(result.data.isEmpty());
        QCOMPARE(result.error_message, QStringLiteral("Response exceeds size limit"));
    }
    void attachmentCancellationTimeoutAndRedirect() {
        HttpFixture stalled(200, {}, false);
        HttpSyncTransport transport(stalled.url(), 30);
        QCOMPARE(transport.attachmentMetadata("token", vaultId, documentId).error_message, QStringLiteral("Request timed out"));
        transport.setTimeout(1000);
        QTimer::singleShot(10, &stalled, [&] { transport.cancelPendingRequests(); });
        QCOMPARE(transport.downloadAttachmentChunk("token", vaultId, documentId, 0).error_message, QStringLiteral("Request canceled"));
        HttpFixture success(204, {});
        transport.setBaseUrl(success.url());
        QVERIFY(transport.cancelAttachment("token", vaultId, documentId).success);
        HttpFixture conflict(409, "{\"error\":\"ATTACHMENT_PUBLISHED\"}");
        transport.setBaseUrl(conflict.url());
        QCOMPARE(transport.cancelAttachment("token", vaultId, documentId).error_message, QStringLiteral("ATTACHMENT_PUBLISHED"));
        AttachmentFixture redirect([](const QByteArray &) {
            return attachmentResponse(307, {}, "Location: http://127.0.0.1:1/private\r\n");
        });
        transport.setBaseUrl(redirect.url());
        const auto redirected = transport.attachmentMetadata("token", vaultId, documentId);
        QVERIFY(!redirected.success);
        QCOMPARE(redirected.http_status, 307);
        QCOMPARE(redirect.requests, 1);
    }
    void attachmentInvalidRequestsDoNotUseNetwork() {
        HttpFixture server(200, "{}");
        HttpSyncTransport transport(server.url());
        QVERIFY(!transport.startAttachment("token", vaultId, documentId, "../bad", 1, QString(64, u'a')).success);
        QVERIFY(!transport.startAttachment("token", vaultId, documentId, "assets/a", 256 * 1024 * 1024 + 1, QString(64, u'a')).success);
        QVERIFY(!transport.attachmentMetadata("token", "../vault", documentId).success);
        QVERIFY(!transport.uploadAttachmentChunk("token", vaultId, documentId, 1, "a").success);
        QVERIFY(!transport.uploadAttachmentChunk("token", vaultId, documentId, 0, QByteArray(1024 * 1024 + 1, 'a')).success);
        QVERIFY(!transport.downloadAttachmentChunk("token", vaultId, documentId, 256 * 1024 * 1024).success);
        QVERIFY(!transport.cancelAttachment("token", vaultId, "bad").success);
        QVERIFY(server.requestLine().isEmpty());
    }
    void largeDeltaUploadRetriesLostCommitWithOriginalIdentity() {
        const QByteArray bytes(5 * 1024 * 1024 + 9, 'x');
        QByteArray assembled;
        bool valid = true;
        bool committed = false;
        ChunkFixture server([&](const QByteArray &line, const QJsonObject &body) -> QPair<int, QByteArray> {
            valid &= line == "POST /api/v1/sync/delta-chunks HTTP/1.1";
            valid &= body["document_id"].toString() == documentId;
            valid &= body["client_id"].toInteger() == 91 && body["clock"].toInteger() == 17;
            valid &= body["idempotency_key"].toString() == QStringLiteral("original-change-id");
            valid &= body["total_size"].toInteger() == bytes.size();
            valid &= body["sha256"].toString().toLatin1() == QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
            if (!committed) {
                valid &= body["offset"].toInteger() == assembled.size();
                const auto chunk = QByteArray::fromBase64(body["chunk_base64"].toString().toLatin1());
                valid &= chunk.size() <= 1024 * 1024;
                assembled += chunk;
                if (assembled.size() == bytes.size()) {
                    committed = true;
                    return {0, {}};
                }
                return {202, QJsonDocument(QJsonObject{{"status", "incomplete"}, {"document_id", documentId}, {"delta_id", QJsonValue::Null}}).toJson()};
            }
            return {201, QJsonDocument(QJsonObject{{"status", "ok"}, {"document_id", documentId}, {"delta_id", 314}}).toJson()};
        });
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url(), 1000);
        const auto lost = transport.pushDelta("token", documentId, 91, 17, bytes, "original-change-id");
        QVERIFY(!lost.success);
        QVERIFY(committed);
        QCOMPARE(assembled, bytes);
        const auto retried = transport.pushDelta("token", documentId, 91, 17, bytes, "original-change-id");
        QVERIFY2(retried.success, qPrintable(retried.error_message));
        QCOMPARE(retried.delta_id, 314);
        QCOMPARE(server.requests, 7);
        QVERIFY(valid);
    }
    void largeDeltaDownloadChecksEveryChunkAndWholeHash_data() {
        QTest::addColumn<bool>("corrupt");
        QTest::newRow("valid") << false;
        QTest::newRow("corrupted") << true;
    }
    void largeDeltaDownloadChecksEveryChunkAndWholeHash() {
        QFETCH(bool, corrupt);
        const QByteArray bytes(5 * 1024 * 1024 + 9, 'x');
        ChunkFixture server([&](const QByteArray &line, const QJsonObject &) -> QPair<int, QByteArray> {
            if (line.startsWith("GET /api/v1/sync/deltas/")) {
                auto record = delta(6, "");
                record["total_size"] = qint64(bytes.size());
                record["sha256"] = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
                return {200, pullBody({record})};
            }
            const auto target = QUrl::fromEncoded(line.split(' ')[1]);
            const auto offset = QUrlQuery(target).queryItemValue("offset").toLongLong();
            auto chunk = bytes.mid(offset, 1024 * 1024);
            if (corrupt && offset == 0) chunk[0] = 'z';
            return {200, QJsonDocument(QJsonObject{{"document_id", documentId}, {"delta_id", 6},
                {"offset", offset}, {"total_size", qint64(bytes.size())},
                {"chunk_base64", QString::fromLatin1(chunk.toBase64())}}).toJson()};
        });
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url());
        const auto result = transport.pullDeltas("token", documentId, 5);
        QCOMPARE(result.success, !corrupt);
        QCOMPARE(result.last_id, corrupt ? 5 : 6);
        if (corrupt) QVERIFY(result.deltas.isEmpty());
        else QCOMPARE(result.deltas.first().delta_bytes, bytes);
        QCOMPARE(server.requests, 7);
    }
    void canceledLargeUploadStopsBeforeNextChunk() {
        const QByteArray bytes(5 * 1024 * 1024 + 9, 'x');
        HttpSyncTransport *current = nullptr;
        ChunkFixture server([&](const QByteArray &, const QJsonObject &) -> QPair<int, QByteArray> {
            current->cancelPendingRequests();
            return {202, QJsonDocument(QJsonObject{{"status", "incomplete"}, {"document_id", documentId}, {"delta_id", QJsonValue::Null}}).toJson()};
        });
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url());
        current = &transport;
        const auto result = transport.pushDelta("token", documentId, 1, 1, bytes, "key");
        QVERIFY(!result.success);
        QVERIFY(result.error_message.contains("canceled"));
        QCOMPARE(server.requests, 1);
    }
    void malformedPushResponse_data() {
        QTest::addColumn<QByteArray>("body");
        QTest::newRow("invalid-json") << QByteArray("not json");
        QTest::newRow("array") << QByteArray("[]");
        QTest::newRow("missing-id") << QByteArray("{}");
        QTest::newRow("zero-id") << QByteArray("{\"delta_id\":0}");
        QTest::newRow("fraction-id") << QByteArray("{\"delta_id\":1.5}");
        QTest::newRow("wrong-document") << QByteArray("{\"delta_id\":1,\"document_id\":\"wrong\",\"status\":\"ok\"}");
    }
    void malformedPushResponse() {
        QFETCH(QByteArray, body);
        HttpFixture server(201, body);
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url());
        const auto result = transport.pushDelta("token", documentId, 1, 1, "delta", "key");
        QVERIFY(!result.success);
        QCOMPARE(result.http_status, 201);
        QCOMPARE(result.delta_id, 0);
        QVERIFY(!result.error_message.isEmpty());
    }
    void malformedPullResponse_data() {
        QTest::addColumn<QByteArray>("body");
        QTest::newRow("invalid-json") << QByteArray("not json");
        QTest::newRow("missing-fields") << QByteArray("{}");
        QTest::newRow("invalid-base64") << pullBody({delta(6, "!!!AQI=")});
        QTest::newRow("noncanonical-base64") << pullBody({delta(6, "AR==")});
        QTest::newRow("empty-delta") << pullBody({delta(6, "")});
        QTest::newRow("repeated-id") << pullBody({delta(6), delta(6)});
        QTest::newRow("decreasing-id") << pullBody({delta(7), delta(6)});
        QTest::newRow("old-id") << pullBody({delta(5)});
        QTest::newRow("empty-page-with-more") << pullBody({}, true);
        QTest::newRow("non-object-delta") << pullBody({42});
        auto fractional = delta(6);
        fractional["client_id"] = 1.5;
        QTest::newRow("fraction-client-id") << pullBody({fractional});
        auto wrongDocument = QJsonDocument::fromJson(pullBody({delta(6)})).object();
        wrongDocument["document_id"] = vaultId;
        QTest::newRow("wrong-document") << QJsonDocument(wrongDocument).toJson();
    }
    void malformedPullResponse() {
        QFETCH(QByteArray, body);
        HttpFixture server(200, body);
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url());
        const auto result = transport.pullDeltas("token", documentId, 5);
        QVERIFY(!result.success);
        QCOMPARE(result.http_status, 200);
        QVERIFY(result.deltas.isEmpty());
        QVERIFY(!result.error_message.isEmpty());
    }
    void validPullPreservesLargeIntegers() {
        constexpr qint64 largeId = (qint64(1) << 53) + 1;
        auto record = delta(largeId);
        record["clock"] = qint64(std::numeric_limits<quint32>::max());
        HttpFixture server(200, pullBody({record}, true));
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url());
        const auto result = transport.pullDeltas("token", documentId, largeId - 1);
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(result.last_id, largeId);
        QCOMPARE(result.deltas.first().clock, qint64(std::numeric_limits<quint32>::max()));
        QCOMPARE(result.deltas.first().delta_bytes, QByteArray::fromHex("0102"));
        QVERIFY(result.has_more);
    }
    void pushPreservesUnsignedClock() {
        const auto body = QJsonDocument(QJsonObject{{"delta_id", 1}, {"document_id", documentId}, {"status", "ok"}}).toJson();
        HttpFixture server(201, body);
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url());
        const auto result = transport.pushDelta("token", documentId, 1,
                                                std::numeric_limits<quint32>::max(), "delta", "key");
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(server.requestBody()["clock"].toInteger(), qint64(std::numeric_limits<quint32>::max()));
    }
    void emptyEndpointIdsAreRejected() {
        HttpFixture authServer(201, "{\"user_id\":\"\",\"username\":\"a\",\"token\":\"\"}");
        HttpSyncTransport authTransport(authServer.url());
        QVERIFY(!authTransport.registerUser("a", "password").success);
        HttpFixture loginServer(200, "{}");
        HttpSyncTransport loginTransport(loginServer.url());
        QVERIFY(!loginTransport.loginUser("a", "password").success);
        HttpFixture vaultServer(201, "{\"id\":\"\"}");
        HttpSyncTransport vaultTransport(vaultServer.url());
        QVERIFY(!vaultTransport.createVault("token", "vault").success);
        HttpFixture documentServer(201, "{\"id\":\"\"}");
        HttpSyncTransport documentTransport(documentServer.url());
        QVERIFY(!documentTransport.upsertDocument("token", vaultId, "note.md").success);
    }
    void timeoutAppliesToEveryEndpoint() {
        HttpFixture server(200, {}, false);
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url(), 30);
        QElapsedTimer elapsed;
        elapsed.start();
        const auto result = transport.loginUser("a", "password");
        QVERIFY(!result.success);
        QCOMPARE(result.http_status, 0);
        QCOMPARE(result.error_message, QStringLiteral("Request timed out"));
        QVERIFY(elapsed.elapsed() < 1000);
    }
    void canceledRequestDoesNotCancelNextRequest() {
        HttpFixture stalledServer(200, {}, false);
        QVERIFY(stalledServer.isListening());
        HttpSyncTransport transport(stalledServer.url(), 5000);
        QTimer::singleShot(30, &stalledServer, [&transport] { transport.cancelPendingRequests(); });
        QElapsedTimer elapsed;
        elapsed.start();
        const auto canceled = transport.pullDeltas("token", documentId, 0);
        QVERIFY(!canceled.success);
        QCOMPARE(canceled.error_message, QStringLiteral("Request canceled"));
        QVERIFY(elapsed.elapsed() < 1000);
        HttpFixture healthyServer(200, pullBody({}));
        QVERIFY(healthyServer.isListening());
        transport.setBaseUrl(healthyServer.url());
        QVERIFY(transport.pullDeltas("token", documentId, 0).success);
    }
    void stableDocumentRegistration() {
        HttpFixture server(201, QJsonDocument(document()).toJson());
        QVERIFY(server.isListening());
        HttpSyncTransport transport(server.url());
        const auto result = transport.upsertDocument("token", vaultId, "note.md", documentId);
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(result.document_id, documentId);
        QCOMPARE(result.info.document_id, documentId);
        QCOMPARE(result.info.path, QStringLiteral("note.md"));
        QCOMPARE(result.info.version, 1);
        QVERIFY(!result.info.deleted);
        QCOMPARE(server.requestBody()["id"].toString(), documentId);
        QCOMPARE(server.requestBody()["path"].toString(), QStringLiteral("note.md"));
    }
    void registrationRejectsUnexpectedIdentity() {
        HttpFixture server(201, QJsonDocument(document()).toJson());
        HttpSyncTransport transport(server.url());
        const auto result = transport.upsertDocument("token", vaultId, "note.md", vaultId);
        QVERIFY(!result.success);
        QCOMPARE(result.http_status, 201);
        QVERIFY(result.document_id.isEmpty());
    }
    void catalogContainsTombstones() {
        auto removed = document("removed.md", 4, true);
        removed["id"] = QStringLiteral("4a2f4143-a450-47d4-81ea-85052cf01d21");
        HttpFixture server(200, QJsonDocument(QJsonArray{document(), removed}).toJson());
        HttpSyncTransport transport(server.url());
        const auto result = transport.listDocuments("token", vaultId);
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(result.documents.size(), 2);
        QCOMPARE(result.documents.last().path, QStringLiteral("removed.md"));
        QCOMPARE(result.documents.last().version, 4);
        QVERIFY(result.documents.last().deleted);
        QCOMPARE(server.requestLine(), "GET /api/v1/vaults/" + vaultId.toUtf8() + "/documents HTTP/1.1");
    }
    void malformedCatalog_data() {
        QTest::addColumn<QByteArray>("body");
        QTest::newRow("invalid-json") << QByteArray("not json");
        QTest::newRow("object") << QByteArray("{}");
        QTest::newRow("duplicate-id") << QJsonDocument(QJsonArray{document(), document()}).toJson();
        auto duplicatePath = document();
        duplicatePath["id"] = QStringLiteral("4a2f4143-a450-47d4-81ea-85052cf01d21");
        QTest::newRow("duplicate-live-path") << QJsonDocument(QJsonArray{document(), duplicatePath}).toJson();
        auto wrongVault = document();
        wrongVault["vault_id"] = documentId;
        QTest::newRow("wrong-vault") << QJsonDocument(QJsonArray{wrongVault}).toJson();
        auto missingVersion = document();
        missingVersion.remove("version");
        QTest::newRow("missing-version") << QJsonDocument(QJsonArray{missingVersion}).toJson();
        auto wrongDeleted = document();
        wrongDeleted["deleted"] = 0;
        QTest::newRow("wrong-deleted-type") << QJsonDocument(QJsonArray{wrongDeleted}).toJson();
    }
    void malformedCatalog() {
        QFETCH(QByteArray, body);
        HttpFixture server(200, body);
        HttpSyncTransport transport(server.url());
        const auto result = transport.listDocuments("token", vaultId);
        QVERIFY(!result.success);
        QVERIFY(result.documents.isEmpty());
        QCOMPARE(result.http_status, 200);
    }
    void metadataRequestsCarryPreconditions() {
        HttpFixture renameServer(200, QJsonDocument(document("renamed.md", 4)).toJson());
        HttpSyncTransport renameTransport(renameServer.url());
        const auto renamed = renameTransport.renameDocument("token", documentId, "renamed.md", 3, "rename-key");
        QVERIFY2(renamed.success, qPrintable(renamed.error_message));
        QCOMPARE(renamed.info.version, 4);
        QCOMPARE(renameServer.requestBody()["expected_version"].toInteger(), 3);
        QCOMPARE(renameServer.requestBody()["idempotency_key"].toString(), QStringLiteral("rename-key"));
        QCOMPARE(renameServer.requestLine(), "PATCH /api/v1/documents/" + documentId.toUtf8() + " HTTP/1.1");

        HttpFixture deleteServer(200, QJsonDocument(document("renamed.md", 5, true)).toJson());
        HttpSyncTransport deleteTransport(deleteServer.url());
        const auto deleted = deleteTransport.deleteDocument("token", documentId, 4, "delete-key");
        QVERIFY2(deleted.success, qPrintable(deleted.error_message));
        QVERIFY(deleted.info.deleted);
        QCOMPARE(deleteServer.requestBody()["expected_version"].toInteger(), 4);
        QCOMPARE(deleteServer.requestBody()["idempotency_key"].toString(), QStringLiteral("delete-key"));
        QCOMPARE(deleteServer.requestLine(), "DELETE /api/v1/documents/" + documentId.toUtf8() + " HTTP/1.1");
    }
    void metadataConflictIsNotAcknowledged() {
        HttpFixture server(409, "{\"error\":\"VERSION_CONFLICT\"}");
        HttpSyncTransport transport(server.url());
        const auto result = transport.deleteDocument("token", documentId, 4, "delete-key");
        QVERIFY(!result.success);
        QCOMPARE(result.http_status, 409);
        QCOMPARE(result.error_message, QStringLiteral("VERSION_CONFLICT"));
        QVERIFY(result.document_id.isEmpty());
    }
    void invalidClientIdIsNotTruncated() {
        HttpFixture server(201, "{}");
        HttpSyncTransport transport(server.url());
        const auto result = transport.pushDelta("token", documentId,
                                                std::numeric_limits<quint64>::max(), 1, "delta");
        QVERIFY(!result.success);
        QCOMPARE(result.http_status, 0);
        QVERIFY(server.requestLine().isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestHttpTransport)
#include "test_http_transport.moc"
