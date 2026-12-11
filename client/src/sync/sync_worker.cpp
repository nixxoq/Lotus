#include "sync/sync_worker.hpp"
#include "sync/change_queue.hpp"
#include "sync/sync_engine.hpp"
#include "sync/sync_session.hpp"

#include <QMap>
#include <QMetaObject>
#include <QTimer>
#include <mutex>
#include <utility>

namespace lotus_sync {

class SyncWorkerTask : public QObject {
    Q_OBJECT

public:
    SyncWorkerTask(QString db_path, std::shared_ptr<ISyncTransport> transport)
        : m_db_path(std::move(db_path)), m_transport(std::move(transport)) {}

    ~SyncWorkerTask() override = default;

public slots:
    void init() {
        QString conn_name = QStringLiteral("sync_worker_%1").arg(reinterpret_cast<quintptr>(this));
        m_queue = std::make_unique<ChangeQueue>(conn_name);
        if (!m_queue->open(m_db_path) || !m_queue->recover()) {
            m_initialization_error = m_queue->lastError();
            return;
        }

        m_engine = std::make_unique<SyncEngine>(*m_queue, m_transport);
        if (!m_pending_token.isEmpty()) {
            m_engine->setAuthToken(m_pending_token);
        }

        m_timer = new QTimer(this);
        connect(m_timer, &QTimer::timeout, this, &SyncWorkerTask::runSyncCycle);
    }

    void startTimer(int interval_ms) {
        if (m_timer) {
            m_timer->start(interval_ms);
        }
    }

    void stopTimer() {
        if (m_timer) {
            m_timer->stop();
        }
    }

    void setAuthToken(const QString &token) {
        m_pending_token = token;
        if (m_engine) {
            m_engine->setAuthToken(token);
        }
    }

    void configureVault(const QString &root, const QString &vault_id, bool read_only) {
        if (m_session) {
            emit syncFailed(QStringLiteral("Create a new worker before changing its vault"));
            return;
        }
        const auto http = std::dynamic_pointer_cast<HttpSyncTransport>(m_transport);
        if (!m_queue || !http) {
            m_initialization_error = QStringLiteral("Vault enrollment requires an initialized HTTP transport");
            m_engine.reset();
            return;
        }
        m_read_only = read_only;
        m_session = std::make_unique<SyncSession>(*m_queue, http, root, vault_id, read_only);
        m_history_vault = vault_id;
        m_attachments = std::make_unique<AttachmentSync>(root, vault_id, http);
        if (!m_attachments->open(&m_initialization_error)) m_engine.reset();
    }

    void requestAttachmentStatuses() {
        if (m_is_syncing.load()) { m_status_requested = true; return; }
        emitAttachmentStatuses();
    }

    void queueAttachmentCancellation(const QString &path) {
        std::lock_guard<std::mutex> lock(m_attachment_mutex);
        m_cancel_attachments.insert(path);
    }

    bool hasAttachmentCancellations() {
        std::lock_guard<std::mutex> lock(m_attachment_mutex);
        return !m_cancel_attachments.isEmpty();
    }

    void cancelAttachment() {
        if (m_is_syncing.load()) return;
        if (m_attachments && !m_network_ready) requestSyncCycle(true);
        else finishAttachmentRequests();
    }

    void requestRevisionHistory(const QString &local_id) {
        m_history_requests.insert(local_id);
        scheduleHistoryRequests();
    }

    void requestRevisionBody(const QString &local_id, const RevisionInfo &revision) {
        m_body_request = std::make_pair(local_id, revision);
        scheduleHistoryRequests();
    }

    void registerDocument(const QString &document_id, std::shared_ptr<SynchronizedDocument> doc) {
        std::lock_guard<std::mutex> lock(m_docs_mutex);
        m_docs[document_id] = std::move(doc);
    }

    std::shared_ptr<SynchronizedDocument> registeredDocument(const QString &document_id) {
        std::lock_guard<std::mutex> lock(m_docs_mutex);
        return m_docs.value(document_id);
    }

