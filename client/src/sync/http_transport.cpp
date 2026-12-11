#include "sync/http_transport.hpp"

#include <QCryptographicHash>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSet>
#include <QThread>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <limits>

namespace lotus_sync {
namespace {
const QString malformedResponse = QStringLiteral("Invalid server response");
constexpr qsizetype directDeltaLimit = 5 * 1024 * 1024;
constexpr qsizetype deltaChunkSize = 1024 * 1024;
constexpr qsizetype maximumDeltaSize = 256 * 1024 * 1024;

bool validSha256(const QString &value) {
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](QChar c) {
        return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f');
    });
}

bool validUuid(const QString &text) {
    const QUuid uuid(text);
    return !uuid.isNull() && text.size() == 36
        && uuid.toString(QUuid::WithoutBraces).compare(text, Qt::CaseInsensitive) == 0;
}

bool integer(const QJsonValue &value, qint64 minimum, qint64 maximum, qint64 *out = nullptr) {
    // Qt 6 preserves integral JSON values as signed 64-bit numbers. Avoid toDouble(),
    // which would lose cursor precision beyond 2^53.
    if (!value.isDouble()) return false;
    const qint64 parsed = value.toInteger(std::numeric_limits<qint64>::min());
    if (parsed < minimum || parsed > maximum) return false;
    if (out) *out = parsed;
    return true;
}

bool base64(const QJsonValue &value, QByteArray *out = nullptr, bool allowEmpty = false) {
    if (!value.isString()) return false;
    const auto encoded = value.toString().toLatin1();
    const auto decoded = QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || (!allowEmpty && decoded.decoded.isEmpty()) || decoded.decoded.toBase64() != encoded)
        return false;
    if (out) *out = decoded.decoded;
    return true;
}

bool object(const QByteArray &body, QJsonObject *out) {
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(body, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) return false;
    *out = document.object();
    return true;
}

QString errorMessage(const QByteArray &body, const QString &fallback) {
    QJsonObject root;
    if (object(body, &root) && root[QStringLiteral("error")].isString()) {
        const auto error = root[QStringLiteral("error")].toString();
        if (!error.isEmpty()) return error;
    }
    return fallback;
}

bool documentInfo(const QJsonValue &value, HttpSyncTransport::DocumentInfo *out) {
    if (!value.isObject()) return false;
    const auto root = value.toObject();
    HttpSyncTransport::DocumentInfo info;
    info.document_id = root[QStringLiteral("id")].toString();
    info.vault_id = root[QStringLiteral("vault_id")].toString();
    info.path = root[QStringLiteral("path")].toString();
    const auto clock = root[QStringLiteral("clock_vector_base64")];
    if (!validUuid(info.document_id) || !validUuid(info.vault_id) || info.path.isEmpty()
        || !integer(root[QStringLiteral("version")], 1, std::numeric_limits<qint64>::max(), &info.version)
        || !root[QStringLiteral("deleted")].isBool()
        || !integer(root[QStringLiteral("created_at")], 0, std::numeric_limits<qint64>::max())
        || !integer(root[QStringLiteral("updated_at")], 0, std::numeric_limits<qint64>::max())
        || (!clock.isNull() && !base64(clock, nullptr, true))) return false;
    info.deleted = root[QStringLiteral("deleted")].toBool();
    *out = info;
    return true;
}

constexpr quint64 attachmentChunkSize = 1024 * 1024;
constexpr quint64 maximumAttachmentSize = 256 * 1024 * 1024;
constexpr qsizetype attachmentMetadataLimit = 256 * 1024;
constexpr qsizetype maximumCatalogAttachments = 100000;

QString attachmentPathKey(const QString &path) {
    return path.normalized(QString::NormalizationForm_D).toCaseFolded().normalized(QString::NormalizationForm_C);
}

bool attachmentPath(const QString &path) {
    if (path.isEmpty() || path.toUtf8().size() > 1024 || QString::fromUtf8(path.toUtf8()) != path)
        return false;
    for (const auto c : path) {
        if (c.category() == QChar::Other_Control || QStringLiteral("\\:<>\"|?*").contains(c)) return false;
    }
    const auto parts = attachmentPathKey(path).split(u'/');
    for (const auto &part : parts) {
        if (part == u".lotus" || part == u".kb" || part == u".obsidian") return false;
        if (part.isEmpty() || part == QStringLiteral(".") || part == QStringLiteral("..")
            || part.endsWith(u' ') || part.endsWith(u'.')) return false;
        const auto stem = part.section(u'.', 0, 0);
        if (stem == QStringLiteral("con") || stem == QStringLiteral("prn") || stem == QStringLiteral("aux")
            || stem == QStringLiteral("nul") || (stem.size() == 4 && (stem.startsWith(QStringLiteral("com"))
                || stem.startsWith(QStringLiteral("lpt"))) && stem[3] >= u'1' && stem[3] <= u'9')) return false;
    }
    return true;
}

bool attachmentInfo(const QJsonValue &value, AttachmentInfo *out) {
    if (!value.isObject()) return false;
    const auto root = value.toObject();
    AttachmentInfo info;
    info.id = root["id"].toString().toLower();
    info.vault_id = root["vault_id"].toString().toLower();
    info.path = root["path"].toString();
    info.sha256 = root["sha256"].toString();
    info.state = root["state"].toString();
    qint64 size, offset;
    if (!validUuid(info.id) || !validUuid(info.vault_id) || !attachmentPath(info.path)
        || !validSha256(info.sha256) || !integer(root["total_size"], 0, maximumAttachmentSize, &size)
        || !integer(root["next_offset"], 0, size, &offset)
        || !integer(root["created_at"], 0, std::numeric_limits<qint64>::max())
        || (info.state != QStringLiteral("published") && info.state != QStringLiteral("uploading")
            && info.state != QStringLiteral("cancelled"))) return false;
    info.total_size = quint64(size);
    info.next_offset = quint64(offset);
    if ((info.state == QStringLiteral("published") && offset != size)
        || (info.state == QStringLiteral("uploading") && (size == 0 || offset >= size || offset % attachmentChunkSize != 0))
        || (info.state == QStringLiteral("cancelled") && offset % attachmentChunkSize != 0)) return false;
    *out = info;
    return true;
}

QString attachmentsRoute(const QString &vault, const QString &id = {}) {
    return QStringLiteral("/api/v1/vaults/") + vault.toLower() + QStringLiteral("/attachments")
        + (id.isEmpty() ? QString() : u'/' + id.toLower());
}

