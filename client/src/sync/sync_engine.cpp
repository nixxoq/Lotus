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
    const auto recovery = m_queue.pendingReplicaRecovery();
    if (!m_queue.lastError().isEmpty() || !recovery.isEmpty()) {
        if (out_error) *out_error = m_queue.lastError().isEmpty()
            ? QStringLiteral("Server recovery is waiting for remote document state") : m_queue.lastError();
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
                const bool stale = res.error_message == QStringLiteral("SERVER_RESTORED")
                    || res.error_message == QStringLiteral("CLIENT_UPGRADE_REQUIRED");
                const bool retained = stale ? m_queue.revertToPending(item.change_id)
                                            : m_queue.markFailed(item.change_id, res.error_message);
                if (!retained) {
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
    const auto cursor = m_queue.getDocumentCursor(document_id);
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
    return pullUpdates(mapping ? mapping->server_id : document_id, cursor,
        [&](const QByteArray &update, qint64 id) {
            if (!doc.mutateAndCommit([&](SynchronizedDocument &candidate) {
                candidate.applyUpdate({update.begin(), update.end()});
                const auto snapshot = candidate.encodeUpdate();
                return m_queue.commitRemoteCheckpoint(document_id,
                    QByteArray(reinterpret_cast<const char *>(snapshot.data()), snapshot.size()), id, out_error);
            })) return false;
            if (out_applied_count) ++*out_applied_count;
            return true;
        }, out_error);
}

bool SyncEngine::recoverReplica(const QString &generation, const QString &local_id,
                                const QString &remote_id, SynchronizedDocument &document,
                                int *pulled, QString *error,
                                const std::function<bool(const QString &, QString *)> &preserve_read_only) {
    try {
        auto restored = SynchronizedDocument::create();
        qint64 cursor = 0;
        int count = 0;
        if (!pullUpdates(remote_id, 0, [&](const QByteArray &update, qint64 id) {
                restored.applyUpdate({update.begin(), update.end()});
                cursor = id;
                ++count;
                return true;
            }, error)) return false;

        const auto serverVector = restored.stateVector();
        const auto serverSnapshot = restored.encodeUpdate();
        const auto serverText = restored.getText();
        SynchronizedDocument::validateSnapshot(
            QByteArray(reinterpret_cast<const char *>(serverSnapshot.data()), serverSnapshot.size()));
        if (!document.mutateAndCommit([&](SynchronizedDocument &candidate) {
            // The note can close and reopen while its server state is downloaded.
            // Preserve edits committed by the new owner before replacing the checkpoint.
            const auto previous = m_queue.getDocumentSnapshot(local_id);
            if (previous.isEmpty() || !m_queue.lastError().isEmpty()) {
                if (error) *error = m_queue.lastError().isEmpty()
                    ? QStringLiteral("Missing durable local replica") : m_queue.lastError();
                return false;
            }
            candidate.applyUpdate({previous.begin(), previous.end()});
            if (preserve_read_only) {
                const auto localText = candidate.getText();
                if (localText != serverText && !preserve_read_only(QString::fromStdString(localText), error))
                    return false;
                const QByteArray snapshot(reinterpret_cast<const char *>(serverSnapshot.data()), serverSnapshot.size());
                if (!m_queue.commitReplicaRecovery(generation, local_id, cursor, previous, snapshot, {},
                                                   candidate.clientId(), error, true)) return false;
                candidate = std::move(restored);
                return true;
            }
            candidate.applyUpdate(serverSnapshot);
            const auto difference = candidate.encodeUpdate(serverVector);
            const auto snapshot = candidate.encodeUpdate();
            const QByteArray localSnapshot(reinterpret_cast<const char *>(snapshot.data()), snapshot.size());
            SynchronizedDocument::validateSnapshot(localSnapshot);
            // State vectors track inserted structures only. Yrs still emits deletions for
            // an equal state vector, so only the canonical empty update can be omitted.
            const QByteArray update = difference == std::vector<uint8_t>{0, 0}
                ? QByteArray() : QByteArray(reinterpret_cast<const char *>(difference.data()), difference.size());
            return m_queue.commitReplicaRecovery(generation, local_id, cursor, previous, localSnapshot,
                                                 update, candidate.clientId(), error);
        })) return false;
        *pulled += count;
        return true;
    } catch (const std::exception &exception) {
        if (error) *error = QString::fromUtf8(exception.what());
        return false;
    }
}

bool SyncEngine::pullUpdates(const QString &remote_id, qint64 after_id,
                             const std::function<bool(const QByteArray &, qint64)> &consume,
                             QString *error) {
    const auto fail = [&](const QString &message) {
        if (error) *error = message;
        return false;
    };
    if (!m_transport) return fail(QStringLiteral("No sync transport configured"));

    const auto token = authToken();
    int bootstrap_retries = 0;
    try {
        for (;;) {
            const auto page = m_transport->pullDeltas(token, remote_id, after_id, 100);
            if (!page.success) {
                if (page.http_status == 409 && page.error_message == QStringLiteral("SNAPSHOT_REQUIRED")
                    && ++bootstrap_retries <= 3) continue;
                return fail(page.error_message);
            }
            bootstrap_retries = 0;
            if (page.bootstrap_through || !page.bootstrap_snapshot.isEmpty()) {
                if (page.bootstrap_through <= after_id || page.bootstrap_snapshot.isEmpty()
                    || page.has_more || !page.deltas.isEmpty())
                    return fail(QStringLiteral("Invalid snapshot boundary"));
                SynchronizedDocument::validateSnapshot(page.bootstrap_snapshot);
                if (!consume(page.bootstrap_snapshot, page.bootstrap_through)) return false;
                after_id = page.bootstrap_through;
                continue;
            }
            if (page.deltas.isEmpty() && page.has_more)
                return fail(QStringLiteral("Remote pagination made no progress"));
            for (const auto &delta : page.deltas) {
                if (delta.delta_id <= after_id)
                    return fail(QStringLiteral("Remote delta IDs are not strictly increasing"));
                if (!consume(delta.delta_bytes, delta.delta_id)) return false;
                after_id = delta.delta_id;
            }
            if (!page.has_more) return true;
        }
    } catch (const std::exception &exception) {
        return fail(QString::fromUtf8(exception.what()));
    }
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
