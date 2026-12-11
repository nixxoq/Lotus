#include "sync/change_queue.hpp"
#include "core/atomic_file.hpp"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>
#include <QVariant>
#include <algorithm>

namespace lotus_sync {



static ChangeStatus stringToStatus(const QString &s) {
    if (s == QStringLiteral("in_flight")) {
        return ChangeStatus::InFlight;
    }
    if (s == QStringLiteral("failed")) {
        return ChangeStatus::Failed;
    }
    if (s == QStringLiteral("acknowledged")) {
        return ChangeStatus::Acknowledged;
    }
    return ChangeStatus::Pending;
}

ChangeQueue::ChangeQueue() {
    m_connection_name =
        QStringLiteral("lotus_sync_queue_%1").arg(reinterpret_cast<quintptr>(this));
}

ChangeQueue::ChangeQueue(const QString &connection_name)
    : m_connection_name(connection_name) {}

ChangeQueue::~ChangeQueue() {
    close();
}

bool ChangeQueue::open(const QString &db_path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_db.isOpen()) {
        closeUnlocked();
    }

    m_db_path = db_path;
    if (!core::AtomicFile::prepareDatabase(db_path, &m_last_error)) return false;

    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connection_name);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_NOFOLLOW"));
    m_db.setDatabaseName(db_path);

    if (!m_db.open()) {
        m_last_error = m_db.lastError().text();
        qWarning() << "Failed to open ChangeQueue database:" << m_db.lastError().text();
        return false;
    }

    QSqlQuery q(m_db);
    for (const auto &pragma : {QStringLiteral("PRAGMA journal_mode = WAL;"),
                              QStringLiteral("PRAGMA synchronous = FULL;"),
                              QStringLiteral("PRAGMA foreign_keys = ON;")}) {
        if (!q.exec(pragma)) {
            m_last_error = q.lastError().text();
            closeUnlocked();
            return false;
        }
    }

    return createSchema();
}

void ChangeQueue::close() {
    std::lock_guard<std::mutex> lock(m_mutex);
    closeUnlocked();
}

void ChangeQueue::closeUnlocked() {
    if (m_db.isOpen()) {
        m_db.close();
    }
    m_db = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connection_name);
}

bool ChangeQueue::isOpen() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_db.isOpen();
}

QString ChangeQueue::databasePath() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_db_path;
}

QString ChangeQueue::lastError() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_last_error;
}

bool ChangeQueue::executeQuery(QSqlQuery &query) {
    m_last_error.clear();
    if (!query.exec()) {
        m_last_error = query.lastError().text();
        return false;
    }
    return true;
}

bool ChangeQueue::transactionLocked(const std::function<bool()> &operation, QString *out_error) {
    if (out_error) out_error->clear();
    m_last_error.clear();
    bool success = false;
    if (!m_db.isOpen()) {
        m_last_error = QStringLiteral("Sync database is not open");
    } else if (!m_db.transaction()) {
        m_last_error = m_db.lastError().text();
    } else {
        try {
            success = operation();
        } catch (...) {
            m_db.rollback();
            throw;
        }
        if (success && !m_db.commit()) {
            m_last_error = m_db.lastError().text();
            success = false;
        }
        if (!success) m_db.rollback();
    }
    if (!success && out_error) *out_error = m_last_error;
    return success;
}

bool ChangeQueue::createSchema() {
    QSqlQuery q(m_db);
    if (!q.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS sync_document_files ("
                               "document_id TEXT PRIMARY KEY, content_hash BLOB NOT NULL)"))) {
        m_last_error = q.lastError().text();
        return false;
    }
    bool ok = q.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS sync_change_queue ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  change_id TEXT NOT NULL UNIQUE,"
        "  vault_id TEXT NOT NULL,"
        "  document_id TEXT NOT NULL,"
        "  delta_blob BLOB NOT NULL,"
        "  client_id INTEGER NOT NULL,"
        "  created_at INTEGER NOT NULL,"
        "  status TEXT NOT NULL DEFAULT 'pending',"
        "  retry_count INTEGER NOT NULL DEFAULT 0,"
        "  next_retry_at INTEGER NOT NULL DEFAULT 0,"
        "  last_error TEXT,"
        "  is_initial INTEGER NOT NULL DEFAULT 0"
        ");"
    ));
    if (!ok) {
        qWarning() << "Failed to create sync_change_queue table:" << q.lastError().text();
        return false;
    }

    if (!q.exec(QStringLiteral("PRAGMA table_info(sync_change_queue)"))) {
        m_last_error = q.lastError().text();
        return false;
    }
    bool has_initial_column = false;
    while (q.next()) has_initial_column |= q.value(1).toString() == QStringLiteral("is_initial");
    if (!has_initial_column && !q.exec(QStringLiteral(
            "ALTER TABLE sync_change_queue ADD COLUMN is_initial INTEGER NOT NULL DEFAULT 0"))) {
        m_last_error = q.lastError().text();
        return false;
    }
    for (const auto &statement : {
             QStringLiteral("CREATE TABLE IF NOT EXISTS sync_remote_binding ("
                            "singleton INTEGER PRIMARY KEY CHECK(singleton = 1), "
                            "endpoint TEXT NOT NULL, vault_id TEXT NOT NULL)"),
             QStringLiteral("CREATE TABLE IF NOT EXISTS sync_initial_snapshots ("
                            "document_id TEXT PRIMARY KEY)"),
             QStringLiteral("CREATE TABLE IF NOT EXISTS sync_server_generation ("
                            "singleton INTEGER PRIMARY KEY CHECK(singleton = 1), generation TEXT NOT NULL)"),
             QStringLiteral("CREATE TABLE IF NOT EXISTS sync_replica_recovery ("
                            "document_id TEXT PRIMARY KEY)"),
             QStringLiteral("CREATE TABLE IF NOT EXISTS sync_metadata_moves ("
                            "local_id TEXT PRIMARY KEY, source_path TEXT NOT NULL, destination_path TEXT NOT NULL)"),
             QStringLiteral("CREATE TABLE IF NOT EXISTS sync_rename_link_updates ("
                            "move_id TEXT NOT NULL, document_id TEXT NOT NULL, relative_path TEXT NOT NULL, "
                            "vault_id TEXT NOT NULL, previous_snapshot BLOB NOT NULL, delta BLOB NOT NULL, "
                            "snapshot BLOB NOT NULL, client_id INTEGER NOT NULL, file_hash BLOB NOT NULL, "
                            "replacement_bytes BLOB NOT NULL, committed INTEGER NOT NULL DEFAULT 0, "
                            "PRIMARY KEY(move_id, document_id))")}) {
        if (!q.exec(statement)) {
            m_last_error = q.lastError().text();
            return false;
        }
    }

    q.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_sync_queue_status_retry "
        "ON sync_change_queue(status, next_retry_at, id);"
    ));
    q.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_sync_queue_doc "
        "ON sync_change_queue(document_id, id);"
    ));

    // Per-document persisted server delta cursors
    ok = q.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS sync_document_cursors ("
        "  document_id TEXT PRIMARY KEY,"
        "  last_server_delta_id INTEGER NOT NULL DEFAULT 0,"
        "  updated_at INTEGER NOT NULL"
        ");"
    ));
    if (!ok) {
        qWarning() << "Failed to create sync_document_cursors table:" << q.lastError().text();
        return false;
    }

    // Persistent mapping between local relative note paths and server UUIDs
    ok = q.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS sync_document_mapping ("
        "  relative_path TEXT PRIMARY KEY,"
        "  server_doc_id TEXT NOT NULL UNIQUE,"
        "  server_vault_id TEXT NOT NULL,"
        "  updated_at INTEGER NOT NULL"
        ");"
    ));
    if (!ok) {
        qWarning() << "Failed to create sync_document_mapping table:" << q.lastError().text();
        return false;
    }

    q.exec(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_sync_doc_mapping_id ON sync_document_mapping(server_doc_id);"
    ));

    // Persistent document snapshots for durable resurrection across restarts
    ok = q.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS sync_document_snapshots ("
        "  document_id TEXT PRIMARY KEY,"
        "  snapshot BLOB NOT NULL,"
        "  updated_at INTEGER NOT NULL"
        ");"
    ));
    if (!ok) {
        qWarning() << "Failed to create sync_document_snapshots table:" << q.lastError().text();
        return false;
    }

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS sync_local_documents ("
            "local_id TEXT PRIMARY KEY, relative_path TEXT NOT NULL UNIQUE, "
            "server_id TEXT UNIQUE, server_vault_id TEXT NOT NULL, "
            "remote_path TEXT NOT NULL DEFAULT '', remote_deleted INTEGER NOT NULL DEFAULT 0, "
            "server_version INTEGER NOT NULL DEFAULT 0, deleted INTEGER NOT NULL DEFAULT 0)"))) {
        m_last_error = q.lastError().text();
        return false;
    }
    bool registrationColumn = false;
    if (!q.exec(QStringLiteral("PRAGMA table_info(sync_local_documents)"))) {
        m_last_error = q.lastError().text();
        return false;
    }
    while (q.next()) registrationColumn |= q.value(1).toString() == QStringLiteral("registration_id");
    if (!registrationColumn && !q.exec(QStringLiteral(
            "ALTER TABLE sync_local_documents ADD COLUMN registration_id TEXT NOT NULL DEFAULT ''"))) {
        m_last_error = q.lastError().text();
        return false;
    }
    // Existing installations used their server ID as the local key. Keep that key
    // so snapshots, queue entries and cursors remain associated during migration.
    if (!q.exec(QStringLiteral(
            "INSERT OR IGNORE INTO sync_local_documents "
            "(local_id, relative_path, server_id, server_vault_id, remote_path) "
            "SELECT server_doc_id, relative_path, server_doc_id, server_vault_id, relative_path "
            "FROM sync_document_mapping"))) {
        m_last_error = q.lastError().text();
        return false;
    }

    return createRevisionSchema();
}