    void protectDocument(const QString &document_id, bool protect) {
        std::lock_guard<std::mutex> lock(m_docs_mutex);
        if (protect) m_protected_documents.insert(document_id);
        else m_protected_documents.remove(document_id);
    }

    bool isProtected(const QString &document_id) {
        std::lock_guard<std::mutex> lock(m_docs_mutex);
        return m_protected_documents.contains(document_id);
    }

    void requireLocalPreparation() { m_requires_preparation = true; }

    void completeLocalPreparation(bool success, const QSet<QString> &protected_ids, const QString &error,
                                  const QSet<QString> &locally_edited_ids) {
        if (!m_waiting_for_preparation || QThread::currentThread()->isInterruptionRequested()) return;
        m_waiting_for_preparation = false;
        m_protected_ids = protected_ids;
        m_locally_edited_ids = locally_edited_ids;
        if (!success) {
            emit syncStarted();
            emit syncFailed(error.isEmpty() ? QStringLiteral("Local sync preparation failed") : error);
            if (m_status_requested || hasAttachmentCancellations()) finishAttachmentRequests();
            emit syncCompleted(0, 0);
            scheduleLiveSync();
            scheduleHistoryRequests();
            return;
        }
        runSyncCycleWithBackoff(m_requested_backoff);
    }

    void unregisterDocument(const QString &document_id) {
        std::lock_guard<std::mutex> lock(m_docs_mutex);
        m_docs.remove(document_id);
    }

    void runSyncCycle() {
        requestSyncCycle(true);
    }

    void requestSyncCycle(bool respect_backoff) {
        if (QThread::currentThread()->isInterruptionRequested()) return;
        if (m_is_syncing.load()) {
            if (!respect_backoff) {
                m_manual_cycle_pending = true;
                m_live_reconcile = true;
            }
            return;
        }
        // A complete pass absorbs a queued startup reconciliation. Manual requests
        // made during a pass need another scan, since the filesystem may have changed.
        m_live_reconcile = false;
        if (std::exchange(m_manual_cycle_pending, false)) respect_backoff = false;
        if (m_requires_preparation) {
            if (m_waiting_for_preparation) {
                m_requested_backoff = m_requested_backoff && respect_backoff;
                return;
            }
            m_requested_backoff = respect_backoff;
            m_waiting_for_preparation = true;
            emit localPreparationRequested();
            return;
        }
        runSyncCycleWithBackoff(respect_backoff);
    }

    void requestLiveSync(const QSet<QString> &pull, bool push, bool reconcile) {
        m_live_pulls.unite(pull);
        m_live_push = m_live_push || (push && !m_read_only);
        m_live_reconcile = m_live_reconcile || reconcile;
        scheduleLiveSync();
    }

    void scheduleLiveSync() {
        if (m_is_syncing.load() || m_waiting_for_preparation || m_live_scheduled
            || (!m_live_reconcile && !m_live_push && m_live_pulls.isEmpty())
            || QThread::currentThread()->isInterruptionRequested()) return;
        m_live_scheduled = true;
        QTimer::singleShot(20, this, [this] {
            m_live_scheduled = false;
            runLiveSync();
        });
    }

    void runLiveSync() {
        if (m_is_syncing.load() || m_waiting_for_preparation || !m_engine
            || (!m_live_reconcile && !m_live_push && m_live_pulls.isEmpty())
            || QThread::currentThread()->isInterruptionRequested()) return;
        if (std::exchange(m_live_reconcile, false) || (m_session && !m_network_ready)) {
            m_live_pulls.clear();
            m_live_push = false;
            requestSyncCycle(true);
            return;
        }
        auto pulls = std::exchange(m_live_pulls, {});
        const bool push = std::exchange(m_live_push, false);
        m_is_syncing.store(true);
        emit syncStarted();
        QString push_error;
        const int flushed = push ? m_engine->flushPendingQueue(50, true, &push_error) : 0;
        if (!push_error.isEmpty()) reportFailure(push_error);
        if (flushed == 50) m_live_push = true;
        int total = 0;
        for (const auto &id : pulls) {
            if (QThread::currentThread()->isInterruptionRequested()) break;
            const auto doc = registeredDocument(id);
            if (!doc) continue;
            int pulled = 0;
            QString error;
            if (!m_engine->pullAndApplyRemoteDeltas(id, *doc, &pulled, &error) && !error.isEmpty())
                reportFailure(QStringLiteral("Live pull failed: ") + error);
            total += pulled;
            if (pulled > 0) emit remoteDeltasApplied(id);
        }
        if (push && (!m_session || m_network_ready) && !QThread::currentThread()->isInterruptionRequested())
            flushRevisionHistory();
        if (m_status_requested || hasAttachmentCancellations()) finishAttachmentRequests();
        m_is_syncing.store(false);
        emit syncCompleted(flushed, total);
        scheduleLiveSync();
        scheduleHistoryRequests();
    }

