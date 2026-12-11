#pragma once

#include "sync/sync_engine.hpp"
#include "sync/attachment_sync.hpp"

#include <QObject>
#include <QString>
#include <QThread>
#include <QSet>
#include <atomic>
#include <memory>

namespace lotus_sync {

class SyncWorkerTask;

/**
 * Dedicated background worker managing periodic, bidirectional synchronization.
 *
 * Runs on an isolated QThread with its own SQLite connection to respect Qt SQL
 * thread affinity, preventing UI freezes during network I/O and delta processing.
 */
class SyncWorker : public QObject {
    Q_OBJECT

public:
    explicit SyncWorker(const QString &db_path,
                        std::shared_ptr<ISyncTransport> transport,
                        QObject *parent = nullptr);
    ~SyncWorker() override;

    void setAuthToken(const QString &token);
    void configureVault(const QString &root, const QString &server_vault_id, bool read_only = false);
    void requireLocalPreparation();
    void completeLocalPreparation(bool success, const QSet<QString> &protected_ids = {},
                                  const QString &error = {}, const QSet<QString> &locally_edited_ids = {});
    [[nodiscard]] std::shared_ptr<SynchronizedDocument> registeredDocument(const QString &document_id) const;
    void protectDocument(const QString &document_id, bool protect);

    // Register or unregister documents for remote delta polling and application.
    void registerDocument(const QString &document_id, std::shared_ptr<SynchronizedDocument> doc);
    void unregisterDocument(const QString &document_id);

    void start(int interval_ms = 5000);
    void stop();
    [[nodiscard]] bool isRunning() const;

public slots:
    void triggerSync();
    void requestLiveSync(const QSet<QString> &pull, bool push = false, bool reconcile = false);
    void requestAttachmentStatuses();
    void cancelAttachment(const QString &relative_path);
    void requestRevisionHistory(const QString &local_id);
    void requestRevisionBody(const QString &local_id, const lotus_sync::RevisionInfo &revision);

signals:
    void localPreparationRequested();
    void syncStarted();
    void syncCompleted(int flushed_count, int pulled_count);
    void syncFailed(const QString &error_message);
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
    QThread m_thread;
    SyncWorkerTask *m_task{nullptr};
    std::shared_ptr<ISyncTransport> m_transport;
    std::atomic<bool> m_running{false};
};

} // namespace lotus_sync
