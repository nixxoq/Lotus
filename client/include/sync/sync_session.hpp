#pragma once

#include "core/vault.hpp"
#include "sync/http_transport.hpp"

#include <QSet>

namespace lotus_sync {

class SyncSession {
public:
    using Documents = QMap<QString, std::shared_ptr<SynchronizedDocument>>;

    SyncSession(ChangeQueue &queue, std::shared_ptr<HttpSyncTransport> transport,
                const QString &root, QString vault_id, bool read_only = false);

    // Preparation runs with the editor's event loop before network work.
    // Owned paths keep the editor's baseline, including failed local saves.
    static bool prepareLocalDocuments(ChangeQueue &queue, const core::Vault &vault,
                                      const QString &local_vault_id, const QSet<QString> &owned_paths,
                                      QString *error);
    static bool recoverLocalMetadata(ChangeQueue &queue, const core::Vault &vault, QString *error,
                                      QSet<QString> *blocked_external_moves = nullptr);
    static bool externalMoveCandidates(ChangeQueue &queue, const core::Vault &vault,
                                        QSet<QString> *missing_ids, QStringList *untracked, QString *error);
    // Caller stops network work and persists editor candidates before resolving local metadata.
    static bool renameLocalDocument(ChangeQueue &queue, const core::Vault &vault,
                                    const QString &local_id, const QString &destination, QString *error,
                                    const QSet<QString> &owned_paths = {}, QStringList *rewritten_ids = nullptr);
    static bool associateExternalMove(ChangeQueue &queue, const core::Vault &vault,
                                      const QString &local_id, const QString &destination, QString *error);
    static bool confirmLocalDeletion(ChangeQueue &queue, const core::Vault &vault,
                                     const QString &local_id, QString *error);
    static bool restoreMissingDocument(ChangeQueue &queue, const core::Vault &vault,
                                       const QString &local_id, QString *error);
    bool enroll(const QString &token, const Documents &documents, QStringList *errors);
    bool reconcile(const QString &token, Documents &documents, QStringList *changed_ids,
                   QStringList *errors, const QSet<QString> &protected_ids = {},
                   const std::function<bool(const QString &)> &is_protected = {},
                   const QSet<QString> &locally_edited_ids = {}, int *listing_status = nullptr);

    [[nodiscard]] bool isReadOnly() const { return m_read_only; }
    [[nodiscard]] QString restoredRole() const { return m_restored_role; }
    bool preserveViewerReplica(const QString &generation, const LocalDocument &record,
                               const QString &markdown, QString *path, QString *error) const;

private:
    ChangeQueue &m_queue;
    std::shared_ptr<HttpSyncTransport> m_transport;
    core::Vault m_vault;
    QString m_vault_id;
    bool m_read_only{};
    QString m_restored_role;
};

} // namespace lotus_sync
