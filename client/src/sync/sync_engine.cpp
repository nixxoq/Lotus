#include "sync/sync_engine.hpp"

#include <algorithm>
#include <vector>

namespace lotus_sync {

SyncEngine::SyncEngine(ChangeQueue &queue, std::shared_ptr<ISyncTransport> transport)
    : m_queue(queue), m_transport(std::move(transport)) {}

void SyncEngine::setAuthToken(const QString &token) {
    std::lock_guard<std::mutex> lock(m_state_mutex);
    m_auth_token = token;
}

QString SyncEngine::authToken() const {
    std::lock_guard<std::mutex> lock(m_state_mutex);
    return m_auth_token;
}

bool SyncEngine::recordLocalEdit(const QString &vault_id,
                                const QString &document_id,
                                const QByteArray &delta_bytes,
                                quint64 client_id,
                                QString *out_change_id) {
    return m_queue.enqueueChange(vault_id, document_id, delta_bytes, client_id, out_change_id);
}

bool SyncEngine::persistLocalUpdate(const QString &vault_id, const QString &document_id,
                                    SynchronizedDocument &doc, const QByteArray &delta_bytes,
                                    quint64 client_id, QString *out_error) {
    if (out_error) out_error->clear();
    try {
        return doc.mutateAndCommit([&](SynchronizedDocument &candidate) {
            candidate.applyUpdate({delta_bytes.begin(), delta_bytes.end()});
            const auto snapshot = candidate.encodeUpdate();
            return m_queue.commitLocalChange(vault_id, document_id, delta_bytes,
                QByteArray(reinterpret_cast<const char *>(snapshot.data()), snapshot.size()),
                client_id, out_error);
        });
    } catch (const std::exception &exception) {
        if (out_error) *out_error = QString::fromUtf8(exception.what());
        return false;
    }
}

int SyncEngine::flushPendingQueue(int batch_size, bool respect_backoff, QString *out_error) {
    if (out_error) out_error->clear();
    if (!m_transport) {
        if (out_error) *out_error = QStringLiteral("No sync transport configured");
        return 0;
    }

    QString token;
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        token = m_auth_token;
    }

    const int quota = std::clamp(batch_size, 1, 100);
    int flushed = 0;
    while (flushed < quota) {
        const auto claimed = m_queue.claimPendingBatch(quota - flushed, respect_backoff);
        if (claimed.isEmpty()) {
            if (out_error) *out_error = m_queue.lastError();
            break;
        }
        const int before = flushed;
        bool failed = false;
        for (int i = 0; i < claimed.size(); ++i) {
            const auto &item = claimed[i];
            const auto mapping = m_queue.document(item.document_id);
            if (!m_queue.lastError().isEmpty()) {
                if (out_error) *out_error = m_queue.lastError();
                for (int j = i; j < claimed.size(); ++j) m_queue.revertToPending(claimed[j].change_id);
                failed = true;
                break;
            }
            if (mapping && (mapping->server_id.isEmpty() || mapping->deleted)) {
                if (!m_queue.revertToPending(item.change_id) && out_error) *out_error = m_queue.lastError();
                continue;
            }
            const QString remote_id = mapping ? mapping->server_id : item.document_id;
            // A recovered replica has a new remote identity. Its original key may
            // already have committed against the deleted document before a lost reply.
            const auto key = mapping && !mapping->registration_id.isEmpty()
                ? QStringLiteral("republished:%1:%2").arg(remote_id, item.change_id) : item.change_id;
            PushResult res = m_transport->pushDelta(
                token, remote_id, item.client_id, 0, item.delta_blob, key);

            if (res.success) {
                if (!m_queue.markAcknowledged(item.change_id)) {
                    if (out_error) *out_error = m_queue.lastError();
                    for (int j = i; j < claimed.size(); ++j) m_queue.revertToPending(claimed[j].change_id);
                    failed = true;
                    break;
                }
                flushed++;
            } else {
                // Record failure with bounded retry and exponential backoff
                if (out_error) *out_error = res.error_message;
                if (!m_queue.markFailed(item.change_id, res.error_message)) {
                    if (out_error) *out_error += QStringLiteral(": ") + m_queue.lastError();
                    m_queue.revertToPending(item.change_id);
                }
                // Revert subsequent unattempted batch items back to pending
                for (int j = i + 1; j < claimed.size(); ++j) {
                    m_queue.revertToPending(claimed[j].change_id);
                }
                failed = true;
                break;
            }
        }
        if (failed || before == flushed) break;
    }
    return flushed;
}

