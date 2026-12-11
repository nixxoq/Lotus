#pragma once

#include <QList>
#include <QMetaType>
#include <QString>
#include <functional>
#include <memory>

namespace lotus_sync {
class HttpSyncTransport;

struct AttachmentStatus {
    QString id, path, state, sha256, error;
    quint64 total_size{0}, offset{0};
    int reference_count{0};
};

// Construct and use on one thread, as with the existing SQLite change queue.
class AttachmentSync {
public:
    AttachmentSync(const QString &root, const QString &server_vault_id,
                   std::shared_ptr<HttpSyncTransport> transport);
    ~AttachmentSync();
    AttachmentSync(const AttachmentSync &) = delete;
    AttachmentSync &operator=(const AttachmentSync &) = delete;
    bool open(QString *error = nullptr);
    bool synchronize(const QString &token, QString *error = nullptr,
                     const std::function<void(const QString &, quint64, quint64)> &progress = {},
                     const std::function<bool()> &should_stop = {}, bool download_only = false);
    bool cancel(const QString &relative_path, const QString &token, QString *error = nullptr,
                bool remote_allowed = true);
    QList<AttachmentStatus> statuses(QString *error = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
} // namespace lotus_sync

Q_DECLARE_METATYPE(lotus_sync::AttachmentStatus)
Q_DECLARE_METATYPE(QList<lotus_sync::AttachmentStatus>)