bool ChangeQueue::enqueueChange(const QString &vault_id,
                               const QString &document_id,
                               const QByteArray &delta_blob,
                               quint64 client_id,
                               QString *out_change_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return enqueueChangeLocked(vault_id, document_id, delta_blob, client_id, out_change_id);
}

bool ChangeQueue::enqueueChangeLocked(const QString &vault_id,
                                     const QString &document_id,
                                     const QByteArray &delta_blob,
                                     quint64 client_id,
                                     QString *out_change_id, bool is_initial, const QString &key_prefix) {
    if (delta_blob.isEmpty()) {
        m_last_error = QStringLiteral("Cannot enqueue an empty delta");
        return false;
    }

    // Invariant: Never enqueue filesystem paths or vault names as server IDs
    if (document_id.contains('/') || document_id.contains('\\') ||
        document_id.endsWith(QStringLiteral(".md"), Qt::CaseInsensitive)) {
        qWarning() << "ChangeQueue invariant violation: Refused to enqueue change with path as document_id:" << document_id;
        m_last_error = QStringLiteral("Document ID must not be a path");
        return false;
    }
    if (vault_id.contains('/') || vault_id.contains('\\')) {
        qWarning() << "ChangeQueue invariant violation: Refused to enqueue change with path as vault_id:" << vault_id;
        m_last_error = QStringLiteral("Vault ID must not be a path");
        return false;
    }

    if (!m_db.isOpen()) {
        m_last_error = QStringLiteral("Sync database is not open");
        return false;
    }

    const auto cid = key_prefix + QUuid::createUuid().toString(QUuid::WithoutBraces);
    qint64 now = QDateTime::currentMSecsSinceEpoch();

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "INSERT INTO sync_change_queue "
        "(change_id, vault_id, document_id, delta_blob, client_id, created_at, status, retry_count, next_retry_at, is_initial) "
        "VALUES (?, ?, ?, ?, ?, ?, 'pending', 0, 0, ?);"
    ));
    q.addBindValue(cid);
    q.addBindValue(vault_id);
    q.addBindValue(document_id);
    q.addBindValue(delta_blob);
    q.addBindValue(static_cast<qulonglong>(client_id));
    q.addBindValue(now);
    q.addBindValue(is_initial);

    if (!executeQuery(q)) {
        qWarning() << "Failed to enqueue change:" << q.lastError().text();
        return false;
    }

    if (out_change_id) {
        *out_change_id = cid;
    }
    return true;
}

bool ChangeQueue::commitLocalChange(const QString &vault_id, const QString &document_id,
                                   const QByteArray &delta, const QByteArray &snapshot,
                                   quint64 client_id, QString *out_error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        return enqueueChangeLocked(vault_id, document_id, delta, client_id, nullptr) &&
               setDocumentSnapshotLocked(document_id, snapshot);
    }, out_error);
}

bool ChangeQueue::commitRemoteCheckpoint(const QString &document_id, const QByteArray &snapshot,
                                        int64_t cursor, QString *out_error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        return setDocumentSnapshotLocked(document_id, snapshot) &&
               setDocumentCursorLocked(document_id, cursor);
    }, out_error);
}

bool ChangeQueue::bindRemoteVault(const QString &endpoint, const QString &vault_id,
                                  QString *out_error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        if (endpoint.isEmpty() || vault_id.isEmpty()) {
            m_last_error = QStringLiteral("Remote endpoint and vault ID are required");
            return false;
        }
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral("SELECT endpoint, vault_id FROM sync_remote_binding WHERE singleton = 1"));
        if (!executeQuery(query)) return false;
        const bool bound = query.next();
        const bool mismatch = bound && (query.value(0).toString() != endpoint || query.value(1).toString() != vault_id);
        if (mismatch) {
            if (!query.exec(QStringLiteral("SELECT 1 FROM sync_local_documents WHERE coalesce(server_id, '') != '' OR registration_id != '' LIMIT 1"))) {
                m_last_error = query.lastError().text();
                return false;
            }
            if (query.next()) {
                m_last_error = QStringLiteral("This local vault is already bound to another remote endpoint or vault");
                return false;
            }
        }
        query.prepare(QStringLiteral(
            "SELECT local_id FROM sync_local_documents WHERE (coalesce(server_id, '') != '' OR registration_id != '') "
            "AND server_vault_id != ? LIMIT 1"));
        query.addBindValue(vault_id);
        if (!executeQuery(query)) return false;
        if (query.next()) {
            m_last_error = QStringLiteral("A confirmed document belongs to another remote vault");
            return false;
        }
        query.prepare(QStringLiteral(
            "SELECT document_id FROM sync_change_queue q WHERE NOT EXISTS "
            "(SELECT 1 FROM sync_local_documents d WHERE d.local_id = q.document_id) LIMIT 1"));
        if (!executeQuery(query)) return false;
        if (query.next()) {
            m_last_error = QStringLiteral("Queued changes have no local document mapping");
            return false;
        }
        if (bound && !mismatch) return true;
        if (mismatch) {
            query.prepare(QStringLiteral("DELETE FROM sync_server_generation"));
            if (!executeQuery(query)) return false;
            query.prepare(QStringLiteral("DELETE FROM sync_replica_recovery"));
            if (!executeQuery(query)) return false;
        }
        query.prepare(QStringLiteral("INSERT INTO sync_remote_binding (singleton, endpoint, vault_id) VALUES (1, ?, ?) "
                                     "ON CONFLICT(singleton) DO UPDATE SET endpoint = excluded.endpoint, vault_id = excluded.vault_id"));
        query.addBindValue(endpoint);
        query.addBindValue(vault_id);
        return executeQuery(query);
    }, out_error);
}

