#include "sync/sync_session.hpp"
#include "core/byte_preservation.hpp"
#include "core/atomic_file.hpp"
#include "index/markdown_parser.hpp"

#include <QDir>
#include <QFileInfo>

#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUuid>
#include <algorithm>

namespace lotus_sync {

SyncSession::SyncSession(ChangeQueue &queue, std::shared_ptr<HttpSyncTransport> transport,
                         const QString &root, QString vault_id, bool read_only)
    : m_queue(queue), m_transport(std::move(transport)), m_vault(root),
      m_vault_id(std::move(vault_id)), m_read_only(read_only) {}

namespace {
QByteArray encoded(const std::vector<uint8_t> &state) {
    return {reinterpret_cast<const char *>(state.data()), qsizetype(state.size())};
}
QByteArray digest(const QByteArray &data) { return QCryptographicHash::hash(data, QCryptographicHash::Sha256); }

bool saveRecoveryCopy(const core::Vault &vault, const QString &relative, const QByteArray &contents,
                      QString *path, QString *error) {
    const auto recovery = QDir(vault.rootPath()).filePath(QStringLiteral(".lotus/recovery"));
    *path = QDir(recovery).filePath(relative);
    const auto written = core::AtomicFile::writeAtomicPreserving(*path, contents, recovery, {}, false);
    if (written.success) return true;
    QByteArray existing;
    if (core::AtomicFile::readMetadata(*path, &existing) && existing == contents) return true;
    *error = written.error_message;
    return false;
}

QString conflictPath(const LocalDocument &record) {
    const QFileInfo info(record.relative_path);
    const auto suffix = QStringLiteral(" (conflict %1)").arg(record.local_id);
    if (info.completeBaseName().endsWith(suffix)) return record.relative_path;
    const auto name = info.completeBaseName() + suffix + QStringLiteral(".md");
    return info.path() == QStringLiteral(".") ? name : info.path() + '/' + name;
}

struct LocalFileInventory {
    QStringList files;
    QList<LocalDocument> records;
    QSet<QString> known;
    QSet<QString> missing;
    QMap<QString, QByteArray> hashes;
    QMap<QByteArray, int> baseline_sources;
    QStringList untracked;
};

QByteArray rewriteLinkBytes(const QByteArray &bytes, const core::FileEncodingInfo &encoding,
                           const QList<indexer::MarkdownLinkEdit> &edits) {
    auto text = QString::fromUtf8(bytes.mid(encoding.has_utf8_bom ? 3 : 0));
    QList<qsizetype> offsets{0};
    for (qsizetype i = 0; i < text.size();) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') i += 2;
        else ++i;
        offsets.append(i);
    }
    // Link positions use the editor's normalized UTF-16 text; only target bytes change on disk.
    for (auto it = edits.crbegin(); it != edits.crend(); ++it) {
        const auto begin = offsets[it->position], end = offsets[it->position + it->length];
        text.replace(begin, end - begin, it->replacement);
    }
    return (encoding.has_utf8_bom ? QByteArray("\xef\xbb\xbf") : QByteArray()) + text.toUtf8();
}

bool planRenameLinks(ChangeQueue &queue, const core::Vault &vault, const LocalDocument &renamed,
                     const QString &destination, const QSet<QString> &owned_paths,
                     QList<RenameLinkUpdate> *updates, QString *error) {
    const auto fail = [&](const QString &message) { if (error) *error = message; return false; };
    try {
        const auto notes = vault.scanMarkdownFiles();
        const auto paths = notes + vault.scanAttachmentFiles();
        for (const auto &path : notes) {
            QByteArray bytes;
            if (!vault.readFile(path, &bytes, error)) return false;
            const auto encoding = core::BytePreservation::analyze(bytes);
            if (!encoding.is_valid_utf8) continue;
            auto id = queue.getLocalDocumentId(path);
            if (!queue.lastError().isEmpty()) return fail(queue.lastError());
            const auto previous = id.isEmpty() ? QByteArray() : queue.getDocumentSnapshot(id);
            if (!queue.lastError().isEmpty()) return fail(queue.lastError());
            auto candidate = SynchronizedDocument::create();
            if (!previous.isEmpty()) candidate.applyUpdate({previous.begin(), previous.end()});
            const auto vector = candidate.stateVector();
            const auto file_text = core::BytePreservation::decode(bytes, encoding);
            const auto baseline = id.isEmpty() ? QByteArray() : queue.getDocumentFileHash(id);
            if (!queue.lastError().isEmpty()) return fail(queue.lastError());
            if (previous.isEmpty() || (digest(bytes) != baseline && !owned_paths.contains(vault.absolutePath(path))))
                (void)candidate.replaceText(file_text.toStdString());
            const auto text = QString::fromStdString(candidate.getText());
            const auto edits = indexer::MarkdownParser::renameLinkEdits(text, path, renamed.relative_path, destination, paths);
            if (edits.isEmpty()) continue;
            for (auto it = edits.crbegin(); it != edits.crend(); ++it)
                (void)candidate.editText(uint32_t(it->position), uint32_t(it->length), it->replacement.toStdString());
            const auto after = QString::fromStdString(candidate.getText());
            RenameLinkUpdate update;
            update.document_id = id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : id;
            update.relative_path = path;
            update.vault_id = renamed.server_vault_id;
            update.previous_snapshot = previous;
            update.delta = encoded(candidate.encodeUpdate(vector));
            update.snapshot = encoded(candidate.encodeUpdate());
            update.client_id = candidate.clientId();
            update.file_hash = digest(bytes);
            update.replacement_bytes = text == file_text ? rewriteLinkBytes(bytes, encoding, edits)
                : core::BytePreservation::serializeEdited(after, encoding);
            updates->append(update);
        }
        return true;
    } catch (const std::exception &exception) { return fail(QString::fromUtf8(exception.what())); }
}

bool projectRenameLinks(ChangeQueue &queue, const core::Vault &vault, QString *error) {
    const auto fail = [&](const QString &message) { if (error) *error = message; return false; };
    const auto updates = queue.pendingRenameLinkProjections();
    if (!queue.lastError().isEmpty()) return fail(queue.lastError());
    for (const auto &update : updates) {
        const auto document = queue.document(update.document_id);
        if (!queue.lastError().isEmpty()) return fail(queue.lastError());
        if (!document || document->deleted) return fail(QStringLiteral("A pending rename link projection lost its document"));
        QString path;
        if (!vault.resolvePath(document->relative_path, &path, error)) return false;
        auto replacement = update.replacement_bytes;
        const auto snapshot = queue.getDocumentSnapshot(document->local_id);
        if (!queue.lastError().isEmpty()) return fail(queue.lastError());
        if (snapshot != update.snapshot) {
            QByteArray current;
            if (!vault.readFile(document->relative_path, &current, error)) return false;
            const auto encoding = core::BytePreservation::analyze(current);
            if (!encoding.is_valid_utf8) return fail(QStringLiteral("Invalid UTF-8 file blocks rename projection"));
            try {
                auto state = SynchronizedDocument::create();
                state.applyUpdate({snapshot.begin(), snapshot.end()});
                replacement = core::BytePreservation::serializeEdited(QString::fromStdString(state.getText()), encoding);
            } catch (const std::exception &exception) { return fail(QString::fromUtf8(exception.what())); }
        }
        const auto baseline = queue.getDocumentFileHash(document->local_id);
        if (!queue.lastError().isEmpty()) return fail(queue.lastError());
        const auto saved = core::AtomicFile::writeAtomicPreserving(path, replacement,
            QDir(vault.rootPath()).filePath(QStringLiteral(".lotus/recovery")), baseline);
        if (!saved.success) return fail(saved.error_message);
        if (!queue.setDocumentFileHash(document->local_id, digest(replacement))
            || !queue.completeRenameLinkProjection(update.move_id, update.document_id)) return fail(queue.lastError());
    }
    return true;
}

bool inspectLocalFiles(ChangeQueue &queue, const core::Vault &vault, const QSet<QString> &owned_paths,
                       LocalFileInventory *inventory, QString *error) {
    if (error) error->clear();
    const auto fail = [&](const QString &message) { if (error) *error = message; return false; };
    if (!vault.isOpen()) return fail(QStringLiteral("Vault is not open"));
    try {
        inventory->files = vault.scanMarkdownFiles();
        inventory->records = queue.documents();
        if (!queue.lastError().isEmpty()) return fail(queue.lastError());
        const QSet<QString> files(inventory->files.begin(), inventory->files.end());
        for (const auto &record : inventory->records) {
            const auto normalized = core::Vault::normalizePath(record.relative_path);
            inventory->known.insert(normalized);
            if (record.deleted) continue;
            const auto hash = queue.getDocumentFileHash(record.local_id);
            if (!queue.lastError().isEmpty()) return fail(queue.lastError());
            inventory->hashes.insert(record.local_id, hash);
            if (!hash.isEmpty()) ++inventory->baseline_sources[hash];
            QString absolute, failure;
            if (!vault.resolvePath(record.relative_path, &absolute, &failure)) return fail(failure);
            if (files.contains(normalized) || owned_paths.contains(absolute)) continue;
            bool exists = false;
            if (!vault.fileExists(record.relative_path, &exists, &failure)) return fail(failure);
            if (exists) return fail(QStringLiteral("Incomplete filesystem scan; existing document was omitted: %1").arg(record.relative_path));
            if (!hash.isEmpty()) inventory->missing.insert(record.local_id);
        }
        for (const auto &file : inventory->files)
            if (!inventory->known.contains(file)) inventory->untracked.append(file);
        return true;
    } catch (const std::exception &exception) {
        return fail(QString::fromUtf8(exception.what()));
    }
}

bool resolutionDocument(ChangeQueue &queue, const core::Vault &vault, const QString &id,
                        LocalDocument *document, QString *error) {
    if (error) error->clear();
    const auto fail = [&](const QString &message) { if (error) *error = message; return false; };
    if (!vault.isOpen()) return fail(QStringLiteral("Vault is not open"));
    const auto record = queue.document(id);
    if (!queue.lastError().isEmpty()) return fail(queue.lastError());
    if (!record || record->deleted || record->remote_deleted)
        return fail(QStringLiteral("Cannot resolve a missing or deleted document record"));
    QString path;
    if (!vault.resolvePath(record->relative_path, &path, error)) return false;
    *document = *record;
    return true;
}

bool resolutionDestination(ChangeQueue &queue, const core::Vault &vault, const QString &path,
                           QString *normalized, QString *absolute, QString *error) {
    if (!vault.resolvePath(path, absolute, error)) return false;
    *normalized = core::Vault::normalizePath(path);
    if (!normalized->endsWith(QStringLiteral(".md"), Qt::CaseInsensitive)
        && !normalized->endsWith(QStringLiteral(".markdown"), Qt::CaseInsensitive)) {
        if (error) *error = QStringLiteral("A document destination must be a Markdown file");
        return false;
    }
    const auto documents = queue.documents();
    if (!queue.lastError().isEmpty()) {
        if (error) *error = queue.lastError();
        return false;
    }
    for (const auto &document : documents) {
        if (core::Vault::normalizePath(document.relative_path) != *normalized) continue;
        if (error) *error = QStringLiteral("Destination belongs to another tracked document");
        return false;
    }
    return true;
}
}

