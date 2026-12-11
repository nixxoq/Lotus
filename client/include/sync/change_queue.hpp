#pragma once

#include "sync/note_history.hpp"

#include <QString>
#include <QByteArray>
#include <QList>
#include <QMap>
#include <QSqlDatabase>
#include <functional>
#include <mutex>
#include <optional>
#include <cstdint>

class QSqlQuery;

namespace lotus_sync {

enum class ChangeStatus {
    Pending,
    InFlight,
    Failed,
    Acknowledged
};

struct QueuedChange {
    int64_t id{0};
    QString change_id;
    QString vault_id;
    QString document_id;
    QByteArray delta_blob;
    quint64 client_id{0};
    qint64 created_at{0};
    ChangeStatus status{ChangeStatus::Pending};
    int retry_count{0};
    qint64 next_retry_at{0};
    QString last_error;
    bool is_initial{false};
};

struct LocalDocument {
    QString local_id;
    QString relative_path;
    QString server_id;
    QString server_vault_id;
    QString remote_path;
    qint64 server_version{0};
    bool deleted{false};
    bool remote_deleted{false};
    QString registration_id;
};

struct DocumentMove {
    QString local_id;
    QString source_path;
    QString destination_path;
};

struct RecoveredDocumentMetadata {
    bool deleted{};
};

struct RenameLinkUpdate {
    QString move_id;
    QString document_id;
    QString relative_path;
    QString vault_id;
    QByteArray previous_snapshot;
    QByteArray delta;
    QByteArray snapshot;
    quint64 client_id{0};
    QByteArray file_hash;
    QByteArray replacement_bytes;
};

/**
 * SQLite-backed persistent offline change queue with atomic claiming and durable cursors.
 */
class ChangeQueue {
public:
    ChangeQueue();
    explicit ChangeQueue(const QString &connection_name);
    ~ChangeQueue();

    bool open(const QString &db_path);
    void close();
    [[nodiscard]] bool isOpen() const;
    [[nodiscard]] QString databasePath() const;
    [[nodiscard]] QString lastError() const;

    // Enqueues a new local change with status = Pending.
    bool enqueueChange(const QString &vault_id,
                       const QString &document_id,
                       const QByteArray &delta_blob,
                       quint64 client_id,
                       QString *out_change_id = nullptr);

    bool commitLocalChange(const QString &vault_id, const QString &document_id,
                           const QByteArray &delta, const QByteArray &snapshot,
                           quint64 client_id, QString *out_error = nullptr);
    bool commitRemoteCheckpoint(const QString &document_id, const QByteArray &snapshot,
                                int64_t cursor, QString *out_error = nullptr);
    bool beginRevision(const QString &local_id, RevisionKind kind, const QByteArray &bytes,
                       QString *revision_id, bool deduplicate_latest = true);
    bool finishRevision(const QString &id);
    [[nodiscard]] QList<RevisionInfo> listRevisions(const QString &local_id);
    [[nodiscard]] std::optional<QByteArray> revisionBody(const QString &local_id, const QString &id);
    [[nodiscard]] std::optional<QByteArray> pendingRevisionChunk(const QString &id, quint64 offset);
    [[nodiscard]] QList<RevisionInfo> pendingRevisions(const QString &vault_id, int limit);
    [[nodiscard]] QString bindRevisionDocument(const QString &id, const QString &vault_id);
    bool acknowledgeRevision(const QString &id, const QString &author, qint64 sequence);
    bool bindRemoteVault(const QString &endpoint, const QString &vault_id,
                         QString *out_error = nullptr);
    [[nodiscard]] QString serverGeneration();
    bool stageServerGeneration(const QString &generation, const QString &vault_id,
        bool recovering, bool writable, const QMap<QString, RecoveredDocumentMetadata> &remote,
        QString *out_error);
    [[nodiscard]] QStringList pendingReplicaRecovery();
    bool commitReplicaRecovery(const QString &generation, const QString &document_id, qint64 cursor,
        const QByteArray &previous_snapshot, const QByteArray &snapshot, const QByteArray &difference,
        quint64 client_id, QString *out_error, bool read_only = false);
    bool finishReplicaRecovery(const QString &document_id);
    bool ensureInitialSnapshot(const QString &vault_id, const QString &local_id,
                               quint64 client_id, QString *out_error = nullptr);
    bool retryFailedChanges();

    // Resets any unacknowledged InFlight edits to Pending upon startup/crash recovery.
    bool recover();

    // Marks a specific change in-flight (for testing/recovery verification).
    bool markInFlight(const QString &change_id);

    // Reverts an in-flight change back to pending without incrementing retry count.
    bool revertToPending(const QString &change_id);