QString ChangeQueue::serverGeneration() {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT generation FROM sync_server_generation WHERE singleton=1"));
    if (!executeQuery(query)) return {};
    if (query.next()) return query.value(0).toString();
    if (query.lastError().isValid()) m_last_error = query.lastError().text();
    return {};
}

bool ChangeQueue::stageServerGeneration(const QString &generation, const QString &vault_id,
        bool recovering, bool writable, const QMap<QString, RecoveredDocumentMetadata> &remote,
        QString *out_error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral("SELECT generation FROM sync_server_generation WHERE singleton=1"));
        if (!executeQuery(query)) return false;
        if (query.next() && query.value(0).toString() == generation) return true;
        if (query.lastError().isValid()) {
            m_last_error = query.lastError().text();
            return false;
        }
        query.finish();

        if (recovering) {
            for (const auto &sql : {
                    "DELETE FROM sync_document_cursors",
                    "DELETE FROM sync_replica_recovery",
                    "UPDATE sync_change_queue SET status='pending', retry_count=0, next_retry_at=0, last_error=NULL "
                    "WHERE status IN ('pending','in_flight','failed')"}) {
                query.prepare(QString::fromLatin1(sql));
                if (!executeQuery(query)) return false;
            }
            if (writable) {
                // Versions with local bodies can be re-sent with the same immutable ID.
                query.prepare(QStringLiteral(
                    "UPDATE sync_note_revisions SET state='pending', server_sequence=0 "
                    "WHERE state='published' AND document_id IN "
                    "(SELECT local_id FROM sync_local_documents WHERE server_vault_id=?)"));
                query.addBindValue(vault_id);
                if (!executeQuery(query)) return false;
            }
            query.prepare(QStringLiteral(
                "SELECT local_id, server_id, deleted FROM sync_local_documents "
                "WHERE server_vault_id=? AND coalesce(server_id,'')<>''"));
            query.addBindValue(vault_id);
            if (!executeQuery(query)) return false;
            struct Binding {
                QString local;
                QString server;
                bool deleted;
            };
            QList<Binding> bindings;
            while (query.next()) {
                bindings.append({query.value(0).toString(), query.value(1).toString(), query.value(2).toBool()});
            }
            if (query.lastError().isValid()) {
                m_last_error = query.lastError().text();
                return false;
            }
            query.finish();
            for (const auto &binding : bindings) {
                const auto restored = remote.constFind(binding.server);
                if (restored == remote.cend()) {
                    if (!writable || binding.deleted) continue;
                    // A document created after the backup can be enrolled under its original ID.
                    query.prepare(QStringLiteral(
                        "UPDATE sync_local_documents SET registration_id=server_id, server_id=NULL, "
                        "remote_path='', remote_deleted=0, server_version=0 WHERE local_id=?"));
                    query.addBindValue(binding.local);
                    if (!executeQuery(query)) return false;
                    query.prepare(QStringLiteral("DELETE FROM sync_initial_snapshots WHERE document_id=?"));
                    query.addBindValue(binding.local);
                    if (!executeQuery(query)) return false;
                    continue;
                }
                if (!restored->deleted) {
                    // Metadata versions can be reused after a restore. A rename or deletion
                    // from the old generation must never overwrite a new-generation decision.
                    query.prepare(QStringLiteral(
                        "UPDATE sync_local_documents SET remote_path=relative_path, deleted=0, "
                        "remote_deleted=0 WHERE local_id=?"));
                    query.addBindValue(binding.local);
                    if (!executeQuery(query)) return false;
                    if (binding.deleted) {
                        // Restore intentionally makes this note live again. Its old
                        // file baseline no longer represents a projected current file.
                        query.prepare(QStringLiteral("DELETE FROM sync_document_files WHERE document_id=?"));
                        query.addBindValue(binding.local);
                        if (!executeQuery(query)) return false;
                    }
                }
                if (restored->deleted) continue;
                query.prepare(QStringLiteral("INSERT INTO sync_replica_recovery(document_id) VALUES (?)"));
                query.addBindValue(binding.local);
                if (!executeQuery(query)) return false;
            }
        }
        query.prepare(QStringLiteral(
            "INSERT INTO sync_server_generation(singleton,generation) VALUES (1,?) "
            "ON CONFLICT(singleton) DO UPDATE SET generation=excluded.generation"));
        query.addBindValue(generation);
        return executeQuery(query);
    }, out_error);
}

QStringList ChangeQueue::pendingReplicaRecovery() {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT document_id FROM sync_replica_recovery ORDER BY document_id"));
    QStringList result;
    if (!executeQuery(query)) return result;
    while (query.next()) result.append(query.value(0).toString());
    if (query.lastError().isValid()) {
        m_last_error = query.lastError().text();
        result.clear();
    }
    return result;
}

bool ChangeQueue::commitReplicaRecovery(const QString &generation, const QString &document_id, qint64 cursor,
        const QByteArray &previous_snapshot, const QByteArray &snapshot, const QByteArray &difference,
        quint64 client_id, QString *out_error, bool read_only) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral(
            "SELECT d.server_vault_id FROM sync_replica_recovery r "
            "JOIN sync_local_documents d ON d.local_id=r.document_id "
            "JOIN sync_server_generation g ON g.singleton=1 "
            "JOIN sync_document_snapshots s ON s.document_id=r.document_id "
            "WHERE g.generation=? AND r.document_id=? AND d.deleted=0 AND coalesce(d.server_id,'')<>'' "
            "AND s.snapshot=?"));
        query.addBindValue(generation);
        query.addBindValue(document_id);
        query.addBindValue(previous_snapshot);
        if (!executeQuery(query)) return false;
        if (!query.next()) {
            m_last_error = QStringLiteral("Recovery generation or local replica changed before checkpoint");
            return false;
        }
        const auto vault_id = query.value(0).toString();
        query.finish();
        if (!setDocumentSnapshotLocked(document_id, snapshot) || !setDocumentCursorLocked(document_id, cursor))
            return false;
        if (read_only) {
            // These operations depend on the separately preserved local replica.
            query.prepare(QStringLiteral("UPDATE sync_change_queue SET status='retained', is_initial=0 "
                                         "WHERE document_id=? AND status IN ('pending','in_flight','failed')"));
            query.addBindValue(document_id);
            if (!executeQuery(query)) return false;
        }
        if (!difference.isEmpty()
            && !enqueueChangeLocked(vault_id, document_id, difference, client_id, nullptr, true,
                                    QStringLiteral("recovery:%1:").arg(generation))) return false;
        query.prepare(QStringLiteral("DELETE FROM sync_replica_recovery WHERE document_id=?"));
        query.addBindValue(document_id);
        return executeQuery(query) && query.numRowsAffected() == 1;
    }, out_error);
}

