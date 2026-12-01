#include "sync/document_handle.hpp"
#include <QtTest>

class TestRustLink : public QObject {
    Q_OBJECT
private slots:
    void qtUtf16SurvivesTheNativeRustBoundary() {
        auto first = lotus_sync::SynchronizedDocument::create(1001);
        const auto text = QString::fromUtf8("Lotus Я😀\n");
        first.applyLocalEdit(0, 0, text.toStdString());
        QCOMPARE(QString::fromStdString(first.getText()), text);
        auto second = lotus_sync::SynchronizedDocument::create(1002);
        second.applyUpdate(first.encodeUpdate());
        QCOMPARE(QString::fromStdString(second.getText()), text);
        QCOMPARE(lotus_core_abi_version(), uint32_t(LOTUS_CORE_ABI_VERSION));
    }
};
QTEST_GUILESS_MAIN(TestRustLink)
#include "test_rust_link.moc"
