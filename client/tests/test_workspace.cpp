#include "ui/main_window.hpp"
#include "ui/live_preview.hpp"
#include "ui/peer_overlay.hpp"
#include "ui/vault_preview.hpp"
#include "index/markdown_parser.hpp"
#include "sync/sync_engine.hpp"
#include <QApplication>
#include <QClipboard>
#include <QCheckBox>
#include <QDialog>
#include <QDate>
#include <QContextMenuEvent>
#include <QInputDialog>
#include <QMenu>
#include <QInputMethodEvent>
#include <QTextTable>
#include <QAbstractTextDocumentLayout>
#include <QMouseEvent>
#include <QToolButton>
#include <QAbstractButton>
#include <QAction>
#include <QFile>
#include <QFileDialog>
#include <QFileSystemModel>
#include <QJsonDocument>
#include <QJsonObject>
#include <QListWidget>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollBar>
#include <QTabBar>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTextBrowser>
#include <QTimer>
#include <QTreeView>
#include <QTreeWidget>

class TestWorkspace : public QObject {
    Q_OBJECT
    static bool write(const QString &path, const QByteArray &bytes) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    }
    static QByteArray read(const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }
    static QList<QTabWidget *> groups(ui::MainWindow &window) {
        return window.findChildren<QTabWidget *>(QStringLiteral("workspaceTabs"));
    }
    static int tabs(ui::MainWindow &window) {
        int count = 0;
        for (auto *group : groups(window)) count += group->count();
        return count;
    }
    static QString stored(ui::MainWindow &window, const QString &path) {
        const auto id = window.changeQueue().getLocalDocumentId(path);
        const auto bytes = window.changeQueue().getDocumentSnapshot(id);
        auto document = kb_sync::SynchronizedDocument::create();
        document.applyUpdate({bytes.begin(), bytes.end()});
        return QString::fromStdString(document.getText());
    }
    static void answer(QMessageBox::StandardButton button) {
        QTimer::singleShot(0, [button] {
            if (auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) dialog->button(button)->click();
        });
    }
    static bool saveAll(ui::MainWindow &window) {
        for (auto *editor : window.findChildren<editor::MarkdownEditor *>())
            if (!editor->filePath().isEmpty() && editor->document()->isModified() && !editor->saveFile()) return false;
        return true;
    }
    static void hoverTableAt(ui::LivePreview *live, const QPoint &point) {
        const auto global = live->viewport()->mapToGlobal(point);
        QMouseEvent event(QEvent::MouseMove, point, global, Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(live->viewport(), &event);
    }

    static void hoverTableGrip(ui::LivePreview *live, int column) {
        QCoreApplication::processEvents();
        const auto *table = live->textCursor().currentTable();
        QVERIFY(table);
        const auto rect = live->document()->documentLayout()->blockBoundingRect(
            table->cellAt(0, column).firstCursorPosition().block());
        const int x = qRound(rect.center().x()) - live->horizontalScrollBar()->value();
        const int y = qFloor(rect.top() - table->format().cellPadding() - table->format().border())
                      - live->verticalScrollBar()->value() - 7;
        hoverTableAt(live, {x, y});
    }

    static void hoverBelowTable(ui::LivePreview *live) {
        QCoreApplication::processEvents();
        const auto *table = live->textCursor().currentTable();
        QVERIFY(table);
        const auto *layout = live->document()->documentLayout();
        const auto first = layout->blockBoundingRect(table->cellAt(0, 0).firstCursorPosition().block());
        const auto last = layout->blockBoundingRect(table->cellAt(0, table->columns() - 1).firstCursorPosition().block());
        qreal bottom = 0;
        for (int column = 0; column < table->columns(); ++column)
            bottom = qMax(bottom, layout->blockBoundingRect(
                table->cellAt(table->rows() - 1, column).lastCursorPosition().block()).bottom());
        const int x = qRound((first.left() + last.right()) / 2) - live->horizontalScrollBar()->value();
        const int y = qFloor(bottom + table->format().cellPadding()) - live->verticalScrollBar()->value() + 8;
        hoverTableAt(live, {x, y});
    }
    static bool commandFromMenu(QWidget *editor, QWidget *viewport, const QStringList &path) {
        bool invoked = false;
        QTimer::singleShot(0, editor, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            for (const auto &name : path) {
                QAction *choice = nullptr;
                if (menu) for (auto *action : menu->actions()) if (action->text() == name) {
                    choice = action;
                    break;
                }
                if (!choice) break;
                if (name == path.last() && !choice->menu()) {
                    choice->trigger();
                    invoked = true;
                    break;
                }
                menu = choice->menu();
            }
            if (auto *popup = QApplication::activePopupWidget()) popup->close();
        });
        QContextMenuEvent event(QContextMenuEvent::Keyboard, {5, 5}, viewport->mapToGlobal(QPoint(5, 5)));
        QApplication::sendEvent(viewport, &event);
        return invoked;
    }

