#pragma once

#include "sync/change_queue.hpp"
#include "sync/document_handle.hpp"

#include <QByteArray>
#include <QList>
#include <QString>
#include <functional>
#include <memory>
#include <mutex>

namespace lotus_sync {

struct DeltaRecord {
    int64_t delta_id{0};
    quint64 client_id{0};
    qint64 clock{0};
    QByteArray delta_bytes;
    quint64 created_at{0};
};

struct PushResult {
    bool success{false};
    int64_t delta_id{0};
    int http_status{0};
    QString error_message;
};

struct PullResult {
    bool success{false};
    int http_status{0};
    QList<DeltaRecord> deltas;
    bool has_more{false};
    int64_t last_id{0};
    QString error_message;
    QByteArray bootstrap_snapshot{};
    int64_t bootstrap_through{0};
};

class ISyncTransport {
public:
    virtual ~ISyncTransport() = default;

    virtual PushResult pushDelta(const QString &auth_token,
                                 const QString &document_id,
                                 quint64 client_id,
                                 qint64 clock,
                                 const QByteArray &delta_bytes,
                                 const QString &idempotency_key = QString()) = 0;

    virtual PullResult pullDeltas(const QString &auth_token,
                                  const QString &document_id,
                                  int64_t after_id,
                                  int limit = 100) = 0;
};

/**
 * SyncEngine manages local change queue persistence and bidirectional synchronization
 * with the remote server.
 */
class SyncEngine {
public:
    SyncEngine(ChangeQueue &queue, std::shared_ptr<ISyncTransport> transport);
    ~SyncEngine() = default;

    void setAuthToken(const QString &token);
    [[nodiscard]] QString authToken() const;

    // Enqueues an offline edit into SQLite queue.
    bool recordLocalEdit(const QString &vault_id,
                         const QString &document_id,
                         const QByteArray &delta_bytes,
                         quint64 client_id,
                         QString *out_change_id = nullptr);

    bool persistLocalUpdate(const QString &vault_id, const QString &document_id,
                            SynchronizedDocument &doc, const QByteArray &delta_bytes,
                            quint64 client_id, QString *out_error = nullptr);

    // Flushes pending changes in the queue to the remote server using atomic claim.
    int flushPendingQueue(int batch_size = 50, bool respect_backoff = false,
                          QString *out_error = nullptr);

    // Pulls remote deltas with pagination and updates persisted SQLite cursors.
    // Halts and reports error without advancing the durable cursor if any delta fails to apply.
    bool pullAndApplyRemoteDeltas(const QString &document_id,
                                 SynchronizedDocument &doc,
                                 int *out_applied_count = nullptr,
                                 QString *out_error = nullptr);

    bool recoverReplica(const QString &generation, const QString &local_id, const QString &remote_id,
                        SynchronizedDocument &document, int *pulled, QString *error,
                        const std::function<bool(const QString &, QString *)> &preserve_read_only = {});

    // Full bidirectional sync cycle: pull remote updates, then push queued local edits.
    bool syncDocument(const QString &vault_id,
                      const QString &document_id,
                      SynchronizedDocument &doc);

    [[nodiscard]] int64_t lastSyncedServerClock(const QString &document_id) const;

private:
    bool pullUpdates(const QString &remote_id, qint64 after_id,
                     const std::function<bool(const QByteArray &, qint64)> &consume, QString *error);
    ChangeQueue &m_queue;
    std::shared_ptr<ISyncTransport> m_transport;
    QString m_auth_token;
    mutable std::mutex m_state_mutex;
};

} // namespace lotus_sync