    void runSyncCycleWithBackoff(bool respect_backoff) {
        if (QThread::currentThread()->isInterruptionRequested()) return;
        if (m_is_syncing.exchange(true)) return;
        emit syncStarted();
        const auto complete = [this](int flushed, int pulled) {
            finishAttachmentRequests();
            m_is_syncing.store(false);
            emit syncCompleted(flushed, pulled);
            scheduleLiveSync();
            scheduleHistoryRequests();
        };
        if (!m_engine) {
            emit syncFailed(m_initialization_error);
            complete(0, 0);
            return;
        }
        int total_pulled = 0;
        QStringList metadata_changed;
        QMap<QString, std::shared_ptr<SynchronizedDocument>> docs_copy;
        {
            std::lock_guard<std::mutex> lock(m_docs_mutex);
            docs_copy = m_docs;
        }

        if (m_session) {
            QStringList errors;
            QStringList changed_ids;
            const auto before = m_queue->documents();
            int listingStatus = 0;
            const bool ready = m_session->reconcile(m_pending_token, docs_copy, &changed_ids, &errors, m_protected_ids,
                [this](const QString &id) { return isProtected(id); }, m_locally_edited_ids, &listingStatus);
            const auto http = std::static_pointer_cast<HttpSyncTransport>(m_transport);
            const auto generation = http->pinnedServerGeneration();
            if (generation != m_server_generation) {
                m_server_generation = generation;
                m_network_ready = false;
                emit liveGenerationChanged(generation, false);
            }
            m_read_only = m_session->isReadOnly();
            if (const auto role = m_session->restoredRole(); !role.isEmpty()) emit restoredRoleChanged(role);
            {
                std::lock_guard<std::mutex> lock(m_docs_mutex);
                for (auto it = docs_copy.cbegin(); it != docs_copy.cend(); ++it) {
                    if (!m_docs.contains(it.key())) m_docs.insert(it.key(), it.value());
                }
                docs_copy = m_docs;
            }
            const auto after = m_queue->documents();
            QMap<QString, LocalDocument> previous;
            for (const auto &record : before) previous.insert(record.local_id, record);
            for (const auto &record : after) {
                const auto prior = previous.value(record.local_id);
                if (!prior.local_id.isEmpty() && (prior.relative_path != record.relative_path
                    || prior.deleted != record.deleted)) {
                    emit documentMetadataChanged(record.local_id, prior.relative_path, record.relative_path, record.deleted);
                }
            }
            metadata_changed = changed_ids;
            for (const auto &error : errors) reportFailure(error);
            if (!ready) {
                if (listingStatus == 401 || listingStatus == 403 || listingStatus == 404) emit membershipCheckNeeded();
                complete(0, 0);
                return;
            }
        }

        if (m_session && !recoverReplicas(docs_copy, &total_pulled)) {
            complete(0, total_pulled);
            return;
        }
        if (m_session && !m_network_ready) {
            m_network_ready = true;
            emit liveGenerationChanged(m_server_generation, true);
        }

        if (!m_read_only && !respect_backoff && !m_queue->retryFailedChanges()) {
            emit syncFailed(m_queue->lastError());
            complete(0, 0);
            return;
        }

        for (auto it = docs_copy.begin(); it != docs_copy.end(); ++it) {
            if (QThread::currentThread()->isInterruptionRequested()) break;
            const auto metadata = m_queue->document(it.key());
            if (metadata && metadata->deleted) continue;
            if (it.value() && it.value()->isValid()) {
                int pulled = 0;
                QString pull_err;
                const bool success = m_engine->pullAndApplyRemoteDeltas(it.key(), *it.value(), &pulled, &pull_err);
                total_pulled += pulled;
                if (pulled > 0 || (success && metadata_changed.contains(it.key()))) {
                    emit remoteDeltasApplied(it.key());
                }
                if (!success && !pull_err.isEmpty()) {
                    reportFailure(QStringLiteral("Delta pull failed for doc %1: %2").arg(it.key(), pull_err));
                }
            }
        }

        if (m_session && !m_network_ready) {
            complete(0, total_pulled);
            return;
        }
        QString push_error;
        const int flushed = m_read_only || QThread::currentThread()->isInterruptionRequested()
            ? 0 : m_engine->flushPendingQueue(50, respect_backoff, &push_error);
        if (!push_error.isEmpty()) reportFailure(push_error);
        if ((!m_session || m_network_ready) && !QThread::currentThread()->isInterruptionRequested())
            flushRevisionHistory();
        if (m_attachments && m_network_ready && !hasAttachmentCancellations()
            && !QThread::currentThread()->isInterruptionRequested()) {
            QString error;
            if (!m_attachments->synchronize(m_pending_token, &error, [this](const QString &path, quint64 offset, quint64 size) {
                    emit attachmentProgress(path, offset, size);
                }, [this] { return hasAttachmentCancellations(); }, m_read_only)) reportFailure(QStringLiteral("Attachments: ") + error);
        }
        complete(flushed, total_pulled);
    }

