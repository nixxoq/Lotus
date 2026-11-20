#include <QtTest>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QFile>

#include "editor/markdown_editor.hpp"
#include "core/atomic_file.hpp"

class TestWatcher : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void testExternalModificationAutoReload();
    void testUnsavedEditConflictDetection();
    void testExternalDeletionDetection();
    void testInternalSaveNoFalseConflict();

private:
    QString createTempFile(const QString &filename, const QByteArray &content);
    QTemporaryDir m_temp_dir;
};

void TestWatcher::initTestCase() {
    QVERIFY(m_temp_dir.isValid());
}

QString TestWatcher::createTempFile(const QString &filename, const QByteArray &content) {
    QString path = m_temp_dir.path() + QLatin1Char('/') + filename;
    QFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        file.write(content);
        file.close();
    }
    return path;
}

void TestWatcher::testExternalModificationAutoReload() {
    QString path = createTempFile(QStringLiteral("test_reload.md"), "# Initial Content\n");

    editor::MarkdownEditor editor;
    QVERIFY(editor.openFile(path));
    QCOMPARE(editor.document()->isModified(), false);
    QCOMPARE(editor.toPlainText(), QStringLiteral("# Initial Content\n"));

    // Modify file externally on disk
    QThread::msleep(50); // Ensure timestamp / sequence difference
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Append));
        file.write("Appended externally.\n");
        file.close();
    }

    // Wait for QFileSystemWatcher event to trigger
    QTRY_COMPARE_WITH_TIMEOUT(editor.toPlainText(), QStringLiteral("# Initial Content\nAppended externally.\n"), 1000);
    QCOMPARE(editor.document()->isModified(), false);
}

void TestWatcher::testUnsavedEditConflictDetection() {
    QString path = createTempFile(QStringLiteral("test_conflict.md"), "Line 1\nLine 2\n");

    editor::MarkdownEditor editor;
    QVERIFY(editor.openFile(path));

    QSignalSpy conflictSpy(&editor, &editor::MarkdownEditor::externalConflictDetected);

    // Make unsaved edit in editor
    QTextCursor cursor = editor.textCursor();
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(QStringLiteral("Unsaved User Edit\n"));
    QCOMPARE(editor.document()->isModified(), true);

    // Modify file externally on disk
    QThread::msleep(50);
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("External modification on disk\n");
        file.close();
    }

    // Wait for conflict signal
    QTRY_COMPARE_WITH_TIMEOUT(conflictSpy.count(), 1, 1000);
    // Verify user edits were NOT silently overwritten
    QVERIFY(editor.toPlainText().contains(QStringLiteral("Unsaved User Edit")));
}

void TestWatcher::testExternalDeletionDetection() {
    QString path = createTempFile(QStringLiteral("test_delete.md"), "To be deleted\n");

    editor::MarkdownEditor editor;
    QVERIFY(editor.openFile(path));

    QSignalSpy deleteSpy(&editor, &editor::MarkdownEditor::fileDeletedExternally);

    // Delete file externally
    QThread::msleep(50);
    QVERIFY(QFile::remove(path));

    // Wait for deletion signal
    QTRY_COMPARE_WITH_TIMEOUT(deleteSpy.count(), 1, 1000);
}

void TestWatcher::testInternalSaveNoFalseConflict() {
    QString path = createTempFile(QStringLiteral("test_internal_save.md"), "Initial\n");

    editor::MarkdownEditor editor;
    QVERIFY(editor.openFile(path));

    QSignalSpy conflictSpy(&editor, &editor::MarkdownEditor::externalConflictDetected);

    // Make edit and save internally
    QTextCursor cursor = editor.textCursor();
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(QStringLiteral("Internal edit\n"));
    QVERIFY(editor.saveFile());

    // Wait to ensure watcher doesn't falsely fire conflict
    QTest::qWait(200);
    QCOMPARE(conflictSpy.count(), 0);
}

QTEST_MAIN(TestWatcher)
#include "test_watcher.moc"
