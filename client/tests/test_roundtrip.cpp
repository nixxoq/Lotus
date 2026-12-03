#include <QtTest>
#include <QCryptographicHash>
#include <QFile>
#include <QTemporaryDir>
#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include "core/byte_preservation.hpp"
#include "core/atomic_file.hpp"
#include "core/vault.hpp"
#include "editor/markdown_editor.hpp"
#include "sync/document_handle.hpp"

class TestRoundtrip : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void testNoOpRoundTripFidelity();
    void testEditedSerializationBOM();
    void testEditedSerializationCRLF();
    void testMixedLineEndingsNormalization();
    void testInvalidUtf8ReadOnly();
    void testAtomicSavePreservesPermissions();
    void testAtomicSaveRejectsSymlinks();
    void testExplicitTrailingNewlines_data();
    void testExplicitTrailingNewlines();
    void testVaultRejectsUnsafePaths();
    void testVaultUnicodeCollisions();
    void testDocumentCommitRollback();
    void testIncrementalUnicodeReplacement();

private:
    QString copyFixtureToTemp(const QString &fixture_name);
    QByteArray fileHash(const QString &path);

    QTemporaryDir m_temp_dir;
    QString m_fixtures_dir;
};

void TestRoundtrip::initTestCase() {
    QVERIFY(m_temp_dir.isValid());
    // Point to fixtures directory in source tree
    m_fixtures_dir = QStringLiteral(TEST_FIXTURES_DIR);
    QVERIFY(QDir(m_fixtures_dir).exists());
}

QString TestRoundtrip::copyFixtureToTemp(const QString &fixture_name) {
    QString src = m_fixtures_dir + QLatin1Char('/') + fixture_name;
    QString dst = m_temp_dir.path() + QLatin1Char('/') + fixture_name;
    if (QFile::exists(dst)) {
        QFile::remove(dst);
    }
    bool copied = QFile::copy(src, dst);
    if (!copied) {
        qWarning() << "Failed to copy fixture" << src << "to" << dst;
    }
    return dst;
}

QByteArray TestRoundtrip::fileHash(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QByteArray();
    return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256);
}

void TestRoundtrip::testNoOpRoundTripFidelity() {
    QStringList fixtures = {
        QStringLiteral("fixture_crlf.md"),
        QStringLiteral("fixture_bom.md"),
        QStringLiteral("fixture_unicode_accents.md")
    };

    for (const QString &fixture : fixtures) {
        QString test_file = copyFixtureToTemp(fixture);
        QByteArray original_hash = fileHash(test_file);
        QVERIFY(!original_hash.isEmpty());

        editor::MarkdownEditor editor;
        QVERIFY(editor.openFile(test_file));
        QVERIFY(!editor.isReadOnlyWarning());
        QCOMPARE(editor.document()->isModified(), false);

        // Save without edits
        QVERIFY(editor.saveFile());

        QByteArray saved_hash = fileHash(test_file);
        QCOMPARE(saved_hash, original_hash); // Bit-for-bit identical!
    }
}

void TestRoundtrip::testEditedSerializationBOM() {
    QString test_file = copyFixtureToTemp(QStringLiteral("fixture_bom.md"));
    editor::MarkdownEditor editor;
    QVERIFY(editor.openFile(test_file));

    core::FileEncodingInfo info = editor.encodingInfo();
    QVERIFY(info.has_utf8_bom);
    QVERIFY(info.has_trailing_newline);

    // Edit text
    QTextCursor cursor_bom = editor.textCursor();
    cursor_bom.movePosition(QTextCursor::End);
    cursor_bom.insertText(QStringLiteral("Added test line\n"));
    QCOMPARE(editor.document()->isModified(), true);

    QVERIFY(editor.saveFile());

    QFile file(test_file);
    QVERIFY(file.open(QIODevice::ReadOnly));
    QByteArray bytes = file.readAll();
    file.close();

    // Verify BOM exists at start
    QVERIFY(bytes.startsWith("\xEF\xBB\xBF"));
    // Verify trailing newline exists
    QVERIFY(bytes.endsWith('\n'));
}

