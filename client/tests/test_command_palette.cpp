#include <QTest>
#include <QAction>
#include <QDir>
#include <QFile>
#include <QInputDialog>
#include <QTemporaryDir>
#include <QTextBrowser>
#include <QTimer>

#include "core/fuzzy_matcher.hpp"
#include "ui/command_palette.hpp"
#include "ui/main_window.hpp"

class TestCommandPalette : public QObject {
    Q_OBJECT

private slots:
    void testFuzzyMatchBasics();
    void testFuzzyMatchScoringHierarchy();
    void testFuzzyRanking();
    void testPaletteItemActivation();
    void testPickerKeyboardModesAndHighlights();
    void testWorkspacePaletteEntryPoints();
};

void TestCommandPalette::testFuzzyMatchBasics() {
    // Empty pattern matches anything with score 0
    auto r1 = core::FuzzyMatcher::match(QString(), QStringLiteral("Hello World"));
    QVERIFY(r1.matched);
    QCOMPARE(r1.score, 0);

    // Exact match
    auto r2 = core::FuzzyMatcher::match(QStringLiteral("hello"), QStringLiteral("Hello"));
    QVERIFY(r2.matched);
    QCOMPARE(r2.score, 2000);

    // Non-match
    auto r3 = core::FuzzyMatcher::match(QStringLiteral("xyz"), QStringLiteral("Hello World"));
    QVERIFY(!r3.matched);

    // Subsequence match
    auto r4 = core::FuzzyMatcher::match(QStringLiteral("hw"), QStringLiteral("Hello World"));
    QVERIFY(r4.matched);
    QVERIFY(r4.score > 0);
}

void TestCommandPalette::testFuzzyMatchScoringHierarchy() {
    // Exact match > Prefix match > Non-prefix match
    auto exact = core::FuzzyMatcher::match(QStringLiteral("note"), QStringLiteral("note"));
    auto prefix = core::FuzzyMatcher::match(QStringLiteral("note"), QStringLiteral("notebook"));
    auto non_prefix = core::FuzzyMatcher::match(QStringLiteral("note"), QStringLiteral("my_personal_note"));

    QVERIFY(exact.matched);
    QVERIFY(prefix.matched);
    QVERIFY(non_prefix.matched);

    QVERIFY(exact.score > prefix.score);
    QVERIFY(prefix.score > non_prefix.score);

    // Basename prefix should score high for paths
    auto path_base_prefix = core::FuzzyMatcher::match(QStringLiteral("adr"), QStringLiteral("docs/architecture/adr-01.md"));
    auto path_scattered = core::FuzzyMatcher::match(QStringLiteral("adr"), QStringLiteral("docs/a-deep-run.md"));

    QVERIFY(path_base_prefix.matched);
    QVERIFY(path_scattered.matched);
    QVERIFY(path_base_prefix.score > path_scattered.score);
}

void TestCommandPalette::testFuzzyRanking() {
    QList<QString> notes = {
        QStringLiteral("work/meeting-notes.md"),
        QStringLiteral("journal/2026-10-19.md"),
        QStringLiteral("architecture/crdt-design.md"),
        QStringLiteral("todo-list.md"),
        QStringLiteral("notes/general.md")
    };

    auto ranked_crdt = core::FuzzyMatcher::rank(QStringLiteral("crdt"), notes, [](const QString &s) { return s; });
    QVERIFY(!ranked_crdt.isEmpty());
    QCOMPARE(ranked_crdt.first(), QStringLiteral("architecture/crdt-design.md"));

    auto ranked_todo = core::FuzzyMatcher::rank(QStringLiteral("todo"), notes, [](const QString &s) { return s; });
    QVERIFY(!ranked_todo.isEmpty());
    QCOMPARE(ranked_todo.first(), QStringLiteral("todo-list.md"));
}

void TestCommandPalette::testPaletteItemActivation() {
    using Kind = ui::PaletteItem::Kind;
    ui::CommandPalette palette(Kind::Command);
    palette.setItems({
        {Kind::Command, "save_note", "Save Active File", "Ctrl+S"},
        {Kind::Command, "open_vault", "Open Vault", "Ctrl+O"},
        {Kind::Note, "notes/alpha.md", "Alpha Note", "notes"}
    });
    auto *input = palette.findChild<QLineEdit *>("paletteQuery");
    auto *list = palette.findChild<QListWidget *>("paletteResults");
    QVERIFY(input && list);
    QCOMPARE(list->count(), 2);
    QCOMPARE(list->item(0)->text(), QStringLiteral("Save Active File"));
    QCOMPARE(list->item(0)->data(Qt::UserRole).toString(), QStringLiteral("Ctrl+S"));
    QTest::keyClick(input, Qt::Key_Down);
    QTest::keyClick(input, Qt::Key_Return);
    QCOMPARE(palette.result(), int(QDialog::Accepted));
    QVERIFY(palette.selectedItem());
    QCOMPARE(palette.selectedItem()->id, QStringLiteral("open_vault"));
}