    void cleanup() {
        stopTimer();
        m_attachments.reset();
        m_session.reset();
        m_engine.reset();
        m_pending_token.clear();
        m_docs.clear();
        m_transport.reset();
        if (m_queue) {
            m_queue->close();
            m_queue.reset();
        }
    }

signals:
    void localPreparationRequested();
    void syncStarted();
    void syncCompleted(int flushed, int pulled);
    void syncFailed(const QString &error);
    void membershipCheckNeeded();
    void liveGenerationChanged(const QString &generation, bool ready);
    void restoredRoleChanged(const QString &role);
    void readOnlyReplicaRecovered(const QString &document_id, const QString &preserved_path);
    void remoteDeltasApplied(const QString &document_id);
    void documentMetadataChanged(const QString &document_id, const QString &old_path,
                                 const QString &new_path, bool deleted);
    void attachmentProgress(const QString &path, quint64 offset, quint64 total_size);
    void attachmentStatuses(const QList<lotus_sync::AttachmentStatus> &statuses, const QString &error);
    void revisionHistoryChanged(const QString &local_id);
    void revisionHistoryReady(const QString &local_id, const QList<lotus_sync::RevisionInfo> &versions, const QString &error);
    void revisionBodyReady(const QString &local_id, const QString &revision_id, const QByteArray &body, const QString &error);

private:
    void reportFailure(const QString &error) {
        if (m_session && m_network_ready && (error.contains(QStringLiteral("SERVER_RESTORED"))
            || error.contains(QStringLiteral("CLIENT_UPGRADE_REQUIRED")))) {
            m_network_ready = false;
            emit liveGenerationChanged(m_server_generation, false);
            m_live_reconcile = true;
        }
        emit syncFailed(error);
    }

