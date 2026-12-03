#include "sync/credential_store.hpp"
#include "sync/invite_link.hpp"
#include <QUrlQuery>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>
#include <cstdio>
#include <future>
#include <memory>

namespace {
const QString server = QStringLiteral("HTTPS://EXAMPLE.COM:443/api/ignored?x=1#fragment");
const QString vault = QStringLiteral("vault-one");
const QString token = QStringLiteral("secret-$();&-кириллица ");
}

class TestCredentials : public QObject {
    Q_OBJECT

private slots:
    void init() {
        m_path = qgetenv("PATH");
        m_dataDir = qgetenv("LOTUS_DATA_DIR");
        m_directory = std::make_unique<QTemporaryDir>();
        QVERIFY(m_directory->isValid());
#ifdef Q_OS_WIN
        qputenv("LOTUS_DATA_DIR", m_directory->path().toUtf8());
#else
        qputenv("PATH", m_directory->path().toUtf8());
#endif
    }
    void cleanup() {
        qputenv("PATH", m_path);
        if (m_dataDir.isNull()) qunsetenv("LOTUS_DATA_DIR");
        else qputenv("LOTUS_DATA_DIR", m_dataDir);
        m_directory.reset();
    }
#ifdef Q_OS_WIN
    void storeUsesStdinAndCanonicalOrigin() {
        QVERIFY(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::store(server, vault, token);
        }).get());
        QCOMPARE(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::load(server, vault);
        }).get(), token);
    }
    void loadPreservesTokenBytes() {
        QVERIFY(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::store(server, vault, token);
        }).get());
        QCOMPARE(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::load(server, vault);
        }).get(), token);
    }
    void vaultAndServerIsolation() {
        QVERIFY(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::store(server, vault, token)
                && lotus_sync::CredentialStore::load(server, "other-vault").isEmpty()
                && lotus_sync::CredentialStore::load("https://other.example", vault).isEmpty()
                && lotus_sync::CredentialStore::load("http://example.com", vault).isEmpty()
                && lotus_sync::CredentialStore::load("https://example.com:444", vault).isEmpty();
        }).get());
    }
    void credentialsAreScopedToTheAccount() {
        QVERIFY(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::store(server, vault, token, "alice")
                && lotus_sync::CredentialStore::load(server, vault, "alice") == token
                && lotus_sync::CredentialStore::load(server, vault, "bob").isEmpty()
                && lotus_sync::CredentialStore::load(server, vault).isEmpty();
        }).get());
    }
#endif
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
#ifndef Q_OS_WIN
        QVERIFY(std::async(std::launch::async, [] {
            return !lotus_sync::CredentialStore::store(server, vault, token)
                && lotus_sync::CredentialStore::load(server, vault).isEmpty();
        }).get());
#endif
    }
    void invalidCredentialsAreRejected() {
        QVERIFY(std::async(std::launch::async, [] {
            return !lotus_sync::CredentialStore::store(server, vault, token + '\n')
                && !lotus_sync::CredentialStore::store(server, {}, token)
                && lotus_sync::CredentialStore::load("file:///tmp/vault", vault).isEmpty();
        }).get());
    }
    void applicationThreadNeverBlocks() {
        QElapsedTimer elapsed;
        elapsed.start();
        QVERIFY(!lotus_sync::CredentialStore::store(server, vault, token));
        QVERIFY(lotus_sync::CredentialStore::load(server, vault).isEmpty());
        QVERIFY(elapsed.elapsed() < 1000);
    }

private:
    std::unique_ptr<QTemporaryDir> m_directory;
    QByteArray m_path;
    QByteArray m_dataDir;
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    TestCredentials tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "test_credentials.moc"
