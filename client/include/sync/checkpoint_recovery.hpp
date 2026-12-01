#pragma once

#include "core/vault.hpp"
#include "index/database.hpp"
#include "sync/change_queue.hpp"

namespace lotus_sync {

struct RecoveryResult {
    bool success{false};
    QString error;
    QString preserved_path;
};

RecoveryResult recoverPendingFileWrites(const core::Vault &vault);
RecoveryResult writeDocumentFile(ChangeQueue &queue, const core::Vault &vault,
                                const LocalDocument &document, const QByteArray &replacement);
RecoveryResult materializeCheckpoint(ChangeQueue &queue, const core::Vault &vault,
                                     indexer::Database &index, const LocalDocument &document);

} // namespace lotus_sync