    bool recoverReplicas(const SyncSession::Documents &documents, int *pulled) {
        const auto recovery = m_queue->pendingReplicaRecovery();
        if (!m_queue->lastError().isEmpty()) {
            reportFailure(m_queue->lastError());
            return false;
        }
        for (const auto &id : recovery) {
            if (QThread::currentThread()->isInterruptionRequested()) return false;
            const auto record = m_queue->document(id);
            QString error = m_queue->lastError();
            if (error.isEmpty() && (!record || record->deleted || record->server_id.isEmpty())) {
                if (m_queue->finishReplicaRecovery(id)) continue;
                error = m_queue->lastError();
            }
            const auto document = documents.value(id);
            if (error.isEmpty() && !document)
                error = QStringLiteral("No local replica for recovery");
            QString preserved;
            std::function<bool(const QString &, QString *)> preserveReadOnly;
            if (m_read_only) preserveReadOnly = [&](const QString &markdown, QString *failure) {
                return m_session->preserveViewerReplica(m_server_generation, *record, markdown, &preserved, failure);
            };
            if (error.isEmpty() && m_engine->recoverReplica(m_server_generation, id, record->server_id,
                                                          *document, pulled, &error, preserveReadOnly)) {
                if (preserveReadOnly) emit readOnlyReplicaRecovered(id, preserved);
                else emit remoteDeltasApplied(id);
                continue;
            }
            reportFailure(QStringLiteral("Recovery failed for %1: %2").arg(id, error));
            return false;
        }
        return true;
    }

    bool verifyHistoryBinding(const HttpSyncTransport &http, QString *error) {
        auto endpoint = http.baseUrl().adjusted(QUrl::RemoveUserInfo | QUrl::RemoveQuery |
            QUrl::RemoveFragment | QUrl::StripTrailingSlash | QUrl::NormalizePathSegments);
        endpoint.setPath({});
        if (!endpoint.isValid() || endpoint.host().isEmpty()
            || (endpoint.scheme() != QStringLiteral("http") && endpoint.scheme() != QStringLiteral("https"))) {
            *error = QStringLiteral("Invalid sync endpoint");
            return false;
        }
        if ((endpoint.scheme() == QStringLiteral("http") && endpoint.port() == 80)
            || (endpoint.scheme() == QStringLiteral("https") && endpoint.port() == 443)) endpoint.setPort(-1);
        return m_queue->bindRemoteVault(endpoint.toString(QUrl::FullyEncoded), m_history_vault, error);
    }

    void flushRevisionHistory() {
        if (m_read_only) return;
        const auto http = std::dynamic_pointer_cast<HttpSyncTransport>(m_transport);
        if (!m_queue || !http || m_history_vault.isEmpty() || m_pending_token.isEmpty()) return;
        const auto pending = m_queue->pendingRevisions(m_history_vault, 8);
        QString error = m_queue->lastError();
        if (!error.isEmpty()) { emit syncFailed(QStringLiteral("History: ") + error); return; }
        if (pending.isEmpty()) return;
        if (!verifyHistoryBinding(*http, &error)) { emit syncFailed(QStringLiteral("History: ") + error); return; }

        int chunks = 4;
        for (const auto &revision : pending) {
            if (chunks == 0 || QThread::currentThread()->isInterruptionRequested()) break;
            const auto document = m_queue->bindRevisionDocument(revision.id, m_history_vault);
            if (document.isEmpty()) {
                if (!m_queue->lastError().isEmpty()) emit syncFailed(QStringLiteral("History: ") + m_queue->lastError());
                continue;
            }
            auto remote = http->startRevision(m_pending_token, document, revision);
            while (remote.success && remote.info.pending && chunks > 0
                   && !QThread::currentThread()->isInterruptionRequested()) {
                const auto data = m_queue->pendingRevisionChunk(revision.id, remote.next_offset);
                if (!data || data->isEmpty()) {
                    remote.success = false;
                    remote.error = QStringLiteral("Cannot read pending revision bytes");
                    break;
                }
                --chunks;
                remote = http->uploadRevisionChunk(m_pending_token, document, revision.id, remote.next_offset, *data);
                if (remote.success && (remote.info.kind != revision.kind || remote.info.created_at != revision.created_at
                    || remote.info.sha256 != revision.sha256 || remote.info.total_size != revision.total_size)) {
                    remote.success = false;
                    remote.error = QStringLiteral("Server returned a different revision");
                }
            }
            if (!remote.success) {
                // Earlier servers do not expose history. Local revisions remain available.
                if (remote.http_status == 404) break;
                if (!QThread::currentThread()->isInterruptionRequested())
                    reportFailure(QStringLiteral("History: ") + remote.error);
                if (m_session && !m_network_ready) break;
                if (remote.http_status == 0 || remote.http_status == 401 || remote.http_status >= 500) break;
                continue;
            }
            if (!remote.info.pending) {
                if (m_queue->acknowledgeRevision(revision.id, remote.info.author, remote.info.sequence))
                    emit revisionHistoryChanged(revision.document_id);
                else emit syncFailed(QStringLiteral("History: ") + m_queue->lastError());
            }
        }
    }