bool SyncSession::externalMoveCandidates(ChangeQueue &queue, const core::Vault &vault,
                                         QSet<QString> *missing_ids, QStringList *untracked, QString *error) {
    missing_ids->clear();
    untracked->clear();
    LocalFileInventory inventory;
    if (!inspectLocalFiles(queue, vault, {}, &inventory, error)) return false;
    if (!inventory.untracked.isEmpty() && !inventory.missing.isEmpty()) {
        *missing_ids = inventory.missing;
        *untracked = inventory.untracked;
    }
    return true;
}

bool SyncSession::renameLocalDocument(ChangeQueue &queue, const core::Vault &vault,
                                      const QString &local_id, const QString &destination, QString *error,
                                      const QSet<QString> &owned_paths, QStringList *rewritten_ids) {
    const auto pending_links = queue.pendingRenameLinkProjections(true);
    if (!queue.lastError().isEmpty()) { if (error) *error = queue.lastError(); return false; }
    if (rewritten_ids) for (const auto &update : pending_links) rewritten_ids->append(update.document_id);
    LocalDocument record;
    if (!resolutionDocument(queue, vault, local_id, &record, error)) return false;
    if (!recoverLocalMetadata(queue, vault, error)) return false;
    // Recovery can have finished an earlier attempt; fetch the resulting path before preflight.
    if (!resolutionDocument(queue, vault, local_id, &record, error)) return false;
    QString target;
    if (!vault.resolvePath(destination, &target, error)) return false;
    const auto normalized = core::Vault::normalizePath(destination);
    if (normalized == record.relative_path) return true;
    QString selected;
    if (!resolutionDestination(queue, vault, destination, &selected, &target, error)) return false;
    bool occupied = false;
    if (!vault.fileExists(selected, &occupied, error)) return false;
    if (occupied) { if (error) *error = QStringLiteral("Rename destination is occupied; both files are preserved"); return false; }
    QByteArray current;
    if (!vault.readFile(record.relative_path, &current, error)) return false;
    const auto baseline = queue.getDocumentFileHash(local_id);
    if (!queue.lastError().isEmpty() || baseline.isEmpty() || digest(current) != baseline) {
        if (error) *error = queue.lastError().isEmpty()
            ? QStringLiteral("Save or prepare the document's external edits before renaming") : queue.lastError();
        return false;
    }
    QList<RenameLinkUpdate> updates;
    auto owned = owned_paths;
    owned.insert(vault.absolutePath(record.relative_path));
    if (!planRenameLinks(queue, vault, record, selected, owned, &updates, error)) return false;
    if (!queue.stageDocumentMove(local_id, record.relative_path, selected, updates)) {
        if (error) *error = queue.lastError();
        return false;
    }
    if (rewritten_ids) for (const auto &update : updates) rewritten_ids->append(update.document_id);
    return recoverLocalMetadata(queue, vault, error);
}

