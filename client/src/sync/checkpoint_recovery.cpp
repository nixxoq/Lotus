#include "sync/checkpoint_recovery.hpp"
#include "sync/document_handle.hpp"
#include "sync/note_history.hpp"
#include "core/atomic_file.hpp"
#include "core/byte_preservation.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>

namespace lotus_sync {
namespace {

QByteArray hash(const QByteArray &bytes) {
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
}

} // namespace

RecoveryResult recoverPendingFileWrites(const core::Vault &vault) {
    const auto result = core::AtomicFile::recoverPendingWrites(
        vault.rootPath(), QDir(vault.rootPath()).filePath(QStringLiteral(".lotus/recovery")));
    return {result.success, result.error_message, result.preserved_path};
}

RecoveryResult writeDocumentFile(ChangeQueue &queue, const core::Vault &vault,
                                const LocalDocument &document, const QByteArray &replacement) {
    const auto recovered = recoverPendingFileWrites(vault);
    if (!recovered.success) return recovered;
    RecoveryResult result;
    QString path;
    if (!vault.resolvePath(document.relative_path, &path, &result.error)) return result;
    if (document.deleted) return {false, QStringLiteral("Cannot write a deleted document"), {}};
    if (QFileInfo::exists(path)) {
        QByteArray current;
        if (!vault.readFile(document.relative_path, &current, &result.error)) return result;
        if (!core::BytePreservation::isValidUtf8(current)) {
            return {false, QStringLiteral("Invalid UTF-8 file left unchanged: %1").arg(document.relative_path), {}};
        }
    }
    const auto baseline = queue.getDocumentFileHash(document.local_id);
    if (!queue.lastError().isEmpty()) return {false, queue.lastError(), {}};
    const auto saved = core::AtomicFile::writeAtomicPreserving(path, replacement,
        QDir(vault.rootPath()).filePath(QStringLiteral(".lotus/recovery")), baseline);
    return {saved.success, saved.error_message,
            saved.preserved_path.isEmpty() ? recovered.preserved_path : saved.preserved_path};
}

RecoveryResult materializeCheckpoint(ChangeQueue &queue, const core::Vault &vault,
                                     indexer::Database &index, const LocalDocument &document) {
    const auto recovered = recoverPendingFileWrites(vault);
    if (!recovered.success) return recovered;
    if (document.deleted) return recovered;
    QString historyError;
    if (!recoverRevisionIntent(queue, vault, document.local_id, &historyError))
        return {false, historyError, recovered.preserved_path};
    const auto snapshot = queue.getDocumentSnapshot(document.local_id);
    if (!queue.lastError().isEmpty()) return {false, queue.lastError(), {}};
    if (snapshot.isEmpty()) return {true, {}, {}};
    try {
        auto replica = SynchronizedDocument::create();
        replica.applyUpdate({snapshot.begin(), snapshot.end()});
        const auto text = QString::fromStdString(replica.getText());
        RecoveryResult result;
        QString path;
        if (!vault.resolvePath(document.relative_path, &path, &result.error)) return result;
        QByteArray current;
        const bool exists = QFileInfo::exists(path);
        if (exists && !vault.readFile(document.relative_path, &current, &result.error)) return result;
        const auto encoding = core::BytePreservation::analyze(current);
        if (!encoding.is_valid_utf8) return {false, QStringLiteral("Invalid UTF-8 file left unchanged: %1").arg(path), {}};
        const auto replacement = core::BytePreservation::decode(current, encoding) == text
            ? current : core::BytePreservation::serializeEdited(text, encoding);
        result = writeDocumentFile(queue, vault, document, replacement);
        if (!result.success) return result;
        if (result.preserved_path.isEmpty()) result.preserved_path = recovered.preserved_path;
        const QFileInfo info(path);
        if (!index.indexNote(document.relative_path, text, hash(replacement), replacement.size(),
                             info.lastModified().toSecsSinceEpoch())) {
            return {false, QStringLiteral("Cannot index recovered note: %1").arg(document.relative_path), result.preserved_path};
        }
        if (!queue.setDocumentFileHash(document.local_id, hash(replacement))) {
            return {false, queue.lastError(), result.preserved_path};
        }
        return result;
    } catch (const std::exception &error) {
        return {false, QString::fromUtf8(error.what()), {}};
    }
}

} // namespace lotus_sync