bool ChangeQueue::finishReplicaRecovery(const QString &document_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("DELETE FROM sync_replica_recovery WHERE document_id=?"));
    query.addBindValue(document_id);
    return executeQuery(query);
}

bool ChangeQueue::ensureInitialSnapshot(const QString &vault_id, const QString &local_id,
                                        quint64 client_id, QString *out_error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral(
            "SELECT d.deleted, d.server_id, d.server_vault_id, s.snapshot FROM sync_local_documents d "
            "LEFT JOIN sync_document_snapshots s ON s.document_id = d.local_id WHERE d.local_id = ?"));
        query.addBindValue(local_id);
        if (!executeQuery(query)) return false;
        if (!query.next() || query.value(0).toBool()) {
            m_last_error = QStringLiteral("Initial snapshot requires an existing live local document");
            return false;
        }
        if (vault_id.isEmpty() || (!query.value(1).toString().isEmpty() && query.value(2).toString() != vault_id)) {
            m_last_error = QStringLiteral("Initial snapshot belongs to another remote vault");
            return false;
        }
        const QByteArray snapshot = query.value(3).toByteArray();
        if (snapshot.isEmpty()) {
            m_last_error = QStringLiteral("Initial snapshot has not been saved");
            return false;
        }
        query.prepare(QStringLiteral("SELECT 1 FROM sync_initial_snapshots WHERE document_id = ?"));
        query.addBindValue(local_id);
        if (!executeQuery(query)) return false;
        if (query.next()) return true;
        if (!enqueueChangeLocked(vault_id, local_id, snapshot, client_id, nullptr, true)) return false;
        query.prepare(QStringLiteral("INSERT INTO sync_initial_snapshots (document_id) VALUES (?)"));
        query.addBindValue(local_id);
        return executeQuery(query);
    }, out_error);
}

bool ChangeQueue::retryFailedChanges() {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "UPDATE sync_change_queue SET status = 'pending', retry_count = 0, next_retry_at = 0, last_error = NULL "
        "WHERE status = 'failed'"));
    return executeQuery(query);
}

bool ChangeQueue::recover() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_db.isOpen()) {
        return false;
    }

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "UPDATE sync_change_queue SET status = 'pending', next_retry_at = 0 "
        "WHERE status = 'in_flight' OR (status = 'pending' AND next_retry_at > 0);"
    ));
    return executeQuery(q);
}

bool ChangeQueue::markInFlight(const QString &change_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_db.isOpen()) {
        return false;
    }

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("UPDATE sync_change_queue SET status = 'in_flight' WHERE change_id = ?;"));
    q.addBindValue(change_id);
    return executeQuery(q) && q.numRowsAffected() > 0;
}

bool ChangeQueue::revertToPending(const QString &change_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_db.isOpen()) {
        return false;
    }

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("UPDATE sync_change_queue SET status = 'pending' WHERE change_id = ? AND status = 'in_flight';"));
    q.addBindValue(change_id);
    return executeQuery(q);
}

QList<QueuedChange> ChangeQueue::claimPendingBatch(int batch_size, bool respect_backoff) {
    int clamped_batch = std::clamp(batch_size, 1, 100);

    std::lock_guard<std::mutex> lock(m_mutex);
    m_last_error.clear();
    QList<QueuedChange> list;
    if (!m_db.isOpen()) {
        m_last_error = QStringLiteral("Sync database is not open");
        return list;
    }

    if (!m_db.transaction()) {
        m_last_error = m_db.lastError().text();
        return list;
    }

    qint64 now = QDateTime::currentMSecsSinceEpoch();

    QSqlQuery q(m_db);
    if (respect_backoff) {
        q.prepare(QStringLiteral(
            "SELECT id, change_id, vault_id, document_id, delta_blob, client_id, created_at, status, retry_count, next_retry_at, last_error, is_initial "
            "FROM sync_change_queue q "
            "WHERE status = 'pending' AND next_retry_at <= ? "
            "AND NOT EXISTS (SELECT 1 FROM sync_local_documents d WHERE d.local_id = q.document_id "
            "AND (coalesce(d.server_id, '') = '' OR d.deleted != 0)) "
            "AND (is_initial = 1 OR NOT EXISTS (SELECT 1 FROM sync_change_queue initial "
            "WHERE initial.document_id = q.document_id AND initial.is_initial = 1)) "
            "ORDER BY is_initial DESC, id ASC LIMIT ?;"
        ));
        q.addBindValue(now);
        q.addBindValue(clamped_batch);
    } else {
        q.prepare(QStringLiteral(
            "SELECT id, change_id, vault_id, document_id, delta_blob, client_id, created_at, status, retry_count, next_retry_at, last_error, is_initial "
            "FROM sync_change_queue q "
            "WHERE status = 'pending' "
            "AND NOT EXISTS (SELECT 1 FROM sync_local_documents d WHERE d.local_id = q.document_id "
            "AND (coalesce(d.server_id, '') = '' OR d.deleted != 0)) "
            "AND (is_initial = 1 OR NOT EXISTS (SELECT 1 FROM sync_change_queue initial "
            "WHERE initial.document_id = q.document_id AND initial.is_initial = 1)) "
            "ORDER BY is_initial DESC, id ASC LIMIT ?;"
        ));
        q.addBindValue(clamped_batch);
    }

    if (!executeQuery(q)) {
        m_db.rollback();
        return list;
    }

    QList<qint64> claimed_ids;
    while (q.next()) {
        QueuedChange change;
        change.id = q.value(0).toLongLong();
        change.change_id = q.value(1).toString();
        change.vault_id = q.value(2).toString();
        change.document_id = q.value(3).toString();
        change.delta_blob = q.value(4).toByteArray();
        change.client_id = q.value(5).toULongLong();
        change.created_at = q.value(6).toLongLong();
        change.status = ChangeStatus::InFlight;
        change.retry_count = q.value(8).toInt();
        change.next_retry_at = q.value(9).toLongLong();
        change.last_error = q.value(10).toString();
        change.is_initial = q.value(11).toBool();

        claimed_ids.append(change.id);
        list.append(change);
    }

    // Atomically transition claimed IDs to in_flight
    for (qint64 id : claimed_ids) {
        QSqlQuery update_q(m_db);
        update_q.prepare(QStringLiteral("UPDATE sync_change_queue SET status = 'in_flight' WHERE id = ?;"));
        update_q.addBindValue(id);
        if (!executeQuery(update_q)) {
            m_db.rollback();
            return {};
        }
    }

    if (!m_db.commit()) {
        m_last_error = m_db.lastError().text();
        m_db.rollback();
        return {};
    }

    if (list.isEmpty()) {
        QSqlQuery failed(m_db);
        failed.prepare(QStringLiteral("SELECT last_error FROM sync_change_queue WHERE status = 'failed' ORDER BY id LIMIT 1"));
        if (!executeQuery(failed)) return {};
        if (failed.next()) m_last_error = QStringLiteral("Failed changes require a manual sync retry: %1").arg(failed.value(0).toString());
    }
    return list;
}