bool SyncSession::associateExternalMove(ChangeQueue &queue, const core::Vault &vault,
                                        const QString &local_id, const QString &destination, QString *error) {
    LocalDocument record;
    if (!resolutionDocument(queue, vault, local_id, &record, error)) return false;
    const auto recovered = core::AtomicFile::recoverPendingWrites(vault.rootPath(),
        QDir(vault.rootPath()).filePath(QStringLiteral(".lotus/recovery")));
    if (!recovered.success) { if (error) *error = recovered.error_message; return false; }
    QString selected, path;
    if (!resolutionDestination(queue, vault, destination, &selected, &path, error)) return false;
    bool source_exists = false;
    if (!vault.fileExists(record.relative_path, &source_exists, error)) return false;
    if (source_exists) { if (error) *error = QStringLiteral("Original document still exists; use Rename or Keep Both"); return false; }
    QByteArray current;
    if (!vault.readFile(selected, &current, error)) return false;
    const auto encoding = core::BytePreservation::analyze(current);
    if (!encoding.is_valid_utf8) { if (error) *error = QStringLiteral("Cannot associate an invalid UTF-8 file"); return false; }
    const auto previous = queue.getDocumentSnapshot(local_id);
    if (!queue.lastError().isEmpty() || previous.isEmpty()) {
        if (error) *error = queue.lastError().isEmpty() ? QStringLiteral("Document has no durable snapshot") : queue.lastError();
        return false;
    }
    try {
        auto source = SynchronizedDocument::create();
        source.applyUpdate({previous.begin(), previous.end()});
        const auto vector = source.stateVector();
        (void)source.replaceText(core::BytePreservation::decode(current, encoding).toStdString());
        QByteArray replacement_bytes;
        const auto pending_links = queue.pendingRenameLinkProjections(true);
        if (!queue.lastError().isEmpty()) { if (error) *error = queue.lastError(); return false; }
        const bool pending_rename = std::any_of(pending_links.begin(), pending_links.end(), [&](const auto &update) {
            return update.move_id == local_id;
        });
        if (pending_rename) {
            auto paths = vault.scanMarkdownFiles();
            paths.removeAll(selected);
            paths.append(record.relative_path);
            const auto edits = indexer::MarkdownParser::renameLinkEdits(QString::fromStdString(source.getText()),
                record.relative_path, record.relative_path, selected, paths);
            for (auto it = edits.crbegin(); it != edits.crend(); ++it)
                (void)source.editText(uint32_t(it->position), uint32_t(it->length), it->replacement.toStdString());
            if (!edits.isEmpty()) replacement_bytes = rewriteLinkBytes(current, encoding, edits);
        }
        QByteArray rechecked;
        if (!vault.fileExists(record.relative_path, &source_exists, error)
            || !vault.readFile(selected, &rechecked, error)) return false;
        if (source_exists || rechecked != current) {
            if (error) *error = QStringLiteral("Files changed while resolving the external move; retry with the current versions");
            return false;
        }
        if (!queue.commitExternalMove(record, selected, previous, encoded(source.encodeUpdate(vector)), encoded(source.encodeUpdate()),
                                      source.clientId(), digest(current), error, replacement_bytes)) return false;
        return projectRenameLinks(queue, vault, error);
    } catch (const std::exception &exception) {
        if (error) *error = QString::fromUtf8(exception.what());
        return false;
    }
}

bool SyncSession::confirmLocalDeletion(ChangeQueue &queue, const core::Vault &vault,
                                       const QString &local_id, QString *error) {
    LocalDocument record;
    if (!resolutionDocument(queue, vault, local_id, &record, error)) return false;
    const auto moves = queue.pendingDocumentMoves();
    if (!queue.lastError().isEmpty()) { if (error) *error = queue.lastError(); return false; }
    for (const auto &move : moves) {
        if (move.local_id != local_id) continue;
        if (error) *error = QStringLiteral("Resolve the pending rename before confirming deletion");
        return false;
    }
    bool exists = false;
    if (!vault.fileExists(record.relative_path, &exists, error)) return false;
    if (exists) { if (error) *error = QStringLiteral("Original document still exists; deletion was not confirmed"); return false; }
    if (queue.updateDocumentMetadata(local_id, record.relative_path, true, record.server_version)) return true;
    if (error) *error = queue.lastError();
    return false;
}

