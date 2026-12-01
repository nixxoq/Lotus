#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

namespace lotus_sync {

struct AttachmentInfo {
    QString id, vault_id, path, sha256, state;
    quint64 total_size{0}, next_offset{0};
};

struct AttachmentResult {
    bool success{false};
    int http_status{0};
    AttachmentInfo info;
    QString error_message;
};

struct AttachmentsResult {
    bool success{false};
    int http_status{0};
    QList<AttachmentInfo> attachments;
    QString error_message;
};

struct AttachmentChunkResult {
    bool success{false};
    int http_status{0};
    QByteArray data;
    quint64 offset{0}, next_offset{0}, total_size{0};
    QString sha256, error_message;
};

} // namespace lotus_sync
