#include "ui/main_window.hpp"
#include "ui/live_preview.hpp"
#include "ui/peer_overlay.hpp"
#include "ui/vault_preview.hpp"
#include "index/markdown_parser.hpp"
#include "sync/attachment_sync.hpp"
#include "sync/sync_engine.hpp"
#include <QApplication>
#include <QClipboard>
#include <QCheckBox>
#include <QDialog>
#include <QMimeData>
#include <QImage>
#include <QDropEvent>
#include <QDragEnterEvent>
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
        auto document = lotus_sync::SynchronizedDocument::create();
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
    void imagePasteAndDropOnSelectedFilesystem() {
        QTemporaryDir root(QDir(qEnvironmentVariable("LOTUS_TEST_FILESYSTEM_ROOT", QDir::tempPath())).filePath("lotus-images-XXXXXX")), outside;
        QVERIFY(root.isValid());
        const auto note = root.filePath("Image.md");
        QVERIFY(write(note, ""));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(note));
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live);
        QImage image(40, 20, QImage::Format_RGB32);
        image.fill(Qt::green);
        auto *mime = new QMimeData;
        mime->setImageData(image);
        QApplication::clipboard()->setMimeData(mime);
        QTest::keyClick(live, Qt::Key_V, Qt::ControlModifier);
        QTRY_COMPARE_WITH_TIMEOUT(window.editor()->toPlainText().count(u"!["), 1, 5000);
        const auto file = outside.filePath("drop.jpg");
        QVERIFY(image.save(file));
        QMimeData files;
        files.setUrls({QUrl::fromLocalFile(file)});
        auto end = live->textCursor();
        end.movePosition(QTextCursor::End);
        const auto point = live->cursorRect(end).center();
        QDragEnterEvent enter(point, Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(live->viewport(), &enter);
        QVERIFY(enter.isAccepted());
        QDropEvent drop(point, Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(live->viewport(), &drop);
        QVERIFY(drop.isAccepted());
        QTRY_COMPARE_WITH_TIMEOUT(window.editor()->toPlainText().count(u"!["), 2, 5000);
        QCOMPARE(QDir(root.filePath("assets")).entryList(QDir::Files).size(), 2);
        QCOMPARE(read(root.filePath("assets/drop.jpg")), read(file));
        const auto text = window.editor()->toPlainText();
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText().count(u"!["), 1);
        window.editor()->redo();
        QCOMPARE(window.editor()->toPlainText(), text);
    }
    void imagePasteKeepsOriginAndClipboardCopy() {
        QTemporaryDir root, other;
        QVERIFY(write(root.filePath("a.md"), "before after"));
        QVERIFY(write(root.filePath("b.md"), "other"));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(root.filePath("a.md")));
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live);
        live->setSourceSelection(7, 7);
        auto *mime = new QMimeData;
        QImage pixels(160, 80, QImage::Format_ARGB32);
        pixels.fill(Qt::green);
        mime->setImageData(pixels);
        mime->setText("must not be inserted");
        mime->setHtml("<img src='https://example.com/remote.png'>");
        QApplication::clipboard()->setMimeData(mime);
        QTest::keyClick(live, Qt::Key_V, Qt::ControlModifier);
        auto local = window.editor()->textCursor();
        local.setPosition(0);
        local.insertText(QStringLiteral("Prefix "));

        QVERIFY(window.openFile(root.filePath("b.md")));
        QTRY_VERIFY_WITH_TIMEOUT(stored(window, "a.md").contains(u"![Image-"), 5000);
        QCOMPARE(stored(window, "b.md"), QStringLiteral("other"));
        QVERIFY(window.openFile(root.filePath("a.md")));
        const auto text = window.editor()->toPlainText();
        QVERIFY(text.startsWith(u"Prefix before "));

        QVERIFY(!text.contains(u"must not"));
        QCOMPARE(QDir(root.filePath("assets")).entryList(QDir::Files).size(), 1);
        auto image = live->document()->find(QString(QChar::ObjectReplacementCharacter));
        QVERIFY(!image.isNull());
        auto cursor = image;
        cursor.setPosition(image.selectionStart());
        const auto rect = live->cursorRect(cursor);
        QTest::mouseClick(live->viewport(), Qt::LeftButton, Qt::NoModifier, rect.topLeft() + QPoint(12, 12));
        auto *handle = live->findChild<QToolButton *>("imageResizeHandle4");
        QTRY_VERIFY(handle && handle->isVisible());
        QTest::keyClick(live, Qt::Key_C, Qt::ControlModifier);
        QVERIFY(QApplication::clipboard()->mimeData()->hasImage());
        QVERIFY(QApplication::clipboard()->mimeData()->text().contains(u"assets/"));
        {
            QVERIFY(write(other.filePath("target.md"), "target"));
            ui::MainWindow destination(other.path());
            destination.show();
            QVERIFY(destination.openFile(other.filePath("target.md")));
            auto *target = destination.findChild<ui::LivePreview *>("workspaceLivePreview");
            QVERIFY(target);
            target->setSourceSelection(6, 6);
            QTest::keyClick(target, Qt::Key_V, Qt::ControlModifier);
            QTRY_VERIFY_WITH_TIMEOUT(destination.editor()->toPlainText().contains(u"assets/"), 5000);
            QCOMPARE(QDir(other.filePath("assets")).entryList(QDir::Files).size(), 1);
            QVERIFY(saveAll(destination));
        }
        live->setSourceSelection(text.size(), text.size());
        QTest::keyClick(live, Qt::Key_V, Qt::ControlModifier);
        QTRY_COMPARE_WITH_TIMEOUT(window.editor()->toPlainText().count(u"![Image-"), 2, 5000);
        QCOMPARE(QDir(root.filePath("assets")).entryList(QDir::Files).size(), 1);
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText(), text);
        QVERIFY(saveAll(window));
    }

    void droppedImageUsesDropPositionAndSourceClipboard() {
        QTemporaryDir root, external;
        QVERIFY(write(root.filePath("Drop.md"), "first\n\nlast"));
        QImage photo(40, 20, QImage::Format_RGB32);
        photo.fill(Qt::red);
        const auto input = external.filePath("drop.png");
        QVERIFY(photo.save(input));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(root.filePath("Drop.md")));
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live);
        auto text = live->document()->find(QStringLiteral("last"));
        auto at = text;
        at.setPosition(text.selectionStart());
        const auto point = live->cursorRect(at).center();
        QMimeData files;
        files.setUrls({QUrl::fromLocalFile(input)});
        QDragEnterEvent enter(point, Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(live->viewport(), &enter);
        QVERIFY(enter.isAccepted());
        QDropEvent drop(point, Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(live->viewport(), &drop);
        QVERIFY(drop.isAccepted());
        QTRY_VERIFY_WITH_TIMEOUT(window.editor()->toPlainText().contains(u"drop.png"), 5000);
        QVERIFY(window.editor()->toPlainText().indexOf(u"![") < window.editor()->toPlainText().indexOf(u"last"));
        QCOMPARE(read(root.filePath("assets/drop.png")), read(input));
        auto *sourceAction = window.findChild<QAction *>("sourceModeAction");
        QVERIFY(sourceAction);
        QCOMPARE(sourceAction->shortcut(), QKeySequence("Ctrl+Alt+1"));
        sourceAction->trigger();
        auto *source = groups(window).first()->findChild<editor::MarkdownEditor *>();
        auto cursor = source->textCursor();
        cursor.movePosition(QTextCursor::End);
        source->setTextCursor(cursor);
        auto *clipboard = new QMimeData;
        clipboard->setUrls({QUrl::fromLocalFile(input)});
        QApplication::clipboard()->setMimeData(clipboard);
        QTest::keyClick(source, Qt::Key_V, Qt::ControlModifier);
        QTRY_COMPARE_WITH_TIMEOUT(window.editor()->toPlainText().count(u"![drop"), 2, 5000);
        QCOMPARE(QDir(root.filePath("assets")).entryList(QDir::Files).size(), 2);
        const auto before = window.editor()->toPlainText();
        window.findChild<QAction *>("readingModeAction")->trigger();
        window.findChild<QAction *>("livePreviewModeAction")->trigger();
        QCOMPARE(window.editor()->toPlainText(), before);
        QVERIFY(saveAll(window));
    }


    void multipleImagesPreserveOrderAndRejectBadFiles() {
        QTemporaryDir root, external;
        QVERIFY(write(root.filePath("Batch.md"), "before after"));
        QImage pixels(40, 20, QImage::Format_RGB32);
        pixels.fill(Qt::red);
        QVERIFY(pixels.save(external.filePath("first.png")));
        pixels.fill(Qt::green);
        QVERIFY(pixels.save(external.filePath("second.png")));
        QVERIFY(write(external.filePath("broken.png"), "not an image"));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(root.filePath("Batch.md")));
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live);
        live->setSourceSelection(7, 7);
        auto *mime = new QMimeData;
        mime->setUrls({QUrl::fromLocalFile(external.filePath("first.png")),
                       QUrl::fromLocalFile(external.filePath("broken.png")),
                       QUrl::fromLocalFile(external.filePath("second.png")),
                       QUrl::fromLocalFile(external.filePath("first.png"))});
        QApplication::clipboard()->setMimeData(mime);
        QTest::keyClick(live, Qt::Key_V, Qt::ControlModifier);
        QTRY_COMPARE_WITH_TIMEOUT(window.editor()->toPlainText().count(u"!["), 3, 5000);
        const auto text = window.editor()->toPlainText();
        QVERIFY(text.indexOf(u"![first.png]") < text.indexOf(u"![second.png]"));
        QVERIFY(text.indexOf(u"![second.png]") < text.indexOf(u"![first (1).png]"));
        QCOMPARE(QDir(root.filePath("assets")).entryList(QDir::Files).size(), 3);
        QVERIFY(!QFileInfo::exists(root.filePath("assets/broken.png")));
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("before after"));
        window.editor()->redo();
        QCOMPARE(window.editor()->toPlainText(), text);
        live->setEditable(false);
        QTest::keyClick(live, Qt::Key_V, Qt::ControlModifier);
        QTest::qWait(50);
        QCOMPARE(window.editor()->toPlainText(), text);
        QCOMPARE(QDir(root.filePath("assets")).entryList(QDir::Files).size(), 3);
        live->setEditable(true);
        QVERIFY(saveAll(window));
        QVERIFY(window.closeCurrentTab());
        QVERIFY(window.openFile(root.filePath("Batch.md")));
        QCOMPARE(window.editor()->toPlainText(), text);
    }

    void closedOriginCancelsImageReferenceInsertion() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("original.md"), "original"));
        QVERIFY(write(root.filePath("next.md"), "next"));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(root.filePath("original.md")));
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        auto *mime = new QMimeData;
        QImage image(80, 40, QImage::Format_RGB32);
        image.fill(Qt::yellow);
        mime->setImageData(image);
        QApplication::clipboard()->setMimeData(mime);
        QTest::keyClick(live, Qt::Key_V, Qt::ControlModifier);
        QVERIFY(window.closeCurrentTab());
        QVERIFY(window.openFile(root.filePath("next.md")));
        QTest::qWait(150);
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("next"));
        QCOMPARE(read(root.filePath("original.md")), QByteArray("original"));
        QVERIFY(saveAll(window));
    }

    void selectedImageResizesOnceAndEscapeCancels() {
        QTemporaryDir root;
        QVERIFY(QDir().mkpath(root.filePath("assets")));
        QImage pixels(160, 80, QImage::Format_ARGB32);
        pixels.fill(Qt::blue);
        QVERIFY(pixels.save(root.filePath("assets/photo.png")));
        const auto path = root.filePath("Picture.md");
        const QByteArray initial("![photo|160x80](assets/photo.png)\n");
        QVERIFY(write(path, initial));
        ui::MainWindow window(root.path());
        window.show();
        QVERIFY(window.openFile(path));
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live);
        QTest::qWait(20);
        auto select = [&] {
            const auto found = live->document()->find(QString(QChar::ObjectReplacementCharacter));
            if (found.isNull()) return false;
            QTextCursor cursor(live->document());
            cursor.setPosition(found.selectionStart());
            QTest::mouseClick(live->viewport(), Qt::LeftButton, Qt::NoModifier,
                              live->cursorRect(cursor).topLeft() + QPoint(10,10));
            return true;
        };
        QVERIFY(select());
        auto *handle = live->findChild<QToolButton *>("imageResizeHandle4");
        QTRY_VERIFY(handle && handle->isVisible());
        const auto drag = [&](bool proportional, QPoint delta = QPoint(20, 10)) {
            QTest::mousePress(handle, Qt::LeftButton, proportional ? Qt::ShiftModifier : Qt::NoModifier);
            const auto destination = handle->mapToGlobal(handle->rect().center()) + delta;
            QMouseEvent move(QEvent::MouseMove, handle->mapFromGlobal(destination), destination,
                Qt::NoButton, Qt::LeftButton, proportional ? Qt::ShiftModifier : Qt::NoModifier);
            QApplication::sendEvent(handle, &move);
        };
        const auto cursorWidth = live->cursorWidth();
        drag(false);
        QCOMPARE(live->cursorWidth(), 0);
        QTest::mouseRelease(handle, Qt::LeftButton);
        QCOMPARE(live->cursorWidth(), cursorWidth);
        QVERIFY(window.editor()->toPlainText().contains(u"|180x90]"));
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText().toUtf8(), initial);
        QVERIFY(select());
        drag(true);
        QTest::keyClick(live, Qt::Key_Escape);
        QCOMPARE(live->cursorWidth(), cursorWidth);
        QTest::mouseRelease(handle, Qt::LeftButton);
        QCOMPARE(window.editor()->toPlainText().toUtf8(), initial);
        QVERIFY(select());
        drag(true, QPoint(20, 40));
        QTest::mouseRelease(handle, Qt::LeftButton);
        QVERIFY(window.editor()->toPlainText().contains(u"|240x120]"));
        const auto found = live->document()->find(QString(QChar::ObjectReplacementCharacter));
        QTextCursor at(live->document());
        at.setPosition(found.selectionStart());
        QTest::mouseClick(live->viewport(), Qt::LeftButton, Qt::NoModifier, live->cursorRect(at).topLeft() + QPoint(10,10));
        QTest::keyClick(live, Qt::Key_Right);
        QVERIFY(!handle->isVisible());
        live->setEditable(false);
        QVERIFY(!handle->isVisible());
        QVERIFY(saveAll(window));
    }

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
            QVERIFY(href.startsWith(u"lotus-footnote:"));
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
            QVERIFY(returnHref.startsWith(u"lotus-footnote:"));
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
        live->setSourceSelection(0, 0);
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
        QVERIFY(QDir().mkpath(root.filePath(".lotus")));
        QVERIFY(write(root.filePath("template.md"), "# {{title}}\n{{date}}\n"));
        QVERIFY(write(root.filePath(".lotus/note_organization.json"), R"({"dailyTemplate":"template.md"})"));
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
        if (const auto folder = qEnvironmentVariable("LOTUS_TABLE_QA"); !folder.isEmpty())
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
        if (const auto folder = qEnvironmentVariable("LOTUS_TABLE_QA"); !folder.isEmpty()) {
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
        if (const auto folder = qEnvironmentVariable("LOTUS_TABLE_QA"); !folder.isEmpty())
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
        auto peer = lotus_sync::SynchronizedDocument::create(812);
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
            auto *live = groups(window).first()->currentWidget()->findChild<ui::LivePreview *>("workspaceLivePreview");
            QVERIFY(live);
            live->setSourceSelection(3, 3);
            QVERIFY(window.splitEditor(Qt::Horizontal));
            QVERIFY(QMetaObject::invokeMethod(&window, "onActionTogglePreview"));
            QVERIFY(QMetaObject::invokeMethod(&window, "onActionTogglePreview"));
            QVERIFY(window.close());
        }
        const auto layout = read(root.filePath(".lotus/workspace.json"));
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
        QVERIFY(QDir().mkpath(root.filePath(".lotus/attachments")));
        QVERIFY(QDir().mkpath(root.filePath(".hidden_dir")));
        QVERIFY(QDir().mkpath(root.filePath("notes")));
        QVERIFY(write(root.filePath("notes/nested.md"), "Nested"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("a.md")));
        auto *tree = window.findChild<QTreeView *>("fileExplorer");
        auto *proxy = qobject_cast<QSortFilterProxyModel *>(tree->model());
        QVERIFY(proxy);
        auto *model = qobject_cast<QFileSystemModel *>(proxy->sourceModel());
        QVERIFY(model);
        QTRY_VERIFY(proxy->mapFromSource(model->index(root.filePath("a.md"))).isValid());
        QTRY_VERIFY(proxy->mapFromSource(model->index(root.filePath("notes"))).isValid());
        QVERIFY(!proxy->mapFromSource(model->index(root.filePath(".lotus"))).isValid());
        QVERIFY(!proxy->mapFromSource(model->index(root.filePath(".hidden_dir"))).isValid());
        // Simulate Windows QFileSystemModel exposing dot-prefixed directories and verify the proxy still hides them.
        model->setFilter(model->filter() | QDir::Hidden);
        QTRY_VERIFY(model->index(root.filePath(".lotus")).isValid());
        QTRY_VERIFY(model->index(root.filePath(".hidden_dir")).isValid());
        QVERIFY(!proxy->mapFromSource(model->index(root.filePath(".lotus"))).isValid());
        QVERIFY(!proxy->mapFromSource(model->index(root.filePath(".hidden_dir"))).isValid());
        QVERIFY(proxy->mapFromSource(model->index(root.filePath("notes"))).isValid());
        for (const auto &path : {"a.md", "b.md", "c.md"}) {
            const auto index = proxy->mapFromSource(model->index(root.filePath(path)));
            QVERIFY(index.isValid());
            QVERIFY(QMetaObject::invokeMethod(&window, "onFileTreeClicked", Qt::DirectConnection, Q_ARG(QModelIndex, index)));
        }
        QCOMPARE(tabs(window), 2);
        const auto names = groups(window).first();
        bool hasA = false;
        for (int i = 0; i < names->count(); ++i) hasA |= names->tabText(i).startsWith("a");
        QVERIFY(hasA);

        auto transport = std::make_shared<lotus_sync::HttpSyncTransport>(QUrl(QStringLiteral("http://127.0.0.1:8080")));
        lotus_sync::AttachmentSync attachments(root.path(), QUuid::createUuid().toString(QUuid::WithoutBraces), transport);
        QString attachmentError;
        QVERIFY2(attachments.open(&attachmentError), qPrintable(attachmentError));
        const auto statuses = attachments.statuses(&attachmentError);
        QVERIFY2(attachmentError.isEmpty(), qPrintable(attachmentError));
        QVERIFY(statuses.isEmpty());
    }
    void corruptLayoutAndBinaryOpenCannotAlterNotes() {
        QTemporaryDir root;
        QVERIFY(write(root.filePath("note.md"), "unchanged"));
        QVERIFY(QDir().mkpath(root.filePath(".lotus")));
        QVERIFY(write(root.filePath(".lotus/workspace.json"), "{invalid"));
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
        const auto output = qEnvironmentVariable("LOTUS_WORKSPACE_SCREENSHOTS");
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
        auto peer = lotus_sync::SynchronizedDocument::create(17001);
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
        QCOMPARE(window.changeQueue().listRevisions(id).front().kind, lotus_sync::RevisionKind::Save);

        editor->moveCursor(QTextCursor::End);
        editor->insertPlainText("Second\n");
        QVERIFY(editor->document()->isModified());
        QTRY_COMPARE_WITH_TIMEOUT(read(path), first + "Second\r\n", 4000);
        const auto revisions = window.changeQueue().listRevisions(id);
        QCOMPARE(revisions.size(), 2);
        QCOMPARE(revisions.front().kind, lotus_sync::RevisionKind::Autosave);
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
        QCOMPARE(window.changeQueue().listRevisions(id).front().kind, lotus_sync::RevisionKind::Restore);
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
        auto remote = lotus_sync::SynchronizedDocument::create(55241);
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
        QCOMPARE(window.changeQueue().listRevisions(id).front().kind, lotus_sync::RevisionKind::Autosave);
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
        auto peer = lotus_sync::SynchronizedDocument::create(17391);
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

    void proportionalImageResizeHandlesShiftToggleAndCoalescing() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QVERIFY(QDir().mkpath(root.filePath("assets")));
        QImage pixels(3200, 1600, QImage::Format_ARGB32);
        pixels.fill(Qt::darkCyan);
        QVERIFY(pixels.save(root.filePath("assets/large.png")));
        QImage small(160, 80, QImage::Format_ARGB32);
        small.fill(Qt::blue);
        QVERIFY(small.save(root.filePath("assets/small.png")));

        const auto note = root.filePath("Proportional.md");
        const QByteArray initial("![small|160x80](assets/small.png)\n\n> ![quoted|160x80](assets/small.png)\n");
        QVERIFY(write(note, initial));
        ui::MainWindow window(root.path());
        window.resize(1280, 800);
        window.show();
        QVERIFY(window.openFile(note));
        auto *live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live);
        QTest::qWait(20);
        const int initialDecodes = live->imageDecodeCount();
        QVERIFY(initialDecodes >= 1);

        const auto selectImage = [&](int occurrence) {
            QTextCursor search(live->document());
            for (int i = 0; i <= occurrence; ++i) {
                search = live->document()->find(QString(QChar::ObjectReplacementCharacter), search);
                if (search.isNull()) return false;
            }
            QTextCursor at(live->document());
            at.setPosition(search.selectionStart());
            QTest::mouseClick(live->viewport(), Qt::LeftButton, Qt::NoModifier,
                              live->cursorRect(at).topLeft() + QPoint(10, 10));
            return true;
        };
        const auto handleCenter = [](QToolButton *h) {
            return h->mapTo(h->parentWidget(), h->rect().center());
        };
        const auto dragHandle = [&](int index, QPoint delta, Qt::KeyboardModifiers mods) -> QToolButton * {
            auto *h = live->findChild<QToolButton *>(QStringLiteral("imageResizeHandle%1").arg(index));
            if (!h || !h->isVisible()) return nullptr;
            QTest::mousePress(h, Qt::LeftButton, mods);
            const auto dest = h->mapToGlobal(h->rect().center()) + delta;
            QMouseEvent move(QEvent::MouseMove, h->mapFromGlobal(dest), dest, Qt::NoButton, Qt::LeftButton, mods);
            QApplication::sendEvent(h, &move);
            return h;
        };

        // 1. Corner handles with Shift keep opposite corner anchored.
        QVERIFY(selectImage(0));
        auto *frame = live->findChild<QWidget *>("imageResizeFrame");
        QVERIFY(frame);
        auto *br = live->findChild<QToolButton *>("imageResizeHandle4");
        auto *tl = live->findChild<QToolButton *>("imageResizeHandle0");
        QTRY_VERIFY(br && br->isVisible() && tl && tl->isVisible());
        const QPoint initialBr = handleCenter(br);
        QVERIFY(dragHandle(0, QPoint(-40, -10), Qt::ShiftModifier));
        QCOMPARE(handleCenter(br), initialBr);
        QCOMPARE(handleCenter(tl), initialBr - QPoint(200, 100));
        QTest::mouseRelease(tl, Qt::LeftButton);
        QVERIFY(window.editor()->toPlainText().contains(u"|200x100]"));
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText().toUtf8(), initial);

        // 2. Side handle WITHOUT Shift changes only its axis; WITH Shift scales proportionally around opposite midpoint.
        QVERIFY(selectImage(0));
        auto *rightHandle = dragHandle(3, QPoint(40, 30), Qt::NoModifier);
        QVERIFY(rightHandle);
        QTest::mouseRelease(rightHandle, Qt::LeftButton);
        QVERIFY(window.editor()->toPlainText().contains(u"|200x80]"));
        window.editor()->undo();

        QVERIFY(selectImage(0));
        auto *leftHandle = live->findChild<QToolButton *>("imageResizeHandle7");
        const QPoint anchoredLeftMid = handleCenter(leftHandle);
        rightHandle = dragHandle(3, QPoint(40, 30), Qt::ShiftModifier);
        QVERIFY(rightHandle);
        QCOMPARE(handleCenter(leftHandle), anchoredLeftMid);
        QCOMPARE(handleCenter(rightHandle), anchoredLeftMid + QPoint(200, 0));
        QTest::mouseRelease(rightHandle, Qt::LeftButton);
        QVERIFY(window.editor()->toPlainText().contains(u"|200x100]"));
        window.editor()->undo();

        QVERIFY(selectImage(0));
        auto *topHandle = live->findChild<QToolButton *>("imageResizeHandle1");
        const QPoint anchoredTopMid = handleCenter(topHandle);
        auto *bottomHandle = dragHandle(5, QPoint(25, 20), Qt::ShiftModifier);
        QVERIFY(bottomHandle);
        QCOMPARE(handleCenter(topHandle), anchoredTopMid);
        QCOMPARE(handleCenter(bottomHandle), anchoredTopMid + QPoint(0, 100));
        QTest::mouseRelease(bottomHandle, Qt::LeftButton);
        QVERIFY(window.editor()->toPlainText().contains(u"|200x100]"));
        window.editor()->undo();

        // 3. Toggling Shift mid-drag (stationary and moving) never jumps.
        QVERIFY(selectImage(0));
        auto *h4 = live->findChild<QToolButton *>("imageResizeHandle4");
        QTest::mousePress(h4, Qt::LeftButton, Qt::NoModifier);
        const auto startGlobal = h4->mapToGlobal(h4->rect().center());
        const auto step1 = startGlobal + QPoint(40, 80); // 160x80 -> 200x160
        QMouseEvent move1(QEvent::MouseMove, h4->mapFromGlobal(step1), step1, Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(h4, &move1);
        const QRect beforeShift = frame->geometry();
        QKeyEvent shiftDown(QEvent::KeyPress, Qt::Key_Shift, Qt::ShiftModifier);
        QApplication::sendEvent(live, &shiftDown);
        QCOMPARE(frame->geometry(), beforeShift);
        const auto step2 = step1 + QPoint(40, 10); // 200x160 * 1.2 = 240x192
        QMouseEvent move2(QEvent::MouseMove, h4->mapFromGlobal(step2), step2, Qt::NoButton, Qt::LeftButton, Qt::ShiftModifier);
        QApplication::sendEvent(h4, &move2);
        const QRect beforeReleaseShift = frame->geometry();
        QKeyEvent shiftUp(QEvent::KeyRelease, Qt::Key_Shift, Qt::NoModifier);
        QApplication::sendEvent(live, &shiftUp);
        QCOMPARE(frame->geometry(), beforeReleaseShift);
        const auto step3 = step2 + QPoint(10, 8); // 250x200
        QMouseEvent move3(QEvent::MouseMove, h4->mapFromGlobal(step3), step3, Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(h4, &move3);
        QTest::mouseRelease(h4, Qt::LeftButton);
        QVERIFY(window.editor()->toPlainText().contains(u"|250x200]"));
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText().toUtf8(), initial);
        window.editor()->redo();
        QVERIFY(window.editor()->toPlainText().contains(u"|250x200]"));
        window.editor()->undo();

        // 4. Layout limits preserve aspect ratio and keep handles attached (narrow window + blockquote).
        window.resize(420, 600);
        QTest::qWait(30);
        QVERIFY(selectImage(1));
        bottomHandle = dragHandle(5, QPoint(0, 1000), Qt::ShiftModifier);
        QVERIFY(bottomHandle);
        const QPoint clampedBottom = handleCenter(bottomHandle);
        const QPoint clampedRight = handleCenter(live->findChild<QToolButton *>("imageResizeHandle3"));
        const QPoint clampedLeft = handleCenter(live->findChild<QToolButton *>("imageResizeHandle7"));
        const int clampedW = clampedRight.x() - clampedLeft.x();
        const int clampedH = clampedBottom.y() - handleCenter(live->findChild<QToolButton *>("imageResizeHandle1")).y();
        QVERIFY(clampedW <= live->viewport()->width() - 24 - 15);
        QVERIFY(qAbs(double(clampedW) / qMax(1, clampedH) - 2.0) < 0.05);
        QTest::mouseRelease(bottomHandle, Qt::LeftButton);
        const QRegularExpression dimRe(QStringLiteral(R"(\|([0-9]+)x([0-9]+)\])"));
        const auto dimMatch = dimRe.match(window.editor()->toPlainText().mid(window.editor()->toPlainText().indexOf(u"quoted")));
        QVERIFY(dimMatch.hasMatch());
        const int committedW = dimMatch.captured(1).toInt();
        const int committedH = dimMatch.captured(2).toInt();
        QVERIFY(committedW <= live->viewport()->width() - 24 - 15);
        QVERIFY(qAbs(committedW - clampedW) <= 1);
        QVERIFY(qAbs(committedH - clampedH) <= 1);
        QVERIFY(qAbs(double(committedW) / qMax(1, committedH) - 2.0) < 0.05);
        window.editor()->undo();

        // Minimum bound preserves 2:1 ratio (2x1).
        QVERIFY(selectImage(0));
        h4 = dragHandle(4, QPoint(-500, -500), Qt::ShiftModifier);
        QVERIFY(h4);
        QTest::mouseRelease(h4, Qt::LeftButton);
        QVERIFY(window.editor()->toPlainText().contains(u"|2x1]"));
        window.editor()->undo();

        // 5. Coalescing and zero redundant disk decodes during rapid drag & commit on near-limit image.
        window.resize(1280, 800);
        const auto largeNote = root.filePath("Large.md");
        QVERIFY(write(largeNote, "![large|640x320](assets/large.png)\n"));
        QVERIFY(saveAll(window));
        QVERIFY(window.closeCurrentTab());
        QVERIFY(window.openFile(largeNote));
        live = window.findChild<ui::LivePreview *>("workspaceLivePreview");
        QVERIFY(live);
        QTest::qWait(20);
        const int decodesAfterOpen = live->imageDecodeCount();
        QCOMPARE(decodesAfterOpen, 1);
        QVERIFY(selectImage(0));
        h4 = live->findChild<QToolButton *>("imageResizeHandle4");
        QTRY_VERIFY(h4 && h4->isVisible());
        const int flushesBefore = live->imageResizeFlushCount();
        QElapsedTimer dragTimer;
        dragTimer.start();
        QTest::mousePress(h4, Qt::LeftButton, Qt::ShiftModifier);
        const auto originPos = h4->mapToGlobal(h4->rect().center());
        for (int step = 1; step <= 60; ++step) {
            const auto pos = originPos + QPoint(step * 2, step);
            QMouseEvent move(QEvent::MouseMove, h4->mapFromGlobal(pos), pos, Qt::NoButton, Qt::LeftButton, Qt::ShiftModifier);
            QApplication::sendEvent(h4, &move);
        }
        const qint64 burstMs = dragTimer.elapsed();
        const int burstFlushes = live->imageResizeFlushCount() - flushesBefore;
        // Native painting can take longer than one frame per event on a busy
        // Windows runner. Only a burst faster than the frame budget must coalesce.
        const int maxCoalescedFlushes = qMin(60, qMax(14, static_cast<int>(burstMs / 4) + 2));
        QVERIFY2(burstFlushes >= 1 && burstFlushes <= maxCoalescedFlushes,
                 qPrintable(QStringLiteral("burstFlushes=%1 burstMs=%2").arg(burstFlushes).arg(burstMs)));
        QCOMPARE(live->imageDecodeCount(), decodesAfterOpen);
        QElapsedTimer releaseTimer;
        releaseTimer.start();
        QTest::mouseRelease(h4, Qt::LeftButton);
        const qint64 releaseMs = releaseTimer.elapsed();
        qInfo("Image resize timings: burst60=%lldms (%d flushes), release=%lldms",
              static_cast<long long>(burstMs), burstFlushes, static_cast<long long>(releaseMs));
        QVERIFY(window.editor()->toPlainText().contains(u"|760x380]"));
        QCOMPARE(live->imageDecodeCount(), decodesAfterOpen);
        QVERIFY(saveAll(window));
        QVERIFY(window.closeCurrentTab());
        QVERIFY(window.openFile(largeNote));
        QVERIFY(window.editor()->toPlainText().contains(u"|760x380]"));
    }
};
QTEST_MAIN(TestWorkspace)
#include "test_workspace.moc"
