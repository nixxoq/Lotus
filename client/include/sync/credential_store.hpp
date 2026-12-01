#pragma once

#include <QString>

namespace lotus_sync {

class CredentialStore {
public:
    // These bounded, blocking calls must run outside the application thread.
    // Failure leaves the caller responsible for retaining credentials in memory.
    static bool store(const QString &serverUrl, const QString &vaultId, const QString &token, const QString &accountId = {});
    static QString load(const QString &serverUrl, const QString &vaultId, const QString &accountId = {});
};

} // namespace lotus_sync