bool headerInteger(const QByteArray &value, quint64 *out) {
    if (value.isEmpty() || value.size() > 20
        || !std::all_of(value.cbegin(), value.cend(), [](char c) { return c >= '0' && c <= '9'; })) return false;
    bool ok;
    *out = value.toULongLong(&ok);
    return ok;
}

QByteArray payload(const QJsonObject &root) {
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}
}

HttpSyncTransport::HttpSyncTransport(const QUrl &base_url, int timeout_ms)
    : m_base_url(base_url), m_timeout_ms(std::max(1, timeout_ms)) {}

void HttpSyncTransport::setBaseUrl(const QUrl &base_url) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_base_url == base_url) return;
    m_base_url = base_url;
    m_server_generation.reset();
    cancelPendingRequests();
}

QUrl HttpSyncTransport::baseUrl() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_base_url;
}

void HttpSyncTransport::setTimeout(int timeout_ms) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_timeout_ms = std::max(1, timeout_ms);
}

int HttpSyncTransport::timeout() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_timeout_ms;
}

void HttpSyncTransport::cancelPendingRequests() {
    m_cancellation_generation.fetch_add(1, std::memory_order_relaxed);
}

HttpSyncTransport::ServerState HttpSyncTransport::serverState() const {
    const auto response = request("GET", QStringLiteral("/api/v1/server-state"),
                                  {}, {}, {}, {}, 4096);
    const auto header = QString::fromLatin1(response.headers.value("x-lotus-generation"));
    if (response.status == 404 && header.isEmpty()) return {}; // Before the recovery protocol.
    if (!response.error.isEmpty()) return {{}, false, response.error};
    QJsonObject root;
    if (!object(response.body, &root)
        || !validUuid(header)
        || root["generation"].toString() != header
        || !integer(root["restore_protocol"], 1, 1)
        || !root["restored"].isBool())
        return {{}, false, malformedResponse};
    return {header, root["restored"].toBool(), {}};
}

void HttpSyncTransport::pinServerGeneration(const QString &generation) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_server_generation == generation) return;
    m_server_generation = generation;
    cancelPendingRequests();
}

QString HttpSyncTransport::pinnedServerGeneration() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_server_generation.value_or(QString{});
}

HttpSyncTransport::HttpResponse HttpSyncTransport::request(const QByteArray &method,
                                                          const QString &path,
                                                          const QString &auth_token,
                                                          const QByteArray &body,
                                                          const QString &query,
                                                          const QByteArray &content_type,
                                                          qsizetype maximum_response_bytes) const {
    const auto generation = m_cancellation_generation.load(std::memory_order_relaxed);
    if (QThread::currentThread()->isInterruptionRequested())
        return {0, {}, QStringLiteral("Request canceled"), {}};
    QUrl url;
    int timeout_ms;
    std::optional<QString> serverGeneration;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        url = m_base_url;
        timeout_ms = m_timeout_ms;
        serverGeneration = m_server_generation;
    }
    const bool versioned = path.startsWith(QStringLiteral("/api/"))
        && !path.startsWith(QStringLiteral("/api/v1/auth/"))
        && path != QStringLiteral("/api/v1/server-state");
    if (versioned && !serverGeneration) {
        const auto state = serverState();
        if (!state.error.isEmpty()) return {0, {}, state.error, {}};
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cancellation_generation.load(std::memory_order_relaxed) != generation)
            return {0, {}, QStringLiteral("Request canceled"), {}};
        if (!m_server_generation) m_server_generation = state.generation;
        serverGeneration = m_server_generation;
    }
    url.setPath(path);
    url.setQuery(query);
    url.setFragment(QString());
    if (!url.isValid() || (url.scheme() != QStringLiteral("http") && url.scheme() != QStringLiteral("https"))
        || url.host().isEmpty() || !url.userInfo().isEmpty())
        return {0, {}, QStringLiteral("Invalid server URL"), {}};

    QNetworkAccessManager manager;
    QNetworkRequest networkRequest(url);
    networkRequest.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    if (!content_type.isEmpty() || !body.isEmpty())
        networkRequest.setHeader(QNetworkRequest::ContentTypeHeader, content_type.isEmpty()
            ? QByteArray("application/json") : content_type);
    if (!auth_token.isEmpty())
        networkRequest.setRawHeader("Authorization", (QStringLiteral("Bearer ") + auth_token).toUtf8());
    if (versioned && !serverGeneration->isEmpty())
        networkRequest.setRawHeader("X-Lotus-Generation", serverGeneration->toLatin1());
    auto *reply = manager.sendCustomRequest(networkRequest, method, body);
    reply->setReadBufferSize(64 * 1024);
    QEventLoop loop;
    QTimer timeoutTimer;
    QTimer cancellationTimer;
    timeoutTimer.setSingleShot(true);
    QString aborted;
    QByteArray responseBody;
    const auto abort = [&](const QString &reason) {
        aborted = reason;
        reply->abort();
        loop.quit();
    };
    const auto read = [&] {
        if (!aborted.isEmpty() || !reply->isOpen()) return;
        const auto length = reply->header(QNetworkRequest::ContentLengthHeader);
        bool ok = false;
        const qint64 advertised = length.toLongLong(&ok);
        if ((ok && advertised > maximum_response_bytes)
            || reply->bytesAvailable() > maximum_response_bytes - responseBody.size()) {
            abort(QStringLiteral("Response exceeds size limit"));
            return;
        }
        responseBody += reply->read(maximum_response_bytes - responseBody.size() + 1);
        if (responseBody.size() > maximum_response_bytes)
            abort(QStringLiteral("Response exceeds size limit"));
    };
    QObject::connect(reply, &QNetworkReply::readyRead, &loop, read);
    QObject::connect(reply, &QNetworkReply::metaDataChanged, &loop, read);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&timeoutTimer, &QTimer::timeout, &loop, [&] {
        abort(QStringLiteral("Request timed out"));
    });
    QObject::connect(&cancellationTimer, &QTimer::timeout, &loop, [&] {
        if (m_cancellation_generation.load(std::memory_order_relaxed) != generation
            || QThread::currentThread()->isInterruptionRequested())
            abort(QStringLiteral("Request canceled"));
    });
    timeoutTimer.start(timeout_ms);
    cancellationTimer.start(20);
    if (!reply->isFinished()) loop.exec();
    read();
    if (!aborted.isEmpty()) return {0, {}, aborted, {}};
    if (m_cancellation_generation.load(std::memory_order_relaxed) != generation)
        return {0, {}, QStringLiteral("Request canceled"), {}};

    HttpResponse response;
    response.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    response.body = std::move(responseBody);
    for (const auto &header : reply->rawHeaderPairs()) {
        const auto name = header.first.toLower();
        if (response.headers.contains(name)) response.headers[name] += "," + header.second;
        else response.headers.insert(name, header.second);
    }
    if (reply->error() != QNetworkReply::NoError)
        response.error = errorMessage(response.body, reply->errorString());
    else if (response.status < 200 || response.status >= 300)
        response.error = errorMessage(response.body, QStringLiteral("HTTP status %1").arg(response.status));
    if (versioned && response.status != 0 && !serverGeneration->isEmpty()
        && response.headers.value("x-lotus-generation") != serverGeneration->toLatin1()) {
        // A restore can happen between requests in a paginated pull or chunk upload.
        // A response from another generation must never be consumed as an acknowledgement.
        response.status = 409;
        response.body.clear();
        response.error = QStringLiteral("SERVER_RESTORED");
    }
    return response;
}

