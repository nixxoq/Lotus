#include "sync/credential_store.hpp"
#include "sync/invite_link.hpp"
#include <QUrlQuery>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>
#include <cstdio>
#include <future>

namespace {
const QString server = QStringLiteral("HTTPS://EXAMPLE.COM:443/api/ignored?x=1#fragment");
const QString vault = QStringLiteral("vault-one");
const QString token = QStringLiteral("secret-$();&-кириллица ");

// The test executable stands in for secret-tool. No secret is written to disk.
int secretTool(const QStringList &args) {
    const auto mode = qgetenv("LOTUS_CREDENTIAL_TEST_MODE");
    if (mode == "timeout") QThread::sleep(30);
    if (mode == "failure") return 1;
    const QString operation = args.value(1);
    QStringList attributes{QStringLiteral("application"), QStringLiteral("Lotus"),
                                 QStringLiteral("server"), QStringLiteral("https://example.com"),
                                 QStringLiteral("vault"), vault};
    if (mode == "account") attributes.append({QStringLiteral("account"), QStringLiteral("alice")});
    if (operation == QStringLiteral("store")) {
        if (args.mid(2, 1) != QStringList{QStringLiteral("--label=Lotus sync token")}
            || args.value(3) != QStringLiteral("--") || args.mid(4) != attributes) return 2;
        QFile input;
        if (!input.open(stdin, QIODevice::ReadOnly)) return 3;
        return input.readAll() == token.toUtf8() ? 0 : 4;
    }
    if (args.value(2) != QStringLiteral("--") || args.mid(3) != attributes) return 5;
    QFile output;
    if (!output.open(stdout, QIODevice::WriteOnly)) return 6;
    const QByteArray result = mode == "invalid-utf8" ? QByteArray("\xff", 1) : token.toUtf8();
    return output.write(result) == result.size() ? 0 : 7;
}
}

class TestCredentials : public QObject {
    Q_OBJECT

private slots:
    void init() {
        m_path = qgetenv("PATH");
        m_mode = qgetenv("LOTUS_CREDENTIAL_TEST_MODE");
        QVERIFY(m_directory.isValid());
        const QString helper = m_directory.filePath(QStringLiteral("secret-tool"));
        QFile::remove(helper);
        QVERIFY(QFile::link(QCoreApplication::applicationFilePath(), helper));
        qputenv("PATH", m_directory.path().toUtf8());
        qunsetenv("LOTUS_CREDENTIAL_TEST_MODE");
    }
    void cleanup() {
        qputenv("PATH", m_path);
        if (m_mode.isNull()) qunsetenv("LOTUS_CREDENTIAL_TEST_MODE");
        else qputenv("LOTUS_CREDENTIAL_TEST_MODE", m_mode);
    }
    void storeUsesStdinAndCanonicalOrigin() {
        QVERIFY(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::store(server, vault, token);
        }).get());
    }
    void loadPreservesTokenBytes() {
        QCOMPARE(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::load(server, vault);
        }).get(), token);
    }
    void vaultAndServerIsolation() {
        QVERIFY(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::load(server, "other-vault").isEmpty()
                && lotus_sync::CredentialStore::load("https://other.example", vault).isEmpty()
                && lotus_sync::CredentialStore::load("http://example.com", vault).isEmpty()
                && lotus_sync::CredentialStore::load("https://example.com:444", vault).isEmpty();
        }).get());
    }
    void credentialsAreScopedToTheAccount() {
        qputenv("LOTUS_CREDENTIAL_TEST_MODE", "account");
        QVERIFY(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::store(server, vault, token, "alice")
                && lotus_sync::CredentialStore::load(server, vault, "alice") == token
                && lotus_sync::CredentialStore::load(server, vault, "bob").isEmpty()
                && lotus_sync::CredentialStore::load(server, vault).isEmpty();
        }).get());
    }
    void secureInviteOriginsAndDesktopHandoff() {
        const auto secret = QString(43, u'a');
        const auto invite = lotus_sync::parseInviteLink(QStringLiteral("https://example.com/join#") + secret);
        QVERIFY(invite);
        QCOMPARE(invite->origin, QUrl("https://example.com"));
        QCOMPARE(invite->token, secret);
        const auto desktop = lotus_sync::parseInviteLink(
            QStringLiteral("lotus://join?server=http%3A%2F%2F127.0.0.1%3A8080#") + secret);
        QVERIFY(desktop);
        QVERIFY(!lotus_sync::parseInviteLink(QStringLiteral("localfirstkb://join?server=https://example.com#") + secret));
        QVERIFY(!lotus_sync::parseInviteLink(QStringLiteral("lotus-note://join?server=https://example.com#") + secret));
        QCOMPARE(desktop->origin, QUrl("http://127.0.0.1:8080"));
        for (const auto &prefix : {QStringLiteral("http://example.com/join#"),
                                  QStringLiteral("https://example.com/join?token=other#"),
                                  QStringLiteral("https://someone@example.com/join#"),
                                  QStringLiteral("lotus://join?server=https://example.com&server=https://evil.test#"),
                                  QStringLiteral("lotus://join?server=https://example.com/foo#")})
            QVERIFY(!lotus_sync::parseInviteLink(prefix + secret));
    }

    void unavailableTool() {
        QVERIFY(QFile::remove(m_directory.filePath(QStringLiteral("secret-tool"))));
        QVERIFY(std::async(std::launch::async, [] {
            return !lotus_sync::CredentialStore::store(server, vault, token)
                && lotus_sync::CredentialStore::load(server, vault).isEmpty();
        }).get());
    }
    void unavailableKeyring() {
        qputenv("LOTUS_CREDENTIAL_TEST_MODE", "failure");
        QVERIFY(std::async(std::launch::async, [] {
            return !lotus_sync::CredentialStore::store(server, vault, token)
                && lotus_sync::CredentialStore::load(server, vault).isEmpty();
        }).get());
    }
    void invalidCredentialsAreRejected() {
        QVERIFY(std::async(std::launch::async, [] {
            return !lotus_sync::CredentialStore::store(server, vault, token + '\n')
                && !lotus_sync::CredentialStore::store(server, {}, token)
                && lotus_sync::CredentialStore::load("file:///tmp/vault", vault).isEmpty();
        }).get());
        qputenv("LOTUS_CREDENTIAL_TEST_MODE", "invalid-utf8");
        QVERIFY(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::load(server, vault).isEmpty();
        }).get());
    }
    void applicationThreadNeverBlocks() {
        QElapsedTimer elapsed;
        elapsed.start();
        qputenv("LOTUS_CREDENTIAL_TEST_MODE", "timeout");
        QVERIFY(!lotus_sync::CredentialStore::store(server, vault, token));
        QVERIFY(lotus_sync::CredentialStore::load(server, vault).isEmpty());
        QVERIFY(elapsed.elapsed() < 1000);
    }
    void subprocessHasDeadline() {
        QElapsedTimer elapsed;
        elapsed.start();
        qputenv("LOTUS_CREDENTIAL_TEST_MODE", "timeout");
        QVERIFY(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::load(server, vault).isEmpty();
        }).get());
        QVERIFY(elapsed.elapsed() < 7000);
    }

private:
    QTemporaryDir m_directory;
    QByteArray m_path;
    QByteArray m_mode;
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.value(1) == QStringLiteral("store") || args.value(1) == QStringLiteral("lookup")) {
        return secretTool(args);
    }
    TestCredentials tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "test_credentials.moc"