void TestRoundtrip::testEditedSerializationCRLF() {
    QString test_file = copyFixtureToTemp(QStringLiteral("fixture_crlf.md"));
    editor::MarkdownEditor editor;
    QVERIFY(editor.openFile(test_file));

    core::FileEncodingInfo info = editor.encodingInfo();
    QCOMPARE(info.line_ending, core::LineEnding::CRLF);
    QCOMPARE(info.predominant_line_ending, core::LineEnding::CRLF);
    QCOMPARE(info.has_trailing_newline, false);

    // Edit text
    QTextCursor cursor_crlf = editor.textCursor();
    cursor_crlf.movePosition(QTextCursor::End);
    cursor_crlf.insertText(QStringLiteral("\nNew CRLF item"));
    QCOMPARE(editor.document()->isModified(), true);
    QVERIFY(editor.saveFile());

    QFile file(test_file);
    QVERIFY(file.open(QIODevice::ReadOnly));
    QByteArray bytes = file.readAll();
    file.close();

    // Verify CRLF used throughout
    QVERIFY(bytes.contains("\r\n"));
    // Verify no trailing newline since original had none
    QVERIFY(!bytes.endsWith('\n') && !bytes.endsWith('\r'));
}

void TestRoundtrip::testMixedLineEndingsNormalization() {
    QString test_file = copyFixtureToTemp(QStringLiteral("fixture_mixed_endings.md"));
    editor::MarkdownEditor editor;
    QVERIFY(editor.openFile(test_file));

    core::FileEncodingInfo info = editor.encodingInfo();
    QCOMPARE(info.line_ending, core::LineEnding::Mixed);
    // Fixture has 3 CRLF and 1 LF -> predominant must be CRLF
    QCOMPARE(info.predominant_line_ending, core::LineEnding::CRLF);
    QCOMPARE(info.crlf_count, 3UL);
    QCOMPARE(info.lf_count, 1UL);

    QVERIFY(info.status_description.contains("Mixed line endings detected (3 CRLF, 1 LF, 0 CR) -> will normalize to CRLF on edit"));

    // Modify text
    QTextCursor cursor_mixed = editor.textCursor();
    cursor_mixed.movePosition(QTextCursor::End);
    cursor_mixed.insertText(QStringLiteral("\nAppended line"));
    QCOMPARE(editor.document()->isModified(), true);
    QVERIFY(editor.saveFile());

    // Read back and re-analyze
    QFile file(test_file);
    QVERIFY(file.open(QIODevice::ReadOnly));
    QByteArray saved_bytes = file.readAll();
    file.close();

    core::FileEncodingInfo saved_info = core::BytePreservation::analyze(saved_bytes);
    // Should now be uniform CRLF!
    QCOMPARE(saved_info.line_ending, core::LineEnding::CRLF);
    QCOMPARE(saved_info.lf_count, 0UL);
}

void TestRoundtrip::testInvalidUtf8ReadOnly() {
    QString test_file = copyFixtureToTemp(QStringLiteral("fixture_invalid_utf8.bin"));
    QByteArray original_hash = fileHash(test_file);

    editor::MarkdownEditor editor;
    QVERIFY(editor.openFile(test_file));

    QVERIFY(editor.isReadOnlyWarning());
    QVERIFY(editor.isReadOnly());
    QVERIFY(!editor.warningMessage().isEmpty());

    // Attempting to save should fail and refuse
    QCOMPARE(editor.saveFile(), false);

    // Original file must be 100% untouched
    QCOMPARE(fileHash(test_file), original_hash);
}

void TestRoundtrip::testAtomicSavePreservesPermissions() {
#ifdef Q_OS_WIN
    QSKIP("POSIX permission bits are tested on Linux; Windows DACL inheritance is tested in test_windows_storage");
#else
    QString test_file = copyFixtureToTemp(QStringLiteral("fixture_bom.md"));

    // Set specific mode: 0640 (rw-r-----)
    QByteArray path_local = test_file.toLocal8Bit();
    chmod(path_local.constData(), 0640);

    struct stat st_before;
    stat(path_local.constData(), &st_before);
    mode_t mode_before = st_before.st_mode & 0777;
    QCOMPARE(mode_before, static_cast<mode_t>(0640));

    editor::MarkdownEditor editor;
    QVERIFY(editor.openFile(test_file));
    editor.setPlainText(editor.toPlainText() + QStringLiteral("Modified for permission check\n"));
    QVERIFY(editor.saveFile());

    struct stat st_after;
    stat(path_local.constData(), &st_after);
    mode_t mode_after = st_after.st_mode & 0777;

    QCOMPARE(mode_after, static_cast<mode_t>(0640));
#endif
}