PushResult HttpSyncTransport::pushDelta(const QString &auth_token,
                                        const QString &document_id,
                                        quint64 client_id,
                                        qint64 clock,
                                        const QByteArray &delta_bytes,
                                        const QString &idempotency_key) {
    if (!validUuid(document_id) || client_id > quint64(std::numeric_limits<qint64>::max())
        || clock < 0 || clock > std::numeric_limits<quint32>::max() || delta_bytes.isEmpty())
        return {false, 0, 0, QStringLiteral("Invalid delta request")};
    if (delta_bytes.size() > maximumDeltaSize)
        return {false, 0, 0, QStringLiteral("Delta exceeds 256MiB assembly limit")};
    const auto generation = m_cancellation_generation.load(std::memory_order_relaxed);
    if (delta_bytes.size() > directDeltaLimit) {
        const auto hash = QString::fromLatin1(QCryptographicHash::hash(delta_bytes, QCryptographicHash::Sha256).toHex());
        QString key = idempotency_key;
        if (key.isEmpty()) {
            const auto identity = document_id.toUtf8() + ':' + QByteArray::number(client_id) + ':'
                + QByteArray::number(clock) + ':' + hash.toLatin1();
            key = QStringLiteral("chunk-") + QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
        }
        for (qsizetype offset = 0; offset < delta_bytes.size(); offset += deltaChunkSize) {
            if (m_cancellation_generation.load(std::memory_order_relaxed) != generation
                || QThread::currentThread()->isInterruptionRequested())
                return {false, 0, 0, QStringLiteral("Request canceled")};
            QJsonObject chunk{{"document_id", document_id}, {"client_id", qint64(client_id)},
                {"clock", clock}, {"idempotency_key", key}, {"total_size", qint64(delta_bytes.size())},
                {"sha256", hash}, {"offset", qint64(offset)},
                {"chunk_base64", QString::fromLatin1(delta_bytes.mid(offset, deltaChunkSize).toBase64())}};
            const auto response = request("POST", QStringLiteral("/api/v1/sync/delta-chunks"), auth_token, payload(chunk));
            if (!response.error.isEmpty()) return {false, 0, response.status, response.error};
            QJsonObject reply;
            if (!object(response.body, &reply) || reply["document_id"].toString() != document_id)
                return {false, 0, response.status, malformedResponse};
            qint64 deltaId;
            if ((response.status == 200 || response.status == 201) && reply["status"].toString() == QStringLiteral("ok")
                && integer(reply["delta_id"], 1, std::numeric_limits<qint64>::max(), &deltaId))
                return {true, deltaId, response.status, {}};
            if (response.status != 202 || reply["status"].toString() != QStringLiteral("incomplete")
                || !reply["delta_id"].isNull() || offset + deltaChunkSize >= delta_bytes.size())
                return {false, 0, response.status, malformedResponse};
        }
        return {false, 0, 0, malformedResponse};
    }
    QJsonObject root{{QStringLiteral("document_id"), document_id},
                     {QStringLiteral("client_id"), qint64(client_id)},
                     {QStringLiteral("clock"), clock},
                     {QStringLiteral("delta_base64"), QString::fromLatin1(delta_bytes.toBase64())}};
    if (!idempotency_key.isEmpty()) root[QStringLiteral("idempotency_key")] = idempotency_key;
    const auto response = request("POST", QStringLiteral("/api/v1/sync/deltas"), auth_token, payload(root));
    if (!response.error.isEmpty()) return {false, 0, response.status, response.error};
    qint64 deltaId;
    if ((response.status != 200 && response.status != 201) || !object(response.body, &root)
        || !integer(root[QStringLiteral("delta_id")], 1, std::numeric_limits<qint64>::max(), &deltaId)
        || root[QStringLiteral("document_id")].toString() != document_id
        || root[QStringLiteral("status")].toString() != QStringLiteral("ok"))
        return {false, 0, response.status, malformedResponse};
    return {true, deltaId, response.status, {}};
}