bool SyncSession::restoreMissingDocument(ChangeQueue &queue, const core::Vault &vault,
                                         const QString &local_id, QString *error) {
    LocalDocument record;
    if (!resolutionDocument(queue, vault, local_id, &record, error)) return false;
    if (!recoverLocalMetadata(queue, vault, error)) return false;
    if (!resolutionDocument(queue, vault, local_id, &record, error)) return false;
    bool exists = false;
    if (!vault.fileExists(record.relative_path, &exists, error)) return false;
    const auto snapshot = queue.getDocumentSnapshot(local_id);
    if (!queue.lastError().isEmpty() || snapshot.isEmpty()) {
        if (error) *error = queue.lastError().isEmpty() ? QStringLiteral("Document has no durable snapshot") : queue.lastError();
        return false;
    }
    try {
        auto source = SynchronizedDocument::create();
        source.applyUpdate({snapshot.begin(), snapshot.end()});
        const auto replacement = QByteArray::fromStdString(source.getText());
        QString path;
        if (!vault.resolvePath(record.relative_path, &path, error)) return false;
        if (exists) {
            QByteArray current;
            if (!vault.readFile(record.relative_path, &current, error)) return false;
            if (current != replacement) {
                if (error) *error = QStringLiteral("Original path is occupied; it was left unchanged");
                return false;
            }
            if (queue.setDocumentFileHash(local_id, digest(current))) return true;
            if (error) *error = queue.lastError();
            return false;
        }
        const auto restored = core::AtomicFile::writeAtomicPreserving(path, replacement,
            QDir(vault.rootPath()).filePath(QStringLiteral(".lotus/recovery")), {}, false);
        if (!restored.success) { if (error) *error = restored.error_message; return false; }
        if (queue.setDocumentFileHash(local_id, digest(replacement))) return true;
        if (error) *error = queue.lastError();
        return false;
    } catch (const std::exception &exception) {
        if (error) *error = QString::fromUtf8(exception.what());
        return false;
    }
}

bool SyncSession::recoverLocalMetadata(ChangeQueue &queue, const core::Vault &vault, QString *error,
                                       QSet<QString> *blocked_external_moves) {
    if (error) error->clear();
    if (blocked_external_moves) blocked_external_moves->clear();
    const auto fail = [&](const QString &message) { if (error) *error = message; return false; };
    const auto recovered = core::AtomicFile::recoverPendingWrites(vault.rootPath(),
        QDir(vault.rootPath()).filePath(QStringLiteral(".lotus/recovery")));
    if (!recovered.success) return fail(recovered.error_message);
    const auto moves = queue.pendingDocumentMoves();
    if (!queue.lastError().isEmpty()) return fail(queue.lastError());
    for (const auto &move : moves) {
        QString source, destination, failure;
        if (!vault.resolvePath(move.source_path, &source, &failure)
            || !vault.resolvePath(move.destination_path, &destination, &failure)) return fail(failure);
        bool source_exists = false, destination_exists = false;
        if (!vault.fileExists(move.source_path, &source_exists, &failure)
            || !vault.fileExists(move.destination_path, &destination_exists, &failure)) return fail(failure);
        if (source_exists) {
            if (destination_exists) return fail(QStringLiteral("Pending move destination is occupied; both files are preserved: %1").arg(move.destination_path));
            const auto result = core::AtomicFile::movePreserving(source, destination, vault.rootPath(),
                QDir(vault.rootPath()).filePath(QStringLiteral(".lotus/recovery")));
            if (!result.success) return fail(result.error_message);
        } else if (destination_exists) {
            QByteArray bytes;
            if (!vault.readFile(move.destination_path, &bytes, &failure)) return fail(failure);
            const auto expected = queue.getDocumentFileHash(move.local_id);
            if (!queue.lastError().isEmpty()) return fail(queue.lastError());
            if (expected.isEmpty())
                return fail(QStringLiteral("Pending move has no durable file baseline"));
            if (digest(bytes) != expected) {
                if (blocked_external_moves) blocked_external_moves->insert(move.local_id);
                return fail(QStringLiteral("Pending move destination differs from its durable file baseline"));
            }
        } else {
            const auto expected = queue.getDocumentFileHash(move.local_id);
            if (!queue.lastError().isEmpty()) return fail(queue.lastError());
            if (!expected.isEmpty()) return fail(QStringLiteral("Pending move source and destination are missing"));
        }
        if (!queue.completeDocumentMove(move.local_id, move.destination_path)) return fail(queue.lastError());
    }
    return projectRenameLinks(queue, vault, error);
}

