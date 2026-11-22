#include <QTest>
#include <QSignalSpy>
#include <QCoreApplication>
#include <QDir>

#include "plugin/plugin_manager.hpp"

class TestPlugin : public QObject {
    Q_OBJECT

private slots:
    void testPluginLifecycleAndMetadata();
    void testHostContextCallbacks();
    void testCommandRegistrationAndExecution();
    void testUnloadingAndCleanup();
    void testInvalidPluginLoading();
};

#ifndef SAMPLE_PLUGIN_PATH
#define SAMPLE_PLUGIN_PATH "./libsample_plugin.so"
#endif

void TestPlugin::testPluginLifecycleAndMetadata() {
    plugin::PluginManager manager;
    manager.setVaultRoot(QStringLiteral("/test/vault"));

    QString err;
    bool ok = manager.loadPlugin(QStringLiteral(SAMPLE_PLUGIN_PATH), &err);
    QVERIFY2(ok, qPrintable(err));

    QVERIFY(manager.isPluginLoaded(QStringLiteral("sample.wordcounter")));

    auto plugins = manager.loadedPlugins();
    QCOMPARE(plugins.size(), 1);

    const auto &meta = plugins.first();
    QCOMPARE(meta.id, QStringLiteral("sample.wordcounter"));
    QCOMPARE(meta.name, QStringLiteral("Sample Word Counter"));
    QCOMPARE(meta.version, QStringLiteral("1.0.0"));
    QCOMPARE(meta.author, QStringLiteral("Knowledge Base Team"));
}

void TestPlugin::testHostContextCallbacks() {
    plugin::PluginManager manager;
    manager.setVaultRoot(QStringLiteral("/my/notes/vault"));
    manager.setActiveNote(QStringLiteral("Folder/Note.md"), QStringLiteral("Hello from note"));

    QSignalSpy log_spy(&manager, &plugin::PluginManager::logMessage);

    QString err;
    QVERIFY(manager.loadPlugin(QStringLiteral(SAMPLE_PLUGIN_PATH), &err));

    // Plugin initialization emits log messages via host API
    QVERIFY(!log_spy.isEmpty());
    bool found_init_log = false;
    for (int i = 0; i < log_spy.size(); ++i) {
        QString msg = log_spy.at(i).at(1).toString();
        if (msg.contains(QStringLiteral("Sample plugin registered command"))) {
            found_init_log = true;
            break;
        }
    }
    QVERIFY(found_init_log);
}

void TestPlugin::testCommandRegistrationAndExecution() {
    plugin::PluginManager manager;
    QString err;
    QVERIFY(manager.loadPlugin(QStringLiteral(SAMPLE_PLUGIN_PATH), &err));

    auto cmds = manager.registeredCommands();
    QCOMPARE(cmds.size(), 1);

    const auto &cmd = cmds.first();
    QCOMPARE(cmd.plugin_id, QStringLiteral("sample.wordcounter"));
    QCOMPARE(cmd.command_id, QStringLiteral("sample.count_words"));
    QCOMPARE(cmd.title, QStringLiteral("Count Words in Active Note"));
    QVERIFY(cmd.callback != nullptr);

    // Execute the callback
    QSignalSpy log_spy(&manager, &plugin::PluginManager::logMessage);
    cmd.callback();

    // Verify callback was invoked inside plugin
    bool invoked_log = false;
    for (int i = 0; i < log_spy.size(); ++i) {
        QString msg = log_spy.at(i).at(1).toString();
        if (msg.contains(QStringLiteral("Word count command invoked"))) {
            invoked_log = true;
            break;
        }
    }
    QVERIFY(invoked_log);
}

void TestPlugin::testUnloadingAndCleanup() {
    plugin::PluginManager manager;
    QString err;
    QVERIFY(manager.loadPlugin(QStringLiteral(SAMPLE_PLUGIN_PATH), &err));
    QCOMPARE(manager.loadedPlugins().size(), 1);
    QCOMPARE(manager.registeredCommands().size(), 1);

    QSignalSpy unload_spy(&manager, &plugin::PluginManager::pluginUnloaded);
    bool ok = manager.unloadPlugin(QStringLiteral("sample.wordcounter"));
    QVERIFY(ok);

    QCOMPARE(unload_spy.size(), 1);
    QCOMPARE(unload_spy.first().first().toString(), QStringLiteral("sample.wordcounter"));

    // Verify unloaded state
    QVERIFY(!manager.isPluginLoaded(QStringLiteral("sample.wordcounter")));
    QVERIFY(manager.loadedPlugins().isEmpty());
    QVERIFY(manager.registeredCommands().isEmpty());
}

void TestPlugin::testInvalidPluginLoading() {
    plugin::PluginManager manager;
    QString err;

    // Non-existent path
    bool ok = manager.loadPlugin(QStringLiteral("/path/does/not/exist.so"), &err);
    QVERIFY(!ok);
    QVERIFY(!err.isEmpty());
}

QTEST_MAIN(TestPlugin)
#include "test_plugin.moc"