PullResult HttpSyncTransport::pullDeltas(const QString &auth_token,
                                        const QString &document_id,
                                        int64_t after_id,
                                        int limit) {
    if (!validUuid(document_id) || after_id < 0 || limit < 1 || limit > 1000)
        return {false, 0, {}, false, after_id, QStringLiteral("Invalid pull request")};
    const auto generation = m_cancellation_generation.load(std::memory_order_relaxed);
    const auto response = request("GET", QStringLiteral("/api/v1/sync/deltas/") + document_id,
                                  auth_token, {}, QStringLiteral("after_id=%1&limit=%2&snapshot=1").arg(after_id).arg(limit));
    if (!response.error.isEmpty()) return {false, response.status, {}, false, after_id, response.error};
    const auto invalid = [&] { return PullResult{false, response.status, {}, false, after_id, malformedResponse}; };
    QJsonObject root;
    if (response.status != 200 || !object(response.body, &root)
        || root[QStringLiteral("document_id")].toString() != document_id
        || !root[QStringLiteral("has_more")].isBool()
        || !root[QStringLiteral("deltas")].isArray()) return invalid();
    const auto snapshot = root[QStringLiteral("latest_snapshot")];
    if (!snapshot.isNull()) {
        // Snapshot consumption belongs to the durable sync layer. Validate it here,
        // so malformed wire data cannot be acknowledged as a successful empty pull.
        if (!snapshot.isObject()) return invalid();
        const auto value = snapshot.toObject();
        if (!integer(value[QStringLiteral("id")], 1, std::numeric_limits<qint64>::max())
            || !integer(value[QStringLiteral("created_at")], 0, std::numeric_limits<qint64>::max())
            || !base64(value[QStringLiteral("snapshot_base64")])
            || !base64(value[QStringLiteral("clock_vector_base64")])) return invalid();
    }
    const bool hasMore = root[QStringLiteral("has_more")].toBool();
    const auto records = root[QStringLiteral("deltas")].toArray();
    const auto bootstrap = root.value(QStringLiteral("bootstrap_snapshot"));
    if (!bootstrap.isNull() && !bootstrap.isUndefined()) {
        if (!bootstrap.isObject() || hasMore || !records.isEmpty() || after_id == std::numeric_limits<qint64>::max())
            return invalid();
        const auto metadata = bootstrap.toObject();
        qint64 id, through, size;
        const auto hash = metadata.value(QStringLiteral("sha256")).toString();
        if (!integer(metadata["id"], 1, std::numeric_limits<qint64>::max(), &id)
            || !integer(metadata["through_delta_id"], after_id + 1, std::numeric_limits<qint64>::max(), &through)
            || !integer(metadata["total_size"], 1, maximumDeltaSize, &size)
            || !validSha256(hash)) return invalid();
        QByteArray bytes;
        bytes.reserve(qsizetype(size));
        for (qint64 offset = 0; offset < size; offset += deltaChunkSize) {
            if (generation != m_cancellation_generation.load(std::memory_order_relaxed) ||
                QThread::currentThread()->isInterruptionRequested())
                return {false, 0, {}, false, after_id, QStringLiteral("Request canceled")};
            const auto chunk = request("GET", QStringLiteral("/api/v1/sync/snapshot-chunks/%1/%2").arg(document_id).arg(id),
                auth_token, {}, QStringLiteral("offset=%1").arg(offset), {}, deltaChunkSize);
            if (!chunk.error.isEmpty()) return {false, chunk.status, {}, false, after_id, chunk.error};
            if (chunk.status != 200 || chunk.body.size() != std::min(qint64(deltaChunkSize), size - offset)) return invalid();
            bytes.append(chunk.body);
        }
        if (QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != hash.toLatin1()) return invalid();
        return {true, response.status, {}, false, through, {}, std::move(bytes), through};
    }
    if (records.size() > limit || (hasMore && records.isEmpty())) return invalid();
    QList<DeltaRecord> deltas;
    qint64 lastId = after_id;
    qint64 pageBytes = 0;
    for (const auto &value : records) {
        if (!value.isObject()) return invalid();
        const auto entry = value.toObject();
        DeltaRecord record;
        qint64 id, clientId, createdAt;
        if (!integer(entry[QStringLiteral("id")], 1, std::numeric_limits<qint64>::max(), &id)
            || id <= lastId
            || !integer(entry[QStringLiteral("client_id")], 0, std::numeric_limits<qint64>::max(), &clientId)
            || !integer(entry[QStringLiteral("clock")], 0, std::numeric_limits<quint32>::max(), &record.clock)
            || !integer(entry[QStringLiteral("created_at")], 0, std::numeric_limits<qint64>::max(), &createdAt)) return invalid();
        if (entry.contains(QStringLiteral("total_size")) || entry.contains(QStringLiteral("sha256"))) {
            qint64 size;
            const auto hash = entry["sha256"].toString();
            if (!integer(entry["total_size"], directDeltaLimit + 1, maximumDeltaSize, &size)
                || !validSha256(hash) || !entry["delta_base64"].isString()
                || !entry["delta_base64"].toString().isEmpty()) return invalid();
            if (pageBytes + size > maximumDeltaSize + directDeltaLimit) return invalid();
            record.delta_bytes.reserve(qsizetype(size));
            for (qint64 offset = 0; offset < size; offset += deltaChunkSize) {
                if (m_cancellation_generation.load(std::memory_order_relaxed) != generation
                    || QThread::currentThread()->isInterruptionRequested())
                    return {false, 0, {}, false, after_id, QStringLiteral("Request canceled")};
                const auto chunk = request("GET", QStringLiteral("/api/v1/sync/delta-chunks/%1/%2").arg(document_id).arg(id),
                    auth_token, {}, QStringLiteral("offset=%1").arg(offset));
                if (!chunk.error.isEmpty()) return {false, chunk.status, {}, false, after_id, chunk.error};
                QJsonObject value;
                QByteArray bytes;
                qint64 chunkId, chunkOffset, chunkTotal;
                if (chunk.status != 200 || !object(chunk.body, &value)
                    || value["document_id"].toString() != document_id
                    || !integer(value["delta_id"], 1, std::numeric_limits<qint64>::max(), &chunkId) || chunkId != id
                    || !integer(value["offset"], 0, size - 1, &chunkOffset) || chunkOffset != offset
                    || !integer(value["total_size"], size, size, &chunkTotal)
                    || !base64(value["chunk_base64"], &bytes)
                    || bytes.size() != std::min(qint64(deltaChunkSize), size - offset)) return invalid();
                record.delta_bytes.append(bytes);
            }
            if (QCryptographicHash::hash(record.delta_bytes, QCryptographicHash::Sha256).toHex() != hash.toLatin1())
                return invalid();
        } else if (!base64(entry[QStringLiteral("delta_base64")], &record.delta_bytes)
                   || record.delta_bytes.size() > directDeltaLimit) return invalid();
        pageBytes += record.delta_bytes.size();
        if (pageBytes > maximumDeltaSize + directDeltaLimit) return invalid();
        record.delta_id = id;
        record.client_id = quint64(clientId);
        record.created_at = quint64(createdAt);
        lastId = id;
        deltas.append(record);
    }
    return {true, response.status, deltas, hasMore, lastId, {}};
}