    // Atomically selects and claims up to batch_size pending items, marking them InFlight.
    // If respect_backoff is true, skips items whose next_retry_at is in the future.
    QList<QueuedChange> claimPendingBatch(int batch_size = 50, bool respect_backoff = false);

    // Peeks pending items without modifying their status (for inspection/testing).
    QList<QueuedChange> peekPending(int limit = 50);

    // Marks an in-flight change acknowledged and deletes it from queue.
    bool markAcknowledged(const QString &change_id);

    // Records failure, increments retry count with exponential backoff, or marks Failed if exceeded.
    bool markFailed(const QString &change_id, const QString &error_message, int max_retries = 5);

    // Durable per-document remote sync cursor management
    [[nodiscard]] int64_t getDocumentCursor(const QString &document_id);
    bool setDocumentCursor(const QString &document_id, int64_t last_server_delta_id);

    // Durable per-document Yrs snapshot persistence across restarts
    [[nodiscard]] QByteArray getDocumentSnapshot(const QString &document_id);
    bool setDocumentSnapshot(const QString &document_id, const QByteArray &snapshot);
    [[nodiscard]] QByteArray getDocumentFileHash(const QString &document_id);
    bool setDocumentFileHash(const QString &document_id, const QByteArray &hash);

    // Persistent mapping between local relative paths and server UUIDs
    [[nodiscard]] QString getServerDocumentId(const QString &relative_path);
    [[nodiscard]] QString getRelativePathForServerDocId(const QString &server_doc_id);
    bool setDocumentMapping(const QString &relative_path, const QString &server_doc_id, const QString &server_vault_id);
    [[nodiscard]] QMap<QString, QString> allDocumentMappings();
    [[nodiscard]] QList<LocalDocument> documents();
    [[nodiscard]] std::optional<LocalDocument> document(const QString &local_id);
    [[nodiscard]] QString getLocalDocumentId(const QString &relative_path);
    bool ensureLocalDocument(const QString &relative_path, const QString &local_id,
                             const QString &vault_id);
    bool confirmRemoteDocument(const QString &local_id, const QString &server_id,
                               const QString &vault_id, qint64 version,
                               const QString &remote_path = QString(), bool remote_deleted = false,
                               const QString &expected_endpoint = QString());
    bool updateDocumentMetadata(const QString &local_id, const QString &relative_path,
                                bool deleted, qint64 version);
    bool importRemoteDocument(const LocalDocument &document, const QByteArray &snapshot,
                              const QString &expected_endpoint = QString());
    bool applyRemoteMetadata(const QString &local_id, const QString &relative_path,
                             const QString &remote_path, qint64 version, bool deleted);
    bool republishDocument(const QString &local_id, const QString &relative_path);
    bool stageDocumentMove(const QString &local_id, const QString &source_path, const QString &destination_path,
                           const QList<RenameLinkUpdate> &link_updates = {});
    bool commitExternalMove(const LocalDocument &document, const QString &destination_path,
                            const QByteArray &previous_snapshot, const QByteArray &delta,
                            const QByteArray &snapshot, quint64 client_id, const QByteArray &file_hash,
                            QString *error, const QByteArray &replacement_bytes = QByteArray());
    bool completeDocumentMove(const QString &local_id, const QString &destination_path);
    [[nodiscard]] QList<DocumentMove> pendingDocumentMoves();
    [[nodiscard]] QList<RenameLinkUpdate> pendingRenameLinkProjections(bool include_staged = false);
    bool completeRenameLinkProjection(const QString &move_id, const QString &document_id);
    [[nodiscard]] bool hasPendingChanges(const QString &local_id);

    [[nodiscard]] int pendingCount() const;
    [[nodiscard]] int totalCount() const;

    void clear();

private:
    friend bool recoverRevisionIntents(ChangeQueue &, const core::Vault &, QString *);
    friend bool recoverRevisionIntent(ChangeQueue &, const core::Vault &, const QString &, QString *);
    bool createRevisionSchema();
    bool recoverRevisionIntentsLocked(const core::Vault &, const QString &local_id);
    bool createSchema();
    void closeUnlocked();
    bool executeQuery(QSqlQuery &query);
    bool transactionLocked(const std::function<bool()> &operation, QString *out_error);
    bool enqueueChangeLocked(const QString &vault_id, const QString &document_id,
                             const QByteArray &delta_blob, quint64 client_id,
                             QString *out_change_id, bool is_initial = false,
                             const QString &key_prefix = {});
    bool setDocumentCursorLocked(const QString &document_id, int64_t cursor);
    bool setDocumentSnapshotLocked(const QString &document_id, const QByteArray &snapshot);
    bool commitRenameLinksLocked(const QString &move_id);

    QString m_connection_name;
    QString m_db_path;
    QSqlDatabase m_db;
    QString m_last_error;
    mutable std::mutex m_mutex;
};

} // namespace lotus_sync
