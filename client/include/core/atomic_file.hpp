#pragma once

#include <QString>
#include <QByteArray>
#include <QStringList>

namespace core {

struct SaveResult {
    // A durability failure may be reported after the destination has already been published.
    bool success{false};
    QString error_message{};
    QString preserved_path{};
};

struct RecoveryInventory {
    bool success{false};
    QString error_message{};
    quint64 transaction_count{0};
    quint64 file_count{0};
    quint64 logical_bytes{0};
};

struct RecoveryArchiveReview {
    bool success{false};
    QString error_message{};
    QByteArray revision{};
    QString source_path{};
    QString destination_path{};
    QStringList entries{};
    quint64 transaction_count{0};
    quint64 file_count{0};
    quint64 logical_bytes{0};
};

class AtomicFile {
public:
    // Validate SQLite's database and sidecars before letting SQLite recover or create them.
    static bool prepareDatabase(const QString &path, QString *error = nullptr);
    // Read private metadata through pinned no-follow descriptors; absence is an empty successful read.
    static bool readMetadata(const QString &path, QByteArray *bytes, QString *error = nullptr);
    static SaveResult writeAtomic(const QString &dest_path, const QByteArray &data);
    // Stream a user-selected file into private staging, then publish without replacing an existing path.
    static SaveResult importFile(const QString &source_path, const QString &dest_path,
                                 const QString &allowed_root, const QString &recovery_dir);
    // The SHA-256 baseline controls visible recovery copies; every displaced inode is retained privately.
    static SaveResult writeAtomicPreserving(const QString &dest_path, const QByteArray &data,
                                          const QString &recovery_dir, const QByteArray &expected_hash,
                                          bool overwrite_existing = true);
    // Replay only retains pending bytes. It never republishes over a newer destination.
    static SaveResult recoverPendingWrites(const QString &allowed_root, const QString &recovery_dir);
    // Missing sources are idempotent no-ops; callers must verify the destination before committing a rename.
    static SaveResult movePreserving(const QString &source_path, const QString &dest_path,
                                     const QString &allowed_root, const QString &recovery_dir);
    // Removal retains the actual inode, including writes made later through an already open descriptor.
    static SaveResult removePreserving(const QString &source_path, const QString &allowed_root,
                                       const QString &recovery_dir);
    // Read-only, no-follow inventory; hardlinked regular files contribute their logical size once.
    static RecoveryInventory retainedInventory(const QString &allowed_root, const QString &recovery_dir);
    // Manual same-filesystem relocation keeps retained inodes alive, including future FD/mmap writes.
    static RecoveryArchiveReview reviewArchive(const QString &allowed_root, const QString &recovery_dir,
                                              const QString &destination_bundle);
    static SaveResult archiveReviewed(const QString &allowed_root, const QString &recovery_dir,
                                      const QString &destination_bundle, const QByteArray &expected_revision);
};

} // namespace core