bool SyncEngine::pullAndApplyRemoteDeltas(const QString &document_id,
                                         SynchronizedDocument &doc,
                                         int *out_applied_count,
                                         QString *out_error) {
    if (out_applied_count) *out_applied_count = 0;
    if (out_error) out_error->clear();
    if (!m_transport) {
        if (out_error) *out_error = QStringLiteral("No sync transport configured");
        return false;
    }

    // Read durable persisted cursor from SQLite
    int64_t after_id = m_queue.getDocumentCursor(document_id);
    if (!m_queue.lastError().isEmpty()) {
        if (out_error) *out_error = m_queue.lastError();
        return false;
    }
    const auto mapping = m_queue.document(document_id);
    if (!m_queue.lastError().isEmpty()) {
        if (out_error) *out_error = m_queue.lastError();
        return false;
    }
    if (mapping && (mapping->server_id.isEmpty() || mapping->deleted)) return true;
    const QString remote_id = mapping ? mapping->server_id : document_id;

    QString token;
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        token = m_auth_token;
    }

    int total_applied = 0;
    bool has_more = true;
    int bootstrap_retries = 0;

    // Follow pagination until all pages of remote deltas are retrieved and applied
    while (has_more) {
        PullResult res = m_transport->pullDeltas(token, remote_id, after_id, 100);
        if (!res.success) {
            if (res.http_status == 409 && res.error_message == QStringLiteral("SNAPSHOT_REQUIRED") &&
                ++bootstrap_retries <= 3) continue;
            if (out_error) *out_error = res.error_message;
            return false;
        }
        bootstrap_retries = 0;
        if (res.bootstrap_through || !res.bootstrap_snapshot.isEmpty()) {
            if (res.bootstrap_through <= after_id || res.bootstrap_snapshot.isEmpty() ||
                res.has_more || !res.deltas.isEmpty()) {
                if (out_error) *out_error = QStringLiteral("Invalid snapshot boundary");
                return false;
            }
            try {
                SynchronizedDocument::validateSnapshot(res.bootstrap_snapshot);
                const auto committed = doc.mutateAndCommit([&](SynchronizedDocument &candidate) {
                    candidate.applyUpdate({res.bootstrap_snapshot.begin(), res.bootstrap_snapshot.end()});
                    const auto merged = candidate.encodeUpdate();
                    return m_queue.commitRemoteCheckpoint(document_id,
                        QByteArray(reinterpret_cast<const char *>(merged.data()), merged.size()),
                        res.bootstrap_through, out_error);
                });
                if (!committed) return false;
                after_id = res.bootstrap_through;
                ++total_applied;
                if (out_applied_count) *out_applied_count = total_applied;
            } catch (const std::exception &error) {
                if (out_error) *out_error = QString::fromUtf8(error.what());
                return false;
            }
            continue;
        }

        if (res.deltas.isEmpty()) {
            if (res.has_more) {
                if (out_error) *out_error = QStringLiteral("Remote pagination made no progress");
                return false;
            }
            break;
        }

        for (const auto &delta : res.deltas) {
            if (delta.delta_id <= after_id) {
                if (out_error) *out_error = QStringLiteral("Remote delta IDs are not strictly increasing");
                return false;
            }
                std::vector<uint8_t> update_data(delta.delta_bytes.begin(), delta.delta_bytes.end());
                try {
                    // Yrs update application is idempotent; duplicate delivery is a no-op
                    const bool committed = doc.mutateAndCommit([&](SynchronizedDocument &candidate) {
                        candidate.applyUpdate(update_data);
                        const auto snapshot = candidate.encodeUpdate();
                        return m_queue.commitRemoteCheckpoint(document_id,
                            QByteArray(reinterpret_cast<const char *>(snapshot.data()), snapshot.size()),
                            delta.delta_id, out_error);
                    });
                    if (!committed) return false;
                    if (!update_data.empty()) ++total_applied;
                    if (out_applied_count) *out_applied_count = total_applied;
                    after_id = delta.delta_id;
                } catch (const std::exception &ex) {
                    // Catch invalid remote update errors at the sync-cycle boundary.
                    // Do NOT advance durable cursor for unapplied deltas; report error without crashing.
                    if (out_applied_count) {
                        *out_applied_count = total_applied;
                    }
                    if (out_error) {
                        *out_error = QString::fromUtf8(ex.what());
                    }
                    return false;
                }
        }

        has_more = res.has_more;
    }

    if (out_applied_count) {
        *out_applied_count = total_applied;
    }
    return true;
}

bool SyncEngine::syncDocument(const QString &vault_id,
                             const QString &document_id,
                             SynchronizedDocument &doc) {
    Q_UNUSED(vault_id);
    bool pulled = pullAndApplyRemoteDeltas(document_id, doc);
    flushPendingQueue();
    return pulled;
}

int64_t SyncEngine::lastSyncedServerClock(const QString &document_id) const {
    return m_queue.getDocumentCursor(document_id);
}

} // namespace lotus_sync
