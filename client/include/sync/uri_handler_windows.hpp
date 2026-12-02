#pragma once

#include <QString>

namespace lotus_sync {

bool registerJoinUriHandler(const QString &executablePath, QString *error = nullptr);
bool unregisterJoinUriHandler(QString *error = nullptr);
[[nodiscard]] QString registeredJoinUriCommand(QString *error = nullptr);

} // namespace lotus_sync