HttpSyncTransport::AuthResult HttpSyncTransport::authenticate(const QString &endpoint,
                                                             int expected_status,
                                                             const QString &username,
                                                             const QString &password,
                                                             const QString &device_name) {
    const auto response = request("POST", endpoint, {}, payload({{QStringLiteral("username"), username},
                                                               {QStringLiteral("password"), password},
                                                               {QStringLiteral("device_name"), device_name}}));
    QJsonObject root;
    if (!response.error.isEmpty()) {
        QString message;
        if (response.status >= 400 && response.status < 500 && object(response.body, &root))
            message = root.value(QStringLiteral("message")).toString();
        return {false, response.status, {}, {}, {}, message.isEmpty() ? response.error : message};
    }
    if (response.status != expected_status || !object(response.body, &root)
        || !validUuid(root[QStringLiteral("user_id")].toString())
        || root[QStringLiteral("username")].toString().isEmpty()
        || root[QStringLiteral("token")].toString().isEmpty()
        || !integer(root[QStringLiteral("expires_at")], 1, std::numeric_limits<qint64>::max()))
        return {false, response.status, {}, {}, {}, malformedResponse};
    return {true, response.status, root[QStringLiteral("user_id")].toString(),
            root[QStringLiteral("username")].toString(), root[QStringLiteral("token")].toString(), {}};
}

HttpSyncTransport::AuthResult HttpSyncTransport::registerUser(const QString &username,
                                                             const QString &password,
                                                             const QString &device_name) {
    return authenticate(QStringLiteral("/api/v1/auth/register"), 201, username, password, device_name);
}

HttpSyncTransport::AuthResult HttpSyncTransport::loginUser(const QString &username,
                                                          const QString &password,
                                                          const QString &device_name) {
    return authenticate(QStringLiteral("/api/v1/auth/login"), 200, username, password, device_name);
}

HttpSyncTransport::VaultResult HttpSyncTransport::createVault(const QString &auth_token,
                                                             const QString &name) {
    const auto response = request("POST", QStringLiteral("/api/v1/vaults"), auth_token,
                                  payload({{QStringLiteral("name"), name}}));
    if (!response.error.isEmpty()) return {false, response.status, {}, response.error};
    QJsonObject root;
    if (response.status != 201 || !object(response.body, &root)
        || !validUuid(root[QStringLiteral("id")].toString())
        || !validUuid(root[QStringLiteral("owner_id")].toString())
        || root[QStringLiteral("name")].toString().isEmpty()
        || !integer(root[QStringLiteral("created_at")], 0, std::numeric_limits<qint64>::max()))
        return {false, response.status, {}, malformedResponse};
    return {true, response.status, root[QStringLiteral("id")].toString(), {}};
}

HttpSyncTransport::SharingReply HttpSyncTransport::sharingRequest(const QByteArray &method,
        const QString &path, const QString &auth_token, const QJsonObject &body) const {
    const auto response = request(method, QStringLiteral("/api/v1/") + path, auth_token,
        method == "POST" || method == "PUT" ? payload(body) : QByteArray{}, {}, {}, 1024 * 1024);
    if (!response.error.isEmpty()) return {{}, response.error, response.status};
    if (response.status == 204) return {{}, {}, response.status};
    const auto json = QJsonDocument::fromJson(response.body);
    if (json.isNull()) return {{}, malformedResponse, response.status};
    return {json, {}, response.status};
}

HttpSyncTransport::VaultList HttpSyncTransport::listVaults(const QString &auth_token) {
    const auto reply = sharingRequest("GET", QStringLiteral("vaults"), auth_token);
    if (!reply.error.isEmpty()) return {{}, reply.error, reply.status};
    if (reply.status != 200 || !reply.data.isArray()) return {{}, malformedResponse, reply.status};
    VaultList result;
    result.http_status = reply.status;
    QSet<QString> seen;
    for (const auto value : reply.data.array()) {
        const auto entry = value.toObject();
        VaultAccess item{entry.value("id").toString(), entry.value("name").toString(), entry.value("role").toString()};
        if (!validUuid(item.id) || item.name.isEmpty() || seen.contains(item.id) ||
            (item.role != u"owner" && item.role != u"editor" && item.role != u"viewer"))
            return {{}, malformedResponse};
        seen.insert(item.id);
        result.vaults.append(std::move(item));
    }
    return result;
}

HttpSyncTransport::DocumentResult HttpSyncTransport::upsertDocument(const QString &auth_token,
                                                                   const QString &vault_id,
                                                                   const QString &path,
                                                                   const QString &document_id) {
    if (!validUuid(vault_id) || (!document_id.isEmpty() && !validUuid(document_id)) || path.isEmpty())
        return {false, 0, {}, QStringLiteral("Invalid document request"), {}};
    QJsonObject root{{QStringLiteral("path"), path}};
    if (!document_id.isEmpty()) root[QStringLiteral("id")] = document_id;
    const auto response = request("POST", QStringLiteral("/api/v1/vaults/") + vault_id + QStringLiteral("/documents"),
                                  auth_token, payload(root));
    if (!response.error.isEmpty()) return {false, response.status, {}, response.error, {}};
    DocumentInfo info;
    if ((response.status != 200 && response.status != 201) || !object(response.body, &root)
        || !documentInfo(root, &info) || info.vault_id != vault_id || info.path != path || info.deleted
        || (!document_id.isEmpty() && info.document_id != document_id))
        return {false, response.status, {}, malformedResponse, {}};
    return {true, response.status, info.document_id, {}, info};
}

HttpSyncTransport::DocumentsResult HttpSyncTransport::listDocuments(const QString &auth_token, const QString &vault_id) {
    if (!validUuid(vault_id)) return {false, 0, {}, QStringLiteral("Invalid vault ID")};
    const auto response = request("GET", QStringLiteral("/api/v1/vaults/") + vault_id + QStringLiteral("/documents"), auth_token);
    if (!response.error.isEmpty()) return {false, response.status, {}, response.error};
    QJsonParseError error;
    const auto root = QJsonDocument::fromJson(response.body, &error);
    if (response.status != 200 || error.error != QJsonParseError::NoError || !root.isArray())
        return {false, response.status, {}, malformedResponse};
    QList<DocumentInfo> documents;
    QSet<QString> ids;
    QSet<QString> livePaths;
    for (const auto &value : root.array()) {
        DocumentInfo info;
        if (!documentInfo(value, &info) || info.vault_id != vault_id || ids.contains(info.document_id)
            || (!info.deleted && livePaths.contains(info.path))) return {false, response.status, {}, malformedResponse};
        ids.insert(info.document_id);
        if (!info.deleted) livePaths.insert(info.path);
        documents.append(info);
    }
    return {true, response.status, documents, {}};
}