private slots:
    void sourceContextMenuTargetsClickAndUsesOneUndo() {
        QTemporaryDir root;
        const auto path = root.filePath("Menu.md");
        QVERIFY(write(path, "First\nSecond\n"));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(path));
        auto *sourceButton = window.findChild<QToolButton *>("workspaceSource");
        QVERIFY(sourceButton);
        sourceButton->click();
        auto *source = groups(window).first()->findChild<editor::MarkdownEditor *>();
        QVERIFY(source);
        auto cursor = source->textCursor();
        cursor.setPosition(1);
        source->setTextCursor(cursor);
        bool invoked = false;
        QTimer::singleShot(0, &window, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu) return;
            for (auto *action : menu->actions()) if (auto *submenu = action->menu(); submenu && submenu->title() == u"Insert") {
                for (auto *insert : submenu->actions()) if (insert->text() == u"Footnote") {
                    insert->trigger();
                    invoked = true;
                    break;
                }
            }
            menu->close();
        });
        QTextCursor target(source->document());
        target.setPosition(12);
        const auto point = source->cursorRect(target).center();
        QContextMenuEvent request(QContextMenuEvent::Mouse, point, source->viewport()->mapToGlobal(point));
        QApplication::sendEvent(source->viewport(), &request);
        QVERIFY(invoked);
        QCOMPARE(source->toPlainText(), QStringLiteral("First\nSecond[^1]\n\n[^1]: "));
        QCOMPARE(stored(window, "Menu.md"), source->toPlainText());
        source->undo();
        QCOMPARE(source->toPlainText(), QStringLiteral("First\nSecond\n"));
    }

    void editFootnoteMathAndFollowItsLinks() {
        QTemporaryDir root;
        const auto path = root.filePath("Math.md");
        const QByteArray initial("\xEF\xBB\xBF" "😀 Reference[^1].\r\n\r\n"
                                 "[^1]: = $$r^2$$ and **bold**.\r\n    - Kept $x_i$.\r\n"
                                 "\r\n# Following\r\n");
        auto edited = initial;
        edited.replace("r^2", "r^32");
        QVERIFY(write(path, initial));
        {
            ui::MainWindow window(root.path());
            window.show();
            QVERIFY(window.openFile(path));
            auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
            QVERIFY(live);
            window.activateWindow();
            live->setFocus();
            QTRY_VERIFY(live->hasFocus());
            const auto source = window.editor()->toPlainText();
            const auto reference = live->document()->find(QStringLiteral("1"));
            const auto href = reference.charFormat().anchorHref();
            QVERIFY(href.startsWith(u"kb-footnote:"));
            QVERIFY(QMetaObject::invokeMethod(live, "anchorClicked", Qt::DirectConnection, Q_ARG(QUrl, QUrl(href))));
            QCOMPARE(live->sourcePosition(), source.indexOf(u"[^1]:"));
            QCOMPARE(read(path), initial);
            const auto caret = source.indexOf(u"r^2") + 2;
            live->setSourceSelection(caret, caret);
            QVERIFY(live->toPlainText().contains(u"$$r^2$$"));
            const auto bold = live->document()->find(QStringLiteral("bold"));
            QCOMPARE(bold.charFormat().fontWeight(), QFont::Bold);
            QTest::keyClicks(live, "3");
            QVERIFY(window.editor()->toPlainText().contains(u"$$r^32$$"));
            window.editor()->undo();
            QCOMPARE(window.editor()->toPlainText(), source);
            window.editor()->redo();
            QVERIFY(window.editor()->saveFile());
            QCOMPARE(read(path), edited);
            const auto back = live->document()->find(QStringLiteral("↩"));
            const auto returnHref = back.charFormat().anchorHref();
            QVERIFY(returnHref.startsWith(u"kb-footnote:"));
            QVERIFY(QMetaObject::invokeMethod(live, "anchorClicked", Qt::DirectConnection, Q_ARG(QUrl, QUrl(returnHref))));
            QCOMPARE(live->sourcePosition(), source.indexOf(u"[^1]"));
        }
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(path));
        for (auto *button : window.findChildren<QToolButton *>()) {
            if (button->property("workspaceIcon").toString() == u"reading") {
                button->click();
                break;
            }
        }
        auto *reading = window.findChild<QTextBrowser *>("workspaceReading");
        QVERIFY(reading && reading->isVisible());
        QCOMPARE(reading->toPlainText().count(QChar::ObjectReplacementCharacter), 2);
        QCOMPARE(read(path), edited);
    }

    void contextCommandPersistsAndRoundTrips_data() {
        QTest::addColumn<QStringList>("path");
        QTest::addColumn<QString>("sourceText");
        QTest::addColumn<QString>("expected");
        const auto add = [](const char *id, QStringList path, const QString &expected, const QString &input = QStringLiteral("world")) {
            QTest::newRow(id) << path << input << expected;
        };
        add("bold", {"Format", "Bold"}, "**world**");
        add("italic", {"Format", "Italic"}, "*world*");
        add("strike", {"Format", "Strikethrough"}, "~~world~~");
        add("default", {"Format", "Highlight", "Default"}, "==world==");
        for (const auto *color : {"Red", "Orange", "Yellow", "Green", "Blue", "Purple"})
            add(color, {"Format", "Highlight", color},
                QStringLiteral("<mark data-color=\"%1\">world</mark>").arg(QString::fromLatin1(color).toLower()));
        add("code", {"Format", "Code"}, "`world`");
        add("inline-math", {"Format", "Math"}, "$x^2$", "x^2");
        add("comment", {"Format", "Comment"}, "%%world%%");
        add("clear-formatting", {"Format", "Clear formatting"}, QStringLiteral(R"(world \*literal\*)"),
            QStringLiteral(R"(**world** \*literal\*)"));
        add("unordered", {"Paragraph", "Bullet list"}, "- world");
        add("ordered", {"Paragraph", "Numbered list"}, "1. world");
        add("task", {"Paragraph", "Task list"}, "- [ ] world");
        for (int level = 1; level <= 6; ++level)
            add(qPrintable(QStringLiteral("h%1").arg(level)), {"Paragraph", QStringLiteral("Heading %1").arg(level)},
                QString(level, u'#') + QStringLiteral(" world"));
        add("body", {"Paragraph", "Body"}, "world", "### world");
        add("quote", {"Paragraph", "Quote"}, "> world");
        add("footnote", {"Insert", "Footnote"}, "world[^1]\n\n[^1]: ");
        add("table", {"Insert", "Table"}, "| world | Column 2 |\n| --- | --- |\n| | |");
        add("table-literal-pipe", {"Insert", "Table"}, QStringLiteral("| a\\|b\\|c | Column 2 |\n| --- | --- |\n| | |"),
            QStringLiteral("a\\|b|c"));
        add("callout", {"Insert", "Callout"}, "> [!note]\n> world");
        add("rule", {"Insert", "Horizontal rule"}, "world\n\n---");
        add("code-block", {"Insert", "Code block"}, "```\nworld\n```");
        add("display-math", {"Insert", "Math block"}, "$$\nx^2\n$$", "x^2");
        add("empty-table", {"Insert", "Table"}, "|  | Column 2 |\n| --- | --- |\n| | |", {});
        add("empty-callout", {"Insert", "Callout"}, "> [!note]\n> ", {});
        add("empty-code-block", {"Insert", "Code block"}, "```\n\n```", {});
    }

    void contextCommandPersistsAndRoundTrips() {
        QFETCH(QStringList, path);
        QFETCH(QString, sourceText);
        QFETCH(QString, expected);
        QTemporaryDir root;
        const auto file = root.filePath("Command.md");
        QVERIFY(write(file, sourceText.toUtf8()));
        {
            ui::MainWindow window(root.path());
            window.show();
            QVERIFY(window.openFile(file));
            auto *sourceButton = window.findChild<QToolButton *>("workspaceSource");
            QVERIFY(sourceButton);
            sourceButton->click();
            auto *source = groups(window).first()->findChild<editor::MarkdownEditor *>();
            QVERIFY(source);
            auto cursor = source->textCursor();
            cursor.select(QTextCursor::Document);
            source->setTextCursor(cursor);
            QVERIFY(commandFromMenu(source, source->viewport(), path));
            QCOMPARE(source->toPlainText(), expected);
            QCOMPARE(stored(window, "Command.md"), expected);
            source->undo();
            QCOMPARE(source->toPlainText(), sourceText);
            source->redo();
            QCOMPARE(source->toPlainText(), expected);
            QVERIFY(saveAll(window));
        }
        QCOMPARE(read(file), expected.toUtf8());
    }

    void livePreviewRedHighlightSurvivesEditingAndReopen() {
        QTemporaryDir root;
        const auto file = root.filePath("Highlight.md");
        QVERIFY(write(file, "world **next**\n"));
        const auto red = QStringLiteral("<mark data-color=\"red\">");
        {
            ui::MainWindow window(root.path());
            window.show();
            QVERIFY(window.openFile(file));
            auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
            QVERIFY(live);
            live->setFocus();
            live->setSourceSelection(0, 5);
            QVERIFY(commandFromMenu(live, live->viewport(), {"Format", "Highlight", "Red"}));
            QCOMPARE(stored(window, "Highlight.md"), red + u"world</mark> **next**\n");
            QVERIFY(live->toPlainText().startsWith(u"world next"));
            const auto middle = red.size() + 2;
            live->setSourceSelection(middle, middle);
            QTest::keyClicks(live, "X");
            QVERIFY(live->toPlainText().startsWith(u"woXrld next"));
            QVERIFY(saveAll(window));
            QVERIFY(read(file).contains("woXrld</mark>"));
        }
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(file));
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live);
        QVERIFY(live->toPlainText().startsWith(u"woXrld next"));
    }

    void linkCommandsUsePickersAndOneUndo() {
        QTemporaryDir root;
        const auto file = root.filePath("Links.md");
        QVERIFY(write(file, "label\n"));
        QVERIFY(write(root.filePath("Target.md"), "# Target\n"));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(file));
        window.findChild<QToolButton *>("workspaceSource")->click();
        auto *source = groups(window).first()->findChild<editor::MarkdownEditor *>();
        QVERIFY(source);
        const auto select = [&] {
            auto cursor = source->textCursor();
            cursor.setPosition(0);
            cursor.setPosition(5, QTextCursor::KeepAnchor);
            source->setTextCursor(cursor);
        };
        bool usedPicker = false;
        QTimer pickerLoop;
        connect(&pickerLoop, &QTimer::timeout, &window, [&] {
            auto *picker = QApplication::activeModalWidget();
            if (!picker || picker->objectName() != u"noteLinkPicker") return;
            auto *query = picker->findChild<QLineEdit *>("paletteQuery");
            if (!query) return;
            pickerLoop.stop();
            usedPicker = true;
            query->setText(QStringLiteral("Target"));
            QTest::keyClick(query, Qt::Key_Return);
        });
        pickerLoop.start(10);
        select();
        QVERIFY(commandFromMenu(source, source->viewport(), {"Add link"}));
        QTRY_VERIFY(usedPicker);
        QCOMPARE(source->toPlainText(), QStringLiteral("[[Target|label]]\n"));
        source->undo();
        QCOMPARE(source->toPlainText(), QStringLiteral("label\n"));

        QTimer addressLoop;
        connect(&addressLoop, &QTimer::timeout, &window, [&] {
            auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget());
            if (!dialog) return;
            addressLoop.stop();
            dialog->setTextValue(QStringLiteral("https://example.com/a(b)"));
            dialog->accept();
        });
        addressLoop.start(10);
        select();
        QVERIFY(commandFromMenu(source, source->viewport(), {"Add external link"}));
        QTRY_COMPARE(source->toPlainText(), QStringLiteral("[label](<https://example.com/a(b)>)\n"));
        source->undo();
        QCOMPARE(source->toPlainText(), QStringLiteral("label\n"));
    }

    void bookmarkedHeadingReopensAfterRename() {
        QTemporaryDir root;
        const auto original = root.filePath("Before.md");
        QVERIFY(write(original, "# Name\n\nText\n"));
        QVERIFY(write(root.filePath("Other.md"), "Other"));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(original));
        auto *bookmark = window.findChild<QAction *>("bookmarkHeadingAction");
        auto *rename = window.findChild<QAction *>("renameNoteAction");
        auto *list = window.findChild<QListWidget *>("vaultBookmarks");
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(bookmark && rename && list && live);
        live->setSourceSelection(3, 3);
        bookmark->trigger();
        QCOMPARE(list->count(), 1);
        QCOMPARE(list->item(0)->text(), QStringLiteral("Before.md#Name"));
        QTimer::singleShot(0, &window, [] {
            auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget());
            if (!dialog) return;
            dialog->setTextValue(QStringLiteral("After.md"));
            dialog->accept();
        });
        rename->trigger();
        QCOMPARE(list->item(0)->text(), QStringLiteral("After.md#Name"));
        QVERIFY(window.openFile(root.filePath("Other.md")));
        QVERIFY(QMetaObject::invokeMethod(list, "itemActivated", Qt::DirectConnection,
                                         Q_ARG(QListWidgetItem *, list->item(0))));
        QCOMPARE(window.editor()->filePath(), root.filePath("After.md"));
        const auto variants = window.findChildren<ui::LivePreview *>("workspaceLivePreview");
        const auto shown = std::find_if(variants.cbegin(), variants.cend(), [](auto *view) { return view->isVisible(); });
        QVERIFY(shown != variants.cend());
        QCOMPARE((*shown)->sourcePosition(), 2);
    }

    void embeddedNoteRefreshesAfterSourceSave() {
        QTemporaryDir root;
        const auto origin = root.filePath("Origin.md"), detail = root.filePath("Detail.md");
        QVERIFY(write(origin, "Before\n\n![[Detail#Section]]\n"));
        QVERIFY(write(detail, "# Section\n\nOld body\n"));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(origin));
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live);
        QVERIFY(live->toPlainText().contains(u"Old body"));
        QVERIFY(window.openFile(detail));
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QStringLiteral("Updated body\n"));
        QVERIFY(saveAll(window));
        QVERIFY(window.openFile(origin));
        QTRY_VERIFY(live->toPlainText().contains(u"Updated body"));
        QCOMPARE(read(origin), QByteArray("Before\n\n![[Detail#Section]]\n"));
    }

    void dailyNotesTemplatesAndBookmarksSurviveReopen() {
        QTemporaryDir root;
        const auto date = QDate::currentDate().toString("yyyy-MM-dd");
        const auto relative = QStringLiteral("Daily/%1.md").arg(date);
        const auto file = root.filePath(relative);
        QVERIFY(QDir().mkpath(root.filePath(".kb")));
        QVERIFY(write(root.filePath("template.md"), "# {{title}}\n{{date}}\n"));
        QVERIFY(write(root.filePath(".kb/note_organization.json"), R"({"dailyTemplate":"template.md"})"));
        {
            ui::MainWindow window(root.path());
            auto *daily = window.findChild<QAction *>("openDailyNoteAction");
            QVERIFY(daily);
            daily->trigger();
            const auto expected = QStringLiteral("# %1\n%1\n").arg(date);
            QCOMPARE(read(file), expected.toUtf8());
            auto *insertTemplate = window.findChild<QAction *>("insertTemplateAction");
            QVERIFY(insertTemplate);
            auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
            QVERIFY(live);
            live->setSourceSelection(expected.size(), expected.size());
            QTimer::singleShot(0, &window, [] {
                if (auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget())) {
                    dialog->setTextValue(QStringLiteral("template.md"));
                    dialog->accept();
                }
            });
            insertTemplate->trigger();
            QCOMPARE(stored(window, relative), expected + expected);
            groups(window).first()->findChild<editor::MarkdownEditor *>()->undo();
            QCOMPARE(stored(window, relative), expected);
            auto *bookmark = window.findChild<QAction *>("bookmarkNoteAction");
            QVERIFY(bookmark);
            bookmark->trigger();
            QCOMPARE(window.findChild<QListWidget *>("vaultBookmarks")->count(), 1);
            QVERIFY(write(file, "Keep existing file\n"));
            daily->trigger();
            QCOMPARE(read(file), QByteArray("Keep existing file\n"));
        }
        ui::MainWindow window(root.path());
        const auto *list = window.findChild<QListWidget *>("vaultBookmarks");
        QVERIFY(list);
        QCOMPARE(list->count(), 1);
        QCOMPARE(list->item(0)->text(), relative);
    }

    void tableKeyboardAndButtonsUseOneDurableEdit() {
        QTemporaryDir root;
        const auto path = root.filePath("Tables.md");
        const QByteArray initial("| Word | Meaning |\n| :--- | ---: |\n| spine | back |\n## Phrases\n");
        QVERIFY(write(path, initial));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(path));
        auto *live = window.findChild<ui::LivePreview *>();
        QVERIFY(live);
        live->setFocus();
        live->setSourceSelection(initial.indexOf("Word"), initial.indexOf("Word"));
        const int pending = window.changeQueue().pendingCount();
        QTest::keyClick(live, Qt::Key_Return);
        QCOMPARE(live->sourcePosition(), initial.indexOf("spine"));
        QCOMPARE(window.changeQueue().pendingCount(), pending);

        live->setSourceSelection(initial.indexOf("spine") + 2, initial.indexOf("spine") + 2);
        QTest::keyClick(live, Qt::Key_Return, Qt::ShiftModifier);
        QVERIFY(window.editor()->toPlainText().contains("sp<br>ine"));
        QVERIFY(live->document()->toPlainText().contains("sp\nine"));
        QTest::keyClick(live, Qt::Key_Backspace);
        QCOMPARE(window.editor()->toPlainText().toUtf8(), initial);
        QTest::keyClick(live, Qt::Key_Return);
        QCOMPARE(window.editor()->toPlainText().toUtf8(),
                 QByteArray("| Word | Meaning |\n| :--- | ---: |\n| spine | back |\n| | |\n## Phrases\n"));
        QCOMPARE(window.changeQueue().pendingCount(), pending + 3);
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText().toUtf8(), initial);
        window.editor()->redo();
        QVERIFY(window.editor()->toPlainText().contains("| | |\n## Phrases"));
        live->setSourceSelection(initial.indexOf("spine"), initial.indexOf("spine"));

        auto *column = live->findChild<QToolButton *>("tableAddColumn");
        auto *row = live->findChild<QToolButton *>("tableAddRow");
        auto *grip = live->findChild<QToolButton *>("tableColumnGrip");
        QVERIFY(column && row && grip);
        QVERIFY(!live->findChild<QToolButton *>("tableMoveGrip"));
        hoverBelowTable(live);
        QTRY_VERIFY(row->isVisible());
        QVERIFY(!column->isVisible());
        QVERIFY(!grip->isVisible());
        const auto *table = live->textCursor().currentTable();
        QVERIFY(table);
        const auto *layout = live->document()->documentLayout();
        const auto first = layout->blockBoundingRect(table->cellAt(0, 0).firstCursorPosition().block());
        const auto last = layout->blockBoundingRect(table->cellAt(0, 1).firstCursorPosition().block());
        const auto padding = table->format().cellPadding();
        const int left = qFloor(first.left() - padding - table->format().border());
        const int right = qFloor(last.right() + padding);
        const int y = live->cursorRect(live->textCursor()).center().y();
        QVERIFY(qAbs(row->geometry().center().x() - (left + right) / 2) <= 1);
        hoverTableAt(live, {(left + right) / 2, y});
        QVERIFY(!column->isVisible() && !row->isVisible() && !grip->isVisible());
        hoverTableAt(live, {left - 3, y});
        QVERIFY(!column->isVisible() && !row->isVisible() && !grip->isVisible());
        hoverTableAt(live, {right + 4, y});
        QTRY_VERIFY(column->isVisible());
        QCOMPARE(column->geometry().left(), right + 1);
        QTest::mouseMove(column, column->rect().center());
        QVERIFY(column->isVisible());
        if (const auto folder = qEnvironmentVariable("KB_TABLE_QA"); !folder.isEmpty())
            QVERIFY(window.grab().save(folder + "/edge-hover.png"));
        hoverTableAt(live, {(left + right) / 2, y});
        QTRY_VERIFY(!column->isVisible());
        hoverTableAt(live, {right + 4, y});
        QTRY_VERIFY(column->isVisible());
        const int beforeColumn = window.changeQueue().pendingCount();
        QTest::mouseClick(column, Qt::LeftButton);
        QVERIFY(window.editor()->toPlainText().contains("| :--- | ---: | --- |"));
        QVERIFY(window.editor()->toPlainText().contains("| spine | back | |"));
        QCOMPARE(window.changeQueue().pendingCount(), beforeColumn + 1);
        hoverBelowTable(live);
        QTRY_VERIFY(row->isVisible());
        QTest::mouseClick(row, Qt::LeftButton);
        QVERIFY(window.editor()->toPlainText().contains("| | | |\n| | | |\n## Phrases"));
        QCOMPARE(window.changeQueue().pendingCount(), beforeColumn + 2);
        QVERIFY(window.splitEditor(Qt::Horizontal));
        const auto rendered = window.findChildren<ui::LivePreview *>();
        QCOMPARE(rendered.size(), 2);
        QCOMPARE(rendered[0]->toPlainText(), rendered[1]->toPlainText());
        const auto expected = window.editor()->toPlainText().toUtf8();
        QTRY_COMPARE_WITH_TIMEOUT(read(path), expected, 4200);
        QVERIFY(window.openVault(root.path()));
        QVERIFY(window.openFile(path));
        QCOMPARE(window.editor()->toPlainText().toUtf8(), expected);
    }

    void tableGripsReorderMoveAndRejectAStaleDrop() {
        QTemporaryDir root;
        const auto path = root.filePath("Move.md");
        const QByteArray original("## Vocabulary\n\n| Word | Meaning |\n| :--- | ---: |\n"
            "| a\\|b | Definition |\n\n## Phrases\n\n| Phrase | Use |\n| --- | --- |\n| Hi | Greeting |\n\n## Ending\n");
        QVERIFY(write(path, original));
        ui::MainWindow window(root.path());
        window.resize(1280, 800);
        window.show();
        QVERIFY(window.openFile(path));
        auto *live = window.findChild<ui::LivePreview *>();
        QVERIFY(live);
        live->setFocus();
        const auto resetCaret = [&] {
            const auto position = window.editor()->toPlainText().indexOf("| a");
            QVERIFY(position >= 0);
            live->setSourceSelection(position + 2, position + 2);
        };
        resetCaret();
        auto *columnGrip = live->findChild<QToolButton *>("tableColumnGrip");
        auto *marker = live->findChild<QWidget *>("tableDropMarker");
        auto *sourceOutline = live->findChild<QWidget *>("tableDragSource");
        auto *ghost = live->findChild<QLabel *>("tableDragHandle");
        QVERIFY(columnGrip && marker && sourceOutline && ghost);
        QVERIFY(!live->findChild<QToolButton *>("tableMoveGrip"));
        QVERIFY(!columnGrip->isVisible());
        if (const auto folder = qEnvironmentVariable("KB_TABLE_QA"); !folder.isEmpty()) {
            QVERIFY(window.grab().save(folder + "/wide.png"));
            window.resize(900, 650);
            QTest::qWait(60);
            QVERIFY(window.grab().save(folder + "/narrow.png"));
            window.resize(1280, 800);
            QTest::qWait(60);
        }
        const auto mouse = [&](QWidget *handle, QEvent::Type type, QPoint point,
                               Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
            const auto global = live->viewport()->mapToGlobal(point);
            QMouseEvent event(type, handle->mapFromGlobal(global), global,
                type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, modifiers);
            QApplication::sendEvent(handle, &event);
        };
        const int pending = window.changeQueue().pendingCount();
        hoverTableGrip(live, 0);
        QTRY_VERIFY(columnGrip->isVisible());
        const auto frame = live->textCursor().currentTable();
        QVERIFY(frame);
        const auto lastHeader = live->document()->documentLayout()->blockBoundingRect(
            frame->cellAt(0, 1).firstCursorPosition().block());
        const int edge = qFloor(lastHeader.right() + frame->format().cellPadding())
            - live->horizontalScrollBar()->value();
        const QPoint toRight(edge - 1, qRound(lastHeader.center().y()) - live->verticalScrollBar()->value());
        mouse(columnGrip, QEvent::MouseButtonPress, columnGrip->geometry().center());
        mouse(columnGrip, QEvent::MouseMove, toRight);
        QVERIFY(sourceOutline->isVisible() && ghost->isVisible());
        QVERIFY(marker->isVisible());
        QCOMPARE(marker->geometry().center().x(), edge);
        QVERIFY(sourceOutline->geometry().right() < marker->geometry().left());
        QVERIFY(qAbs(ghost->geometry().center().x() - toRight.x()) <= 1);
        if (const auto folder = qEnvironmentVariable("KB_TABLE_QA"); !folder.isEmpty())
            QVERIFY(window.grab().save(folder + "/column-drag.png"));
        mouse(columnGrip, QEvent::MouseButtonRelease, toRight);
        QVERIFY(window.editor()->toPlainText().contains("| Meaning | Word |\n| ---: | :--- |"));
        QVERIFY(!sourceOutline->isVisible() && !ghost->isVisible());
        QCOMPARE(window.changeQueue().pendingCount(), pending + 1);
        const auto reordered = window.editor()->toPlainText();
        const int secondHeader = reordered.indexOf("Word");
        live->setSourceSelection(secondHeader, secondHeader);
        hoverTableGrip(live, 1);
        QTRY_VERIFY(columnGrip->isVisible());
        const auto *reorderedTable = live->textCursor().currentTable();
        QVERIFY(reorderedTable);
        const auto firstHeader = live->document()->documentLayout()->blockBoundingRect(
            reorderedTable->cellAt(0, 0).firstCursorPosition().block());
        const QPoint toLeft(qFloor(firstHeader.left() - reorderedTable->format().cellPadding())
            - live->horizontalScrollBar()->value(), qRound(firstHeader.center().y()) - live->verticalScrollBar()->value());
        mouse(columnGrip, QEvent::MouseButtonPress, columnGrip->geometry().center());
        mouse(columnGrip, QEvent::MouseMove, toLeft);
        QVERIFY(sourceOutline->isVisible() && marker->isVisible());
        mouse(columnGrip, QEvent::MouseButtonRelease, toLeft);
        QCOMPARE(window.editor()->toPlainText().toUtf8(), original);
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText(), reordered);
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText().toUtf8(), original);

        resetCaret();
        auto end = live->document()->find("Ending");
        QVERIFY(!end.isNull());
        const auto beforeEnding = live->cursorRect(end).topLeft() - QPoint(0, 3);
        QVERIFY(live->viewport()->rect().contains(beforeEnding));
        hoverTableGrip(live, 0);
        QTRY_VERIFY(columnGrip->isVisible());
        mouse(columnGrip, QEvent::MouseButtonPress, columnGrip->geometry().center(), Qt::ShiftModifier);
        mouse(columnGrip, QEvent::MouseMove, beforeEnding);
        QVERIFY(marker->isVisible());
        QVERIFY(sourceOutline->isVisible());
        QVERIFY(sourceOutline->geometry().width() > columnGrip->width());
        auto id = window.changeQueue().getLocalDocumentId("Move.md");
        auto peer = kb_sync::SynchronizedDocument::create(812);
        const auto snapshot = window.changeQueue().getDocumentSnapshot(id);
        peer.applyUpdate({snapshot.begin(), snapshot.end()});
        peer.insertText("default", 0, "Peer\n\n");
        const auto update = peer.encodeUpdate();
        QVERIFY(window.changeQueue().commitRemoteCheckpoint(id,
            QByteArray(reinterpret_cast<const char *>(update.data()), update.size()), 1));
        const auto beforeRemote = window.changeQueue().pendingCount();
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QVERIFY(!marker->isVisible());
        QVERIFY(!sourceOutline->isVisible() && !ghost->isVisible());
        mouse(columnGrip, QEvent::MouseButtonRelease, beforeEnding);
        QCOMPARE(window.editor()->toPlainText().toUtf8(), QByteArray("Peer\n\n") + original);
        QCOMPARE(window.changeQueue().pendingCount(), beforeRemote);

        resetCaret();
        end = live->document()->find("Ending");
        const auto destination = live->cursorRect(end).topLeft() - QPoint(0, 3);
        hoverTableGrip(live, 0);
        QTRY_VERIFY(columnGrip->isVisible());
        mouse(columnGrip, QEvent::MouseButtonPress, columnGrip->geometry().center(), Qt::ShiftModifier);
        mouse(columnGrip, QEvent::MouseMove, destination);
        QVERIFY(marker->isVisible());
        QTest::keyClick(live, Qt::Key_Escape);
        QVERIFY(!marker->isVisible());
        mouse(columnGrip, QEvent::MouseButtonRelease, destination);
        QCOMPARE(window.changeQueue().pendingCount(), beforeRemote);
        hoverTableGrip(live, 0);
        QTRY_VERIFY(columnGrip->isVisible());
        mouse(columnGrip, QEvent::MouseButtonPress, columnGrip->geometry().center(), Qt::ShiftModifier);
        mouse(columnGrip, QEvent::MouseMove, destination);
        QVERIFY(marker->isVisible());
        mouse(columnGrip, QEvent::MouseButtonRelease, destination);
        const auto moved = window.editor()->toPlainText();
        QVERIFY2(moved.indexOf("## Phrases") < moved.indexOf("| Word"), qPrintable(moved));
        QVERIFY2(moved.indexOf("| Word") < moved.indexOf("## Ending"), qPrintable(moved));
        QVERIFY(moved.contains("| a\\|b | Definition |"));
        QCOMPARE(window.changeQueue().pendingCount(), beforeRemote + 1);
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText().toUtf8(), QByteArray("Peer\n\n") + original);
    }
    void dirtyTabsKeepIndependentCandidatesAndBytes() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("a.md"), QByteArray::fromHex("efbbbf") + "aaaa\r\n"));
        QVERIFY(write(root.filePath("b.md"), "BBBB\n"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("a.md")));
        auto *a = window.editor();
        auto cursor = a->textCursor(); cursor.setPosition(2); a->setTextCursor(cursor);
        a->insertPlainText(QString::fromUtf8("🙂"));
        const auto textA = a->toPlainText();
        QVERIFY(window.openFile(root.filePath("b.md")));
        window.editor()->insertPlainText("B edit ");
        const auto textB = window.editor()->toPlainText();
        QCOMPARE(tabs(window), 2);
        QVERIFY(window.openFile(root.filePath("a.md")));
        QCOMPARE(window.editor(), a);
        QCOMPARE(a->toPlainText(), textA);
        QCOMPARE(a->textCursor().position(), 4);
        QCOMPARE(stored(window, "a.md"), textA);
        QCOMPARE(stored(window, "b.md"), textB);
        QCOMPARE(read(root.filePath("a.md")), QByteArray::fromHex("efbbbf") + "aaaa\r\n");
        QVERIFY(saveAll(window));
        QVERIFY(read(root.filePath("a.md")).startsWith(QByteArray::fromHex("efbbbf")));
        QVERIFY(read(root.filePath("a.md")).endsWith("\r\n"));
    }
    void sharedViewsCommitOnceAndKeepCursorUndoAfterOwnerCloses() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("note.md"), "aaaa"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("note.md")));
        auto *first = window.editor();
        auto cursor = first->textCursor(); cursor.setPosition(1); first->setTextCursor(cursor);
        QVERIFY(window.splitEditor(Qt::Horizontal));
        auto *second = window.editor();
        QVERIFY(first != second);
        QCOMPARE(first->document(), second->document());
        cursor = second->textCursor(); cursor.setPosition(3); second->setTextCursor(cursor);
        const int pending = window.changeQueue().pendingCount();
        second->insertPlainText(QString::fromUtf8("界🙂"));
        QCOMPARE(window.changeQueue().pendingCount(), pending + 1);
        QCOMPARE(first->toPlainText(), QString::fromUtf8("aaa界🙂a"));
        QCOMPARE(first->textCursor().position(), 1);
        second->undo();
        QCOMPARE(first->toPlainText(), QStringLiteral("aaaa"));
        second->redo();
        QCOMPARE(stored(window, "note.md"), first->toPlainText());
        // Close the original owner view; the other view must keep its session and undo stack.
        groups(window).first()->setCurrentIndex(0);
        first->setFocus();
        QTest::mouseClick(first->viewport(), Qt::LeftButton);
        QCOMPARE(window.editor(), first);
        QVERIFY(window.closeCurrentTab());
        QCOMPARE(tabs(window), 1);
        QCOMPARE(window.editor(), second);
        second->insertPlainText("!");
        QVERIFY(second->saveFile());
        QCOMPARE(read(root.filePath("note.md")), second->toPlainText().toUtf8());
    }
    void closeBarriersPreserveFailedCandidateAndDiscardIsDurable() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("a.md"), "saved"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("a.md")));
        window.editor()->insertPlainText("dirty ");
        answer(QMessageBox::Cancel);
        QVERIFY(!window.closeCurrentTab());
        QCOMPARE(tabs(window), 1);
        window.editor()->setFileWriter([](const QString &, const QByteArray &) { return core::SaveResult{false, "injected full disk", {}}; });
        answer(QMessageBox::Save);
        QVERIFY(!window.closeCurrentTab());
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("dirty saved"));
        QCOMPARE(read(root.filePath("a.md")), QByteArray("saved"));
        answer(QMessageBox::Discard);
        QVERIFY(window.closeCurrentTab());
        QCOMPARE(tabs(window), 0);
        QCOMPARE(stored(window, "a.md"), QStringLiteral("saved"));
    }
    void deletingActiveCleanNoteDoesNotCloseDirtyOtherNote() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("a.md"), "A"));
        QVERIFY(write(root.filePath("b.md"), "B"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("b.md")));
        auto *b = window.editor();
        b->insertPlainText("dirty ");
        const auto bId = window.changeQueue().getLocalDocumentId("b.md");
        QVERIFY(window.openFile(root.filePath("a.md")));
        const auto aId = window.changeQueue().getLocalDocumentId("a.md");
        QVERIFY(window.changeQueue().updateDocumentMetadata(aId, "a.md", true, 1));
        QVERIFY(QMetaObject::invokeMethod(&window, "onDocumentMetadataChanged", Qt::DirectConnection,
            Q_ARG(QString, aId), Q_ARG(QString, QStringLiteral("a.md")), Q_ARG(QString, QStringLiteral("a.md")), Q_ARG(bool, true)));
        QCOMPARE(tabs(window), 1);
        QCOMPARE(window.editor(), b);
        QCOMPARE(b->toPlainText(), QStringLiteral("dirty B"));
        QCOMPARE(window.changeQueue().getLocalDocumentId("b.md"), bId);
        b->insertPlainText("more ");
        QVERIFY(b->saveFile());
        QCOMPARE(read(root.filePath("b.md")), QByteArray("dirty more B"));
    }
    void inactiveDirtyDeletionPreservesConflictCandidate() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("a.md"), "A"));
        QVERIFY(write(root.filePath("b.md"), "B"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("b.md")));
        auto *b = window.editor();
        b->insertPlainText("dirty ");
        const auto id = window.changeQueue().getLocalDocumentId("b.md");
        QVERIFY(window.openFile(root.filePath("a.md")));
        auto *a = window.editor();
        QVERIFY(window.changeQueue().updateDocumentMetadata(id, "b.md", true, 1));
        QVERIFY(QMetaObject::invokeMethod(&window, "onDocumentMetadataChanged", Qt::DirectConnection,
            Q_ARG(QString, id), Q_ARG(QString, QStringLiteral("b.md")), Q_ARG(QString, QStringLiteral("b.md")), Q_ARG(bool, true)));
        QCOMPARE(window.editor(), a);
        QCOMPARE(tabs(window), 2);
        QCOMPARE(b->toPlainText(), QStringLiteral("dirty B"));
        QVERIFY(b->filePath().contains("conflict"));
        QVERIFY(b->saveFile());
        QCOMPARE(read(b->filePath()), QByteArray("dirty B"));
    }
    void movingAndClosingGroupRoutesSaveToFocusedView() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("a.md"), "A"));
        QVERIFY(write(root.filePath("b.md"), "B"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("a.md")));
        QVERIFY(window.splitEditor(Qt::Vertical));
        QVERIFY(window.openFile(root.filePath("b.md")));
        QVERIFY(window.moveCurrentTab(0));
        QCOMPARE(window.editor()->filePath(), root.filePath("b.md"));
        window.editor()->insertPlainText("focused ");
        QVERIFY(window.editor()->saveFile());
        QCOMPARE(read(root.filePath("b.md")), QByteArray("focused B"));
        auto *close = window.findChild<QAction *>("closeGroupAction");
        QVERIFY(close);
        close->trigger();
        QCOMPARE(window.editorGroupCount(), 1);
        QCOMPARE(tabs(window), 1);
        QCOMPARE(window.editor()->filePath(), root.filePath("a.md"));
    }
    void renameUpdatesSharedViewsAndInactiveDirtyLinks() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("a.md"), "[[b]]\n"));
        QVERIFY(write(root.filePath("b.md"), "# B\n"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("a.md")));
        window.editor()->moveCursor(QTextCursor::End);
        window.editor()->insertPlainText("unsaved");
        auto *a = window.editor();
        QVERIFY(window.openFile(root.filePath("b.md")));
        auto *b = window.editor();
        QVERIFY(window.splitEditor(Qt::Vertical));
        auto *otherB = window.editor();
        const auto id = window.changeQueue().getLocalDocumentId("b.md");
        QString error;
        QVERIFY2(window.renameDocument(id, "renamed.md", &error), qPrintable(error));
        QCOMPARE(b->filePath(), root.filePath("renamed.md"));
        QCOMPARE(otherB->filePath(), b->filePath());
        QVERIFY(a->toPlainText().contains("[[renamed]]"));
        QVERIFY(a->toPlainText().contains("unsaved"));
        QVERIFY(saveAll(window));
    }
    void restoreSplitWorkspaceUsesIdsAndKeepsVaultsSeparate() {
        QTemporaryDir root, other;
        QVERIFY(write(root.filePath("a.md"), "private note content"));
        QVERIFY(write(root.filePath("b.md"), "# Heading\nText"));
        QVERIFY(write(other.filePath("other.md"), "other vault"));
        {
            ui::MainWindow window(root.path());
            QVERIFY(window.openFile(root.filePath("a.md")));
            QVERIFY(window.openFile(root.filePath("b.md")));
            auto cursor = window.editor()->textCursor(); cursor.setPosition(3); window.editor()->setTextCursor(cursor);
            QVERIFY(window.splitEditor(Qt::Horizontal));
            QVERIFY(QMetaObject::invokeMethod(&window, "onActionTogglePreview"));
            QVERIFY(QMetaObject::invokeMethod(&window, "onActionTogglePreview"));
            QVERIFY(window.close());
        }
        const auto layout = read(root.filePath(".kb/workspace.json"));
        QVERIFY(!layout.isEmpty());
        QVERIFY(!layout.contains("private note content"));
        ui::MainWindow restored(root.path());
        QCOMPARE(restored.editorGroupCount(), 2);
        QCOMPARE(tabs(restored), 3);
        QCOMPARE(restored.editor()->filePath(), root.filePath("b.md"));
        QCOMPARE(restored.editor()->textCursor().position(), 3);
        QVERIFY(restored.openVault(other.path()));
        QCOMPARE(restored.editorGroupCount(), 1);
        QCOMPARE(tabs(restored), 0);
        QVERIFY(restored.openFile(other.filePath("other.md")));
        QVERIFY(restored.openVault(root.path()));
        QCOMPARE(restored.editorGroupCount(), 2);
        QCOMPARE(tabs(restored), 3);
    }
    void historyIncludesAlreadyOpenTabs() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("a.md"), "A"));
        QVERIFY(write(root.filePath("b.md"), "B"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("a.md")));
        QVERIFY(window.openFile(root.filePath("b.md")));
        QVERIFY(window.openFile(root.filePath("a.md")));
        window.findChild<QAction *>("backAction")->trigger();
        QCOMPARE(window.editor()->filePath(), root.filePath("b.md"));
        window.findChild<QAction *>("forwardAction")->trigger();
        QCOMPARE(window.editor()->filePath(), root.filePath("a.md"));
        QCOMPARE(tabs(window), 2);
    }
    void scrollPositionsRestoreIndependently() {
        QTemporaryDir root;
        QByteArray text;
        for (int i = 0; i < 300; ++i) text += "Line " + QByteArray::number(i) + " with a useful thought.\n\n";
        QVERIFY(write(root.filePath("long.md"), text));
        {
            ui::MainWindow window(root.path());
            window.resize(1280, 800);
            window.show();
            QVERIFY(window.openFile(root.filePath("long.md")));
            window.findChild<QAction *>("sourceModeAction")->trigger();
            auto *source = window.editor();
            QVERIFY(window.splitEditor(Qt::Horizontal));
            auto *reading = window.editor()->parentWidget()->findChild<QTextBrowser *>("workspaceReading");
            window.findChild<QAction *>("readingModeAction")->trigger();
            QTest::qWait(40);
            QVERIFY(source->verticalScrollBar()->maximum() > 200);
            QVERIFY(reading->verticalScrollBar()->maximum() > 400);
            source->verticalScrollBar()->setValue(200);
            reading->verticalScrollBar()->setValue(400);
            QVERIFY(window.close());
        }
        ui::MainWindow window(root.path());
        window.resize(1280, 800);
        window.show();
        QTest::qWait(40);
        editor::MarkdownEditor *source = nullptr;
        QTextBrowser *reading = nullptr;
        for (auto *editor : window.findChildren<editor::MarkdownEditor *>()) if (editor->isVisible()) source = editor;
        for (auto *browser : window.findChildren<QTextBrowser *>("workspaceReading")) if (browser->isVisible()) reading = browser;
        QVERIFY(source);
        QVERIFY(reading);
        QCOMPARE(source->verticalScrollBar()->value(), 200);
        QCOMPARE(reading->verticalScrollBar()->value(), 400);
    }
    void attachmentImportKeepsOriginatingNoteAfterTabSwitch() {
        QTemporaryDir root, external;
        QVERIFY(write(root.filePath("a.md"), "A"));
        QVERIFY(write(root.filePath("b.md"), "B"));
        const QByteArray binary(1024 * 1024 + 37, char(0x82));
        const auto source = external.filePath("import.bin");
        QVERIFY(write(source, binary));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("a.md")));
        window.findChild<QAction *>("addAttachmentAction")->trigger();
        auto *dialog = window.findChild<QFileDialog *>("addAttachmentDialog");
        QVERIFY(dialog);
        dialog->selectFile(source);
        static_cast<QDialog *>(dialog)->accept();
        QVERIFY(window.openFile(root.filePath("b.md")));
        QVERIFY(window.splitEditor(Qt::Horizontal));
        QTRY_VERIFY_WITH_TIMEOUT(stored(window, "a.md").contains("assets/import.bin"), 5000);
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("B"));
        QCOMPARE(stored(window, "b.md"), QStringLiteral("B"));
        QCOMPARE(read(root.filePath("assets/import.bin")), binary);
        QVERIFY(saveAll(window));
    }
    void explorerPreviewDoesNotDowngradePinnedTab() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("a.md"), "A"));
        QVERIFY(write(root.filePath("b.md"), "B"));
        QVERIFY(write(root.filePath("c.md"), "C"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("a.md")));
        auto *tree = window.findChild<QTreeView *>("fileExplorer");
        auto *model = qobject_cast<QFileSystemModel *>(tree->model());
        QTRY_VERIFY(model->index(root.filePath("a.md")).isValid());
        for (const auto &path : {"a.md", "b.md", "c.md"}) {
            const auto index = model->index(root.filePath(path));
            QVERIFY(QMetaObject::invokeMethod(&window, "onFileTreeClicked", Qt::DirectConnection, Q_ARG(QModelIndex, index)));
        }
        QCOMPARE(tabs(window), 2);
        const auto names = groups(window).first();
        bool hasA = false;
        for (int i = 0; i < names->count(); ++i) hasA |= names->tabText(i).startsWith("a");
        QVERIFY(hasA);
    }
    void corruptLayoutAndBinaryOpenCannotAlterNotes() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("note.md"), "unchanged"));
        QVERIFY(QDir().mkpath(root.filePath(".kb")));
        QVERIFY(write(root.filePath(".kb/workspace.json"), "{invalid"));
        QVERIFY(write(root.filePath("file.bin"), QByteArray::fromHex("00ff")));
        ui::MainWindow window(root.path());
        QCOMPARE(tabs(window), 0);
        QVERIFY(!window.openFile(root.filePath("file.bin")));
        QCOMPARE(read(root.filePath("note.md")), QByteArray("unchanged"));
        QCOMPARE(window.changeQueue().getLocalDocumentId("file.bin"), QString());
    }
    void sourceReadingUpdatesAndScreenshots() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("Welcome.md"), "# A quieter place to think\n\nYour notes, connected.\n\n## Today\n\n- [ ] Capture an idea\n- [x] Keep your files local\n\nSee [[Research]] and [attachment guide](Attachments.md).\n\n## Code & details\n\n```cpp\nauto thought = connect(ideas);\n```\n\n| Principle | Practice |\n| --- | --- |\n| Local first | Your Markdown stays yours |\n| Connected | Follow links and backlinks |\n\n> Small notes. Strong connections.\n"));
        QVERIFY(write(root.filePath("Research.md"), "# Research\n\nRelated to [[Welcome]]."));
        QVERIFY(write(root.filePath("Attachments.md"), "# Attachments\n\nUse the paperclip rail button to import and sync files."));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(root.filePath("Welcome.md")));
        QVERIFY(window.splitEditor(Qt::Horizontal));
        QVERIFY(QMetaObject::invokeMethod(&window, "onActionTogglePreview"));
        QVERIFY(QMetaObject::invokeMethod(&window, "onActionTogglePreview"));
        auto *source = groups(window).first()->findChild<editor::MarkdownEditor *>();
        QVERIFY(source);
        source->moveCursor(QTextCursor::End);
        source->insertPlainText("\nA new thought appears in both views.");
        bool rendered = false;
        for (auto *browser : window.findChildren<QTextBrowser *>()) rendered |= browser->toPlainText().contains("A new thought");
        QVERIFY(rendered);
        QVERIFY(saveAll(window));
        const auto output = qEnvironmentVariable("KB_WORKSPACE_SCREENSHOTS");
        if (!output.isEmpty()) {
            QVERIFY(QDir().mkpath(output));
            for (const auto &size : {QSize(1920, 1080), QSize(1280, 800), QSize(900, 650)}) {
                window.resize(size);
                if (size.width() == 900) window.findChild<QAction *>("toggleSidebarAction")->trigger();
                QTest::qWait(80);
                QVERIFY(window.grab().save(output + QStringLiteral("/workspace-%1x%2.png").arg(size.width()).arg(size.height())));
            }
            window.findChild<QAction *>("closeGroupAction")->trigger();
            window.resize(1280, 800);
            window.findChild<QAction *>("toggleSidebarAction")->trigger();
            window.findChild<QAction *>("readingModeAction")->trigger();
            window.findChild<QAction *>("toggleInspectorAction")->trigger();
            QTest::qWait(80);
            QVERIFY(window.grab().save(output + "/reading-inspector.png"));
            window.findChild<QAction *>("sourceModeAction")->trigger();
            window.findChild<QAction *>("toggleInspectorAction")->trigger();
            QTest::qWait(80);
            QVERIFY(window.grab().save(output + "/source.png"));
            window.findChild<QAction *>("attachmentPanelAction")->trigger();
            QTest::qWait(80);
            QVERIFY(window.grab().save(output + "/attachments.png"));
            window.findChild<QAction *>("filesPanelAction")->trigger();
            QVERIFY(QMetaObject::invokeMethod(&window, "onActionSearch"));
            window.findChild<QLineEdit *>("workspaceSearch")->setText("notes");
            QTest::qWait(80);
            QVERIFY(window.grab().save(output + "/search.png"));
        }
    }
    void livePreviewCommitsOnlySourceEditsAndRestoresMode() {
        QTemporaryDir root;
        const QString path = root.filePath("English.md");
        const QByteArray bom = QByteArray::fromHex("efbbbf");
        const QByteArray input = "## Vocabulary\r\n| Word | Meaning |\r\n| --- | --- |\r\n"
            "| spine | **backbone** |\r\n| | |\r\n## Phrases\r\n"
            "| Phrase | Meaning |\r\n| --- | --- |\r\n| box-office success | hit |\r\n";
        QVERIFY(write(path, bom + input));
        QString saved;
        {
            ui::MainWindow window(root.path());
            window.show();
            QVERIFY(window.openFile(path));
            auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
            QVERIFY(live && live->isVisible());
            const int pending = window.changeQueue().pendingCount();
            auto *source = window.editor();
            const auto original = source->toPlainText();
            const auto word = original.indexOf(QStringLiteral("spine"));
            live->setFocus();
            live->setSourceSelection(word, word + 5);
            QCOMPARE(window.changeQueue().pendingCount(), pending);
            QCOMPARE(read(path), bom + input);
            QInputMethodEvent commit;
            commit.setCommitString(QString::fromUtf8("хребет 😀"));
            QApplication::sendEvent(live, &commit);
            QVERIFY(source->toPlainText().contains(QString::fromUtf8("| хребет 😀 | **backbone** |")));
            QCOMPARE(window.changeQueue().pendingCount(), pending + 1);
            QTest::keyClick(live, Qt::Key_Tab);
            QVERIFY(live->sourcePosition() > word);
            const auto hit = source->toPlainText().indexOf(QStringLiteral("hit"));
            live->setSourceSelection(hit, hit + 3);
            QApplication::clipboard()->setText(QStringLiteral("a|b\nsecond line"));
            QTest::keyClick(live, Qt::Key_V, Qt::ControlModifier);
            QVERIFY(source->toPlainText().contains(QStringLiteral("a\\|b<br>second line")));
            const auto edited = source->toPlainText();
            QTest::keyClick(live, Qt::Key_Z, Qt::ControlModifier);
            QVERIFY(source->toPlainText().contains(QStringLiteral("| hit |")));
            QTest::keySequence(live, QKeySequence::keyBindings(QKeySequence::Redo).first());
            QCOMPARE(source->toPlainText(), edited);
            QCOMPARE(stored(window, "English.md"), edited);
            QCOMPARE(read(path), bom + input);
            QVERIFY(source->saveFile());
            auto expected = edited.toUtf8();
            expected.replace("\n", "\r\n");
            QCOMPARE(read(path), bom + expected);
            saved = edited;
            QVERIFY(window.close());
        }
        ui::MainWindow restored(root.path());
        restored.show();
        auto *live = restored.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live && live->isVisible());
        QCOMPARE(restored.editor()->toPlainText(), saved);
    }

    void livePreviewMergesRemoteTextDuringComposition() {
        QTemporaryDir root;
        const auto path = root.filePath("Note.md");
        const QByteArray markdown("## English\n| Word | Meaning | Hint |\n| --- | --- | --- |\n| spine | bone |\n");
        QVERIFY(write(path, markdown));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(path));
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live);
        live->setFocus();
        const auto id = window.changeQueue().getLocalDocumentId("Note.md");
        const auto baseline = window.changeQueue().getDocumentSnapshot(id);
        auto peer = kb_sync::SynchronizedDocument::create(17001);
        peer.applyUpdate({baseline.begin(), baseline.end()});
        const int word = markdown.indexOf("spine");
        live->setSourceSelection(word, word + 5);
        const int pending = window.changeQueue().pendingCount();
        QInputMethodEvent composing(QString::fromUtf8("椎"), {});
        QApplication::sendEvent(live, &composing);
        QCOMPARE(window.changeQueue().pendingCount(), pending);

        peer.insertText("default", 0, "Peer heading\n\n");
        const auto changed = peer.encodeUpdate();
        QVERIFY(window.changeQueue().commitRemoteCheckpoint(id,
            QByteArray(reinterpret_cast<const char *>(changed.data()), changed.size()), 1));
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QInputMethodEvent commit;
        commit.setCommitString(QString::fromUtf8("脊椎"));
        QApplication::sendEvent(live, &commit);
        const auto edited = window.editor()->toPlainText();
        QVERIFY(edited.startsWith(QStringLiteral("Peer heading\n\n")));
        QVERIFY(edited.contains(QString::fromUtf8("| 脊椎 | bone |")));

        const auto wordEnd = edited.indexOf(QString::fromUtf8("脊椎")) + 2;
        live->setSourceSelection(wordEnd, wordEnd);
        QTest::keyClicks(live, " (QA)");
        QVERIFY(window.editor()->toPlainText().contains(QString::fromUtf8("| 脊椎 (QA) | bone |")));

        const auto bone = window.editor()->toPlainText().indexOf(QStringLiteral("bone"));
        live->setSourceSelection(bone, bone);
        QTest::keyClick(live, Qt::Key_Tab);
        QTest::keyClicks(live, "hint");
        QVERIFY(window.editor()->toPlainText().contains(QString::fromUtf8("| 脊椎 (QA) | bone | hint |")));
        QVERIFY(window.editor()->saveFile());
        QCOMPARE(stored(window, "Note.md"), window.editor()->toPlainText());
    }

    void findInNoteHighlightsModesWithoutEditing() {
        QTemporaryDir root;
        const auto path = root.filePath("Search.md");
        auto text = QString::fromUtf8("check Перо\n\n| Word | Meaning |\n| --- | --- |\n| **Check** | feather |\n\n");
        text += QStringLiteral("filler line\n\n").repeated(100) + QString::fromUtf8("check ПЕРО\n");
        const auto bytes = text.toUtf8();
        QVERIFY(write(path, bytes));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(path));
        QTest::qWait(20);
        auto *editor = window.editor();
        auto *live = window.findChild<ui::LivePreview *>();
        auto *reading = window.findChild<QTextBrowser *>("workspaceReading");
        QVERIFY(live && reading);
        auto *find = window.findChild<QAction *>("findInNoteAction");
        auto *query = window.findChild<QLineEdit *>("noteFindQuery");
        auto *count = window.findChild<QLabel *>("noteFindCount");
        auto *matchCase = window.findChild<QCheckBox *>("noteFindCase");
        QVERIFY(find && query && count && matchCase);
        const int pending = window.changeQueue().pendingCount();
        const int caret = live->sourcePosition();

        QTest::keyClick(live, Qt::Key_F, Qt::ControlModifier);
        QTRY_VERIFY(query->isVisible());
        query->setText("check");
        QTRY_COMPARE(count->text(), QStringLiteral("1 / 3"));
        QCOMPARE(live->extraSelections().size(), 3);
        QCOMPARE(live->extraSelections().at(1).cursor.selectedText(), QStringLiteral("Check"));
        auto *peer = dynamic_cast<ui::PeerOverlay *>(live->viewport()->findChild<QWidget *>("peerCarets"));
        QVERIFY(peer);
        peer->setMarks({{QStringLiteral("Peer"), QColor("cyan"), 0, 5}});
        QCOMPARE(live->extraSelections().size(), 4);
        QTest::keyClick(query, Qt::Key_Return, Qt::ShiftModifier);
        QCOMPARE(count->text(), QStringLiteral("3 / 3"));
        QVERIFY(live->verticalScrollBar()->value() > 0);
        QTest::keyClick(query, Qt::Key_Return);
        QCOMPARE(count->text(), QStringLiteral("1 / 3"));
        QCOMPARE(live->sourcePosition(), caret);
        matchCase->setChecked(true);
        QCOMPARE(count->text(), QStringLiteral("1 / 2"));
        QTest::keyClick(query, Qt::Key_Escape);
        QVERIFY(query->isHidden() || !query->isVisible());
        QCOMPARE(live->extraSelections().size(), 1);

        window.findChild<QAction *>("readingModeAction")->trigger();
        find->trigger();
        matchCase->setChecked(false);
        query->setText(QString::fromUtf8("перо"));
        QCOMPARE(count->text(), QStringLiteral("1 / 2"));
        QCOMPARE(reading->extraSelections().size(), 2);
        window.findChild<QAction *>("sourceModeAction")->trigger();
        query->setText("**Check**");
        QCOMPARE(editor->extraSelections().size(), 1);
        QCOMPARE(count->text(), QStringLiteral("1 / 1"));

        QVERIFY(window.splitEditor(Qt::Horizontal));
        auto *split = window.editor();
        QVERIFY(split != editor);
        QVERIFY(split->extraSelections().isEmpty());
        QCOMPARE(editor->extraSelections().size(), 1);
        QCOMPARE(window.changeQueue().pendingCount(), pending);
        QVERIFY(!editor->document()->isModified());
        QCOMPARE(editor->toPlainText(), text);
        QCOMPARE(read(path), bytes);
    }

    void vaultSearchJumpsToSecondOccurrenceAndUsesUnsavedBuffer() {
        QTemporaryDir root, other;
        QVERIFY(QDir(root.path()).mkpath("first"));
        QVERIFY(QDir(root.path()).mkpath("second"));
        const auto path = root.filePath("first/Notes.md");
        const QByteArray bytes("check one\n\n**check** two\n");
        QVERIFY(write(path, bytes));
        QVERIFY(write(root.filePath("second/Notes.md"), "separate checklist\n"));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(path));
        auto *sidebar = window.findChild<QLineEdit *>("workspaceSearch");
        auto *results = window.findChild<QTreeWidget *>("workspaceSearchResults");
        QVERIFY(sidebar && results);
        QVERIFY(QMetaObject::invokeMethod(&window, "onActionSearch"));
        const auto groupFor = [&](const QString &relative) -> QTreeWidgetItem * {
            for (int i = 0; i < results->topLevelItemCount(); ++i) {
                auto *item = results->topLevelItem(i);
                if (item->data(0, Qt::UserRole).toString() == relative) return item;
            }
            return nullptr;
        };
        sidebar->setText("check");
        QTRY_VERIFY(groupFor("first/Notes.md"));
        QTRY_VERIFY(groupFor("second/Notes.md"));
        auto *group = groupFor("first/Notes.md");
        QCOMPARE(group->childCount(), 2);
        group->setExpanded(true);
        const auto second = group->child(1);
        QVERIFY(!results->visualItemRect(second).isEmpty());
        const int pending = window.changeQueue().pendingCount();
        QTest::mouseClick(results->viewport(), Qt::LeftButton, Qt::NoModifier, results->visualItemRect(second).center());
        auto *count = window.findChild<QLabel *>("noteFindCount");
        QVERIFY(count);
        QCOMPARE(count->text(), QStringLiteral("2 / 2"));
        QCOMPARE(window.editor()->filePath(), path);
        QCOMPARE(window.changeQueue().pendingCount(), pending);

        window.editor()->moveCursor(QTextCursor::End);
        window.editor()->insertPlainText(QString::fromUtf8("несохранено!"));
        sidebar->setText(QString::fromUtf8("несохранено!"));
        QTRY_VERIFY(groupFor("first/Notes.md"));
        QVERIFY(!groupFor("second/Notes.md"));
        QCOMPARE(read(path), bytes);
        QVERIFY(window.editor()->saveFile());
        sidebar->setText("check");
        QVERIFY(window.openVault(other.path()));
        QTest::qWait(250);
        QCOMPARE(results->topLevelItemCount(), 0);
        QVERIFY(sidebar->text().isEmpty());
    }

    void linkCompletionEditsTheActiveFragmentOnly() {
        QTemporaryDir root;
        QVERIFY(QDir(root.path()).mkpath("A"));
        QVERIFY(QDir(root.path()).mkpath("B"));
        QVERIFY(write(root.filePath("A/Guide.md"), "# First\n"));
        QVERIFY(write(root.filePath("B/Guide.md"), "# Second\n"));
        const auto source = root.filePath("Source.md");
        QVERIFY(write(source, "Intro "));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(source));
        window.findChild<QAction *>("sourceModeAction")->trigger();
        auto *editor = window.editor();
        editor->setFocus();
        editor->moveCursor(QTextCursor::End);
        QTest::keyClicks(editor, "[[Gui");
        QTRY_VERIFY(window.findChild<QListWidget *>("linkSuggestionItems"));
        auto *list = window.findChild<QListWidget *>("linkSuggestionItems");
        QTRY_VERIFY(list->isVisible());
        QCOMPARE(list->count(), 2);
        const int pending = window.changeQueue().pendingCount();
        const auto selectedBefore = list->currentRow();
        QTest::keyClick(editor, Qt::Key_Down);
        QVERIFY(list->currentRow() != selectedBefore);
        const auto target = list->currentItem()->data(Qt::UserRole).toString();
        QTest::keyClick(editor, Qt::Key_Return);
        QVERIFY(!list->isVisible());
        const auto links = indexer::MarkdownParser::wikiLinks(editor->toPlainText());
        QCOMPARE(links.size(), 1);
        QCOMPARE(indexer::MarkdownParser::resolveNoteLink(links.first().target, "Source.md",
            {"A/Guide.md", "B/Guide.md"}, true), target);
        QCOMPARE(window.changeQueue().pendingCount(), pending + 1);
        editor->undo();
        QCOMPARE(editor->toPlainText(), QStringLiteral("Intro [[Gui"));
        QCOMPARE(read(source), QByteArray("Intro "));

        QTest::keyClicks(editor, "d");
        QTRY_VERIFY(list->isVisible());
        QTest::keyClick(editor, Qt::Key_Escape);
        QVERIFY(!list->isVisible());
        QCOMPARE(editor->toPlainText(), QStringLiteral("Intro [[Guid"));
        auto fragment = editor->textCursor();
        fragment.setPosition(QStringLiteral("Intro [[").size());
        fragment.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
        editor->setTextCursor(fragment);
        QTest::keyClicks(editor, "A/Guide");
        QTRY_VERIFY(list->isVisible());
        QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), QStringLiteral("A/Guide.md"));
        QVERIFY(window.splitEditor(Qt::Horizontal));
        QVERIFY(!list->isVisible());
    }

    void saveAndAutosaveRecordExactBytesAndRestoreIsUndoable() {
        QTemporaryDir root;
        const auto path = root.filePath("History.md");
        const auto bom = QByteArray::fromHex("efbbbf");
        QVERIFY(write(path, bom + "# History\r\n"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(path));
        auto *editor = window.editor();
        auto *autosave = window.findChild<QAction *>("autosaveAction");
        QVERIFY(autosave && autosave->isChecked());
        const auto id = window.changeQueue().getLocalDocumentId("History.md");
        editor->moveCursor(QTextCursor::End);
        editor->insertPlainText(QString::fromUtf8("First 😀\n"));
        QVERIFY(editor->saveFile());
        const auto first = read(path);
        QCOMPARE(first, bom + QString::fromUtf8("# History\r\nFirst 😀\r\n").toUtf8());
        QVERIFY(editor->saveFile());
        QCOMPARE(window.changeQueue().listRevisions(id).size(), 1);
        QCOMPARE(window.changeQueue().listRevisions(id).front().kind, kb_sync::RevisionKind::Save);

        editor->moveCursor(QTextCursor::End);
        editor->insertPlainText("Second\n");
        QVERIFY(editor->document()->isModified());
        QTRY_COMPARE_WITH_TIMEOUT(read(path), first + "Second\r\n", 4000);
        const auto revisions = window.changeQueue().listRevisions(id);
        QCOMPARE(revisions.size(), 2);
        QCOMPARE(revisions.front().kind, kb_sync::RevisionKind::Autosave);
        QCOMPARE(window.changeQueue().revisionBody(id, revisions.back().id).value(), first);

        autosave->trigger();
        QVERIFY(!autosave->isChecked());
        auto *history = window.findChild<QAction *>("noteHistoryAction");
        QVERIFY(history);
        const QString second = editor->toPlainText();
        QTimer safety;
        safety.setSingleShot(true);
        connect(&safety, &QTimer::timeout, &window, [&] {
            if (auto *top = qobject_cast<QDialog *>(QApplication::activeModalWidget())) top->reject();
            if (auto *dialog = window.findChild<QDialog *>("noteHistoryDialog")) dialog->reject();
        });
        safety.start(4500);
        QTimer::singleShot(0, &window, [&] {
            auto *dialog = window.findChild<QDialog *>("noteHistoryDialog");
            QVERIFY(dialog);
            auto *versions = dialog->findChild<QListWidget *>("noteHistoryList");
            auto *restore = dialog->findChild<QPushButton *>("restoreRevisionAction");
            QVERIFY(versions && restore);
            QCOMPARE(versions->count(), 2);
            versions->setCurrentRow(1);
            QCOMPARE(editor->toPlainText(), second);
            QCOMPARE(read(path), first + "Second\r\n");
            QTimer::singleShot(0, dialog, [] {
                if (auto *question = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
                    question->button(QMessageBox::Yes)->click();
            });
            restore->click();
        });
        history->trigger();
        QCOMPARE(read(path), first);
        QCOMPARE(window.changeQueue().listRevisions(id).front().kind, kb_sync::RevisionKind::Restore);
        editor->undo();
        QCOMPARE(editor->toPlainText(), second);
        QVERIFY(editor->saveFile());
        QVERIFY(window.openVault(root.path()));
        QVERIFY(!autosave->isChecked());
    }

    void autosaveDeadlineAndRemoteProjectionHaveDistinctHistory() {
        QTemporaryDir root;
        const auto path = root.filePath("History.md");
        QVERIFY(write(path, "base\n"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(path));
        auto *editor = window.editor();
        const auto id = window.changeQueue().getLocalDocumentId("History.md");
        const auto baseline = window.changeQueue().getDocumentSnapshot(id);
        auto remote = kb_sync::SynchronizedDocument::create(55241);
        remote.applyUpdate({baseline.begin(), baseline.end()});
        remote.insertText("default", 0, "peer ");
        const auto update = remote.encodeUpdate();
        QVERIFY(window.changeQueue().commitRemoteCheckpoint(id,
            QByteArray(reinterpret_cast<const char *>(update.data()), update.size()), 1));
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QCOMPARE(read(path), QByteArray("peer base\n"));
        QVERIFY(window.changeQueue().listRevisions(id).isEmpty());

        auto *idle = editor->findChild<QTimer *>("autosaveIdleTimer");
        auto *deadline = editor->findChild<QTimer *>("autosaveDeadlineTimer");
        QVERIFY(idle && deadline);
        QCOMPARE(idle->interval(), 2000);
        QCOMPARE(deadline->interval(), 30000);
        idle->setInterval(1800);
        deadline->setInterval(120);
        editor->moveCursor(QTextCursor::End);
        // Edits every 25 ms must not keep pushing the deadline forward.
        bool wroteWhileTyping = false;
        for (int i = 0; i < 12 && !wroteWhileTyping; ++i) {
            editor->insertPlainText("x");
            QTest::qWait(25);
            wroteWhileTyping = read(path).endsWith('x');
        }
        QVERIFY(wroteWhileTyping);
        QCOMPARE(window.changeQueue().listRevisions(id).front().kind, kb_sync::RevisionKind::Autosave);
    }

    void liveLinkCompletionInTableAndAfterRemoteEdit() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("Guide.md"), "# Topic\n\nA paragraph. ^topic-id\n"));
        const auto path = root.filePath("Table.md");
        const QByteArray table("| Task | Note |\n| --- | --- |\n| row | Fill |\n");
        QVERIFY(write(path, table));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(path));
        auto *live = window.findChild<ui::LivePreview *>();
        QVERIFY(live);
        live->setFocus();
        const int cell = table.indexOf("Fill");
        live->setSourceSelection(cell, cell + 4);
        QTest::keyClicks(live, "[[Guide#To");
        QTRY_VERIFY(window.findChild<QListWidget *>("linkSuggestionItems"));
        auto *list = window.findChild<QListWidget *>("linkSuggestionItems");
        QTRY_VERIFY(list->isVisible());
        QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), QStringLiteral("Topic"));
        const int pending = window.changeQueue().pendingCount();
        QTest::keyClick(live, Qt::Key_Return);
        QVERIFY(window.editor()->toPlainText().contains("| row | [[Guide#Topic]] |"));
        QCOMPARE(window.changeQueue().pendingCount(), pending + 1);
        window.editor()->undo();
        const auto before = window.editor()->toPlainText();
        QVERIFY(before.contains("[[Guide#To"));
        const int begin = before.indexOf("[[Guide#To");
        live->setSourceSelection(begin, begin + QStringLiteral("[[Guide#To").size());
        QTest::keyClicks(live, "[[Guide|caption");
        QTRY_VERIFY(list->isVisible());
        QTest::mouseClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, list->visualItemRect(list->item(0)).center());
        QVERIFY(!list->isVisible());
        QVERIFY(window.editor()->toPlainText().contains("| row | [[Guide|caption]] |"));
        const auto alias = QStringLiteral("[[Guide|caption]]");
        live->setSourceSelection(begin, begin + alias.size());
        QTest::keyClicks(live, "[[Guide#^");
        QVERIFY2(window.editor()->toPlainText().contains("| row | [[Guide#^ |"),
                 qPrintable(window.editor()->toPlainText()));
        QTRY_VERIFY(list->isVisible());
        QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), QStringLiteral("topic-id"));

        const auto id = window.changeQueue().getLocalDocumentId("Table.md");
        const auto baseline = window.changeQueue().getDocumentSnapshot(id);
        auto peer = kb_sync::SynchronizedDocument::create(17391);
        peer.applyUpdate({baseline.begin(), baseline.end()});
        peer.insertText("default", 0, "Peer\n\n");
        const auto update = peer.encodeUpdate();
        QVERIFY(window.changeQueue().commitRemoteCheckpoint(id,
            QByteArray(reinterpret_cast<const char *>(update.data()), update.size()), 1));
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QVERIFY(!list->isVisible());
        QVERIFY(window.editor()->toPlainText().startsWith("Peer\n"));
        QVERIFY(!window.editor()->toPlainText().contains("topic-id"));
        QCOMPARE(read(path), table);
    }
    void inspectorEditsPropertiesAndLinksOneOccurrence() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto target = root.filePath("Target.md");
        const auto source = root.filePath("Source.md");
        const QByteArray before = "\xEF\xBB\xBF---\r\n"
            "title: \"Heading\" # comment\r\nunknown: [a, b]\r\naliases: [Alias]\r\n"
            "tags: [alpha]\r\n---\r\n# Body\r\n";
        QVERIFY(write(target, before));
        QVERIFY(write(source, "[[Target]] and [[Target]]\nAlias and Alias\n#alphabet\n"));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(target));
        window.findChild<QAction *>("toggleInspectorAction")->trigger();
        auto *properties = window.findChild<QListWidget *>("workspaceProperties");
        auto *inspector = window.findChild<QWidget *>("workspaceInspector")->findChild<QTabWidget *>();
        QVERIFY(properties && inspector);
        inspector->setCurrentWidget(properties);
        QTRY_COMPARE(properties->count(), 3);
        QTimer::singleShot(0, &window, [] {
            auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget());
            QVERIFY(dialog);
            dialog->setTextValue("New title");
            dialog->accept();
        });
        properties->itemActivated(properties->item(0));
        QVERIFY(saveAll(window));
        auto after = before;
        after.replace("\"Heading\"", "\"New title\"");
        QCOMPARE(read(target), after);

        auto *tags = window.findChild<QListWidget *>("workspaceTags");
        inspector->setCurrentWidget(tags);
        QTRY_COMPARE(tags->count(), 2);
        tags->itemActivated(tags->item(0));
        QCOMPARE(window.findChild<QLineEdit *>("workspaceSearch")->text(), QStringLiteral("tag:alpha"));

        auto *backlinks = window.findChild<QListWidget *>("workspaceBacklinks");
        auto *mentions = window.findChild<QListWidget *>("workspaceUnlinkedMentions");
        inspector->setCurrentWidget(backlinks->parentWidget());
        QTRY_COMPARE(backlinks->count(), 2);
        QTRY_COMPARE(mentions->count(), 2);
        mentions->setCurrentRow(1);
        window.findChild<QPushButton *>("linkMentionButton")->click();
        const auto linked = QStringLiteral("[[Target]] and [[Target]]\nAlias and [[/Target.md|Alias]]\n#alphabet\n");
        QCOMPARE(window.editor()->toPlainText(), linked);
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText(), QString::fromUtf8(read(source)));
    }
};
QTEST_MAIN(TestWorkspace)
#include "test_workspace.moc"
