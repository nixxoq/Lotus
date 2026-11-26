#include "sync/credential_store.hpp"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QProcess>
#include <QStandardPaths>
#include <QThread>
#include <QUrl>

namespace kb_sync {
namespace {

QStringList attributes(const QString &serverUrl, const QString &vaultId, const QString &accountId) {
    const QUrl url(serverUrl, QUrl::StrictMode);
    if (!url.isValid() || (url.scheme() != QStringLiteral("https") && url.scheme() != QStringLiteral("http"))
        || url.host().isEmpty() || !url.userInfo().isEmpty()
        || vaultId.isEmpty() || vaultId.contains(QChar::Null)
        || accountId.contains(QChar::Null)) return {};

    QUrl origin;
    origin.setScheme(url.scheme());
    origin.setHost(url.host());
    const int defaultPort = url.scheme() == QStringLiteral("https") ? 443 : 80;
    if (url.port(defaultPort) != defaultPort) origin.setPort(url.port());
    QStringList keys{QStringLiteral("application"), QStringLiteral("LocalFirstKB"),
            QStringLiteral("server"), QString::fromLatin1(origin.toEncoded()),
            QStringLiteral("vault"), vaultId};
    if (!accountId.isEmpty()) keys.append({QStringLiteral("account"), accountId});
    return keys;
}

bool validToken(const QString &token) {
    return !token.isEmpty() && token.toUtf8().size() <= 65536 && !token.contains(QChar::Null)
        && !token.contains('\r') && !token.contains('\n');
}

bool run(const QStringList &arguments, const QByteArray &input, QByteArray *output = nullptr) {
    auto *app = QCoreApplication::instance();
    if (app && QThread::currentThread() == app->thread()) return false;
    const QString executable = QStandardPaths::findExecutable(QStringLiteral("secret-tool"));
    if (executable.isEmpty()) return false;

    QDeadlineTimer deadline(5000);
    QProcess process;
    process.setStandardErrorFile(QProcess::nullDevice());
    if (!output) process.setStandardOutputFile(QProcess::nullDevice());
    process.start(executable, arguments);
    if (!process.waitForStarted(deadline.remainingTime())) return false;
    // Secret Service receives the token through a pipe, never through argv or a file.
    if (process.write(input) != input.size()) {
        process.kill();
        process.waitForFinished(500);
        return false;
    }
    process.closeWriteChannel();
    if (!process.waitForFinished(deadline.remainingTime())) {
        process.kill();
        process.waitForFinished(500);
        return false;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) return false;
    if (output) *output = process.readAllStandardOutput();
    return true;
}

} // namespace

bool CredentialStore::store(const QString &serverUrl, const QString &vaultId, const QString &token, const QString &accountId) {
    const auto keys = attributes(serverUrl, vaultId, accountId);
    if (keys.isEmpty() || !validToken(token)) return false;
    return run(QStringList{QStringLiteral("store"), QStringLiteral("--label=LocalFirstKB sync token"),
                           QStringLiteral("--")} + keys, token.toUtf8());
}

QString CredentialStore::load(const QString &serverUrl, const QString &vaultId, const QString &accountId) {
    const auto keys = attributes(serverUrl, vaultId, accountId);
    if (keys.isEmpty()) return {};
    QByteArray bytes;
    if (!run(QStringList{QStringLiteral("lookup"), QStringLiteral("--")} + keys, {}, &bytes)) return {};
    const QString token = QString::fromUtf8(bytes);
    return validToken(token) && token.toUtf8() == bytes ? token : QString();
}

} // namespace kb_sync