void TestRoundtrip::testAtomicSaveRejectsSymlinks() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString target = directory.filePath(QStringLiteral("target.md"));
    const QString link = directory.filePath(QStringLiteral("link.md"));
    QVERIFY(core::AtomicFile::writeAtomic(target, QByteArray("original")).success);
#ifdef Q_OS_WIN
    const DWORD linkFlags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (!CreateSymbolicLinkW(QDir::toNativeSeparators(link).toStdWString().c_str(),
                             QDir::toNativeSeparators(target).toStdWString().c_str(), linkFlags)) {
        QSKIP("NTFS symlink creation requires Developer Mode or SeCreateSymbolicLinkPrivilege");
    }
#else
    QVERIFY(QFile::link(target, link));
#endif
    const auto result = core::AtomicFile::writeAtomic(link, QByteArray("replacement"));
    QVERIFY(!result.success);
    QVERIFY(!result.error_message.isEmpty());
    QVERIFY(QFileInfo(link).isSymLink());
    QFile file(target);
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), QByteArray("original"));
}

void TestRoundtrip::testExplicitTrailingNewlines_data() {
    QTest::addColumn<QByteArray>("original");
    QTest::addColumn<QString>("edited");
    QTest::addColumn<QByteArray>("expected");
    QTest::newRow("add-two") << QByteArray("first") << QStringLiteral("first\n\n") << QByteArray("first\n\n");
    QTest::newRow("remove-last") << QByteArray("first\n") << QStringLiteral("first") << QByteArray("first");
    QTest::newRow("clear") << QByteArray("first\n") << QString() << QByteArray();
    QTest::newRow("bom-crlf") << QByteArray("\xEF\xBB\xBF" "first\r\nsecond")
        << QStringLiteral("first\nsecond\n\n") << QByteArray("\xEF\xBB\xBF" "first\r\nsecond\r\n\r\n");
}

void TestRoundtrip::testExplicitTrailingNewlines() {
    QFETCH(QByteArray, original);
    QFETCH(QString, edited);
    QFETCH(QByteArray, expected);
    const auto encoding = core::BytePreservation::analyze(original);
    QCOMPARE(core::BytePreservation::serializeEdited(edited, encoding), expected);
    const QString path = m_temp_dir.filePath(QStringLiteral("explicit-newlines.md"));
    QVERIFY(core::AtomicFile::writeAtomic(path, original).success);
    editor::MarkdownEditor editor;
    QVERIFY(editor.openFile(path));
    editor.selectAll();
    editor.insertPlainText(edited);
    QVERIFY(editor.saveFile());
    QFile saved(path);
    QVERIFY(saved.open(QIODevice::ReadOnly));
    QCOMPARE(saved.readAll(), expected);
}

void TestRoundtrip::testVaultRejectsUnsafePaths() {
    QTemporaryDir root;
    QTemporaryDir outside;
    QVERIFY(root.isValid());
    QVERIFY(outside.isValid());
    core::Vault vault(root.path());
    QVERIFY(vault.isOpen());
    QCOMPARE(vault.absolutePath(QStringLiteral("folder/note.md")), root.filePath(QStringLiteral("folder/note.md")));
    for (const QString &path : {QStringLiteral("../escape.md"), QStringLiteral("a/../../escape.md"),
                               QStringLiteral("/tmp/escape.md"), QStringLiteral("C:/escape.md"),
                               QStringLiteral(".lotus/sync_config.json")}) {
        QVERIFY2(vault.absolutePath(path).isEmpty(), qPrintable(path));
    }
    QVERIFY(vault.relativePath(root.path() + QStringLiteral("-sibling/note.md")).isEmpty());
    QVERIFY(core::AtomicFile::writeAtomic(outside.filePath(QStringLiteral("external.md")), QByteArray("outside")).success);
#ifdef Q_OS_WIN
    const DWORD dirFlags = SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (CreateSymbolicLinkW(QDir::toNativeSeparators(root.filePath(QStringLiteral("link"))).toStdWString().c_str(),
                            QDir::toNativeSeparators(outside.path()).toStdWString().c_str(), dirFlags)) {
        QVERIFY(vault.absolutePath(QStringLiteral("link/note.md")).isEmpty());
    }
    const DWORD fileFlags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (CreateSymbolicLinkW(QDir::toNativeSeparators(root.filePath(QStringLiteral("linked.md"))).toStdWString().c_str(),
                            QDir::toNativeSeparators(outside.filePath(QStringLiteral("external.md"))).toStdWString().c_str(), fileFlags)) {
        QVERIFY(vault.absolutePath(QStringLiteral("linked.md")).isEmpty());
        QVERIFY(!vault.scanMarkdownFiles().contains(QStringLiteral("linked.md")));
    }
#else
    QVERIFY(QFile::link(outside.path(), root.filePath(QStringLiteral("link"))));
    QVERIFY(vault.absolutePath(QStringLiteral("link/note.md")).isEmpty());
    QVERIFY(QFile::link(outside.filePath(QStringLiteral("external.md")), root.filePath(QStringLiteral("linked.md"))));
    QVERIFY(vault.absolutePath(QStringLiteral("linked.md")).isEmpty());
    QVERIFY(!vault.scanMarkdownFiles().contains(QStringLiteral("linked.md")));
#endif
}