HttpSyncTransport::DocumentResult HttpSyncTransport::renameDocument(const QString &auth_token,
                                                                   const QString &document_id,
                                                                   const QString &path,
                                                                   qint64 expected_version,
                                                                   const QString &idempotency_key) {
    if (!validUuid(document_id) || path.isEmpty() || expected_version < 1 || idempotency_key.isEmpty())
        return {false, 0, {}, QStringLiteral("Invalid rename request"), {}};
    const auto response = request("PATCH", QStringLiteral("/api/v1/documents/") + document_id, auth_token,
                                  payload({{QStringLiteral("path"), path},
                                           {QStringLiteral("expected_version"), expected_version},
                                           {QStringLiteral("idempotency_key"), idempotency_key}}));
    if (!response.error.isEmpty()) return {false, response.status, {}, response.error, {}};
    QJsonObject root;
    DocumentInfo info;
    if (response.status != 200 || !object(response.body, &root) || !documentInfo(root, &info)
        || info.document_id != document_id || info.path != path || info.deleted || info.version <= expected_version)
        return {false, response.status, {}, malformedResponse, {}};
    return {true, response.status, info.document_id, {}, info};
}

HttpSyncTransport::DocumentResult HttpSyncTransport::deleteDocument(const QString &auth_token,
                                                                   const QString &document_id,
                                                                   qint64 expected_version,
                                                                   const QString &idempotency_key) {
    if (!validUuid(document_id) || expected_version < 1 || idempotency_key.isEmpty())
        return {false, 0, {}, QStringLiteral("Invalid deletion request"), {}};
    const auto response = request("DELETE", QStringLiteral("/api/v1/documents/") + document_id, auth_token,
                                  payload({{QStringLiteral("expected_version"), expected_version},
                                           {QStringLiteral("idempotency_key"), idempotency_key}}));
    if (!response.error.isEmpty()) return {false, response.status, {}, response.error, {}};
    QJsonObject root;
    DocumentInfo info;
    if (response.status != 200 || !object(response.body, &root) || !documentInfo(root, &info)
        || info.document_id != document_id || !info.deleted || info.version <= expected_version)
        return {false, response.status, {}, malformedResponse, {}};
    return {true, response.status, info.document_id, {}, info};
}

AttachmentResult HttpSyncTransport::startAttachment(const QString &auth_token, const QString &vault_id,
    const QString &id, const QString &path, quint64 total_size, const QString &sha256) {
    if (!validUuid(vault_id) || !validUuid(id) || !attachmentPath(path)
        || total_size > maximumAttachmentSize || !validSha256(sha256))
        return {false, 0, {}, QStringLiteral("Invalid attachment request")};
    const auto response = request("POST", attachmentsRoute(vault_id), auth_token,
        payload({{"id", id.toLower()}, {"path", path}, {"total_size", qint64(total_size)}, {"sha256", sha256}}),
        {}, {}, attachmentMetadataLimit);
    if (!response.error.isEmpty()) return {false, response.status, {}, response.error};
    QJsonObject root;
    AttachmentInfo info;
    if (!object(response.body, &root) || !attachmentInfo(root, &info) || info.id != id.toLower()
        || info.vault_id != vault_id.toLower() || info.path != path || info.total_size != total_size
        || info.sha256 != sha256 || (response.status != 200 && response.status != 202)
        || (response.status == 200 ? info.state != QStringLiteral("published") : info.state != QStringLiteral("uploading")))
        return {false, response.status, {}, malformedResponse};
    return {true, response.status, info, {}};
}

AttachmentResult HttpSyncTransport::attachmentMetadata(const QString &auth_token, const QString &vault_id,
    const QString &id) {
    if (!validUuid(vault_id) || !validUuid(id)) return {false, 0, {}, QStringLiteral("Invalid attachment identity")};
    const auto response = request("GET", attachmentsRoute(vault_id, id), auth_token, {}, {}, {}, attachmentMetadataLimit);
    if (!response.error.isEmpty()) return {false, response.status, {}, response.error};
    QJsonObject root;
    AttachmentInfo info;
    if (response.status != 200 || !object(response.body, &root) || !attachmentInfo(root, &info)
        || info.id != id.toLower() || info.vault_id != vault_id.toLower()) return {false, response.status, {}, malformedResponse};
    return {true, response.status, info, {}};
}

AttachmentsResult HttpSyncTransport::listAttachments(const QString &auth_token, const QString &vault_id) {
    if (!validUuid(vault_id)) return {false, 0, {}, QStringLiteral("Invalid vault ID")};
    const auto generation = m_cancellation_generation.load(std::memory_order_relaxed);
    QList<AttachmentInfo> attachments;
    QSet<QString> paths;
    QSet<QString> directories;
    QString after;
    while (true) {
        if (m_cancellation_generation.load(std::memory_order_relaxed) != generation
            || QThread::currentThread()->isInterruptionRequested()) return {false, 0, {}, QStringLiteral("Request canceled")};
        const auto response = request("GET", attachmentsRoute(vault_id), auth_token, {},
            QStringLiteral("limit=100") + (after.isEmpty() ? QString() : QStringLiteral("&after_id=") + after),
            {}, attachmentMetadataLimit);
        if (!response.error.isEmpty()) return {false, response.status, {}, response.error};
        QJsonObject root;
        if (response.status != 200 || !object(response.body, &root) || !root["attachments"].isArray()
            || !root["has_more"].isBool()) return {false, response.status, {}, malformedResponse};
        const auto page = root["attachments"].toArray();
        const bool more = root["has_more"].toBool();
        if (page.size() > 100 || (page.isEmpty() && more)) return {false, response.status, {}, malformedResponse};
        for (const auto &value : page) {
            AttachmentInfo info;
            if (!attachmentInfo(value, &info) || info.vault_id != vault_id.toLower()
                || info.state != QStringLiteral("published") || info.id <= after)
                return {false, response.status, {}, malformedResponse};
            const auto key = attachmentPathKey(info.path);
            if (paths.contains(key) || directories.contains(key)) return {false, response.status, {}, malformedResponse};
            for (qsizetype slash = key.indexOf(u'/'); slash >= 0; slash = key.indexOf(u'/', slash + 1)) {
                const auto parent = key.left(slash);
                if (paths.contains(parent)) return {false, response.status, {}, malformedResponse};
                directories.insert(parent);
            }
            paths.insert(key);
            after = info.id;
            if (attachments.size() >= maximumCatalogAttachments)
                return {false, response.status, {}, QStringLiteral("Attachment catalog exceeds safety limit")};
            attachments.append(info);
        }
        if (!more) return {true, response.status, attachments, {}};
        if (attachments.size() >= maximumCatalogAttachments) return {false, response.status, {}, QStringLiteral("Attachment catalog exceeds safety limit")};
    }
}

