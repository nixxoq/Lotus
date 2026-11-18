#pragma once

#include <QObject>
#include <QFileSystemWatcher>
#include <QHash>
#include <QDateTime>
#include <QByteArray>

namespace core {

enum class ExternalChangeType {
    Modified,
    Deleted,
    Created
};

class FileWatcher : public QObject {
    Q_OBJECT

public:
    explicit FileWatcher(QObject *parent = nullptr);

    void watchFile(const QString &file_path);
    void unwatchFile(const QString &file_path);
    void watchDirectory(const QString &dir_path);
    void unwatchDirectory(const QString &dir_path);

    void markInternalSave(const QString &file_path, const QByteArray &new_content_hash);
    QByteArray currentFileHash(const QString &file_path);

signals:
    void fileModifiedExternally(const QString &file_path);
    void fileDeletedExternally(const QString &file_path);
    void directoryChanged(const QString &dir_path);

private slots:
    void onFileChanged(const QString &path);
    void onDirectoryChanged(const QString &path);

private:
    QFileSystemWatcher m_watcher;
    QHash<QString, QByteArray> m_known_hashes;
    QHash<QString, bool> m_ignore_next_change;
};

} // namespace core