QList<QueuedChange> ChangeQueue::peekPending(int limit) {
    int clamped_limit = std::clamp(limit, 1, 100);
    std::lock_guard<std::mutex> lock(m_mutex);
    QList<QueuedChange> list;
    if (!m_db.isOpen()) {
        return list;
    }

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "SELECT id, change_id, vault_id, document_id, delta_blob, client_id, created_at, status, retry_count, next_retry_at, last_error, is_initial "
        "FROM sync_change_queue WHERE status = 'pending' "
        "ORDER BY is_initial DESC, id ASC LIMIT ?;"
    ));
    q.addBindValue(clamped_limit);

    if (q.exec()) {
        while (q.next()) {
            QueuedChange change;
            change.id = q.value(0).toLongLong();
            change.change_id = q.value(1).toString();
            change.vault_id = q.value(2).toString();
            change.document_id = q.value(3).toString();
            change.delta_blob = q.value(4).toByteArray();
            change.client_id = q.value(5).toULongLong();
            change.created_at = q.value(6).toLongLong();
            change.status = stringToStatus(q.value(7).toString());
            change.retry_count = q.value(8).toInt();
            change.next_retry_at = q.value(9).toLongLong();
            change.last_error = q.value(10).toString();
            change.is_initial = q.value(11).toBool();
            list.append(change);
        }
    }
    return list;
}

bool ChangeQueue::markAcknowledged(const QString &change_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_db.isOpen()) {
        m_last_error = QStringLiteral("Sync database is not open");
        return false;
    }

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("DELETE FROM sync_change_queue WHERE change_id = ?;"));
    q.addBindValue(change_id);
    if (!executeQuery(q)) return false;
    if (q.numRowsAffected() == 0) {
        m_last_error = QStringLiteral("Acknowledged queue entry no longer exists");
        return false;
    }
    return true;
}

bool ChangeQueue::markFailed(const QString &change_id, const QString &error_message, int max_retries) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_db.isOpen()) {
        return false;
    }

    // Query current retry count
    QSqlQuery check_q(m_db);
    check_q.prepare(QStringLiteral("SELECT retry_count FROM sync_change_queue WHERE change_id = ?;"));
    check_q.addBindValue(change_id);
    if (!executeQuery(check_q) || !check_q.next()) {
        return false;
    }
    int current_retries = check_q.value(0).toInt() + 1;

    QString next_status = (current_retries >= max_retries) ? QStringLiteral("failed") : QStringLiteral("pending");

    // Exponential backoff: 1s, 2s, 4s, 8s, 16s, up to 60s
    int backoff_sec = std::min(60, 1 << std::min(current_retries, 6));
    qint64 next_retry_at = QDateTime::currentMSecsSinceEpoch() + (backoff_sec * 1000);

    QSqlQuery update_q(m_db);
    update_q.prepare(QStringLiteral(
        "UPDATE sync_change_queue "
        "SET status = ?, retry_count = ?, next_retry_at = ?, last_error = ? "
        "WHERE change_id = ?;"
    ));
    update_q.addBindValue(next_status);
    update_q.addBindValue(current_retries);
    update_q.addBindValue(next_retry_at);
    update_q.addBindValue(error_message);
    update_q.addBindValue(change_id);

    return executeQuery(update_q) && update_q.numRowsAffected() > 0;
}

int64_t ChangeQueue::getDocumentCursor(const QString &document_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_db.isOpen()) {
        m_last_error = QStringLiteral("Sync database is not open");
        return 0;
    }

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "SELECT last_server_delta_id FROM sync_document_cursors WHERE document_id = ?;"
    ));
    q.addBindValue(document_id);
    if (executeQuery(q) && q.next()) {
        return q.value(0).toLongLong();
    }
    return 0;
}

bool ChangeQueue::setDocumentCursor(const QString &document_id, int64_t last_server_delta_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return setDocumentCursorLocked(document_id, last_server_delta_id);
}

bool ChangeQueue::setDocumentCursorLocked(const QString &document_id, int64_t last_server_delta_id) {
    if (!m_db.isOpen()) {
        m_last_error = QStringLiteral("Sync database is not open");
        return false;
    }

    qint64 now = QDateTime::currentMSecsSinceEpoch();
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "INSERT INTO sync_document_cursors (document_id, last_server_delta_id, updated_at) "
        "VALUES (?, ?, ?) "
        "ON CONFLICT(document_id) DO UPDATE SET "
        "last_server_delta_id = MAX(sync_document_cursors.last_server_delta_id, excluded.last_server_delta_id), "
        "updated_at = excluded.updated_at;"
    ));
    q.addBindValue(document_id);
    q.addBindValue(static_cast<qlonglong>(last_server_delta_id));
    q.addBindValue(now);

    return executeQuery(q);
}

QByteArray ChangeQueue::getDocumentSnapshot(const QString &document_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_db.isOpen()) {
        m_last_error = QStringLiteral("Sync database is not open");
        return {};
    }

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("SELECT snapshot FROM sync_document_snapshots WHERE document_id = ?;"));
    q.addBindValue(document_id);
    if (executeQuery(q) && q.next()) {
        return q.value(0).toByteArray();
    }
    return {};
}

bool ChangeQueue::setDocumentSnapshot(const QString &document_id, const QByteArray &snapshot) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return setDocumentSnapshotLocked(document_id, snapshot);
}

bool ChangeQueue::setDocumentSnapshotLocked(const QString &document_id, const QByteArray &snapshot) {
    if (!m_db.isOpen() || snapshot.isEmpty()) {
        m_last_error = QStringLiteral("Sync database is closed or document snapshot is empty");
        return false;
    }

    qint64 now = QDateTime::currentMSecsSinceEpoch();
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "INSERT INTO sync_document_snapshots (document_id, snapshot, updated_at) "
        "VALUES (?, ?, ?) "
        "ON CONFLICT(document_id) DO UPDATE SET snapshot = excluded.snapshot, updated_at = excluded.updated_at;"
    ));
    q.addBindValue(document_id);
    q.addBindValue(snapshot);
    q.addBindValue(now);
    return executeQuery(q);
}

QByteArray ChangeQueue::getDocumentFileHash(const QString &document_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT content_hash FROM sync_document_files WHERE document_id = ?"));
    query.addBindValue(document_id);
    return executeQuery(query) && query.next() ? query.value(0).toByteArray() : QByteArray();
}

bool ChangeQueue::setDocumentFileHash(const QString &document_id, const QByteArray &hash) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (hash.size() != 32) {
        m_last_error = QStringLiteral("Expected a SHA-256 file hash");
        return false;
    }
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("INSERT INTO sync_document_files(document_id, content_hash) VALUES (?, ?) "
                                  "ON CONFLICT(document_id) DO UPDATE SET content_hash = excluded.content_hash"));
    query.addBindValue(document_id);
    query.addBindValue(hash);
    return executeQuery(query);
}

QString ChangeQueue::getServerDocumentId(const QString &relative_path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT server_id FROM sync_local_documents WHERE relative_path = ?"));
    query.addBindValue(relative_path);
    return executeQuery(query) && query.next() ? query.value(0).toString() : QString();
}

QString ChangeQueue::getLocalDocumentId(const QString &relative_path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT local_id FROM sync_local_documents WHERE relative_path = ?"));
    query.addBindValue(relative_path);
    return executeQuery(query) && query.next() ? query.value(0).toString() : QString();
}

QString ChangeQueue::getRelativePathForServerDocId(const QString &server_doc_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT relative_path FROM sync_local_documents WHERE server_id = ?"));
    query.addBindValue(server_doc_id);
    return executeQuery(query) && query.next() ? query.value(0).toString() : QString();
}

