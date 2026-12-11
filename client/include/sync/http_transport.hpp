#pragma once

#include <QJsonDocument>
#include <QJsonObject>
#include "sync/sync_engine.hpp"
#include "sync/attachment_types.hpp"
#include "sync/note_history.hpp"

#include <QHash>

#include <QNetworkAccessManager>
#include <QUrl>
#include <atomic>
#include <memory>
#include <mutex>

namespace lotus_sync {

/**
 * Real Qt Network HTTP transport communicating with the Rust Axum backend server.
 */
class HttpSyncTransport : public ISyncTransport {
public:
    explicit HttpSyncTransport(const QUrl &base_url = QUrl(QStringLiteral("http://127.0.0.1:8080")),
                               int timeout_ms = 5000);
    ~HttpSyncTransport() override = default;

    void setBaseUrl(const QUrl &base_url);
    [[nodiscard]] QUrl baseUrl() const;

    void setTimeout(int timeout_ms);
    [[nodiscard]] int timeout() const;

    // Cancels requests already running; subsequent requests start normally.
    void cancelPendingRequests();

    struct ServerState {
        QString generation;
        bool restored{};
        QString error;
    };
    [[nodiscard]] virtual ServerState serverState() const;
    void pinServerGeneration(const QString &generation);
    [[nodiscard]] QString pinnedServerGeneration() const;

    PushResult pushDelta(const QString &auth_token,
                         const QString &document_id,
                         quint64 client_id,
                         qint64 clock,
                         const QByteArray &delta_bytes,
                         const QString &idempotency_key = QString()) override;

    PullResult pullDeltas(const QString &auth_token,
                          const QString &document_id,
                          int64_t after_id,
                          int limit = 100) override;

    // Helper client endpoints for end-to-end integration
    struct AuthResult {
        bool success{false};
        int http_status{0};
        QString user_id;
        QString username;
        QString token;
        QString error_message;
    };
    AuthResult registerUser(const QString &username,
                           const QString &password,
                           const QString &device_name = QStringLiteral("Desktop"));
    AuthResult loginUser(const QString &username,
                        const QString &password,
                        const QString &device_name = QStringLiteral("Desktop"));

    struct VaultResult {
        bool success{false};
        int http_status{0};
        QString vault_id;
        QString error_message;
    };
    VaultResult createVault(const QString &auth_token, const QString &name);

    struct VaultAccess {
        QString id, name, role;
    };
    struct VaultList {
        QList<VaultAccess> vaults;
        QString error;
        int http_status{};
    };
    struct SharingReply {
        QJsonDocument data;
        QString error;
        int status{};
    };
    VaultList listVaults(const QString &auth_token);
    SharingReply sharingRequest(const QByteArray &method, const QString &path,
                                const QString &auth_token, const QJsonObject &body = {}) const;

    struct DocumentInfo {
        QString document_id;
        QString vault_id;
        QString path;
        qint64 version{0};
        bool deleted{false};
    };
    struct DocumentResult {
        bool success{false};
        int http_status{0};
        QString document_id;
        QString error_message;
        DocumentInfo info;
    };
    struct DocumentsResult {
        bool success{false};
        int http_status{0};
        QList<DocumentInfo> documents;
        QString error_message;
    };
    virtual DocumentResult upsertDocument(const QString &auth_token,
                                 const QString &vault_id,
                                 const QString &path,
                                 const QString &document_id = QString());
    virtual DocumentsResult listDocuments(const QString &auth_token, const QString &vault_id);
    virtual DocumentResult renameDocument(const QString &auth_token,
                                  const QString &document_id,
                                  const QString &path,
                                  qint64 expected_version,
                                  const QString &idempotency_key);
    virtual DocumentResult deleteDocument(const QString &auth_token,
                                  const QString &document_id,
                                  qint64 expected_version,
                                  const QString &idempotency_key);

    virtual AttachmentResult startAttachment(const QString &auth_token, const QString &vault_id,
        const QString &id, const QString &path, quint64 total_size, const QString &sha256);
    virtual AttachmentResult attachmentMetadata(const QString &auth_token, const QString &vault_id,
        const QString &id);
    virtual AttachmentsResult listAttachments(const QString &auth_token, const QString &vault_id);
    virtual AttachmentResult uploadAttachmentChunk(const QString &auth_token, const QString &vault_id,
        const QString &id, quint64 offset, const QByteArray &data);
    virtual AttachmentChunkResult downloadAttachmentChunk(const QString &auth_token, const QString &vault_id,
        const QString &id, quint64 offset);
    virtual AttachmentResult cancelAttachment(const QString &auth_token, const QString &vault_id,
        const QString &id);

    struct RevisionTransferResult {
        bool success{false};
        int http_status{0};
        RevisionInfo info;
        quint64 next_offset{0};
        QString error;
    };
    RevisionTransferResult startRevision(const QString &token, const QString &document_id,
                                         const RevisionInfo &revision);
    RevisionTransferResult uploadRevisionChunk(const QString &token, const QString &document_id,
        const QString &revision_id, quint64 offset, const QByteArray &data);
    bool fetchRevisionHistory(const QString &token, const QString &document_id,
                              QList<RevisionInfo> *result, QString *error);
    std::optional<QByteArray> fetchRevisionBody(const QString &token, const RevisionInfo &revision,
                                                QString *error);

private:
    static RevisionTransferResult revisionTransfer(const RevisionInfo *expected, const QString &document_id,
        const QString &revision_id, int status, const QByteArray &body, const QString &network_error);
    struct HttpResponse {
        int status{0};
        QByteArray body;
        QString error;
        QHash<QByteArray, QByteArray> headers;
    };
    HttpResponse request(const QByteArray &method,
                         const QString &path,
                         const QString &auth_token = QString(),
                         const QByteArray &body = QByteArray(),
                         const QString &query = QString(),
                         const QByteArray &content_type = QByteArray(),
                         qsizetype maximum_response_bytes = 384 * 1024 * 1024) const;
    AuthResult authenticate(const QString &endpoint,
                            int expected_status,
                            const QString &username,
                            const QString &password,
                            const QString &device_name);

    QUrl m_base_url;
    int m_timeout_ms{5000};
    mutable std::mutex m_mutex;
    mutable std::optional<QString> m_server_generation;
    std::atomic<quint64> m_cancellation_generation{0};
};

} // namespace lotus_sync
