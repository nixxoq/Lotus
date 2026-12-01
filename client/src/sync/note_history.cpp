#include "sync/note_history.hpp"

#include "core/byte_preservation.hpp"
#include "core/vault.hpp"
#include "sync/change_queue.hpp"
#include "sync/checkpoint_recovery.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

namespace lotus_sync {
namespace {

QString sha256(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

RevisionInfo revisionInfo(const QSqlQuery &q) {
    RevisionInfo info;
    info.id = q.value(0).toString();
    info.document_id = q.value(1).toString();
    info.author = q.value(2).toString();
    info.created_at = q.value(3).toLongLong();
    parseRevisionKind(q.value(4).toString(), &info.kind);
    info.total_size = q.value(5).toULongLong();
    info.sha256 = q.value(6).toString();
    info.pending = q.value(7).toString() == QStringLiteral("pending");
    info.sequence = q.value(8).toLongLong();
    return info;
}

} // namespace

QString revisionKindName(RevisionKind kind) {
    switch (kind) {
    case RevisionKind::Save: return QStringLiteral("save");
    case RevisionKind::Autosave: return QStringLiteral("autosave");
    case RevisionKind::Restore: return QStringLiteral("restore");
    }
    return {};
}

bool parseRevisionKind(const QString &name, RevisionKind *kind) {
    if (name == QStringLiteral("save")) *kind = RevisionKind::Save;
    else if (name == QStringLiteral("autosave")) *kind = RevisionKind::Autosave;
    else if (name == QStringLiteral("restore")) *kind = RevisionKind::Restore;
    else return false;
    return true;
}

bool ChangeQueue::createRevisionSchema() {
    QSqlQuery query(m_db);
    for (const auto &sql : {
            QStringLiteral("CREATE TABLE IF NOT EXISTS sync_note_revisions("
                "revision_id TEXT PRIMARY KEY, document_id TEXT NOT NULL, "
                "author TEXT NOT NULL DEFAULT '', created_at INTEGER NOT NULL, "
                "kind TEXT NOT NULL CHECK(kind IN ('save','autosave','restore')), "
                "body BLOB NOT NULL, sha256 TEXT NOT NULL, "
                "state TEXT NOT NULL CHECK(state IN ('writing','pending','published')), "
                "server_document_id TEXT NOT NULL DEFAULT '', server_sequence INTEGER NOT NULL DEFAULT 0)"),
            QStringLiteral("CREATE INDEX IF NOT EXISTS idx_note_revisions_document "
                "ON sync_note_revisions(document_id,created_at)"),
            QStringLiteral("CREATE INDEX IF NOT EXISTS idx_note_revisions_pending "
                "ON sync_note_revisions(state,created_at)"),
            QStringLiteral("CREATE UNIQUE INDEX IF NOT EXISTS idx_note_revisions_writing "
                "ON sync_note_revisions(document_id) WHERE state='writing'")}) {
        query.prepare(sql);
        if (!executeQuery(query)) return false;
    }
    return true;
}

bool ChangeQueue::beginRevision(const QString &local_id, RevisionKind kind, const QByteArray &bytes,
                                QString *revision_id, bool deduplicate_latest) {
    std::lock_guard<std::mutex> guard(m_mutex);
    if (revision_id) revision_id->clear();
    if (!m_db.isOpen() || bytes.size() > maximumRevisionSize || !core::BytePreservation::isValidUtf8(bytes)) {
        m_last_error = QStringLiteral("History requires a valid UTF-8 note of up to 256 MiB");
        return false;
    }
    const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto digest = sha256(bytes);
    bool inserted = false;
    const auto success = transactionLocked([&] {
        QSqlQuery query(m_db);
        if (deduplicate_latest) {
            query.prepare(QStringLiteral("SELECT sha256 FROM sync_note_revisions WHERE document_id=? "
                                         "AND state<>'writing' ORDER BY rowid DESC LIMIT 1"));
            query.addBindValue(local_id);
            if (!executeQuery(query)) return false;
            if (query.next() && query.value(0).toString() == digest) return true;
            if (query.lastError().isValid()) {
                m_last_error = query.lastError().text();
                return false;
            }
            query.finish();
        }
        query.prepare(QStringLiteral("INSERT INTO sync_note_revisions"
            "(revision_id,document_id,created_at,kind,body,sha256,state,server_document_id) "
            "SELECT ?,local_id,?,?,?,?,'writing',coalesce(server_id,'') "
            "FROM sync_local_documents WHERE local_id=? AND deleted=0"));
        query.addBindValue(id);
        query.addBindValue(QDateTime::currentMSecsSinceEpoch());
        query.addBindValue(revisionKindName(kind));
        query.addBindValue(bytes.isNull() ? QByteArray("") : bytes);
        query.addBindValue(digest);
        query.addBindValue(local_id);
        if (!executeQuery(query)) return false;
        inserted = query.numRowsAffected() == 1;
        if (!inserted) m_last_error = QStringLiteral("Cannot record history for a missing or deleted note");
        return inserted;
    }, nullptr);
    if (success && inserted && revision_id) *revision_id = id;
    return success;
}

bool ChangeQueue::finishRevision(const QString &id) {
    if (id.isEmpty()) return true;
    std::lock_guard<std::mutex> guard(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE sync_note_revisions SET state=CASE WHEN state='writing' THEN 'pending' "
                                 "ELSE state END WHERE revision_id=?"));
    query.addBindValue(id);
    if (!executeQuery(query)) return false;
    if (query.numRowsAffected() == 1) return true;
    m_last_error = QStringLiteral("Revision intent no longer exists");
    return false;
}

QList<RevisionInfo> ChangeQueue::listRevisions(const QString &local_id) {
    std::lock_guard<std::mutex> guard(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT revision_id,document_id,author,created_at,kind,length(body),"
        "sha256,state,server_sequence FROM sync_note_revisions WHERE document_id=? AND state<>'writing' "
        "ORDER BY created_at DESC,rowid DESC"));
    query.addBindValue(local_id);
    QList<RevisionInfo> result;
    if (!executeQuery(query)) return result;
    while (query.next()) result.append(revisionInfo(query));
    if (query.lastError().isValid()) {
        m_last_error = query.lastError().text();
        result.clear();
    }
    return result;
}

