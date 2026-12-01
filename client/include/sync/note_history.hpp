#pragma once

#include <QList>
#include <QMetaType>
#include <QString>

namespace core { class Vault; }

namespace lotus_sync {

class ChangeQueue;

enum class RevisionKind { Save, Autosave, Restore };
inline constexpr qsizetype revisionChunkSize = 1024 * 1024;
inline constexpr qsizetype maximumRevisionSize = 256 * 1024 * 1024;

struct RevisionInfo {
    QString id;
    QString document_id;
    QString author;
    qint64 created_at{0};
    RevisionKind kind{RevisionKind::Save};
    quint64 total_size{0};
    QString sha256;
    bool pending{false};
    qint64 sequence{0};
};

QString revisionKindName(RevisionKind kind);
bool parseRevisionKind(const QString &name, RevisionKind *kind);

// Run after native file recovery and before materializing a newer checkpoint.
bool recoverRevisionIntents(ChangeQueue &queue, const core::Vault &vault, QString *error);
bool recoverRevisionIntent(ChangeQueue &queue, const core::Vault &vault,
                           const QString &local_id, QString *error);

} // namespace lotus_sync

Q_DECLARE_METATYPE(lotus_sync::RevisionInfo)