bool SyncSession::prepareLocalDocuments(ChangeQueue &queue, const core::Vault &vault,
                                       const QString &local_vault_id, const QSet<QString> &owned_paths,
                                       QString *error) {
    if (error) error->clear();
    const auto fail = [error](const QString &message) { if (error) *error = message; return false; };
    if (!vault.isOpen()) return fail(QStringLiteral("Vault is not open"));
    if (!recoverLocalMetadata(queue, vault, error)) return false;
    try {
        LocalFileInventory inventory;
        if (!inspectLocalFiles(queue, vault, owned_paths, &inventory, error)) return false;
        const auto &files = inventory.files;
        auto &records = inventory.records;
        // Resolve correspondence for the whole scan before publishing any tombstone or new identity.
        QMap<QString, QString> detected_moves;
        for (const auto &record : records) {
            if (!inventory.missing.contains(record.local_id)) continue;
            const auto baseline = inventory.hashes.value(record.local_id);
            QStringList matches;
            QString path_error;
            for (const auto &candidate : inventory.untracked) {
                QByteArray bytes;
                if (!vault.readFile(candidate, &bytes, &path_error)) return fail(path_error);
                if (digest(bytes) == baseline) matches.append(candidate);
            }
            if (matches.size() > 1 || (!matches.isEmpty() && inventory.baseline_sources.value(baseline) != 1)) return fail(QStringLiteral("Ambiguous rename of %1; files are preserved").arg(record.relative_path));
            if (matches.isEmpty() && !inventory.untracked.isEmpty())
                return fail(QStringLiteral("Ambiguous rename or deletion of %1; select its moved file, Keep Both, or confirm deletion").arg(record.relative_path));
            if (matches.size() == 1) {
                detected_moves.insert(record.local_id, matches.first());
            } else detected_moves.insert(record.local_id, QString());
        }
        for (auto &record : records) {
            if (!detected_moves.contains(record.local_id)) continue;
            const auto destination = detected_moves.value(record.local_id);
            if (!destination.isEmpty()) {
                if (!queue.updateDocumentMetadata(record.local_id, destination, false, record.server_version))
                    return fail(queue.lastError());
                record.relative_path = destination;
            } else if (!queue.updateDocumentMetadata(record.local_id, record.relative_path, true, record.server_version)) {
                return fail(queue.lastError());
            }
        }
        for (const auto &relative : files) {
            QString path, path_error;
            if (!vault.resolvePath(relative, &path, &path_error)) return fail(path_error);
            if (owned_paths.contains(path)) continue;
            QString id = queue.getLocalDocumentId(relative);
            if (!queue.lastError().isEmpty()) return fail(queue.lastError());
            auto record = id.isEmpty() ? std::optional<LocalDocument>{} : queue.document(id);
            if (record && record->deleted) {
                if (record->remote_deleted) {
                    if (!queue.republishDocument(id, relative)) return fail(queue.lastError());
                } else if (!queue.updateDocumentMetadata(id, relative, false, record->server_version)) {
                    return fail(queue.lastError());
                }
            }
            QByteArray bytes;
            if (!vault.readFile(relative, &bytes, &path_error)) return fail(path_error);
            const auto encoding = core::BytePreservation::analyze(bytes);
            const auto hash = digest(bytes);
            const auto baseline = id.isEmpty() ? QByteArray{} : queue.getDocumentFileHash(id);
            if (!queue.lastError().isEmpty()) return fail(queue.lastError());
            if (record && !record->server_id.isEmpty() && baseline.isEmpty()) {
                const auto previous = queue.getDocumentSnapshot(id);
                if (!queue.lastError().isEmpty()) return fail(queue.lastError());
                auto source = SynchronizedDocument::create();
                if (!previous.isEmpty()) source.applyUpdate({previous.begin(), previous.end()});
                else if (!queue.commitRemoteCheckpoint(id, encoded(source.encodeUpdate()), 0, error)) return false;
                if (encoding.is_valid_utf8 && core::BytePreservation::decode(bytes, encoding).toStdString() == source.getText()) {
                    if (!queue.setDocumentFileHash(id, hash)) return fail(queue.lastError());
                } else {
                    LocalDocument untracked;
                    untracked.local_id = QStringLiteral("untracked-") + QString::fromLatin1(hash.toHex().left(16));
                    untracked.relative_path = relative;
                    QString destination;
                    if (!vault.resolvePath(conflictPath(untracked), &destination, &path_error)) return fail(path_error);
                    const auto preserved = core::AtomicFile::movePreserving(path, destination, vault.rootPath(),
                        QDir(vault.rootPath()).filePath(QStringLiteral(".lotus/recovery")));
                    if (!preserved.success) return fail(preserved.error_message);
                }
                continue;
            }
            if (!encoding.is_valid_utf8) continue;
            if (!id.isEmpty() && baseline == hash
                && !queue.getDocumentSnapshot(id).isEmpty()) continue;
            if (!queue.lastError().isEmpty()) return fail(queue.lastError());
            if (id.isEmpty()) id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            if (!queue.ensureLocalDocument(relative, id, local_vault_id)) return fail(queue.lastError());
            auto source = SynchronizedDocument::create();
            const auto previous = queue.getDocumentSnapshot(id);
            if (!queue.lastError().isEmpty()) return fail(queue.lastError());
            if (previous.isEmpty() && record && !record->server_id.isEmpty()) continue;
            if (!previous.isEmpty()) source.applyUpdate({previous.begin(), previous.end()});
            const auto delta = source.replaceText(core::BytePreservation::decode(bytes, encoding).toStdString());
            const auto state = encoded(source.encodeUpdate());
            if (!queue.commitLocalChange(local_vault_id, id, delta.empty() ? state : encoded(delta), state, source.clientId(), error)
                || !queue.setDocumentFileHash(id, hash)) return fail(error && !error->isEmpty() ? *error : queue.lastError());
        }
    } catch (const std::exception &exception) { return fail(QString::fromUtf8(exception.what())); }
    return true;
}

bool SyncSession::enroll(const QString &token, const Documents &documents, QStringList *errors) {
    errors->clear();
    if (!m_vault.isOpen() || !m_transport || m_vault_id.isEmpty()) {
        errors->append(QStringLiteral("Invalid sync session"));
        return false;
    }
    auto endpoint = m_transport->baseUrl().adjusted(QUrl::RemoveUserInfo | QUrl::RemoveQuery
        | QUrl::RemoveFragment | QUrl::StripTrailingSlash | QUrl::NormalizePathSegments);
    endpoint.setPath({}); // Transport routes start at the server root.
    if (!endpoint.isValid() || endpoint.host().isEmpty()
        || (endpoint.scheme() != "http" && endpoint.scheme() != "https")) {
        errors->append(QStringLiteral("Invalid sync endpoint"));
        return false;
    }
    if ((endpoint.scheme() == "http" && endpoint.port() == 80)
        || (endpoint.scheme() == "https" && endpoint.port() == 443)) endpoint.setPort(-1);
    QString error;
    if (!m_queue.bindRemoteVault(endpoint.toString(QUrl::FullyEncoded), m_vault_id, &error)) {
        errors->append(error);
        return false;
    }
    const auto records = m_queue.documents();
    if (!m_queue.lastError().isEmpty()) {
        errors->append(m_queue.lastError());
        return false;
    }
    for (const auto &record : records) {
        if (record.deleted) continue;
        QString path;
        if (!m_vault.resolvePath(record.relative_path, &path, &error)) {
            errors->append(error);
            return false;
        }
        const auto snapshot = m_queue.getDocumentSnapshot(record.local_id);
        if (!m_queue.lastError().isEmpty() || snapshot.isEmpty()) {
            errors->append(QStringLiteral("No durable local state for %1: %2").arg(record.relative_path, m_queue.lastError()));
            return false;
        }
        try {
            auto source = SynchronizedDocument::create();
            source.applyUpdate({snapshot.begin(), snapshot.end()});
            if (!record.server_id.isEmpty()) {
                if (!m_queue.ensureInitialSnapshot(m_vault_id, record.local_id, source.clientId(), &error)) {
                    errors->append(error);
                    return false;
                }
                continue;
            }
            auto remote = m_transport->upsertDocument(token, m_vault_id, record.relative_path, record.registration_id.isEmpty() ? record.local_id : record.registration_id);
            const auto owned = documents.value(record.local_id);
            const bool join_empty = !remote.success && remote.http_status == 409
                && remote.error_message == QStringLiteral("PATH_CONFLICT") && owned && owned->getText().empty();
            if (join_empty) remote = m_transport->upsertDocument(token, m_vault_id, record.relative_path);
            if (!remote.success) {
                errors->append(QStringLiteral("Cannot connect %1: %2").arg(record.relative_path, remote.error_message));
                continue;
            }
            const auto confirm = [&] {
                return m_queue.ensureInitialSnapshot(m_vault_id, record.local_id, source.clientId(), &error)
                    && m_queue.confirmRemoteDocument(record.local_id, remote.document_id, m_vault_id,
                                                     remote.info.version, remote.info.path, false,
                                                     endpoint.toString(QUrl::FullyEncoded));
            };
            bool confirmed;
            if (join_empty) {
                confirmed = owned->mutateAndCommit([&](SynchronizedDocument &candidate) {
                    if (!candidate.getText().empty()) {
                        error = QStringLiteral("Local text changed while connecting; both versions are preserved");
                        return false;
                    }
                    return confirm();
                });
            } else {
                confirmed = confirm();
            }
            if (!confirmed) {
                errors->append(error.isEmpty() ? m_queue.lastError() : error);
                return false;
            }
        } catch (const std::exception &exception) {
            errors->append(QString::fromUtf8(exception.what()));
            return false;
        }
    }
    return true;
}

