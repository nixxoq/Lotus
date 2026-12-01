#include <QTest>
#include <QTemporaryDir>
#include <QFile>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>

#include "core/obsidian_migration.hpp"

class TestMigration : public QObject {
    Q_OBJECT

private slots:
    void testCanMigrateDetection();
    void testNonDestructiveMigration();
    void testPartialAndCorruptConfigs();
};

static QByteArray fileSha256(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return QByteArray();
    return QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha256);
}

void TestMigration::testCanMigrateDetection() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    // Initially no .obsidian
    QVERIFY(!core::ObsidianMigration::canMigrate(temp.path()));

    // Create .obsidian directory
    QDir(temp.path()).mkdir(QStringLiteral(".obsidian"));
    QVERIFY(core::ObsidianMigration::canMigrate(temp.path()));
}

void TestMigration::testNonDestructiveMigration() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QString vault = temp.path();

    QDir(vault).mkdir(QStringLiteral(".obsidian"));

    // Write app.json
    QString app_json = QStringLiteral(
        "{\n"
        "  \"attachmentFolderPath\": \"assets\",\n"
        "  \"newFileFolderPath\": \"inbox\",\n"
        "  \"livePreview\": true,\n"
        "  \"showLineNumber\": true,\n"
        "  \"spellcheck\": false,\n"
        "  \"userIgnoreFilters\": [\"node_modules/\", \".git/\"]\n"
        "}"
    );
    QString app_path = vault + QStringLiteral("/.obsidian/app.json");
    {
        QFile f(app_path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(app_json.toUtf8());
        f.close();
    }

    // Write hotkeys.json
    QString hotkeys_json = QStringLiteral(
        "{\n"
        "  \"editor:save-file\": [{\"modifiers\": [\"Mod\"], \"key\": \"S\"}],\n"
        "  \"editor:toggle-source\": [{\"modifiers\": [\"Mod\"], \"key\": \"E\"}],\n"
        "  \"graph:open\": [{\"modifiers\": [\"Mod\"], \"key\": \"G\"}]\n"
        "}"
    );
    QString hotkeys_path = vault + QStringLiteral("/.obsidian/hotkeys.json");
    {
        QFile f(hotkeys_path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(hotkeys_json.toUtf8());
        f.close();
    }

    // Compute checksums before migration
    QByteArray app_hash_before = fileSha256(app_path);
    QByteArray hotkeys_hash_before = fileSha256(hotkeys_path);
    QVERIFY(!app_hash_before.isEmpty());
    QVERIFY(!hotkeys_hash_before.isEmpty());

    // Execute migration
    core::MigrationReport report = core::ObsidianMigration::migrate(vault);

    QVERIFY(report.success);
    QCOMPARE(report.preferences_imported, 6);
    QCOMPARE(report.hotkeys_imported, 3);
    QVERIFY(report.warnings.isEmpty());

    // Check .lotus/settings.json was created and has proper content
    QString settings_path = vault + QStringLiteral("/.lotus/settings.json");
    QVERIFY(QFile::exists(settings_path));

    QFile sf(settings_path);
    QVERIFY(sf.open(QIODevice::ReadOnly));
    QJsonDocument doc = QJsonDocument::fromJson(sf.readAll());
    sf.close();

    QVERIFY(doc.isObject());
    QJsonObject root = doc.object();
    QCOMPARE(root[QStringLiteral("migrated_from")].toString(), QStringLiteral("obsidian"));

    QJsonObject prefs = root[QStringLiteral("vault_preferences")].toObject();
    QCOMPARE(prefs[QStringLiteral("attachment_folder")].toString(), QStringLiteral("assets"));
    QCOMPARE(prefs[QStringLiteral("new_file_folder")].toString(), QStringLiteral("inbox"));
    QCOMPARE(prefs[QStringLiteral("live_preview")].toBool(), true);
    QCOMPARE(prefs[QStringLiteral("spellcheck")].toBool(), false);

    QJsonObject hotkeys = root[QStringLiteral("hotkeys")].toObject();
    QCOMPARE(hotkeys[QStringLiteral("save")].toString(), QStringLiteral("Ctrl+S"));
    QCOMPARE(hotkeys[QStringLiteral("toggle_preview")].toString(), QStringLiteral("Ctrl+E"));
    QCOMPARE(hotkeys[QStringLiteral("toggle_graph")].toString(), QStringLiteral("Ctrl+G"));

    // NON-DESTRUCTIVE CHECK:
    // Assert original .obsidian files have identical hashes to before migration
    QByteArray app_hash_after = fileSha256(app_path);
    QByteArray hotkeys_hash_after = fileSha256(hotkeys_path);
    QCOMPARE(app_hash_before, app_hash_after);
    QCOMPARE(hotkeys_hash_before, hotkeys_hash_after);
}

void TestMigration::testPartialAndCorruptConfigs() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QString vault = temp.path();

    QDir(vault).mkdir(QStringLiteral(".obsidian"));

    // Write invalid JSON to app.json
    QString app_path = vault + QStringLiteral("/.obsidian/app.json");
    {
        QFile f(app_path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("NOT VALID JSON {{{{");
        f.close();
    }

    // Execute migration - should not crash, should record warning
    core::MigrationReport report = core::ObsidianMigration::migrate(vault);
    QVERIFY(report.success);
    QVERIFY(!report.warnings.isEmpty());

    // Target .lotus/settings.json should still be valid JSON
    QString settings_path = vault + QStringLiteral("/.lotus/settings.json");
    QVERIFY(QFile::exists(settings_path));
}

QTEST_MAIN(TestMigration)
#include "test_migration.moc"