AttachmentResult HttpSyncTransport::uploadAttachmentChunk(const QString &auth_token, const QString &vault_id,
    const QString &id, quint64 offset, const QByteArray &data) {
    if (!validUuid(vault_id) || !validUuid(id) || offset >= maximumAttachmentSize
        || offset % attachmentChunkSize != 0 || data.isEmpty() || quint64(data.size()) > attachmentChunkSize
        || offset + quint64(data.size()) > maximumAttachmentSize)
        return {false, 0, {}, QStringLiteral("Invalid attachment chunk")};
    const auto response = request("PUT", attachmentsRoute(vault_id, id) + QStringLiteral("/chunks"), auth_token,
        data, QStringLiteral("offset=%1").arg(offset), "application/octet-stream", attachmentMetadataLimit);
    if (!response.error.isEmpty()) return {false, response.status, {}, response.error};
    QJsonObject root;
    AttachmentInfo info;
    if (!object(response.body, &root) || !attachmentInfo(root, &info) || info.id != id.toLower()
        || info.vault_id != vault_id.toLower() || info.next_offset < offset + quint64(data.size())
        || info.total_size < offset + quint64(data.size())
        || quint64(data.size()) != std::min(attachmentChunkSize, info.total_size - offset)
        || (response.status != 200 && response.status != 202)
        || (response.status == 200 ? info.state != QStringLiteral("published") : info.state != QStringLiteral("uploading")))
        return {false, response.status, {}, malformedResponse};
    return {true, response.status, info, {}};
}

AttachmentChunkResult HttpSyncTransport::downloadAttachmentChunk(const QString &auth_token, const QString &vault_id,
    const QString &id, quint64 offset) {
    if (!validUuid(vault_id) || !validUuid(id) || offset >= maximumAttachmentSize || offset % attachmentChunkSize != 0)
        return {false, 0, {}, 0, 0, 0, {}, QStringLiteral("Invalid attachment chunk")};
    const auto response = request("GET", attachmentsRoute(vault_id, id) + QStringLiteral("/chunks"), auth_token,
        {}, QStringLiteral("offset=%1").arg(offset), {}, attachmentChunkSize);
    if (!response.error.isEmpty()) return {false, response.status, {}, 0, 0, 0, {}, response.error};
    AttachmentChunkResult result;
    const auto headers = response.headers;
    result.sha256 = QString::fromLatin1(headers.value("x-attachment-sha256"));
    if (response.status != 200 || headers.value("content-type").toLower() != "application/octet-stream"
        || !headerInteger(headers.value("x-attachment-offset"), &result.offset) || result.offset != offset
        || !headerInteger(headers.value("x-attachment-next-offset"), &result.next_offset)
        || !headerInteger(headers.value("x-attachment-size"), &result.total_size)
        || result.total_size > maximumAttachmentSize || result.total_size <= offset
        || result.next_offset != offset + quint64(response.body.size())
        || quint64(response.body.size()) != std::min(attachmentChunkSize, result.total_size - offset)
        || !validSha256(result.sha256)) return {false, response.status, {}, 0, 0, 0, {}, malformedResponse};
    result.success = true;
    result.http_status = response.status;
    result.data = response.body;
    return result;
}

AttachmentResult HttpSyncTransport::cancelAttachment(const QString &auth_token, const QString &vault_id,
    const QString &id) {
    if (!validUuid(vault_id) || !validUuid(id)) return {false, 0, {}, QStringLiteral("Invalid attachment identity")};
    const auto response = request("DELETE", attachmentsRoute(vault_id, id), auth_token, {}, {}, {}, attachmentMetadataLimit);
    if (!response.error.isEmpty()) return {false, response.status, {}, response.error};
    if (response.status != 204 || !response.body.isEmpty()) return {false, response.status, {}, malformedResponse};
    return {true, response.status, {}, {}};
}

namespace {

QString revisionsRoute(const QString &document_id, const QString &revision_id = {}) {
    return QStringLiteral("/api/v1/documents/") + document_id.toLower() + QStringLiteral("/revisions")
        + (revision_id.isEmpty() ? QString() : u'/' + revision_id.toLower());
}

bool decodeRevision(const QJsonObject &root, RevisionInfo *info, quint64 *next_offset) {
    info->id = root["id"].toString().toLower();
    info->document_id = root["document_id"].toString().toLower();
    info->author = root["author"].toString();
    info->sha256 = root["sha256"].toString();
    const auto state = root["state"].toString();
    qint64 size, offset;
    if (!validUuid(info->id) || !validUuid(info->document_id) || info->author.isEmpty()
        || !parseRevisionKind(root["kind"].toString(), &info->kind) || !validSha256(info->sha256)
        || !integer(root["created_at"], 0, std::numeric_limits<qint64>::max(), &info->created_at)
        || !integer(root["sequence"], 1, std::numeric_limits<qint64>::max(), &info->sequence)
        || !integer(root["total_size"], 0, maximumRevisionSize, &size)
        || !integer(root["next_offset"], 0, size, &offset)
        || (state != QStringLiteral("published") && state != QStringLiteral("uploading"))) return false;
    info->pending = state == QStringLiteral("uploading");
    info->total_size = quint64(size);
    *next_offset = quint64(offset);
    return info->pending ? offset < size && offset % revisionChunkSize == 0 : offset == size;
}

} // namespace

HttpSyncTransport::RevisionTransferResult HttpSyncTransport::revisionTransfer(const RevisionInfo *expected,
    const QString &document_id, const QString &revision_id, int status, const QByteArray &body,
    const QString &network_error) {
    RevisionTransferResult result;
    result.http_status = status;
    if (!network_error.isEmpty()) {
        result.error = network_error;
        return result;
    }
    QJsonObject root;
    if (!object(body, &root) || !decodeRevision(root, &result.info, &result.next_offset)
        || (status != 200 && status != 202) || (status == 202) != result.info.pending
        || result.info.id != revision_id.toLower() || result.info.document_id != document_id.toLower()
        || (expected && (expected->kind != result.info.kind || expected->created_at != result.info.created_at
            || expected->total_size != result.info.total_size || expected->sha256 != result.info.sha256))) {
        result.error = malformedResponse;
        return result;
    }
    result.success = true;
    return result;
}