void TestCommandPalette::testPickerKeyboardModesAndHighlights() {
    using Kind = ui::PaletteItem::Kind;
    using Activation = ui::CommandPalette::Activation;
    ui::CommandPalette palette(Kind::Note);
    palette.setItems({
        {Kind::Note, "journal/meeting.md", "meeting", "journal", nullptr, true},
        {Kind::Note, "work/meeting.md", "meeting", "work"},
        {Kind::Command, "save", "Save", "Ctrl+S"}
    });
    auto *input = palette.findChild<QLineEdit *>("paletteQuery");
    auto *list = palette.findChild<QListWidget *>("paletteResults");
    QVERIFY(input && list);
    QCOMPARE(list->count(), 1);
    QCOMPARE(list->item(0)->text(), QStringLiteral("journal/meeting"));
    input->setText("wom");
    QCOMPARE(list->count(), 1);
    QCOMPARE(list->item(0)->text(), QStringLiteral("work/meeting"));
    QCOMPARE(list->item(0)->data(Qt::UserRole + 1).toList(), QVariantList({0, 1, 5}));
    QTest::keyClick(input, Qt::Key_Return, Qt::ControlModifier | Qt::AltModifier);
    QCOMPARE(palette.activation(), Activation::OpenRight);
    QCOMPARE(palette.selectedItem()->id, QStringLiteral("work/meeting.md"));

    input->setText("meeting");
    QCOMPARE(list->count(), 2);
    QTest::keyClick(input, Qt::Key_Return, Qt::ControlModifier);
    QCOMPARE(palette.activation(), Activation::NewTab);
    input->setText("New draft");
    QCOMPARE(list->count(), 0);
    QTest::keyClick(input, Qt::Key_Return, Qt::ShiftModifier);
    QCOMPARE(palette.activation(), Activation::Create);
    QCOMPARE(palette.query(), QStringLiteral("New draft"));
    QVERIFY(!palette.selectedItem());
    QTest::keyClick(input, Qt::Key_Escape);
    QCOMPARE(palette.result(), int(QDialog::Rejected));

    QList<int> positions;
    const auto cyrillic = core::FuzzyMatcher::match(QStringLiteral("юд"), QStringLiteral("folder/Юлия День"), &positions);
    QVERIFY(cyrillic.matched);
    QCOMPARE(positions, QList<int>({7, 12}));
}

void TestCommandPalette::testWorkspacePaletteEntryPoints() {
    QTemporaryDir vault;
    QVERIFY(vault.isValid());
    QVERIFY(QDir(vault.path()).mkpath("work"));
    for (const auto &path : {QString("Alpha.md"), QString("work/Alpha.md")}) {
        QFile file(vault.filePath(path));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write("This is a note.\n") > 0);
    }
    ui::MainWindow window(vault.path());
    window.show();

    auto *commands = window.findChild<QAction *>("commandPaletteAction");
    auto *notes = window.findChild<QAction *>("quickSwitcherAction");
    QVERIFY(commands && notes);
    QCOMPARE(commands->shortcut(), QKeySequence("Ctrl+P"));
    QCOMPARE(notes->shortcut(), QKeySequence("Ctrl+K"));
    QVERIFY(window.openFile(vault.filePath("Alpha.md")));
    auto *live = window.findChild<QTextBrowser *>("workspaceLivePreview");
    QVERIFY(live);
    window.activateWindow();
    live->setFocus();
    QVERIFY(QTest::qWaitForWindowActive(&window));

    QStringList commandTitles;
    QTimer::singleShot(0, &window, [&] {
        auto *dialog = window.findChild<QDialog *>("commandPalette");
        if (!dialog) return;
        if (auto *list = dialog->findChild<QListWidget *>("paletteResults"))
            for (int i = 0; i < list->count(); ++i) commandTitles.append(list->item(i)->text());
        dialog->reject();
    });
    QTest::keyClick(live, Qt::Key_P, Qt::ControlModifier);
    QVERIFY(commandTitles.contains("Save"));
    QVERIFY(!commandTitles.contains("Alpha"));
    QTRY_COMPARE(QApplication::focusWidget(), live);

    QString createdName;
    const auto choose = [&](const QString &query, Qt::KeyboardModifiers modifiers, QString *firstResult = nullptr) {
        QTimer::singleShot(0, &window, [&] {
            auto *dialog = window.findChild<QDialog *>("quickSwitcher");
            if (!dialog) return;
            auto *input = dialog->findChild<QLineEdit *>("paletteQuery");
            auto *list = dialog->findChild<QListWidget *>("paletteResults");
            if (!input || !list) { dialog->reject(); return; }
            if (firstResult && list->count() > 0) *firstResult = list->item(0)->text();
            input->setText(query);
            if (modifiers == Qt::ShiftModifier) QTimer::singleShot(0, &window, [&] {
                if (auto *create = window.findChild<QInputDialog *>()) {
                    createdName = create->textValue();
                    create->accept();
                }
            });
            QTest::keyClick(input, Qt::Key_Return, modifiers);
            if (dialog->isVisible()) dialog->reject();
        });
        auto *focused = QApplication::focusWidget();
        if (focused && focused->window() == &window)
            QTest::keyClick(focused, Qt::Key_K, Qt::ControlModifier);
        else
            notes->trigger();
    };
    QString recent;
    choose("Alpha", Qt::ControlModifier, &recent);
    QCOMPARE(recent, QStringLiteral("Alpha"));
    QCOMPARE(window.findChild<QTabWidget *>("workspaceTabs")->count(), 2);
    choose("work/Alpha", Qt::ControlModifier | Qt::AltModifier);
    QCOMPARE(window.editorGroupCount(), 2);
    QCOMPARE(window.editor()->filePath(), vault.filePath("work/Alpha.md"));
    choose("New draft", Qt::ShiftModifier);
    QCOMPARE(createdName, QStringLiteral("New draft"));
    QVERIFY(QFile::exists(vault.filePath("New draft.md")));
    QCOMPARE(window.editor()->filePath(), vault.filePath("New draft.md"));
}

QTEST_MAIN(TestCommandPalette)
#include "test_command_palette.moc"