    void scheduleHistoryRequests() {
        if (m_history_scheduled || m_is_syncing.load() || m_waiting_for_preparation ||
            (m_history_requests.isEmpty() && !m_body_request) ||
            QThread::currentThread()->isInterruptionRequested()) return;
        m_history_scheduled = true;
        QTimer::singleShot(0, this, [this] {
            m_history_scheduled = false;
            runHistoryRequest();
        });
    }

    void runHistoryRequest() {
        if (m_is_syncing.load() || m_waiting_for_preparation ||
            QThread::currentThread()->isInterruptionRequested()) return;
        m_is_syncing.store(true);
        const auto http = std::dynamic_pointer_cast<HttpSyncTransport>(m_transport);
        if (const auto request = std::exchange(m_body_request, std::nullopt)) {
            const auto &[id, revision] = *request;
            QString error;
            QByteArray bytes;
            const auto document = m_queue ? m_queue->document(id) : std::nullopt;
            if (!http || !document || document->server_id != revision.document_id ||
                document->server_vault_id != m_history_vault || m_pending_token.isEmpty()) {
                error = QStringLiteral("Remote revision is unavailable in this vault session");
            } else if (verifyHistoryBinding(*http, &error)) {
                const auto result = http->fetchRevisionBody(m_pending_token, revision, &error);
                if (result) bytes = *result;
            }
            emit revisionBodyReady(id, revision.id, bytes, error);
        } else if (!m_history_requests.isEmpty()) {
            const auto id = *m_history_requests.cbegin();
            m_history_requests.remove(id);
            QList<RevisionInfo> versions;
            QString error;
            const auto document = m_queue ? m_queue->document(id) : std::nullopt;
            if (http && document && !document->server_id.isEmpty() && document->server_vault_id == m_history_vault
                && !m_pending_token.isEmpty() && verifyHistoryBinding(*http, &error)) {
                http->fetchRevisionHistory(m_pending_token, document->server_id, &versions, &error);
            }
            emit revisionHistoryReady(id, versions, error);
        }
        if (m_status_requested || hasAttachmentCancellations()) finishAttachmentRequests();
        m_is_syncing.store(false);
        scheduleLiveSync();
        scheduleHistoryRequests();
    }

    void emitAttachmentStatuses() {
        m_status_requested = false;
        if (!m_engine && !m_initialization_error.isEmpty()) {
            emit attachmentStatuses({}, m_initialization_error);
            return;
        }
        QString error;
        const auto statuses = m_attachments ? m_attachments->statuses(&error) : QList<AttachmentStatus>{};
        emit attachmentStatuses(statuses, error);
    }

    void finishAttachmentRequests() {
        const bool was_syncing = m_is_syncing.exchange(true);
        if (m_attachments && !QThread::currentThread()->isInterruptionRequested()) {
            while (hasAttachmentCancellations() && !QThread::currentThread()->isInterruptionRequested()) {
                QSet<QString> paths;
                {
                    std::lock_guard<std::mutex> lock(m_attachment_mutex);
                    paths = std::exchange(m_cancel_attachments, {});
                }
                for (const auto &path : paths) {
                    QString error;
                    if (!m_read_only && !m_attachments->cancel(path, m_pending_token, &error, m_network_ready))
                        reportFailure(QStringLiteral("Attachments: ") + error);
                }
            }
            emitAttachmentStatuses();
        } else if (m_status_requested) emitAttachmentStatuses();
        m_is_syncing.store(was_syncing);
    }

