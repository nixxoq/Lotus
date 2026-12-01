#pragma once

#include "sync/change_queue.hpp"
#include "sync/document_handle.hpp"

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QString>
#include <functional>
#include <memory>
#include <mutex>
#include <set>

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
 * Mock transport for deterministic testing of offline, retry, failure, and convergence scenarios.
 */
class MockSyncTransport : public ISyncTransport {
public:
    void setNetworkOnline(bool online) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_online = online;
    }

    void setFailureStatusCode(int code, const QString &msg = QStringLiteral("Simulated server error")) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_failure_code = code;
        m_failure_msg = msg;
    }

    void clearFailureStatusCode() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_failure_code = 0;
        m_failure_msg.clear();
    }

    void addRemoteDelta(const QString &document_id,
                        quint64 client_id,
                        qint64 clock,
                        const QByteArray &delta_bytes) {
        std::lock_guard<std::mutex> lock(m_mutex);
        DeltaRecord rec;
        rec.delta_id = ++m_next_delta_id;
        rec.client_id = client_id;
        rec.clock = clock;
        rec.delta_bytes = delta_bytes;
        rec.created_at = 1700000000;
        m_remote_deltas[document_id].append(rec);
    }

    PushResult pushDelta(const QString &auth_token,
                         const QString &document_id,
                         quint64 client_id,
                         qint64 clock,
                         const QByteArray &delta_bytes,
                         const QString &idempotency_key = QString()) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        Q_UNUSED(auth_token);

        if (!m_online) {
            return {false, 0, 0, QStringLiteral("Network unreachable")};
        }
        if (m_failure_code != 0) {
            return {false, 0, m_failure_code, m_failure_msg};
        }

        // Idempotency deduplication check
        if (!idempotency_key.isEmpty() && m_seen_idempotency_keys.count(idempotency_key)) {
            int64_t existing_id = m_idempotency_map[idempotency_key];
            return {true, existing_id, 200, QString()};
        }

        int64_t did = ++m_next_delta_id;
        DeltaRecord rec{did, client_id, clock, delta_bytes, 1700000000};
        m_pushed_deltas[document_id].append(rec);

        if (!idempotency_key.isEmpty()) {
            m_seen_idempotency_keys.insert(idempotency_key);
            m_idempotency_map[idempotency_key] = did;
        }

        return {true, did, 201, QString()};
    }

    PullResult pullDeltas(const QString &auth_token,
                          const QString &document_id,
                          int64_t after_id,
                          int limit = 100) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        Q_UNUSED(auth_token);

        if (!m_online) {
            return {false, 0, {}, false, 0, QStringLiteral("Network unreachable")};
        }
        if (m_failure_code != 0) {
            return {false, m_failure_code, {}, false, 0, m_failure_msg};
        }

        QList<DeltaRecord> out;
        const auto &all = m_remote_deltas[document_id];
        int64_t last = after_id;
        bool has_more = false;

        for (int i = 0; i < all.size(); ++i) {
            const auto &d = all[i];
            if (d.delta_id > after_id) {
                if (out.size() < limit) {
                    out.append(d);
                    last = d.delta_id;
                } else {
                    has_more = true;
                    break;
                }
            }
        }
        return {true, 200, out, has_more, last, QString()};
    }

    int pushedCount(const QString &document_id) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_pushed_deltas.value(document_id).size();
    }

    QList<DeltaRecord> getPushedDeltas(const QString &document_id) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_pushed_deltas.value(document_id);
    }

private:
    mutable std::mutex m_mutex;
    bool m_online{true};
    int m_failure_code{0};
    QString m_failure_msg;
    int64_t m_next_delta_id{100};
    QMap<QString, QList<DeltaRecord>> m_remote_deltas;
    QMap<QString, QList<DeltaRecord>> m_pushed_deltas;
    std::set<QString> m_seen_idempotency_keys;
    QMap<QString, int64_t> m_idempotency_map;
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

    // Full bidirectional sync cycle: pull remote updates, then push queued local edits.
    bool syncDocument(const QString &vault_id,
                      const QString &document_id,
                      SynchronizedDocument &doc);

    [[nodiscard]] int64_t lastSyncedServerClock(const QString &document_id) const;

private:
    ChangeQueue &m_queue;
    std::shared_ptr<ISyncTransport> m_transport;
    QString m_auth_token;
    mutable std::mutex m_state_mutex;
};

} // namespace lotus_sync