bool ChangeQueue::setDocumentMapping(const QString &relative_path, const QString &server_doc_id,
                                     const QString &server_vault_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO sync_local_documents (local_id, relative_path, server_id, server_vault_id, remote_path) "
        "VALUES (?, ?, ?, ?, ?) ON CONFLICT(relative_path) DO UPDATE SET "
        "server_id = excluded.server_id, server_vault_id = excluded.server_vault_id, "
        "remote_path = excluded.remote_path"));
    query.addBindValue(server_doc_id);
    query.addBindValue(relative_path);
    query.addBindValue(server_doc_id);
    query.addBindValue(server_vault_id);
    query.addBindValue(relative_path);
    return executeQuery(query);
}

QMap<QString, QString> ChangeQueue::allDocumentMappings() {
    std::lock_guard<std::mutex> lock(m_mutex);
    QMap<QString, QString> mappings;
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT relative_path, local_id FROM sync_local_documents WHERE deleted = 0"));
    if (executeQuery(query)) {
        while (query.next()) mappings[query.value(0).toString()] = query.value(1).toString();
    }
    return mappings;
}

static LocalDocument readDocument(const QSqlQuery &query) {
    LocalDocument result;
    result.local_id = query.value(0).toString();
    result.relative_path = query.value(1).toString();
    result.server_id = query.value(2).toString();
    result.server_vault_id = query.value(3).toString();
    result.server_version = query.value(4).toLongLong();
    result.deleted = query.value(5).toBool();
    result.remote_path = query.value(6).toString();
    result.remote_deleted = query.value(7).toBool();
    result.registration_id = query.value(8).toString();
    return result;
}

QList<LocalDocument> ChangeQueue::documents() {
    std::lock_guard<std::mutex> lock(m_mutex);
    QList<LocalDocument> result;
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "SELECT local_id, relative_path, server_id, server_vault_id, server_version, deleted, "
        "remote_path, remote_deleted, registration_id FROM sync_local_documents ORDER BY relative_path"));
    if (executeQuery(query)) {
        while (query.next()) result.append(readDocument(query));
    }
    return result;
}

std::optional<LocalDocument> ChangeQueue::document(const QString &local_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "SELECT local_id, relative_path, server_id, server_vault_id, server_version, deleted, "
        "remote_path, remote_deleted, registration_id FROM sync_local_documents WHERE local_id = ?"));
    query.addBindValue(local_id);
    if (executeQuery(query) && query.next()) return readDocument(query);
    return std::nullopt;
}

bool ChangeQueue::ensureLocalDocument(const QString &relative_path, const QString &local_id,
                                      const QString &vault_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (local_id.isEmpty() || relative_path.isEmpty()) {
        m_last_error = QStringLiteral("Local document ID and path are required");
        return false;
    }
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO sync_local_documents (local_id, relative_path, server_vault_id) VALUES (?, ?, ?) "
        "ON CONFLICT(local_id) DO NOTHING"));
    query.addBindValue(local_id);
    query.addBindValue(relative_path);
    query.addBindValue(vault_id);
    if (!executeQuery(query)) return false;
    query.prepare(QStringLiteral("SELECT relative_path FROM sync_local_documents WHERE local_id = ?"));
    query.addBindValue(local_id);
    if (!executeQuery(query) || !query.next()) return false;
    if (query.value(0).toString() != relative_path) {
        m_last_error = QStringLiteral("Local document ID already belongs to a different path");
        return false;
    }
    return true;
}

bool ChangeQueue::confirmRemoteDocument(const QString &local_id, const QString &server_id,
                                        const QString &vault_id, qint64 version,
                                        const QString &remote_path, bool remote_deleted,
                                        const QString &expected_endpoint) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        if (server_id.isEmpty() || vault_id.isEmpty()) {
            m_last_error = QStringLiteral("Confirmed server document and vault IDs must not be empty");
            return false;
        }
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral("SELECT server_id, server_vault_id, deleted FROM sync_local_documents WHERE local_id = ?"));
        query.addBindValue(local_id);
        if (!executeQuery(query)) return false;
        if (!query.next()) {
            m_last_error = QStringLiteral("Cannot confirm a missing local document");
            return false;
        }
        if (query.value(2).toBool()) {
            m_last_error = QStringLiteral("Cannot confirm a deleted local document");
            return false;
        }
        const QString previous_id = query.value(0).toString();
        if (!previous_id.isEmpty() && (previous_id != server_id || query.value(1).toString() != vault_id)) {
            m_last_error = QStringLiteral("A confirmed local document cannot be rebound to another remote document or vault");
            return false;
        }
        if (!expected_endpoint.isEmpty()) {
            query.prepare(QStringLiteral("SELECT endpoint, vault_id FROM sync_remote_binding WHERE singleton = 1"));
            if (!executeQuery(query)) return false;
            if (!query.next() || query.value(0).toString() != expected_endpoint || query.value(1).toString() != vault_id) {
                m_last_error = QStringLiteral("Remote binding changed while confirming the document");
                return false;
            }
        }
        query.prepare(QStringLiteral(
            "UPDATE sync_local_documents SET server_id = ?, server_vault_id = ?, "
            "server_version = ?, remote_path = CASE WHEN ? = '' THEN relative_path ELSE ? END, "
            "remote_deleted = ? WHERE local_id = ?"));
        query.addBindValue(server_id);
        query.addBindValue(vault_id);
        query.addBindValue(version);
        query.addBindValue(remote_path.isNull() ? QStringLiteral("") : remote_path);
        query.addBindValue(remote_path.isNull() ? QStringLiteral("") : remote_path);
        query.addBindValue(remote_deleted);
        query.addBindValue(local_id);
        return executeQuery(query) && query.numRowsAffected() == 1;
    }, nullptr);
}

bool ChangeQueue::updateDocumentMetadata(const QString &local_id, const QString &relative_path,
                                         bool deleted, qint64 version) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "UPDATE sync_local_documents SET relative_path = ?, deleted = ?, server_version = ? "
        "WHERE local_id = ?"));
    query.addBindValue(relative_path);
    query.addBindValue(deleted);
    query.addBindValue(version);
    query.addBindValue(local_id);
    return executeQuery(query) && query.numRowsAffected() == 1;
}

bool ChangeQueue::importRemoteDocument(const LocalDocument &document, const QByteArray &snapshot,
                                        const QString &expected_endpoint) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        QSqlQuery query(m_db);
        if (document.local_id.isEmpty() || document.relative_path.isEmpty() || document.server_id.isEmpty()
            || document.server_vault_id.isEmpty() || snapshot.isEmpty() || document.server_version < 1) {
            m_last_error = QStringLiteral("Remote import requires complete metadata and a durable snapshot");
            return false;
        }
        if (!expected_endpoint.isEmpty()) {
            query.prepare(QStringLiteral("SELECT endpoint, vault_id FROM sync_remote_binding WHERE singleton = 1"));
            if (!executeQuery(query)) return false;
            if (!query.next() || query.value(0).toString() != expected_endpoint
                || query.value(1).toString() != document.server_vault_id) {
                m_last_error = QStringLiteral("Remote binding changed while importing the document");
                return false;
            }
        }
        query.prepare(QStringLiteral("INSERT INTO sync_local_documents "
            "(local_id, relative_path, server_id, server_vault_id, remote_path, server_version) VALUES (?, ?, ?, ?, ?, ?)"));
        query.addBindValue(document.local_id);
        query.addBindValue(document.relative_path);
        query.addBindValue(document.server_id);
        query.addBindValue(document.server_vault_id);
        query.addBindValue(document.remote_path);
        query.addBindValue(document.server_version);
        if (!executeQuery(query) || !setDocumentSnapshotLocked(document.local_id, snapshot)
            || !setDocumentCursorLocked(document.local_id, 0)) return false;
        query.prepare(QStringLiteral("INSERT INTO sync_initial_snapshots(document_id) VALUES (?)"));
        query.addBindValue(document.local_id);
        return executeQuery(query);
    }, nullptr);
}

