#include "core/file_watcher.hpp"

#include <QFile>
#include <QFileInfo>
#include <QCryptographicHash>

namespace core {

FileWatcher::FileWatcher(QObject *parent)
    : QObject(parent)
{
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, &FileWatcher::onFileChanged);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &FileWatcher::onDirectoryChanged);
}

void FileWatcher::watchFile(const QString &file_path) {
    if (file_path.isEmpty() || !QFile::exists(file_path)) return;
    if (!m_watcher.files().contains(file_path)) {
        m_watcher.addPath(file_path);
    }
    m_known_hashes[file_path] = currentFileHash(file_path);
    m_ignore_next_change[file_path] = false;
}

void FileWatcher::unwatchFile(const QString &file_path) {
    if (m_watcher.files().contains(file_path)) {
        m_watcher.removePath(file_path);
    }
    m_known_hashes.remove(file_path);
    m_ignore_next_change.remove(file_path);
}

void FileWatcher::watchDirectory(const QString &dir_path) {
    if (dir_path.isEmpty()) return;
    if (!m_watcher.directories().contains(dir_path)) {
        m_watcher.addPath(dir_path);
    }
}

void FileWatcher::unwatchDirectory(const QString &dir_path) {
    if (m_watcher.directories().contains(dir_path)) {
        m_watcher.removePath(dir_path);
    }
}

void FileWatcher::markInternalSave(const QString &file_path, const QByteArray &new_content_hash) {
    m_known_hashes[file_path] = new_content_hash;
    m_ignore_next_change[file_path] = true;
    // Ensure file is watched after atomic rename
    if (!m_watcher.files().contains(file_path) && QFile::exists(file_path)) {
        m_watcher.addPath(file_path);
    }
}

QByteArray FileWatcher::currentFileHash(const QString &file_path) {
    QFile file(file_path);
    if (!file.open(QIODevice::ReadOnly)) return QByteArray();
    return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256);
}

void FileWatcher::onFileChanged(const QString &path) {
    if (!QFile::exists(path)) {
        emit fileDeletedExternally(path);
        return;
    }

    // Re-watch file in case atomic rename changed the inode
    if (!m_watcher.files().contains(path)) {
        m_watcher.addPath(path);
    }

    if (m_ignore_next_change.value(path, false)) {
        m_ignore_next_change[path] = false;
        return;
    }

    QByteArray current_hash = currentFileHash(path);
    if (current_hash == m_known_hashes.value(path)) {
        // Content did not actually change (spurious touch or metadata change)
        return;
    }

    m_known_hashes[path] = current_hash;
    emit fileModifiedExternally(path);
}

void FileWatcher::onDirectoryChanged(const QString &path) {
    emit directoryChanged(path);
}

} // namespace core