    QString m_db_path;
    std::shared_ptr<ISyncTransport> m_transport;
    QString m_pending_token;
    std::unique_ptr<ChangeQueue> m_queue;
    std::unique_ptr<SyncEngine> m_engine;
    std::unique_ptr<SyncSession> m_session;
    std::unique_ptr<AttachmentSync> m_attachments;
    std::mutex m_attachment_mutex;
    QSet<QString> m_cancel_attachments;
    bool m_status_requested{false};
    bool m_network_ready{false};
    QString m_server_generation;
    QString m_initialization_error;
    QTimer *m_timer{nullptr};
    std::mutex m_docs_mutex;
    QMap<QString, std::shared_ptr<SynchronizedDocument>> m_docs;
    std::atomic<bool> m_is_syncing{false};
    bool m_requires_preparation{false};
    bool m_waiting_for_preparation{false};
    bool m_requested_backoff{true};
    QSet<QString> m_protected_ids;
    QSet<QString> m_locally_edited_ids;
    QSet<QString> m_protected_documents;
    QSet<QString> m_live_pulls;
    bool m_live_scheduled{false};
    bool m_manual_cycle_pending{false};
    bool m_live_push{false};
    bool m_live_reconcile{false};
    QString m_history_vault;
    bool m_read_only{};
    QSet<QString> m_history_requests;
    std::optional<std::pair<QString, RevisionInfo>> m_body_request;
    bool m_history_scheduled{false};
};

SyncWorker::SyncWorker(const QString &db_path,
                       std::shared_ptr<ISyncTransport> transport,
                       QObject *parent)
    : QObject(parent), m_task(new SyncWorkerTask(db_path, transport)), m_transport(std::move(transport)) {
    qRegisterMetaType<QList<lotus_sync::AttachmentStatus>>();
    qRegisterMetaType<QList<lotus_sync::RevisionInfo>>();
    m_task->moveToThread(&m_thread);

    connect(&m_thread, &QThread::started, m_task, &SyncWorkerTask::init);
    connect(&m_thread, &QThread::finished, m_task, &SyncWorkerTask::cleanup);
    connect(&m_thread, &QThread::finished, m_task, &QObject::deleteLater);

    connect(m_task, &SyncWorkerTask::syncStarted, this, &SyncWorker::syncStarted);
    connect(m_task, &SyncWorkerTask::syncCompleted, this, &SyncWorker::syncCompleted);
    connect(m_task, &SyncWorkerTask::syncFailed, this, &SyncWorker::syncFailed);
    connect(m_task, &SyncWorkerTask::membershipCheckNeeded, this, &SyncWorker::membershipCheckNeeded);
    connect(m_task, &SyncWorkerTask::liveGenerationChanged, this, &SyncWorker::liveGenerationChanged);
    connect(m_task, &SyncWorkerTask::restoredRoleChanged, this, &SyncWorker::restoredRoleChanged);
    connect(m_task, &SyncWorkerTask::readOnlyReplicaRecovered, this, &SyncWorker::readOnlyReplicaRecovered);
    connect(m_task, &SyncWorkerTask::remoteDeltasApplied, this, &SyncWorker::remoteDeltasApplied);
    connect(m_task, &SyncWorkerTask::documentMetadataChanged, this, &SyncWorker::documentMetadataChanged);
    connect(m_task, &SyncWorkerTask::localPreparationRequested, this, &SyncWorker::localPreparationRequested);
    connect(m_task, &SyncWorkerTask::attachmentProgress, this, &SyncWorker::attachmentProgress);
    connect(m_task, &SyncWorkerTask::attachmentStatuses, this, &SyncWorker::attachmentStatuses);
    connect(m_task, &SyncWorkerTask::revisionHistoryChanged, this, &SyncWorker::revisionHistoryChanged);
    connect(m_task, &SyncWorkerTask::revisionHistoryReady, this, &SyncWorker::revisionHistoryReady);
    connect(m_task, &SyncWorkerTask::revisionBodyReady, this, &SyncWorker::revisionBodyReady);

    m_thread.start();
}

SyncWorker::~SyncWorker() {
    m_thread.requestInterruption();
    if (const auto http = std::dynamic_pointer_cast<HttpSyncTransport>(m_transport)) http->cancelPendingRequests();
    stop();
    m_thread.quit();
    m_thread.wait();
}

void SyncWorker::requireLocalPreparation() {
    auto *task = m_task;
    QMetaObject::invokeMethod(task, [task] { task->requireLocalPreparation(); });
}

void SyncWorker::completeLocalPreparation(bool success, const QSet<QString> &protected_ids, const QString &error,
                                          const QSet<QString> &locally_edited_ids) {
    auto *task = m_task;
    QMetaObject::invokeMethod(task, [task, success, protected_ids, error, locally_edited_ids] {
        task->completeLocalPreparation(success, protected_ids, error, locally_edited_ids);
    });
}

std::shared_ptr<SynchronizedDocument> SyncWorker::registeredDocument(const QString &document_id) const {
    return m_task->registeredDocument(document_id);
}

void SyncWorker::protectDocument(const QString &document_id, bool protect) {
    m_task->protectDocument(document_id, protect);
}

void SyncWorker::setAuthToken(const QString &token) {
    SyncWorkerTask *task = m_task;
    QMetaObject::invokeMethod(task, [task, token]() {
        task->setAuthToken(token);
    });
}

void SyncWorker::configureVault(const QString &root, const QString &server_vault_id, bool read_only) {
    SyncWorkerTask *task = m_task;
    QMetaObject::invokeMethod(task, [task, root, server_vault_id, read_only] {
        task->configureVault(root, server_vault_id, read_only);
    });
}

void SyncWorker::registerDocument(const QString &document_id, std::shared_ptr<SynchronizedDocument> doc) {
    SyncWorkerTask *task = m_task;
    QMetaObject::invokeMethod(task, [task, document_id, doc = std::move(doc)]() mutable {
        task->registerDocument(document_id, std::move(doc));
    });
}

void SyncWorker::unregisterDocument(const QString &document_id) {
    SyncWorkerTask *task = m_task;
    QMetaObject::invokeMethod(task, [task, document_id]() {
        task->unregisterDocument(document_id);
    });
}

void SyncWorker::start(int interval_ms) {
    if (m_running.exchange(true)) {
        return;
    }
    SyncWorkerTask *task = m_task;
    QMetaObject::invokeMethod(task, [task, interval_ms]() {
        task->startTimer(interval_ms);
    });
}

void SyncWorker::stop() {
    if (!m_running.exchange(false)) {
        return;
    }
    SyncWorkerTask *task = m_task;
    QMetaObject::invokeMethod(task, [task]() {
        task->stopTimer();
    });
}

bool SyncWorker::isRunning() const {
    return m_running.load();
}

void SyncWorker::triggerSync() {
    SyncWorkerTask *task = m_task;
    QMetaObject::invokeMethod(task, [task]() {
        task->requestSyncCycle(false);
    });
}

void SyncWorker::requestLiveSync(const QSet<QString> &pull, bool push, bool reconcile) {
    auto *task = m_task;
    QMetaObject::invokeMethod(task, [task, pull, push, reconcile] {
        task->requestLiveSync(pull, push, reconcile);
    });
}

void SyncWorker::requestAttachmentStatuses() {
    auto *task = m_task;
    QMetaObject::invokeMethod(task, [task] { task->requestAttachmentStatuses(); });
}

void SyncWorker::cancelAttachment(const QString &path) {
    auto *task = m_task;
    task->queueAttachmentCancellation(path);
    if (const auto http = std::dynamic_pointer_cast<HttpSyncTransport>(m_transport)) http->cancelPendingRequests();
    QMetaObject::invokeMethod(task, [task] { task->cancelAttachment(); });
}

void SyncWorker::requestRevisionHistory(const QString &local_id) {
    auto *task = m_task;
    QMetaObject::invokeMethod(task, [task, local_id] { task->requestRevisionHistory(local_id); });
}

void SyncWorker::requestRevisionBody(const QString &local_id, const RevisionInfo &revision) {
    auto *task = m_task;
    QMetaObject::invokeMethod(task, [task, local_id, revision] { task->requestRevisionBody(local_id, revision); });
}

} // namespace lotus_sync

#include "sync_worker.moc"