bool ChangeQueue::applyRemoteMetadata(const QString &local_id, const QString &relative_path,
                                      const QString &remote_path, qint64 version, bool deleted) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral("UPDATE sync_local_documents SET relative_path = ?, remote_path = ?, "
                                     "server_version = ?, deleted = ?, remote_deleted = ? WHERE local_id = ?"));
        query.addBindValue(relative_path);
        query.addBindValue(remote_path);
        query.addBindValue(version);
        query.addBindValue(deleted);
        query.addBindValue(deleted);
        query.addBindValue(local_id);
        if (!executeQuery(query) || query.numRowsAffected() != 1) return false;
        if (!deleted) return true;
        // A confirmed tombstone has no further outbound deltas. Its complete snapshot is retained.
        query.prepare(QStringLiteral("DELETE FROM sync_change_queue WHERE document_id = ?"));
        query.addBindValue(local_id);
        return executeQuery(query);
    }, nullptr);
}

bool ChangeQueue::republishDocument(const QString &local_id, const QString &relative_path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral("UPDATE sync_local_documents SET relative_path = ?, server_id = NULL, "
            "remote_path = '', server_version = 0, deleted = 0, remote_deleted = 0, registration_id = ? WHERE local_id = ?"));
        query.addBindValue(relative_path);
        query.addBindValue(QUuid::createUuid().toString(QUuid::WithoutBraces));
        query.addBindValue(local_id);
        if (!executeQuery(query) || query.numRowsAffected() != 1) return false;
        query.prepare(QStringLiteral("DELETE FROM sync_initial_snapshots WHERE document_id = ?"));
        query.addBindValue(local_id);
        if (!executeQuery(query)) return false;
        query.prepare(QStringLiteral("DELETE FROM sync_document_cursors WHERE document_id = ?"));
        query.addBindValue(local_id);
        return executeQuery(query);
    }, nullptr);
}

bool ChangeQueue::stageDocumentMove(const QString &local_id, const QString &source_path,
                                     const QString &destination_path, const QList<RenameLinkUpdate> &link_updates) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral("INSERT INTO sync_metadata_moves(local_id, source_path, destination_path) "
            "SELECT local_id, ?, ? FROM sync_local_documents WHERE local_id = ? AND relative_path = ? "
            "ON CONFLICT(local_id) DO NOTHING"));
        query.addBindValue(source_path);
        query.addBindValue(destination_path);
        query.addBindValue(local_id);
        query.addBindValue(source_path);
        if (!executeQuery(query)) return false;
        query.prepare(QStringLiteral("SELECT source_path, destination_path FROM sync_metadata_moves WHERE local_id = ?"));
        query.addBindValue(local_id);
        if (!executeQuery(query)) return false;
        if (!query.next() || query.value(0).toString() != source_path || query.value(1).toString() != destination_path) {
            m_last_error = QStringLiteral("A different document move is already pending");
            return false;
        }
        for (const auto &update : link_updates) {
            query.prepare(QStringLiteral("INSERT INTO sync_rename_link_updates "
                "(move_id, document_id, relative_path, vault_id, previous_snapshot, delta, snapshot, client_id, file_hash, replacement_bytes) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"));
            query.addBindValue(local_id);
            query.addBindValue(update.document_id);
            query.addBindValue(update.relative_path);
            query.addBindValue(update.vault_id);
            query.addBindValue(update.previous_snapshot.isNull() ? QByteArray("") : update.previous_snapshot);
            query.addBindValue(update.delta);
            query.addBindValue(update.snapshot);
            query.addBindValue(qulonglong(update.client_id));
            query.addBindValue(update.file_hash);
            query.addBindValue(update.replacement_bytes.isNull() ? QByteArray("") : update.replacement_bytes);
            if (!executeQuery(query)) return false;
        }
        return true;
    }, nullptr);
}

bool ChangeQueue::commitExternalMove(const LocalDocument &document, const QString &destination_path,
                                     const QByteArray &previous_snapshot, const QByteArray &delta,
                                     const QByteArray &snapshot, quint64 client_id, const QByteArray &file_hash,
                                     QString *error, const QByteArray &replacement_bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        if (file_hash.size() != 32 || snapshot.isEmpty() || previous_snapshot.isEmpty()) {
            m_last_error = QStringLiteral("External move requires a durable snapshot and SHA-256 baseline");
            return false;
        }
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral("UPDATE sync_local_documents SET relative_path = ? WHERE local_id = ? "
            "AND relative_path = ? AND deleted = 0 AND remote_deleted = 0 "
            "AND EXISTS(SELECT 1 FROM sync_document_snapshots WHERE document_id = ? AND snapshot = ?) "
            "AND (NOT EXISTS(SELECT 1 FROM sync_metadata_moves WHERE local_id = ?) "
            "OR EXISTS(SELECT 1 FROM sync_metadata_moves WHERE local_id = ? AND source_path = ? AND destination_path = ?))"));
        query.addBindValue(destination_path);
        query.addBindValue(document.local_id);
        query.addBindValue(document.relative_path);
        query.addBindValue(document.local_id);
        query.addBindValue(previous_snapshot);
        query.addBindValue(document.local_id);
        query.addBindValue(document.local_id);
        query.addBindValue(document.relative_path);
        query.addBindValue(destination_path);
        if (!executeQuery(query)) return false;
        if (query.numRowsAffected() != 1) {
            m_last_error = QStringLiteral("Document changed while resolving its external move");
            return false;
        }
        // Association owns the moved note's latest text; replay only the other prepared link edits.
        query.prepare(QStringLiteral("DELETE FROM sync_rename_link_updates WHERE move_id = ? AND document_id = ? AND committed = 0"));
        query.addBindValue(document.local_id);
        query.addBindValue(document.local_id);
        if (!executeQuery(query) || !commitRenameLinksLocked(document.local_id)) return false;
        if ((!delta.isEmpty() && !enqueueChangeLocked(document.server_vault_id, document.local_id, delta, client_id, nullptr))
            || !setDocumentSnapshotLocked(document.local_id, snapshot)) return false;
        query.prepare(QStringLiteral("INSERT INTO sync_document_files(document_id, content_hash) VALUES (?, ?) "
            "ON CONFLICT(document_id) DO UPDATE SET content_hash = excluded.content_hash"));
        query.addBindValue(document.local_id);
        query.addBindValue(file_hash);
        if (!executeQuery(query)) return false;
        if (!replacement_bytes.isNull()) {
            query.prepare(QStringLiteral("INSERT INTO sync_rename_link_updates "
                "(move_id, document_id, relative_path, vault_id, previous_snapshot, delta, snapshot, client_id, file_hash, replacement_bytes, committed) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 1)"));
            query.addBindValue(document.local_id);
            query.addBindValue(document.local_id);
            query.addBindValue(destination_path);
            query.addBindValue(document.server_vault_id);
            query.addBindValue(previous_snapshot);
            query.addBindValue(delta);
            query.addBindValue(snapshot);
            query.addBindValue(qulonglong(client_id));
            query.addBindValue(file_hash);
            query.addBindValue(replacement_bytes);
            if (!executeQuery(query)) return false;
        }
        query.prepare(QStringLiteral("DELETE FROM sync_metadata_moves WHERE local_id = ? AND source_path = ? AND destination_path = ?"));
        query.addBindValue(document.local_id);
        query.addBindValue(document.relative_path);
        query.addBindValue(destination_path);
        return executeQuery(query);
    }, error);
}