std::optional<QByteArray> ChangeQueue::revisionBody(const QString &local_id, const QString &id) {
    std::lock_guard<std::mutex> guard(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT body,sha256 FROM sync_note_revisions "
                                 "WHERE document_id=? AND revision_id=? AND state<>'writing'"));
    query.addBindValue(local_id);
    query.addBindValue(id);
    if (!executeQuery(query) || !query.next()) return std::nullopt;
    const auto body = query.value(0).toByteArray();
    if (sha256(body) != query.value(1).toString()) {
        m_last_error = QStringLiteral("Local revision contents failed the checksum");
        return std::nullopt;
    }
    return body;
}

std::optional<QByteArray> ChangeQueue::pendingRevisionChunk(const QString &id, quint64 offset) {
    if (offset >= quint64(maximumRevisionSize)) return std::nullopt;
    std::lock_guard<std::mutex> guard(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT substr(body,?,?) FROM sync_note_revisions "
                                 "WHERE revision_id=? AND state='pending'"));
    query.addBindValue(qint64(offset + 1));
    query.addBindValue(revisionChunkSize);
    query.addBindValue(id);
    if (!executeQuery(query) || !query.next()) return std::nullopt;
    return query.value(0).toByteArray();
}

QList<RevisionInfo> ChangeQueue::pendingRevisions(const QString &vault_id, int limit) {
    std::lock_guard<std::mutex> guard(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "SELECT r.revision_id,r.document_id,r.author,r.created_at,r.kind,length(r.body),r.sha256,r.state,r.server_sequence "
        "FROM sync_note_revisions r JOIN sync_local_documents d ON d.local_id=r.document_id "
        "JOIN sync_remote_binding b ON b.vault_id=d.server_vault_id WHERE r.state='pending' "
        "AND d.server_vault_id=? AND d.deleted=0 AND coalesce(d.server_id,'')<>'' "
        "AND (r.server_document_id='' OR r.server_document_id=d.server_id) ORDER BY r.rowid LIMIT ?"));
    query.addBindValue(vault_id);
    query.addBindValue(qBound(1, limit, 100));
    QList<RevisionInfo> result;
    if (!executeQuery(query)) return result;
    while (query.next()) result.append(revisionInfo(query));
    if (query.lastError().isValid()) {
        m_last_error = query.lastError().text();
        result.clear();
    }
    return result;
}