bool SyncSession::preserveViewerReplica(const QString &generation, const LocalDocument &record,
        const QString &markdown, QString *path, QString *error) const {
    QByteArray original;
    QString readError;
    const bool read = m_vault.readFile(record.relative_path, &original, &readError);
    const auto encoding = core::BytePreservation::analyze(original);
    const auto bytes = read && encoding.is_valid_utf8
        ? core::BytePreservation::serializeEdited(markdown, encoding) : markdown.toUtf8();
    const auto relative = QStringLiteral("Server restore %1/%2/%3/%4")
        .arg(generation, record.local_id, QString::fromLatin1(digest(bytes).toHex()),
             QFileInfo(record.relative_path).fileName());
    return saveRecoveryCopy(m_vault, relative, bytes, path, error);
}

bool SyncSession::reconcile(const QString &token, Documents &documents, QStringList *changed_ids,
                            QStringList *errors, const QSet<QString> &protected_ids,
                            const std::function<bool(const QString &)> &is_protected,
                            const QSet<QString> &locally_edited_ids, int *listing_status) {
    if (listing_status) *listing_status = 0;
    m_restored_role.clear();
    errors->clear();
    changed_ids->clear();
    const auto fail = [&](const QString &message) { errors->append(message); return false; };
    const auto protected_now = [&](const QString &id) {
        return protected_ids.contains(id) || (is_protected && is_protected(id));
    };
    try {
        if (!m_transport || !m_vault.isOpen()) return fail(QStringLiteral("Invalid sync session"));
        auto endpoint = m_transport->baseUrl().adjusted(QUrl::RemoveUserInfo | QUrl::RemoveQuery
            | QUrl::RemoveFragment | QUrl::StripTrailingSlash | QUrl::NormalizePathSegments);
        endpoint.setPath({});
        if (!endpoint.isValid() || endpoint.host().isEmpty()
            || (endpoint.scheme() != "http" && endpoint.scheme() != "https")) return fail(QStringLiteral("Invalid sync endpoint"));
        if ((endpoint.scheme() == "http" && endpoint.port() == 80)
            || (endpoint.scheme() == "https" && endpoint.port() == 443)) endpoint.setPort(-1);
        QString error;
        if (!recoverLocalMetadata(m_queue, m_vault, &error)) return fail(error);
        if (!m_queue.bindRemoteVault(endpoint.toString(QUrl::FullyEncoded), m_vault_id, &error)) return fail(error);
        const auto previous_generation = m_queue.serverGeneration();
        if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
        const auto server_state = m_transport->serverState();
        if (!server_state.error.isEmpty()) return fail(server_state.error);
        if (server_state.generation.isEmpty() && !previous_generation.isEmpty())
            return fail(QStringLiteral("Server no longer advertises its recovery generation"));
        const bool recovering = previous_generation != server_state.generation
            && (!previous_generation.isEmpty() || server_state.restored);
        m_transport->pinServerGeneration(server_state.generation);
        const auto pending_recovery = m_queue.pendingReplicaRecovery();
        if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
        if (recovering || !pending_recovery.isEmpty()) {
            const auto access = m_transport->listVaults(token);
            if (listing_status) *listing_status = access.http_status;
            if (!access.error.isEmpty()) return fail(access.error);
            const auto current = std::find_if(access.vaults.cbegin(), access.vaults.cend(),
                [&](const auto &vault) { return vault.id == m_vault_id; });
            if (current == access.vaults.cend()) {
                if (listing_status) *listing_status = 403;
                return fail(QStringLiteral("Access to the restored vault is unavailable. Your local edits are preserved."));
            }
            m_restored_role = current->role;
            m_read_only = current->role == QStringLiteral("viewer");
        }
        const auto listing = m_transport->listDocuments(token, m_vault_id);
        if (listing_status) *listing_status = listing.http_status;
        if (!listing.success) return fail(listing.error_message);
        QMap<QString, HttpSyncTransport::DocumentInfo> remote;
        QSet<QString> paths;
        for (const auto &info : listing.documents) {
            QString absolute;
            if (!m_vault.resolvePath(info.path, &absolute, &error)) return fail(error);
            const auto normalized = core::Vault::normalizePath(info.path);
            if (remote.contains(info.document_id) || (!info.deleted && paths.contains(normalized)))
                return fail(QStringLiteral("Remote metadata contains colliding IDs or paths"));
            if (!info.deleted) paths.insert(normalized);
            remote.insert(info.document_id, info);
        }
        if (previous_generation != server_state.generation) {
            QMap<QString, RecoveredDocumentMetadata> restore_metadata;
            if (recovering) {
                for (auto it = remote.cbegin(); it != remote.cend(); ++it)
                    restore_metadata.insert(it.key(), {it->deleted});
                const auto previous = m_queue.documents();
                if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
                QJsonArray changes;
                for (const auto &record : previous) {
                    const auto info = remote.constFind(record.server_id);
                    if (info == remote.cend() || info->deleted
                        || (!record.deleted && record.relative_path == info->path)) continue;
                    changes.append(QJsonObject{{"document_id", record.server_id},
                        {"local_path", record.relative_path},
                        {"locally_deleted", record.deleted},
                        {"restored_path", info->path}});
                }
                if (!changes.isEmpty()) {
                    const auto bytes = QJsonDocument(changes).toJson(QJsonDocument::Indented);
                    const auto relative = QStringLiteral("Server restore %1/metadata-%2.json")
                        .arg(server_state.generation, QString::fromLatin1(digest(bytes).toHex()));
                    QString path;
                    if (!saveRecoveryCopy(m_vault, relative, bytes, &path, &error)) return fail(error);
                    errors->append(QStringLiteral("Server restore changed note paths or deletion status. "
                                                  "Previous local metadata was saved in %1").arg(path));
                }
            }
            if (!m_queue.stageServerGeneration(server_state.generation, m_vault_id, recovering,
                    !m_read_only, restore_metadata, &error)) return fail(error);
        }
        const auto recovery_dir = QDir(m_vault.rootPath()).filePath(QStringLiteral(".lotus/recovery"));
        const auto move = [&](const LocalDocument &record, const QString &destination) {
            QString from, to;
            if (!m_vault.resolvePath(record.relative_path, &from, &error)
                || !m_vault.resolvePath(destination, &to, &error)) return false;
            bool source_exists = false, destination_exists = false;
            if (!m_vault.fileExists(record.relative_path, &source_exists, &error)
                || !m_vault.fileExists(destination, &destination_exists, &error)) return false;
            if (from == to) return true;
            const auto registered = m_queue.document(record.local_id);
            if (!m_queue.lastError().isEmpty()) { error = m_queue.lastError(); return false; }
            if (registered) {
                if (!m_queue.stageDocumentMove(record.local_id, record.relative_path, core::Vault::normalizePath(destination))) {
                    error = m_queue.lastError();
                    return false;
                }
                return recoverLocalMetadata(m_queue, m_vault, &error);
            }
            if (source_exists) {
                const auto result = core::AtomicFile::movePreserving(from, to, m_vault.rootPath(), recovery_dir);
                if (!result.success) { error = result.error_message; return false; }
            } else if (destination_exists) {
                // A move may have published before its SQLite metadata commit failed.
                QByteArray actual;
                if (!m_vault.readFile(destination, &actual, &error)) return false;
                const auto expected = m_queue.getDocumentFileHash(record.local_id);
                if (!m_queue.lastError().isEmpty() || expected.isEmpty() || digest(actual) != expected) {
                    error = QStringLiteral("Cannot associate a moved file with its durable document");
                    return false;
                }
            }
            return true;
        };
        auto records = m_queue.documents();
        if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
        // Preserve independent histories under a deterministic ordinary Markdown name.
        // A repeated cycle after filesystem/SQL failure resumes the same destination.
        for (auto &record : records) {
            if (m_read_only || record.deleted || !record.server_id.isEmpty()) continue;
            for (const auto &info : listing.documents) {
                if (info.deleted || core::Vault::normalizePath(info.path) != record.relative_path
                    || info.document_id == (record.registration_id.isEmpty() ? record.local_id : record.registration_id)) continue;
                const auto snapshot = m_queue.getDocumentSnapshot(record.local_id);
                if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
                auto source = SynchronizedDocument::create();
                source.applyUpdate({snapshot.begin(), snapshot.end()});
                const auto owned = documents.value(record.local_id);
                if (owned && owned->getText().empty() && source.getText().empty()) continue;
                if (protected_now(record.local_id)) { errors->append(QStringLiteral("Local document is not durably saved: %1").arg(record.relative_path)); continue; }
                const auto target = conflictPath(record);
                if (!move(record, target)) return fail(error);
                if (!m_queue.updateDocumentMetadata(record.local_id, target, false, record.server_version)) return fail(m_queue.lastError());
                changed_ids->append(record.local_id);
                record.relative_path = target;
                break;
            }
        }
        for (auto record : records) {
            const auto current = m_queue.document(record.local_id);
            if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
            if (!current) continue;
            record = *current;
            if (record.server_id.isEmpty() || !remote.contains(record.server_id)) continue;
            const auto info = remote.value(record.server_id);
            if (info.deleted) {
                if (record.remote_deleted) continue;
                const auto process_deletion = [&](SynchronizedDocument &) {
                    if (protected_now(record.local_id)) { errors->append(QStringLiteral("Remote deletion deferred until local text is saved: %1").arg(record.relative_path)); return true; }
                    const bool pending = m_queue.hasPendingChanges(record.local_id);
                    if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
                    // Live publication can acknowledge an edit before the user saves
                    // its Markdown or before an explicit move reaches the server.
                    const bool local_move = !record.remote_path.isEmpty() && record.relative_path != record.remote_path;
                    if (!m_read_only && !record.deleted && (pending || locally_edited_ids.contains(record.local_id) || local_move)) {
                        const auto target = conflictPath(record);
                        if (!move(record, target)) return fail(error);
                        if (!m_queue.republishDocument(record.local_id, target)) return fail(m_queue.lastError());
                    } else {
                        QString path;
                        if (!m_vault.resolvePath(record.relative_path, &path, &error)) return fail(error);
                        const auto removed = core::AtomicFile::removePreserving(path, m_vault.rootPath(), recovery_dir);
                        if (!removed.success) return fail(removed.error_message);
                        if (!m_queue.applyRemoteMetadata(record.local_id, record.relative_path, info.path, info.version, true)) return fail(m_queue.lastError());
                        documents.remove(record.local_id);
                    }
                    changed_ids->append(record.local_id);
                    return true;
                };
                auto owned = documents.value(record.local_id);
                auto temporary = SynchronizedDocument::create();
                if (!(owned ? owned->mutateAndCommit(process_deletion) : process_deletion(temporary))) return false;
                continue;
            }
            if (!record.deleted && info.path == record.relative_path) {
                if (!m_queue.applyRemoteMetadata(record.local_id, record.relative_path, info.path, info.version, false)) return fail(m_queue.lastError());
            } else if (!m_read_only && (record.deleted || record.relative_path != record.remote_path)) {
                const auto key = QStringLiteral("metadata:%1:%2:%3:%4").arg(server_state.generation, record.server_id).arg(info.version)
                    .arg(QString::fromLatin1(digest(record.deleted ? QByteArray("delete") : record.relative_path.toUtf8()).toHex()));
                const auto result = record.deleted
                    ? m_transport->deleteDocument(token, record.server_id, info.version, key)
                    : m_transport->renameDocument(token, record.server_id, record.relative_path, info.version, key);
                if (!result.success) { errors->append(result.error_message); continue; }
                if (!m_queue.applyRemoteMetadata(record.local_id, record.relative_path, result.info.path,
                                                 result.info.version, result.info.deleted)) return fail(m_queue.lastError());
                changed_ids->append(record.local_id);
                if (record.deleted) documents.remove(record.local_id);
            } else if (info.path != record.relative_path) {
                const QString occupant_id = m_queue.getLocalDocumentId(core::Vault::normalizePath(info.path));
                if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
                if (!occupant_id.isEmpty() && occupant_id != record.local_id) {
                    const auto occupant = m_queue.document(occupant_id);
                    if (!m_queue.lastError().isEmpty() || !occupant) return fail(m_queue.lastError());
                    if (protected_now(occupant_id)) {
                        errors->append(QStringLiteral("Rename deferred until destination text is saved: %1").arg(info.path));
                        continue;
                    }
                    const auto preserved = conflictPath(*occupant);
                    if (!move(*occupant, preserved)) return fail(error);
                    if (!m_queue.updateDocumentMetadata(occupant_id, preserved, occupant->deleted, occupant->server_version)) return fail(m_queue.lastError());
                    changed_ids->append(occupant_id);
                } else {
                    QString destination;
                    if (!m_vault.resolvePath(info.path, &destination, &error)) return fail(error);
                    QString source;
                    if (!m_vault.resolvePath(record.relative_path, &source, &error)) return fail(error);
                    bool destination_exists = false, source_exists = false;
                    if (!m_vault.fileExists(info.path, &destination_exists, &error)
                        || !m_vault.fileExists(record.relative_path, &source_exists, &error)) return fail(error);
                    if (destination_exists && source_exists) {
                        QByteArray bytes;
                        if (!m_vault.readFile(info.path, &bytes, &error)) return fail(error);
                        // Invalid UTF-8 may deliberately be outside the sync registry; retain it visibly too.
                        LocalDocument untracked;
                        untracked.local_id = QStringLiteral("untracked-") + QString::fromLatin1(digest(bytes).toHex().left(16));
                        untracked.relative_path = core::Vault::normalizePath(info.path);
                        if (!move(untracked, conflictPath(untracked))) return fail(error);
                    }
                }
                if (!move(record, info.path)) { errors->append(error); continue; }
                if (!m_queue.applyRemoteMetadata(record.local_id, core::Vault::normalizePath(info.path), info.path, info.version, false)) return fail(m_queue.lastError());
                changed_ids->append(record.local_id);
            } else if (!m_queue.applyRemoteMetadata(record.local_id, record.relative_path, info.path, info.version, false)) {
                return fail(m_queue.lastError());
            }
        }
        records = m_queue.documents();
        if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
        QSet<QString> confirmed;
        for (const auto &record : records) if (!record.server_id.isEmpty()) confirmed.insert(record.server_id);
        for (const auto &info : listing.documents) {
            if (info.deleted || confirmed.contains(info.document_id)) continue;
            const auto path = core::Vault::normalizePath(info.path);
            const auto occupant_id = m_queue.getLocalDocumentId(path);
            if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
            if (!occupant_id.isEmpty()) {
                const auto occupant = m_queue.document(occupant_id);
                if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
                if (!occupant || !occupant->deleted || !occupant->remote_deleted) continue;
                if (!m_queue.updateDocumentMetadata(occupant_id, QStringLiteral(".lotus/deleted/%1.md").arg(occupant_id),
                                                    true, occupant->server_version)) return fail(m_queue.lastError());
            }
            bool existing_file = false;
            if (!m_vault.fileExists(path, &existing_file, &error)) return fail(error);
            if (existing_file) {
                QByteArray bytes;
                if (!m_vault.readFile(path, &bytes, &error)) return fail(error);
                LocalDocument untracked;
                untracked.local_id = QStringLiteral("untracked-") + QString::fromLatin1(digest(bytes).toHex().left(16));
                untracked.relative_path = path;
                if (!move(untracked, conflictPath(untracked))) return fail(error);
            }
            const auto source = SynchronizedDocument::createShared();
            LocalDocument imported;
            imported.local_id = info.document_id;
            imported.server_id = info.document_id;
            imported.server_vault_id = m_vault_id;
            imported.relative_path = path;
            imported.remote_path = info.path;
            imported.server_version = info.version;
            if (!m_queue.importRemoteDocument(imported, encoded(source->encodeUpdate()), endpoint.toString(QUrl::FullyEncoded))) return fail(m_queue.lastError());
            documents.insert(imported.local_id, source);
            changed_ids->append(imported.local_id);
        }
        records = m_queue.documents();
        if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
        for (const auto &record : records) {
            if (record.deleted) continue;
            const auto snapshot = m_queue.getDocumentSnapshot(record.local_id);
            if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
            if (snapshot.isEmpty()) continue;
            auto source = documents.value(record.local_id);
            if (!source) { source = SynchronizedDocument::createShared(); documents.insert(record.local_id, source); }
            source->applyUpdate({snapshot.begin(), snapshot.end()});
        }
        QSet<QString> previously_confirmed;
        for (const auto &record : records) if (!record.server_id.isEmpty()) previously_confirmed.insert(record.local_id);
        QStringList enrollment_errors;
        const bool enrolled = m_read_only || enroll(token, documents, &enrollment_errors);
        errors->append(enrollment_errors);
        const auto confirmed_records = m_queue.documents();
        if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
        for (const auto &record : confirmed_records) {
            if (record.deleted || record.server_id.isEmpty()) continue;
            const auto hash = m_queue.getDocumentFileHash(record.local_id);
            if (!m_queue.lastError().isEmpty()) return fail(m_queue.lastError());
            if (hash.isEmpty() || !previously_confirmed.contains(record.local_id)) changed_ids->append(record.local_id);
        }
        changed_ids->removeDuplicates();
        return enrolled;
    } catch (const std::exception &exception) {
        return fail(QString::fromUtf8(exception.what()));
    }
}

} // namespace lotus_sync