bool ChangeQueue::commitRenameLinksLocked(const QString &local_id) {
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT document_id, relative_path, vault_id, previous_snapshot, delta, "
        "snapshot, client_id, file_hash FROM sync_rename_link_updates WHERE move_id = ? AND committed = 0"));
    query.addBindValue(local_id);
    if (!executeQuery(query)) return false;
    QList<RenameLinkUpdate> updates;
    while (query.next()) {
        RenameLinkUpdate update;
        update.document_id = query.value(0).toString();
        update.relative_path = query.value(1).toString();
        update.vault_id = query.value(2).toString();
        update.previous_snapshot = query.value(3).toByteArray();
        update.delta = query.value(4).toByteArray();
        update.snapshot = query.value(5).toByteArray();
        update.client_id = query.value(6).toULongLong();
        update.file_hash = query.value(7).toByteArray();
        updates.append(update);
    }
    for (const auto &update : updates) {
        query.prepare(QStringLiteral("SELECT snapshot FROM sync_document_snapshots WHERE document_id = ?"));
        query.addBindValue(update.document_id);
        if (!executeQuery(query)) return false;
        const auto previous = query.next() ? query.value(0).toByteArray() : QByteArray();
        if (previous != update.previous_snapshot) {
            m_last_error = QStringLiteral("A referencing note changed during rename; its edits were left untouched");
            return false;
        }
        query.prepare(QStringLiteral("INSERT INTO sync_local_documents(local_id, relative_path, server_vault_id) "
            "VALUES (?, ?, ?) ON CONFLICT(local_id) DO NOTHING"));
        query.addBindValue(update.document_id);
        query.addBindValue(update.relative_path);
        query.addBindValue(update.vault_id);
        if (!executeQuery(query)) return false;
        query.prepare(QStringLiteral("SELECT relative_path, deleted FROM sync_local_documents WHERE local_id = ?"));
        query.addBindValue(update.document_id);
        if (!executeQuery(query) || !query.next() || query.value(0).toString() != update.relative_path || query.value(1).toBool()) {
            m_last_error = QStringLiteral("A referencing note moved or was deleted during rename");
            return false;
        }
        if (!enqueueChangeLocked(update.vault_id, update.document_id, update.delta, update.client_id, nullptr)
            || !setDocumentSnapshotLocked(update.document_id, update.snapshot)) return false;
        query.prepare(QStringLiteral("INSERT INTO sync_document_files(document_id, content_hash) VALUES (?, ?) "
            "ON CONFLICT(document_id) DO UPDATE SET content_hash = excluded.content_hash"));
        query.addBindValue(update.document_id);
        query.addBindValue(update.file_hash);
        if (!executeQuery(query)) return false;
    }
    query.prepare(QStringLiteral("UPDATE sync_rename_link_updates SET committed = 1 WHERE move_id = ?"));
    query.addBindValue(local_id);
    if (!executeQuery(query)) return false;
    return true;
}

bool ChangeQueue::completeDocumentMove(const QString &local_id, const QString &destination_path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return transactionLocked([&] {
        QSqlQuery query(m_db);
        if (!commitRenameLinksLocked(local_id)) return false;
        query.prepare(QStringLiteral("UPDATE sync_local_documents SET relative_path = ? WHERE local_id = ? "
            "AND EXISTS(SELECT 1 FROM sync_metadata_moves WHERE local_id = ? AND destination_path = ?)"));
        query.addBindValue(destination_path);
        query.addBindValue(local_id);
        query.addBindValue(local_id);
        query.addBindValue(destination_path);
        if (!executeQuery(query) || query.numRowsAffected() != 1) return false;
        query.prepare(QStringLiteral("DELETE FROM sync_metadata_moves WHERE local_id = ?"));
        query.addBindValue(local_id);
        return executeQuery(query);
    }, nullptr);
}

QList<DocumentMove> ChangeQueue::pendingDocumentMoves() {
    std::lock_guard<std::mutex> lock(m_mutex);
    QList<DocumentMove> moves;
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT local_id, source_path, destination_path FROM sync_metadata_moves ORDER BY local_id"));
    if (executeQuery(query)) while (query.next())
        moves.append({query.value(0).toString(), query.value(1).toString(), query.value(2).toString()});
    return moves;
}

QList<RenameLinkUpdate> ChangeQueue::pendingRenameLinkProjections(bool include_staged) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QList<RenameLinkUpdate> updates;
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT move_id, document_id, snapshot, replacement_bytes "
        "FROM sync_rename_link_updates WHERE committed = 1 OR ? ORDER BY move_id, document_id"));
    query.addBindValue(include_staged);
    if (executeQuery(query)) while (query.next()) {
        RenameLinkUpdate update;
        update.move_id = query.value(0).toString();
        update.document_id = query.value(1).toString();
        update.snapshot = query.value(2).toByteArray();
        update.replacement_bytes = query.value(3).toByteArray();
        updates.append(update);
    }
    return updates;
}

bool ChangeQueue::completeRenameLinkProjection(const QString &move_id, const QString &document_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("DELETE FROM sync_rename_link_updates WHERE move_id = ? AND document_id = ? AND committed = 1"));
    query.addBindValue(move_id);
    query.addBindValue(document_id);
    return executeQuery(query);
}

bool ChangeQueue::hasPendingChanges(const QString &local_id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT 1 FROM sync_change_queue WHERE document_id=? "
                                 "AND status IN ('pending','in_flight','failed') LIMIT 1"));
    query.addBindValue(local_id);
    return executeQuery(query) && query.next();
}

int ChangeQueue::pendingCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_db.isOpen()) {
        return 0;
    }

    QSqlQuery q(m_db);
    if (q.exec(QStringLiteral("SELECT COUNT(*) FROM sync_change_queue WHERE status = 'pending' OR status = 'in_flight';")) && q.next()) {
        return q.value(0).toInt();
    }
    return 0;
}

int ChangeQueue::totalCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_db.isOpen()) {
        return 0;
    }

    QSqlQuery q(m_db);
    if (q.exec(QStringLiteral("SELECT COUNT(*) FROM sync_change_queue;")) && q.next()) {
        return q.value(0).toInt();
    }
    return 0;
}

void ChangeQueue::clear() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_db.isOpen()) {
        return;
    }
    QSqlQuery q(m_db);
    q.exec(QStringLiteral("DELETE FROM sync_change_queue;"));
    q.exec(QStringLiteral("DELETE FROM sync_document_cursors;"));
    q.exec(QStringLiteral("DELETE FROM sync_document_mapping;"));
    q.exec(QStringLiteral("DELETE FROM sync_local_documents;"));
    q.exec(QStringLiteral("DELETE FROM sync_document_snapshots;"));
    q.exec(QStringLiteral("DELETE FROM sync_document_files;"));
    q.exec(QStringLiteral("DELETE FROM sync_initial_snapshots;"));
    q.exec(QStringLiteral("DELETE FROM sync_remote_binding;"));
    q.exec(QStringLiteral("DELETE FROM sync_server_generation;"));
    q.exec(QStringLiteral("DELETE FROM sync_replica_recovery;"));
    q.exec(QStringLiteral("DELETE FROM sync_metadata_moves;"));
    q.exec(QStringLiteral("DELETE FROM sync_rename_link_updates;"));
}

} // namespace lotus_sync