void TestRoundtrip::testVaultUnicodeCollisions() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QString nfc = QString::fromUtf8("café.md");
    const QString nfd = nfc.normalized(QString::NormalizationForm_D);
    QVERIFY(core::AtomicFile::writeAtomic(root.filePath(nfd), QByteArray("decomposed")).success);
    core::Vault vault(root.path());
    QCOMPARE(vault.absolutePath(nfc), root.filePath(nfd));
    QCOMPARE(vault.relativePath(root.filePath(nfd)), nfc);
    QVERIFY(core::AtomicFile::writeAtomic(root.filePath(nfc), QByteArray("composed")).success);
    QVERIFY(vault.absolutePath(nfc).isEmpty());
    QVERIFY(vault.absolutePath(nfd).isEmpty());
    QVERIFY(vault.scanMarkdownFiles().isEmpty());
}

void TestRoundtrip::testDocumentCommitRollback() {
    auto document = lotus_sync::SynchronizedDocument::create(201);
    document.insertText("default", 0, "Текст😀");
    const auto original = document.encodeUpdate();
    QVERIFY(!document.mutateAndCommit([](lotus_sync::SynchronizedDocument &candidate) {
        candidate.insertText("default", candidate.getTextLength(), " lost");
        return false;
    }));
    QCOMPARE(document.encodeUpdate(), original);
    QVERIFY_EXCEPTION_THROWN(document.mutateAndCommit([](lotus_sync::SynchronizedDocument &candidate) -> bool {
        candidate.deleteText("default", 0, candidate.getTextLength());
        throw std::runtime_error("persistence failed");
    }), std::runtime_error);
    QCOMPARE(document.encodeUpdate(), original);
    QVERIFY(document.mutateAndCommit([](lotus_sync::SynchronizedDocument &candidate) {
        candidate.insertText("default", candidate.getTextLength(), " сохранён");
        return true;
    }));
    QCOMPARE(document.clientId(), uint64_t(201));
    QCOMPARE(document.getText(), std::string("Текст😀 сохранён"));
}

void TestRoundtrip::testIncrementalUnicodeReplacement() {
    auto first = lotus_sync::SynchronizedDocument::create(202);
    auto second = lotus_sync::SynchronizedDocument::create(203);
    first.insertText("default", 0, "Привет😀 мир!");
    second.applyUpdate(first.encodeUpdate());
    const auto first_delta = first.replaceText("Добрый Привет😀 мир!");
    const auto second_delta = second.replaceText("Привет😀 мир! Пока");
    first.applyUpdate(second_delta);
    second.applyUpdate(first_delta);
    QCOMPARE(first.getText(), std::string("Добрый Привет😀 мир! Пока"));
    QCOMPARE(first.getText(), second.getText());
    const auto emoji_delta = first.replaceText("Добрый Привет😃 мир! Пока");
    second.applyUpdate(emoji_delta);
    QCOMPARE(second.getText(), std::string("Добрый Привет😃 мир! Пока"));
    QVERIFY(first.replaceText(first.getText()).empty());
    const auto snapshot = first.encodeUpdate();
    QVERIFY_EXCEPTION_THROWN(first.replaceText(std::string_view("\xFF", 1)), lotus_sync::LotusCoreException);
    QCOMPARE(first.encodeUpdate(), snapshot);
}

QTEST_MAIN(TestRoundtrip)
#include "test_roundtrip.moc"