HttpSyncTransport::RevisionTransferResult HttpSyncTransport::startRevision(const QString &token,
    const QString &document_id, const RevisionInfo &revision) {
    if (!validUuid(document_id) || !validUuid(revision.id) || revision.total_size > maximumRevisionSize
        || revision.created_at < 0 || !validSha256(revision.sha256))
        return {false, 0, {}, 0, QStringLiteral("Invalid revision metadata")};
    const auto response = request("POST", revisionsRoute(document_id), token,
        payload({{"id", revision.id.toLower()}, {"kind", revisionKindName(revision.kind)},
                 {"created_at", revision.created_at}, {"total_size", qint64(revision.total_size)},
                 {"sha256", revision.sha256}}),
        {}, "application/json", attachmentMetadataLimit);
    return revisionTransfer(&revision, document_id, revision.id, response.status, response.body, response.error);
}

HttpSyncTransport::RevisionTransferResult HttpSyncTransport::uploadRevisionChunk(const QString &token,
    const QString &document_id, const QString &revision_id, quint64 offset, const QByteArray &data) {
    if (!validUuid(document_id) || !validUuid(revision_id) || offset >= maximumRevisionSize
        || offset % revisionChunkSize || data.isEmpty() || data.size() > revisionChunkSize
        || offset + quint64(data.size()) > maximumRevisionSize)
        return {false, 0, {}, 0, QStringLiteral("Invalid revision chunk")};
    const auto response = request("PUT", revisionsRoute(document_id, revision_id) + QStringLiteral("/chunks"),
        token, data, QStringLiteral("offset=%1").arg(offset), "application/octet-stream", attachmentMetadataLimit);
    auto result = revisionTransfer(nullptr, document_id, revision_id, response.status, response.body, response.error);
    if (result.success && (result.next_offset < offset + quint64(data.size())
        || result.info.total_size <= offset
        || quint64(data.size()) != std::min(quint64(revisionChunkSize), result.info.total_size - offset))) {
        result.success = false;
        result.error = malformedResponse;
    }
    return result;
}

bool HttpSyncTransport::fetchRevisionHistory(const QString &token, const QString &document_id,
    QList<RevisionInfo> *result, QString *error) {
    result->clear();
    const auto fail = [error](const QString &message) { if (error) *error = message; return false; };
    if (error) error->clear();
    if (!validUuid(document_id)) return fail(QStringLiteral("Invalid revision document identity"));
    qint64 before = 0;
    qint64 previous = 0;
    QSet<QString> seen;
    QList<RevisionInfo> revisions;
    // Bound work even if a remote server claims to have an endless catalog.
    for (int page = 0; page < 1000; ++page) {
        const auto query = before ? QStringLiteral("limit=100&before=%1").arg(before) : QStringLiteral("limit=100");
        const auto response = request("GET", revisionsRoute(document_id), token, {}, query, {}, attachmentMetadataLimit);
        if (!response.error.isEmpty()) return fail(response.error);
        QJsonObject root;
        if (response.status != 200 || !object(response.body, &root) || !root["revisions"].isArray()
            || !root.contains("next_before")) return fail(malformedResponse);
        const auto entries = root["revisions"].toArray();
        if (entries.size() > 100) return fail(malformedResponse);
        for (const auto &entry : entries) {
            RevisionInfo info;
            quint64 ignored;
            if (!entry.isObject() || !decodeRevision(entry.toObject(), &info, &ignored)
                || info.document_id != document_id.toLower() || info.pending || seen.contains(info.id)
                || (previous && info.sequence >= previous)) return fail(malformedResponse);
            previous = info.sequence;
            seen.insert(info.id);
            revisions.append(info);
        }
        if (root["next_before"].isNull()) {
            *result = std::move(revisions);
            return true;
        }
        if (entries.isEmpty() || !integer(root["next_before"], 1, previous, &before)
            || before != previous) return fail(malformedResponse);
    }
    return fail(QStringLiteral("Remote revision history exceeded the catalog limit"));
}

std::optional<QByteArray> HttpSyncTransport::fetchRevisionBody(const QString &token,
    const RevisionInfo &revision, QString *error) {
    const auto fail = [error](const QString &message) -> std::optional<QByteArray> {
        if (error) *error = message;
        return std::nullopt;
    };
    if (error) error->clear();
    if (!validUuid(revision.id) || !validUuid(revision.document_id) || !validSha256(revision.sha256)
        || revision.pending || revision.total_size > maximumRevisionSize)
        return fail(QStringLiteral("Invalid revision metadata"));
    const auto path = revisionsRoute(revision.document_id, revision.id) + QStringLiteral("/chunks");
    QByteArray body;
    body.reserve(qsizetype(revision.total_size));
    quint64 offset = 0;
    // Authorize even empty revisions. A zero-byte body still has an identity and checksum.
    do {
        const auto response = request("GET", path, token, {}, QStringLiteral("offset=%1").arg(offset), {},
                                      revisionChunkSize);
        if (!response.error.isEmpty()) return fail(response.error);
        const auto &headers = response.headers;
        quint64 received_offset, received_next, received_size;
        if (response.status != 200 || headers.value("content-type").toLower() != "application/octet-stream"
            || !headerInteger(headers.value("x-revision-offset"), &received_offset) || received_offset != offset
            || !headerInteger(headers.value("x-revision-next-offset"), &received_next)
            || !headerInteger(headers.value("x-revision-size"), &received_size) || received_size != revision.total_size
            || QString::fromLatin1(headers.value("x-revision-sha256")) != revision.sha256
            || quint64(response.body.size()) != std::min(quint64(revisionChunkSize), revision.total_size - offset)
            || received_next != offset + quint64(response.body.size())) return fail(malformedResponse);
        body += response.body;
        offset = received_next;
    } while (offset < revision.total_size);
    if (QString::fromLatin1(QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex()) != revision.sha256
        || !body.isValidUtf8()) return fail(QStringLiteral("Revision contents failed verification"));
    return body;
}

} // namespace lotus_sync