QString ChangeQueue::bindRevisionDocument(const QString &id, const QString &vault_id) {
    std::lock_guard<std::mutex> guard(m_mutex);
    QString server_id;
    const auto success = transactionLocked([&] {
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral("SELECT d.server_id,r.server_document_id FROM sync_note_revisions r "
            "JOIN sync_local_documents d ON d.local_id=r.document_id "
            "JOIN sync_remote_binding b ON b.vault_id=d.server_vault_id "
            "WHERE r.revision_id=? AND r.state='pending' AND d.server_vault_id=? AND d.deleted=0"));
        query.addBindValue(id);
        query.addBindValue(vault_id);
        if (!executeQuery(query)) return false;
        if (!query.next()) return true;
        server_id = query.value(0).toString();
        const auto previous = query.value(1).toString();
        if (server_id.isEmpty() || previous == server_id) return true;
        if (!previous.isEmpty()) { server_id.clear(); return true; }
        query.finish();
        query.prepare(QStringLiteral("UPDATE sync_note_revisions SET server_document_id=? WHERE revision_id=? "
                                     "AND state='pending' AND server_document_id=''"));
        query.addBindValue(server_id);
        query.addBindValue(id);
        return executeQuery(query) && query.numRowsAffected() == 1;
    }, nullptr);
    return success ? server_id : QString();
}

bool ChangeQueue::acknowledgeRevision(const QString &id, const QString &author, qint64 sequence) {
    std::lock_guard<std::mutex> guard(m_mutex);
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE sync_note_revisions SET author=?,server_sequence=?,state='published' "
                                 "WHERE revision_id=? AND state='pending' AND server_document_id<>''"));
    query.addBindValue(author);
    query.addBindValue(sequence);
    query.addBindValue(id);
    if (!executeQuery(query)) return false;
    if (query.numRowsAffected() == 1) return true;
    m_last_error = QStringLiteral("Pending revision no longer exists");
    return false;
}

bool ChangeQueue::recoverRevisionIntentsLocked(const core::Vault &vault, const QString &local_id) {
    // Resolve by stable ID, since the path may have changed before this recovery.
    QSqlQuery intents(m_db);
    intents.prepare(QStringLiteral("SELECT r.revision_id,d.relative_path,r.sha256,length(r.body) "
        "FROM sync_note_revisions r LEFT JOIN sync_local_documents d ON d.local_id=r.document_id AND d.deleted=0 "
        "WHERE r.state='writing' AND (?='' OR r.document_id=?)"));
    intents.addBindValue(local_id.isNull() ? QStringLiteral("") : local_id);
    intents.addBindValue(local_id.isNull() ? QStringLiteral("") : local_id);
    if (!executeQuery(intents)) return false;

    QList<QPair<QString, bool>> completed;
    while (intents.next()) {
        if (completed.isEmpty()) {
            const auto native = recoverPendingFileWrites(vault);
            if (!native.success) {
                m_last_error = native.error;
                return false;
            }
        }
        const auto path = intents.value(1).toString();
        bool exists = false;
        QByteArray bytes;
        if (!path.isEmpty() && (!vault.fileExists(path, &exists, &m_last_error) ||
            (exists && !vault.readFile(path, &bytes, &m_last_error, maximumRevisionSize)))) return false;
        const auto published = exists && bytes.size() == intents.value(3).toLongLong()
            && sha256(bytes) == intents.value(2).toString();
        completed.append({intents.value(0).toString(), published});
    }
    if (intents.lastError().isValid()) {
        m_last_error = intents.lastError().text();
        return false;
    }
    intents.finish();
    return transactionLocked([&] {
        QSqlQuery query(m_db);
        for (const auto &[id, published] : completed) {
            query.prepare(published
                ? QStringLiteral("UPDATE sync_note_revisions SET state='pending' WHERE revision_id=? AND state='writing'")
                : QStringLiteral("DELETE FROM sync_note_revisions WHERE revision_id=? AND state='writing'"));
            query.addBindValue(id);
            if (!executeQuery(query)) return false;
        }
        return true;
    }, nullptr);
}

bool recoverRevisionIntent(ChangeQueue &queue, const core::Vault &vault,
                           const QString &local_id, QString *error) {
    std::lock_guard<std::mutex> guard(queue.m_mutex);
    const auto success = queue.recoverRevisionIntentsLocked(vault, local_id);
    if (error) *error = success ? QString() : queue.m_last_error;
    return success;
}

bool recoverRevisionIntents(ChangeQueue &queue, const core::Vault &vault, QString *error) {
    return recoverRevisionIntent(queue, vault, {}, error);
}

} // namespace lotus_sync
