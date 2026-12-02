#include <QtTest>
#include "core/geogebra_block.hpp"
#include "core/markdown_renderer.hpp"
#include "core/math_render.hpp"
#include "core/table_edit.hpp"
#include "ui/vault_preview.hpp"
#include <QDir>
#include <QFile>
#include <QImage>
#include <QPainter>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextTable>

class TestPreview : public QObject {
    Q_OBJECT

private slots:
    void noteResourcesAndPublicInvitesUseSeparateSchemes() {
        QTextDocument document;
        const QString invite = QStringLiteral("lotus://join?server=https://example.com#") + QString(43, u'a');
        core::MarkdownRenderer::renderDocument(document, QStringLiteral("[[Note]] [Invite](") + invite + u')');
        QCOMPARE(document.find(QStringLiteral("Note")).charFormat().anchorHref(), QStringLiteral("lotus-note:///Note"));
        QCOMPARE(QUrl(document.find(QStringLiteral("Invite")).charFormat().anchorHref()), QUrl(invite));
    }
    void imagesAndGeoGebraAttachmentsRemainSeparate() {
        const QString source = QStringLiteral("![photo|80x40](assets/photo.png)\n\n"
            "![Wave](assets/wave.ggb)\n\n![[assets/circle.ggb|3d]]\n");
        QTextDocument document;
        core::MarkdownRenderOptions options;
        int imageRequests = 0;
        options.imageResource = [&](const QUrl &url) {
            ++imageRequests;
            if (!url.toString().endsWith(u"photo.png")) return QImage{};
            QImage image(160, 80, QImage::Format_RGB32);
            image.fill(Qt::green);
            return image;
        };
        const auto map = core::MarkdownRenderer::renderDocument(document, source, -1, options);
        QCOMPARE(imageRequests, 1);
        QCOMPARE(map.images.size(), 1);
        QCOMPARE(map.images.first().size, QSizeF(80, 40));
        QCOMPARE(map.geogebraBlocks.size(), 2);
        QCOMPARE(map.geogebraBlocks[0].attachmentTarget, QStringLiteral("assets/wave.ggb"));
        QCOMPARE(map.geogebraBlocks[1].attachmentTarget, QStringLiteral("assets/circle.ggb"));
    }
    void highlightStaysRenderedAtTheCaret_data() {
        QTest::addColumn<QString>("open");
        QTest::addColumn<QString>("close");
        QTest::addColumn<QColor>("background");
        QTest::newRow("Default") << QStringLiteral("==") << QStringLiteral("==") << QColor("#655a2c");
        const QList<QPair<QString, QString>> colors{
            {"red", "#723b40"}, {"orange", "#724d32"}, {"yellow", "#655a2c"},
            {"green", "#335b42"}, {"blue", "#345276"}, {"purple", "#594577"}};
        for (const auto &[name, color] : colors)
            QTest::newRow(name.toLatin1().constData()) << QStringLiteral("<mark data-color=\"%1\">").arg(name)
                                                      << QStringLiteral("</mark>") << QColor(color);
    }

    void highlightStaysRenderedAtTheCaret() {
        QFETCH(QString, open);
        QFETCH(QString, close);
        QFETCH(QColor, background);
        const auto markdown = QStringLiteral("😀 ") + open + QStringLiteral("world") + close + QStringLiteral(" and **bold**");
        const auto world = markdown.indexOf(u"world");
        QTextDocument document;
        for (auto caret : {world, world + 2, world + 5, world + 5 + close.size()}) {
            const auto map = core::MarkdownRenderer::renderDocument(document, markdown, caret);
            QCOMPARE(document.toPlainText(), QStringLiteral("😀 world and bold"));
            QCOMPARE(document.find(QStringLiteral("world")).charFormat().background().color(), background);
            if (caret < world + 5) QCOMPARE(map.sourcePosition(map.documentPosition(caret)), caret);
        }
        const auto map = core::MarkdownRenderer::renderDocument(document, markdown, world - 1);
        QCOMPARE(document.toPlainText(), QStringLiteral("😀 ") + open + u"world" + close + u" and bold");
        QCOMPARE(map.sourcePosition(map.documentPosition(world - 1)), world - 1);
    }

    void commentsRevealIndependentlyOfAdjacentText() {
        const QString markdown = QStringLiteral("**Start** %%hidden\n[[Private link]]%% ==end==\n\n`%%literal%%`\n");
        QTextDocument document;
        auto map = core::MarkdownRenderer::renderDocument(document, markdown);
        QVERIFY(!document.toPlainText().contains(u"hidden"));
        QVERIFY(!document.toPlainText().contains(u"Private link"));
        QVERIFY(document.toPlainText().contains(u"%%literal%%"));
        QVERIFY(document.find(QStringLiteral("end")).charFormat().background().color() == QColor("#655a2c"));
        const auto inside = markdown.indexOf(u"Private") + 2;
        map = core::MarkdownRenderer::renderDocument(document, markdown, inside);
        QVERIFY(document.toPlainText().contains(u"[[Private link]]%%"));
        QVERIFY(!document.toPlainText().contains(u"**Start**"));
        QVERIFY(!document.toPlainText().contains(u"==end=="));
        QVERIFY(document.find(QStringLiteral("Private link")).charFormat().anchorHref().isEmpty());
        QCOMPARE(map.sourcePosition(map.documentPosition(inside)), inside);
    }

    void inlineTokensKeepNeighboringFormatting() {
        const auto markdown = QStringLiteral("| **bold** |\n| --- |\n| *a* [[Note|link]] and `code` |\n");
        QTextDocument document;
        for (auto caret : {markdown.indexOf(u"link") + 1, markdown.indexOf(u"code") + 1}) {
            const auto map = core::MarkdownRenderer::renderDocument(document, markdown, caret);
            QVERIFY(document.toPlainText().contains(u"a link and code"));
            QCOMPARE(document.find(QStringLiteral("link")).charFormat().anchorHref(), QStringLiteral("lotus-note:///Note"));
            QCOMPARE(document.find(QStringLiteral("code")).charFormat().fontFamilies().toStringList(),
                     QStringList{QStringLiteral("monospace")});
            QCOMPARE(map.sourcePosition(map.documentPosition(caret)), caret);
        }
    }

    void footnoteReferencesDefinitionsAndReturnLinks() {
        const auto markdown = QStringLiteral("😀 First[^n], again[^n] and missing[^x].\n\n"
            "```md\n[^n]: Literal.\n```\n\n[^n]: **Note**\n    More text.\n\nFollowing");
        QTextDocument document;
        const auto map = core::MarkdownRenderer::renderDocument(document, markdown);
        const int refOne = markdown.indexOf(u"[^n]");
        const int refTwo = markdown.indexOf(u"[^n]", refOne + 1);
        const int definition = markdown.indexOf(u"[^n]: **");
        const auto target = QStringLiteral("lotus-footnote:/%1").arg(definition);
        const auto anchors = document.find(QStringLiteral("↩1"));
        QCOMPARE(anchors.charFormat().anchorHref(), QStringLiteral("lotus-footnote:/%1").arg(refOne));
        QCOMPARE(document.find(QStringLiteral("↩2")).charFormat().anchorHref(), QStringLiteral("lotus-footnote:/%1").arg(refTwo));
        QTextCursor marker(&document);
        marker.setPosition(map.documentPosition(refOne));
        marker.movePosition(QTextCursor::Right, QTextCursor::KeepAnchor);
        QCOMPARE(marker.charFormat().anchorHref(), target);
        QCOMPARE(marker.charFormat().verticalAlignment(), QTextCharFormat::AlignSuperScript);
        QVERIFY(document.toPlainText().contains(u"n. Note\nMore text."));
        QVERIFY(document.toPlainText().contains(u"x?"));
        QCOMPARE(document.find(QStringLiteral("Note")).charFormat().fontWeight(), QFont::Bold);
        const auto contentEnd = document.find(QStringLiteral("More text.")).selectionEnd();
        QCOMPARE(map.documentPosition(markdown.indexOf(u"More text.") + QStringLiteral("More text.").size()), contentEnd);
    }

    void footnoteMathAndBlocksShareTheMarkdownProjection() {
        const auto source = QStringLiteral(
            "😀 Reference[^1] and another[^2].\n\n"
            "[^1]: = $$r^2$$ **bold** $x_i$ and `$code$`\n"
            "    - [[Note|inside]] with $y^2$\n"
            "    > A *quote*\n"
            "    $$\n"
            "    \\sqrt{2}\n"
            "    $$\n"
            "    ```text\n"
            "    $$literal$$ [[Not a link]]\n"
            "    ```\n\n"
            "[^2]: Separate.\n\n# Following");
        QTextDocument document;
        auto map = core::MarkdownRenderer::renderDocument(document, source);
        for (const auto expr : {u"$$r^2$$", u"$x_i$", u"$y^2$", u"$$\n    \\sqrt{2}"}) {
            QTextCursor cursor(&document);
            cursor.setPosition(map.documentPosition(source.indexOf(QStringView(expr))));
            cursor.movePosition(QTextCursor::Right, QTextCursor::KeepAnchor);
            const auto image = cursor.charFormat().toImageFormat();
            QVERIFY2(image.isValid(), qPrintable(document.toPlainText()));
            QVERIFY(!document.resource(QTextDocument::ImageResource, QUrl(image.name())).value<QImage>().isNull());
        }
        QVERIFY(document.toPlainText().contains(u"1. = "));
        QCOMPARE(document.find(QStringLiteral("bold")).charFormat().fontWeight(), QFont::Bold);
        QCOMPARE(document.find(QStringLiteral("inside")).charFormat().anchorHref(), QStringLiteral("lotus-note:///Note"));
        QVERIFY(document.find(QStringLiteral("quote")).charFormat().fontItalic());
        QVERIFY(document.toPlainText().contains(u"$code$"));
        QVERIFY(document.toPlainText().contains(u"$$literal$$ [[Not a link]]"));
        QVERIFY(document.toPlainText().contains(u"2. Separate."));
        QCOMPARE(document.find(QStringLiteral("Following")).blockFormat().headingLevel(), 1);

        for (const auto caret : {source.indexOf(u"r^2") + 1, source.indexOf(u"sqrt") + 2}) {
            map = core::MarkdownRenderer::renderDocument(document, source, caret);
            QCOMPARE(map.sourcePosition(map.documentPosition(caret)), caret);
            QVERIFY(document.toPlainText().contains(QStringView(source).mid(caret - 1, 3)));
            QVERIFY(document.find(QStringLiteral("bold")).charFormat().fontWeight() == QFont::Bold);
        }
    }

    void unclosedFootnoteMathStopsAtTheDefinitionBoundary() {
        const auto source = QStringLiteral(
            "Ref[^bad] and [^other].\n\n[^bad]: $$\n    broken\n\n"
            "[^other]: Error $$\\nosuchcommand{x}$$.\n\n"
            "# Following\n\n$$x^2$$");
        QTextDocument document;
        core::MarkdownRenderer::renderDocument(document, source);
        QVERIFY(document.toPlainText().contains(u"broken"));
        const auto error = document.find(QStringLiteral("nosuchcommand"));
        QVERIFY(!error.isNull());
        QVERIFY(!error.charFormat().toolTip().isEmpty());
        QCOMPARE(document.find(QStringLiteral("Following")).blockFormat().headingLevel(), 1);
        QCOMPARE(document.toPlainText().count(QChar::ObjectReplacementCharacter), 1);
    }

    void formulasRenderOfflineAndRetainEditableSource() {
        const auto text = QStringLiteral("Inline $x_i^2 + \\frac{1}{2}$\n\n"
            "$$\n\\sqrt{2} + \\sum_{i=0}^{n} i + \\begin{pmatrix}a&b\\\\c&d\\end{pmatrix}\n$$\n\n"
            "$\\nosuchcommand{x}$");
        QTextDocument document;
        auto map = core::MarkdownRenderer::renderDocument(document, text);
        for (const auto start : {text.indexOf(u'$'), text.indexOf(u"$$")}) {
            QTextCursor cursor(&document);
            cursor.setPosition(map.documentPosition(start));
            cursor.movePosition(QTextCursor::Right, QTextCursor::KeepAnchor);
            const auto image = cursor.charFormat().toImageFormat();
            QVERIFY2(image.isValid(), qPrintable(document.toPlainText()));
            QVERIFY(document.resource(QTextDocument::ImageResource, QUrl(image.name())).value<QImage>().width() > 0);
        }
        QVERIFY(!document.find(QStringLiteral("nosuchcommand")).charFormat().toolTip().isEmpty());
        const auto active = text.indexOf(u"x_i") + 1;
        map = core::MarkdownRenderer::renderDocument(document, text, active);
        QVERIFY(document.toPlainText().contains(u"$x_i^2 + \\frac{1}{2}$"));
        QCOMPARE(map.sourcePosition(map.documentPosition(active)), active);
    }

    void headingEmbedFootnotesNavigateInTheOriginalNote() {
        const auto child = QStringLiteral("# Intro 😀\n\n# Chosen\nRef[^inside] and other[^elsewhere].\n\n"
            "[^inside]: body\n\n# Next\n[^elsewhere]: more");
        QTextDocument document;
        core::MarkdownRenderOptions options;
        options.path = "Origin.md";
        options.resolve = [](const QString &, const QString &, bool) { return QStringLiteral("Child.md"); };
        options.load = [&](const QString &) -> std::optional<QString> { return child; };
        core::MarkdownRenderer::renderDocument(document, QStringLiteral("![[Child#Chosen]]"), -1, options);
        QCOMPARE(document.find(QStringLiteral("inside")).charFormat().anchorHref(),
                 QStringLiteral("lotus-footnote:/%1?note=Child.md").arg(child.indexOf(u"[^inside]:")));
        QCOMPARE(document.find(QStringLiteral("elsewhere")).charFormat().anchorHref(),
                 QStringLiteral("lotus-footnote:/%1?note=Child.md").arg(child.indexOf(u"[^elsewhere]:")));
        QCOMPARE(document.find(QStringLiteral("↩")).charFormat().anchorHref(),
                 QStringLiteral("lotus-footnote:/%1?note=Child.md").arg(child.indexOf(u"[^inside]")));
    }

    void testVaultImageContainment() {
        QTemporaryDir root, outside;
        QVERIFY(QDir().mkpath(root.filePath("assets")));
        QVERIFY(QDir().mkpath(root.filePath(".lotus")));
        QImage image(2, 2, QImage::Format_ARGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(root.filePath("assets/image.png")));
        QVERIFY(image.save(outside.filePath("outside.png")));
        QVERIFY(image.save(root.filePath(".lotus/private.png")));
#ifdef Q_OS_WIN
        (void)QFile::link(outside.filePath("outside.png"), root.filePath("assets/linked.png"));
#else
        QVERIFY(QFile::link(outside.filePath("outside.png"), root.filePath("assets/linked.png")));
#endif
        struct PreviewProbe : ui::VaultPreviewBrowser { using VaultPreviewBrowser::loadResource; } browser;
        browser.setNote(root.path(), "note.md");
        const auto resource = browser.loadResource(QTextDocument::ImageResource, QUrl("lotus-note:///assets%2Fimage.png"));
        QCOMPARE(qvariant_cast<QImage>(resource).size(), QSize(2, 2));
        for (const auto &url : {QUrl::fromLocalFile(outside.filePath("outside.png")), QUrl("assets/linked.png"),
                QUrl("lotus-note:///.lotus%2Fprivate.png"), QUrl("../outside.png"), QUrl("https://example.com/image.png")})
            QVERIFY(!browser.loadResource(QTextDocument::ImageResource, url).isValid());

        browser.resize(300, 120);
        browser.show();
        const auto paintsPhoto = [&](const QString &markdown) {
            browser.renderMarkdown(markdown);
            QImage painted(300, 120, QImage::Format_RGB32);
            painted.fill(Qt::white);
            {
                QPainter painter(&painted);
                browser.document()->drawContents(&painter);
            }
            for (int y = 0; y < painted.height(); ++y)
                for (int x = 0; x < painted.width(); ++x)
                    if (painted.pixelColor(x, y) == Qt::blue) return true;
            return false;
        };
        const auto drawsPhoto = [&](const QString &path) {
            return paintsPhoto(QStringLiteral("![Photo|40x20](%1)").arg(path));
        };
        QVERIFY(drawsPhoto(QStringLiteral("assets/image.png")));
        QVERIFY(!drawsPhoto(QUrl::fromLocalFile(outside.filePath("outside.png")).toString(QUrl::FullyEncoded)));
        QVERIFY(!drawsPhoto(QDir(root.path()).relativeFilePath(outside.filePath("outside.png"))));
        QVERIFY(!drawsPhoto(QStringLiteral("assets/linked.png")));
        QVERIFY(!drawsPhoto(QStringLiteral(".lotus/private.png")));

        QFile embed(root.filePath("assets/Embed.md"));
        QVERIFY(embed.open(QIODevice::WriteOnly));
        const QByteArray embeddedImage("![Photo|40x20](image.png)\n");
        QCOMPARE(embed.write(embeddedImage), embeddedImage.size());
        embed.close();
        QVERIFY(paintsPhoto(QStringLiteral("![[assets/Embed]]")));
    }

    void imageDimensionsAndAltRemainVisibleAtTheCaret() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QVERIFY(QDir().mkpath(root.filePath("assets")));
        QImage image(400, 200, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(root.filePath("assets/example.png")));

        ui::VaultPreviewBrowser browser;
        browser.resize(680, 400);
        browser.show();
        browser.setNote(root.path(), "note.md");
        const auto markdown = QStringLiteral("😀\n\n![label\\|literal|320x180](assets/example.png \"title\")\n\n"
                                             "![[assets/example.png|180]]");
        const auto caret = markdown.indexOf(u"literal");
        for (const auto reveal : {qsizetype(-1), caret}) {
            const auto map = browser.renderMarkdown(markdown, reveal);
            QCOMPARE(map.images.size(), 2);
            const QList<qsizetype> starts{markdown.indexOf(u"![label"), markdown.indexOf(u"![[assets")};
            for (qsizetype i = 0; i < starts.size(); ++i) {
                const auto &span = map.images[i];
                const auto position = starts[i];
                QCOMPARE(span.begin, position);
                QCOMPARE(span.documentPosition, map.documentPosition(position));
                QVERIFY(span.editable);
                QVERIFY(!span.addSizeSeparator);
                QTextCursor cursor(browser.document());
                cursor.setPosition(span.documentPosition);
                cursor.movePosition(QTextCursor::Right, QTextCursor::KeepAnchor);
                const auto format = cursor.charFormat().toImageFormat();
                QVERIFY2(format.isValid(), qPrintable(browser.toPlainText()));
                const bool wiki = position > caret;
                QCOMPARE(markdown.mid(span.sizeOffset, span.sizeLength),
                         wiki ? QStringLiteral("180") : QStringLiteral("320x180"));
                QCOMPARE(format.width(), wiki ? 180.0 : 320.0);
                QCOMPARE(format.height(), wiki ? 90.0 : 180.0);
                QCOMPARE(format.property(QTextFormat::ImageAltText).toString(),
                         wiki ? QStringLiteral("assets/example.png") : QStringLiteral("label|literal"));
                QVERIFY(cursor.blockFormat().alignment().testFlag(Qt::AlignHCenter));
            }
        }
    }

    void imageDimensionsRespectViewportAndPreserveOtherMarkdown() {
        QTemporaryDir root;
        QImage image(400, 200, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(root.filePath("example.png")));
        ui::VaultPreviewBrowser browser;
        browser.resize(680, 400);
        browser.show();
        browser.setNote(root.path(), "note.md");
        const QString markdown = QStringLiteral("![[example.png| label\\|literal  ]]\n");
        auto map = browser.renderMarkdown(markdown);
        QCOMPARE(map.images.size(), 1);
        auto span = map.images.constFirst();
        QVERIFY(span.addSizeSeparator);
        QCOMPARE(span.sizeLength, 0);
        auto resized = markdown;
        resized.insert(span.sizeOffset, QStringLiteral("|440x220"));
        QCOMPARE(resized, QStringLiteral("![[example.png| label\\|literal|440x220  ]]\n"));
        map = browser.renderMarkdown(resized);
        QCOMPARE(map.images.constFirst().size, QSizeF(440, 220));

        QSignalSpy widthChanged(&browser, &ui::VaultPreviewBrowser::imageLayoutWidthChanged);
        browser.resize(300, 400);
        QTRY_VERIFY(!widthChanged.isEmpty());
        map = browser.renderMarkdown(resized);
        span = map.images.constFirst();
        QVERIFY(span.size.width() < 300);
        QCOMPARE(span.size.height(), span.size.width() / 2);
        QCOMPARE(resized.mid(span.sizeOffset, span.sizeLength), QStringLiteral("440x220"));

        map = browser.renderMarkdown(QStringLiteral("| Image | Text |\n| --- | --- |\n"
            "| ![a|120x60](example.png) | yes |\n"));
        QCOMPARE(map.cells.size(), 4);
        QCOMPARE(map.images.size(), 1);
        QCOMPARE(map.images.constFirst().size, QSizeF(120, 60));

        const auto normal = browser.renderMarkdown(QStringLiteral("![a|120x60](example.png)\n")).images.constFirst().maxWidth;
        const auto quoted = browser.renderMarkdown(QStringLiteral("> ![a|120x60](example.png)\n")).images.constFirst().maxWidth;
        QVERIFY(normal > 0 && quoted > 0);
        QVERIFY(quoted < normal);
    }

    void imageResourceCacheReusesDecodedPixelsAndInvalidates() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QVERIFY(QDir().mkpath(root.filePath("assets")));
        QImage first(400, 200, QImage::Format_RGB32);
        first.fill(Qt::blue);
        QVERIFY(first.save(root.filePath("assets/example.png")));

        ui::VaultPreviewBrowser browser;
        browser.resize(680, 400);
        browser.setNote(root.path(), "note.md");
        QCOMPARE(browser.imageDecodeCount(), 0);
        auto map = browser.renderMarkdown(QStringLiteral("![a|160x80](assets/example.png)\n"));
        QCOMPARE(map.images.size(), 1);
        QCOMPARE(browser.imageDecodeCount(), 1);

        map = browser.renderMarkdown(QStringLiteral("![a|200x100](assets/example.png)\n"));
        QCOMPARE(map.images.constFirst().size, QSizeF(200, 100));
        QCOMPARE(browser.imageDecodeCount(), 1);

        QImage second(120, 60, QImage::Format_RGB32);
        second.fill(Qt::red);
        QVERIFY(second.save(root.filePath("assets/example.png")));
        browser.invalidateImageCache({QStringLiteral("assets/example.png")});
        map = browser.renderMarkdown(QStringLiteral("![a](assets/example.png)\n"));
        QCOMPARE(map.images.constFirst().size, QSizeF(120, 60));
        QCOMPARE(browser.imageDecodeCount(), 2);
    }
    void tableMenuCommandsAndEmptySortKeys() {
        using enum core::TableCommand;
        const QString markdown = QStringLiteral(
            "| Key | Value |\n| --- | --- |\n| **b** | one |\n| | empty |\n| [[Z|A]] | two |\n\n# Other");
        QTextDocument doc;
        const auto map = core::MarkdownRenderer::renderDocument(doc, markdown);
        QCOMPARE(map.tables.size(), 1);
        const auto edit = [&](core::TableCommand command, int row, int column) {
            auto result = markdown;
            auto edits = core::editTable(markdown, map.tables.first(), row, column, command).edits;
            for (auto it = edits.crbegin(); it != edits.crend(); ++it)
                result.replace(it->position, it->removed, it->inserted);
            return result;
        };
        QCOMPARE(edit(SortAscending, 1, 0),
                 QStringLiteral("| Key | Value |\n| --- | --- |\n| [[Z|A]] | two |\n| **b** | one |\n| | empty |\n\n# Other"));
        QVERIFY(edit(AlignCenter, 1, 0).contains(u"| :---: | --- |"));
        QVERIFY(edit(RowDelete, 1, 0).contains(u"| --- | --- |\n| | empty |"));
        QVERIFY(edit(ColumnDuplicate, 1, 0).contains(u"| Key | Key | Value |"));
    }

    void noteEmbedsAndCalloutFolding() {
        QTextDocument doc;
        core::MarkdownRenderOptions options;
        options.path = "Origin.md";
        options.resolve = [](const QString &target, const QString &, bool) {
            return target == u"Child" ? QStringLiteral("Child.md") : QString{};
        };
        options.load = [](const QString &) -> std::optional<QString> {
            return QStringLiteral("# First\nStarts here\n![[Child#First]]\n\n# Second\nOnly this\nand this\n^item");
        };
        const QString markdown = QStringLiteral("![[Child#First]]\n\n![[Child#^item]]\n\n![[Missing]]\n\n> [!tip]- Folded\n> Hidden text\n\n==Visible==");
        auto map = core::MarkdownRenderer::renderDocument(doc, markdown, -1, options);
        QCOMPARE(map.embeddedPositions.size(), 3);
        const auto plain = doc.toPlainText();
        QVERIFY(plain.contains(u"Starts here"));
        QVERIFY(plain.contains(u"Only this"));
        QVERIFY(plain.contains(u"and this"));
        QVERIFY(!plain.contains(u"and this\n^item"));
        QVERIFY(plain.contains(u"Recursive embed"));
        QVERIFY(plain.contains(u"Missing embed"));
        QVERIFY(plain.contains(u"Folded"));
        QVERIFY(!plain.contains(u"Hidden text"));
        options.collapsed = [](const QString &, bool) { return false; };
        core::MarkdownRenderer::renderDocument(doc, markdown, -1, options);
        QVERIFY(doc.toPlainText().contains(u"Hidden text"));
        QVERIFY(doc.toHtml().contains(u"#655a2c"));
    }

    void nestedCalloutAndTableEmbedRenderTheirContent() {
        QTextDocument document;
        core::MarkdownRenderOptions options;
        options.path = "Origin.md";
        options.resolve = [](const QString &, const QString &, bool) { return QStringLiteral("Child.md"); };
        options.load = [](const QString &) -> std::optional<QString> { return QStringLiteral("Child text"); };
        const auto markdown = QStringLiteral("> [!note]+ Outer\n> - List item\n> > [!tip]- Inner\n"
            "> > **Body**\n\n| Embed |\n| --- |\n| ![[Child]] |\n");
        const auto map = core::MarkdownRenderer::renderDocument(document, markdown, -1, options);
        QCOMPARE(map.embeddedPositions.size(), 1);
        QVERIFY(document.toPlainText().contains(u"Child text"));
        QVERIFY(document.toPlainText().contains(u"• List item"));
        QVERIFY(document.toPlainText().contains(u"Inner"));
        QVERIFY(!document.toPlainText().contains(u"Body"));
        options.collapsed = [](const QString &, bool) { return false; };
        core::MarkdownRenderer::renderDocument(document, markdown, -1, options);
        QCOMPARE(document.find(QStringLiteral("Body")).charFormat().fontWeight(), QFont::Bold);
    }

    void testWikilinkTransformationBasic();
    void testWikilinkWithAlias();
    void testWikilinkWithAnchorAndAlias();
    void testImageEmbed();
    void testEscapedFilenameAndCase();
    void testCodeAndEscapesRemainLiteral();
    void testAliasMarkupEscaped();
    void testRenderToHtmlWithFrontmatter();
    void testRenderHeadingsAndLists();
    void testAdjacentTablesKeepFollowingBlocks();
    void testTableBoundaryVariants();
    void testSourceSpansAndActiveSyntax();
    void tableEditsPreserveSourceAndExcludeFencedDropTargets();
    void geoGebraFenceParsingRoundTripAndReveal();
    void geoGebraAttachmentEmbedsAndOptions();
    void geoGebraFormulaToggleAndPasteDetection();
};

void TestPreview::testWikilinkTransformationBasic() {
    QString md = QStringLiteral("Check out [[Architecture]] for details.");
    QString transformed = core::MarkdownRenderer::transformWikilinks(md);

    QVERIFY(transformed.contains(QStringLiteral("href=\"lotus-note:///Architecture\"")));
    QVERIFY(transformed.contains(QStringLiteral(">Architecture</a>")));
    QVERIFY(!transformed.contains(QStringLiteral("[[Architecture]]")));
}

void TestPreview::testWikilinkWithAlias() {
    QString md = QStringLiteral("See [[Architecture|System Design]] for specs.");
    QString transformed = core::MarkdownRenderer::transformWikilinks(md);

    QVERIFY(transformed.contains(QStringLiteral("href=\"lotus-note:///Architecture\"")));
    QVERIFY(transformed.contains(QStringLiteral(">System Design</a>")));
}

void TestPreview::testWikilinkWithAnchorAndAlias() {
    QString md = QStringLiteral("Read [[Roadmap#Phase 2|Milestone Plan]].");
    QString transformed = core::MarkdownRenderer::transformWikilinks(md);

    QVERIFY(transformed.contains(QStringLiteral("href=\"lotus-note:///Roadmap#Phase%202\"")));
    QVERIFY(transformed.contains(QStringLiteral(">Milestone Plan</a>")));
}

void TestPreview::testImageEmbed() {
    QString md = QStringLiteral("Diagram:\n![[flowchart.png]]\nDone.");
    QString transformed = core::MarkdownRenderer::transformWikilinks(md);

    QVERIFY(transformed.contains(QStringLiteral("<img src=\"lotus-note:///flowchart.png\"")));
    QVERIFY(transformed.contains(QStringLiteral("alt=\"flowchart.png\"")));
}

void TestPreview::testEscapedFilenameAndCase() {
    const auto transformed = core::MarkdownRenderer::transformWikilinks(
        QStringLiteral("😀 [[Notes/New\\#\\[\\]\\|Name.md#Heading|Alias]] end"));
    QVERIFY(transformed.contains(QStringLiteral("href=\"lotus-note:///Notes%2FNew%23%5B%5D%7CName.md#Heading\"")));
    QVERIFY(transformed.startsWith(QStringLiteral("😀 <a ")));
    QVERIFY(transformed.endsWith(QStringLiteral(">Alias</a> end")));
    const auto embedded = core::MarkdownRenderer::transformWikilinks(QStringLiteral("![[image\\#.PNG|<image>]]"));
    QVERIFY(embedded.contains(QStringLiteral("src=\"lotus-note:///image%23.PNG\"")));
    QVERIFY(embedded.contains(QStringLiteral("alt=\"&lt;image&gt;\"")));
}

void TestPreview::testCodeAndEscapesRemainLiteral() {
    const QString markdown = QStringLiteral(
        "---\nexample: [[Old]]\n---\n`[[Old]]`\n```md\n[[Old]]\n```\n"
        "~~~\n[[Old]]\n~~~\n    [[Old]]\n<!-- [[Old]] -->\n\\[[Old]]\n[[Live]]");
    auto expected = markdown;
    expected.replace(QStringLiteral("[[Live]]"), QStringLiteral("<a href=\"lotus-note:///Live\" class=\"lotus-wikilink\">Live</a>"));
    QCOMPARE(core::MarkdownRenderer::transformWikilinks(markdown), expected);
    const auto html = core::MarkdownRenderer::renderToHtml(QStringLiteral("`[[Old]]`\n\n[[Live]]"));
    QVERIFY(html.contains(QStringLiteral("[[Old]]")));
    QVERIFY(!html.contains(QStringLiteral("lotus-note:///Old")));
    QVERIFY(html.contains(QStringLiteral("lotus-note:///Live")));
}

void TestPreview::testAliasMarkupEscaped() {
    const auto transformed = core::MarkdownRenderer::transformWikilinks(
        QStringLiteral("[[Target|<img src=x onerror=\"boom\"> & text]]"));
    QVERIFY(transformed.contains(QStringLiteral("&lt;img src=x onerror=&quot;boom&quot;&gt; &amp; text")));
    QVERIFY(!transformed.contains(QStringLiteral("<img")));
    QVERIFY(transformed.contains(QStringLiteral("href=\"lotus-note:///Target\"")));
}

void TestPreview::testRenderToHtmlWithFrontmatter() {
    QString md = QStringLiteral(
        "---\n"
        "title: Sample Page\n"
        "tags: [preview, test]\n"
        "---\n"
        "# Main Heading\n"
        "Paragraph text."
    );

    QString html = core::MarkdownRenderer::renderToHtml(md);

    QVERIFY(html.contains(QStringLiteral("Frontmatter:")));
    QVERIFY(html.contains(QStringLiteral("title: Sample Page")));
    QVERIFY(html.contains(QStringLiteral("Main Heading")));
    QVERIFY(html.contains(QStringLiteral("Paragraph text.")));
}

void TestPreview::testRenderHeadingsAndLists() {
    QString md = QStringLiteral(
        "# Heading 1\n\n"
        "- Item Alpha\n"
        "- Item Beta\n\n"
        "```cpp\nint x = 42;\n```"
    );

    QString html = core::MarkdownRenderer::renderToHtml(md);
    QVERIFY(html.contains(QStringLiteral("Heading 1")));
    QVERIFY(html.contains(QStringLiteral("Item Alpha")));
    QVERIFY(html.contains(QStringLiteral("Item Beta")));
    QVERIFY(html.contains(QStringLiteral("int x = 42;")));
}

void TestPreview::testAdjacentTablesKeepFollowingBlocks() {
    const auto markdown = QStringLiteral(
        "## Vocabulary\n"
        "| Word | Definition |\n| --- | --- |\n"
        "| spine | **backbone** and `support` with [link](Guide.md) |\n"
        "| | |\n"
        "## Phrases\n"
        "| Phrase | Meaning |\n| --- | --- |\n"
        "| box-office success | *a **hit** film* |\n"
        "Following paragraph.\n");
    QTextDocument document;
    const auto map = core::MarkdownRenderer::renderDocument(document, markdown);
    QList<QTextTable *> tables;
    for (auto *frame : document.rootFrame()->childFrames()) {
        if (auto *table = qobject_cast<QTextTable *>(frame)) tables.append(table);
    }
    QCOMPARE(tables.size(), 2);
    QCOMPARE(tables[0]->rows(), 3);
    QCOMPARE(tables[1]->rows(), 2);
    QCOMPARE(tables[0]->columns(), 2);
    QCOMPARE(tables[1]->columns(), 2);
    QCOMPARE(map.cells.size(), 10);
    for (int column = 0; column < 2; ++column) {
        QVERIFY(tables[0]->cellAt(2, column).firstCursorPosition().block().text().isEmpty());
    }
    const auto heading = document.find(QStringLiteral("Phrases"));
    QVERIFY(!heading.isNull());
    QCOMPARE(heading.block().text(), QStringLiteral("Phrases"));
    QCOMPARE(heading.blockFormat().headingLevel(), 2);
    QVERIFY(heading.selectionStart() > tables[0]->lastPosition());
    QVERIFY(heading.selectionEnd() < tables[1]->firstPosition());
    const auto prose = document.find(QStringLiteral("Following paragraph."));
    QVERIFY(!prose.isNull());
    QVERIFY(prose.selectionStart() > tables[1]->lastPosition());
    QCOMPARE(document.find(QStringLiteral("backbone")).charFormat().fontWeight(), QFont::Bold);
    QVERIFY(document.find(QStringLiteral("hit")).charFormat().fontItalic());
    QCOMPARE(document.find(QStringLiteral("hit")).charFormat().fontWeight(), QFont::Bold);
    QCOMPARE(document.find(QStringLiteral("support")).charFormat().fontFamilies().toStringList(),
             QStringList({QStringLiteral("monospace")}));
    QCOMPARE(document.find(QStringLiteral("link")).charFormat().anchorHref(), QStringLiteral("Guide.md"));

    QTextDocument reading;
    reading.setHtml(core::MarkdownRenderer::renderToHtml(markdown));
    QCOMPARE(reading.toPlainText().split(u'\n', Qt::SkipEmptyParts),
             document.toPlainText().split(u'\n', Qt::SkipEmptyParts));
    QCOMPARE(reading.rootFrame()->childFrames().size(), 2);
}

void TestPreview::testTableBoundaryVariants() {
    for (const auto &separator : {QString(), QStringLiteral("\n")}) {
        const auto markdown = QStringLiteral(
            "| Term | Meaning |\n| --- | --- |\n"
            "| a\\|b | first |\n| | |\n") + separator +
            QStringLiteral("## Phrases\n\nNext paragraph.\n");
        const auto html = core::MarkdownRenderer::renderToHtml(markdown);
        QCOMPARE(html.count(QStringLiteral("<table")), 1);
        QCOMPARE(html.count(QStringLiteral("<tr>")), 3);
        QVERIFY(html.indexOf(QStringLiteral("</table>")) < html.indexOf(QStringLiteral(">Phrases</span></h2>")));
        QVERIFY(html.indexOf(QStringLiteral("Next paragraph.")) > html.indexOf(QStringLiteral("</h2>")));
        QVERIFY(html.contains(QStringLiteral("a|b")));
    }
    const auto prose = core::MarkdownRenderer::renderToHtml(QStringLiteral(
        "| A | B |\n| --- | --- |\n| one | two |\nFollowing paragraph.\n"));
    QVERIFY(prose.indexOf(QStringLiteral("Following paragraph.")) > prose.indexOf(QStringLiteral("</table>")));

    const auto fenced = core::MarkdownRenderer::renderToHtml(QStringLiteral(
        "```md\n| A | B |\n| --- | --- |\nplain text\n```\n"));
    QVERIFY(!fenced.contains(QStringLiteral("<table")));
    QVERIFY(fenced.contains(QStringLiteral("| --- | --- |")));
}

void TestPreview::testSourceSpansAndActiveSyntax() {
    const auto markdown = QStringLiteral(
        "# Heading 😀\n| Term | Definition |\n| --- | --- |\n"
        "| a\\|b | **🧭 compass** <br>second |\n| | |\n"
        "| wiki | [[Target|alias]] |\n");
    QTextDocument document;
    auto map = core::MarkdownRenderer::renderDocument(document, markdown);
    QCOMPARE(map.cells.size(), 8);
    QVERIFY(document.toPlainText().contains(QStringLiteral("a|b")));
    QVERIFY(!document.toPlainText().contains(QStringLiteral("<br>")));
    QCOMPARE(document.find(QStringLiteral("alias")).charFormat().anchorHref(), QStringLiteral("lotus-note:///Target"));
    const auto cell = map.cells[3];
    QCOMPARE(markdown.mid(cell.begin, cell.end - cell.begin), QStringLiteral("**🧭 compass** <br>second"));
    QCOMPARE(map.cells[4].begin, map.cells[4].end);
    QCOMPARE(map.cells[4].documentBegin, map.cells[4].documentEnd);
    const auto compass = markdown.indexOf(QStringLiteral("🧭 compass"));
    const auto rendered = document.find(QStringLiteral("🧭 compass"));
    QCOMPARE(map.documentPosition(compass), rendered.selectionStart());
    QCOMPARE(map.sourcePosition(rendered.selectionStart() + 2), compass + 2);
    map = core::MarkdownRenderer::renderDocument(document, markdown, compass);
    QVERIFY(document.toPlainText().contains(QStringLiteral("**🧭 compass** \nsecond")));
    QCOMPARE(map.cells[3].documentEnd - map.cells[3].documentBegin, cell.end - cell.begin - 3);
    QCOMPARE(map.sourcePosition(map.documentPosition(compass + 2)), compass + 2);
    QVERIFY(!document.toPlainText().contains(QStringLiteral("# Heading")));
    map = core::MarkdownRenderer::renderDocument(document, markdown, 4);
    QVERIFY(document.toPlainText().contains(QStringLiteral("# Heading")));
    QVERIFY(!document.toPlainText().contains(QStringLiteral("**🧭 compass**")));
}

void TestPreview::tableEditsPreserveSourceAndExcludeFencedDropTargets() {
    const auto source = QStringLiteral(
        "## Vocabulary\n\n| Word | Meaning |\n| :--- | ---: |\n"
        "| a\\|b | [[Target|**ярлик**]] | surplus |\n| lone |\n"
        "## Phrases\n\n| Phrase | Meaning |\n| --- | --- |\n| こんにちは | Hi |\n\n"
        "```md\n\n# not a heading\n```\n");
    QTextDocument doc;
    const auto map = core::MarkdownRenderer::renderDocument(doc, source);
    QCOMPARE(map.tables.size(), 2);
    QVERIFY(!map.tableDropOffsets.contains(source.indexOf("# not")));
    const auto apply = [&](const core::TableEdit &change) {
        QString result = source;
        for (auto it = change.edits.crbegin(); it != change.edits.crend(); ++it)
            result.replace(it->position, it->removed, it->inserted);
        return result;
    };
    const auto column = apply(core::appendTableColumn(source, map.tables.first(), 1));
    QVERIFY(column.contains("| Word | Meaning | |\n| :--- | ---: | --- |"));
    QVERIFY(column.contains("| a\\|b | [[Target|**ярлик**]] | | surplus |"));
    QVERIFY(column.contains("| lone | | |\n## Phrases"));
    const auto reordered = apply(core::moveTableColumn(source, map.tables.first(), 0, 1));
    QVERIFY(reordered.contains("| Meaning | Word |\n| ---: | :--- |"));
    QVERIFY(reordered.contains("| [[Target|**ярлик**]] | a\\|b | surplus |\n| | lone |"));
    const auto moved = apply(core::moveTable(source, map, 0, source.size()));
    QCOMPARE(core::MarkdownRenderer::renderDocument(doc, moved).tables.size(), 2);
    QVERIFY(moved.contains(source.mid(source.indexOf("## Phrases"))));
    QVERIFY(moved.indexOf("## Phrases") < moved.indexOf("| Word"));
    QVERIFY(core::moveTable(source, map, 0, source.indexOf("# not")).edits.isEmpty());
}

void TestPreview::geoGebraFenceParsingRoundTripAndReveal() {
    const QString source = QStringLiteral(
        "# Lesson\n\n"
        "```geogebra app=geometry height=500\n"
        "A = (0, 0)\n"
        "B = (3, 4)\n"
        "# state: UEsDBBQACAgI\n"
        "```\n\n"
        "After graph\n");
    QTextDocument doc;
    auto map = core::MarkdownRenderer::renderDocument(doc, source);
    QCOMPARE(map.geogebraBlocks.size(), 1);
    const auto &block = map.geogebraBlocks.first();
    QCOMPARE(block.kind, core::GeoGebraSpec::Kind::FencedBlock);
    QCOMPARE(block.app, core::GeoGebraApp::Geometry);
    QCOMPARE(block.height, 500);
    QCOMPARE(block.commands, QStringList({QStringLiteral("A = (0, 0)"), QStringLiteral("B = (3, 4)")}));
    QCOMPARE(block.stateBase64, QStringLiteral("UEsDBBQACAgI"));
    QVERIFY(block.documentBlockNumber >= 0);
    QVERIFY(!doc.toPlainText().contains(QStringLiteral("A = (0, 0)")));
    QVERIFY(doc.toPlainText().contains(QStringLiteral("After graph")));

    const QString roundTrip = core::serializeGeoGebraFence(block);
    QVERIFY(roundTrip.startsWith(QStringLiteral("```geogebra app=geometry height=500\n")));
    QVERIFY(roundTrip.contains(QStringLiteral("A = (0, 0)\nB = (3, 4)\n")));
    QVERIFY(roundTrip.contains(QStringLiteral("# state: UEsDBBQACAgI\n```")));

    const auto inside = source.indexOf(QStringLiteral("B = (3, 4)"));
    map = core::MarkdownRenderer::renderDocument(doc, source, inside);
    QVERIFY(map.geogebraBlocks.isEmpty());
    QVERIFY(doc.toPlainText().contains(QStringLiteral("A = (0, 0)")));
    QCOMPARE(map.sourcePosition(map.documentPosition(inside)), inside);
}

void TestPreview::geoGebraAttachmentEmbedsAndOptions() {
    const QString source = QStringLiteral(
        "Intro\n\n"
        "![[assets/circle.ggb|3d]]\n\n"
        "![Wave](assets/wave.ggb)\n");
    QTextDocument doc;
    auto map = core::MarkdownRenderer::renderDocument(doc, source);
    QCOMPARE(map.geogebraBlocks.size(), 2);
    QCOMPARE(map.geogebraBlocks[0].kind, core::GeoGebraSpec::Kind::Attachment);
    QCOMPARE(map.geogebraBlocks[0].attachmentTarget, QStringLiteral("assets/circle.ggb"));
    QCOMPARE(map.geogebraBlocks[0].app, core::GeoGebraApp::ThreeD);
    QCOMPARE(map.geogebraBlocks[0].attachmentWikilink, true);

    QCOMPARE(map.geogebraBlocks[1].kind, core::GeoGebraSpec::Kind::Attachment);
    QCOMPARE(map.geogebraBlocks[1].attachmentTarget, QStringLiteral("assets/wave.ggb"));
    QCOMPARE(map.geogebraBlocks[1].attachmentWikilink, false);

    QCOMPARE(core::extractGeoGebraMaterialId(QStringLiteral("https://www.geogebra.org/m/abc123XY")),
             QStringLiteral("abc123XY"));

    auto compact = core::parseGeoGebraFence(
        u"geogebra app=3d height=560 panel=false", u"f(x,y) = x^2 + y^2", 0, 40);
    QCOMPARE(compact.app, core::GeoGebraApp::ThreeD);
    QCOMPARE(compact.height, 560);
    QCOMPARE(compact.showPanel, false);
    const QString compactMd = core::serializeGeoGebraFence(compact);
    QVERIFY(compactMd.startsWith(QStringLiteral("```geogebra app=3d height=560 panel=false\n")));
}

void TestPreview::geoGebraFormulaToggleAndPasteDetection() {
    QCOMPARE(core::normalizeFormulaForLatex(QStringLiteral("y = x²")), QStringLiteral("y = x^2"));
    QCOMPARE(core::normalizeFormulaForLatex(QStringLiteral("f(x) = √(x² + 1) − π")),
             QStringLiteral("f(x) = \\sqrt{x^2 + 1} - \\pi"));

    const auto cmds = core::latexToGeoGebraCommands(QStringLiteral("f(x) = \\frac{1}{x^2 + 1} + \\sin(x)"));
    QCOMPARE(cmds, QStringList({QStringLiteral("f(x) = ((1)/(x^2 + 1)) + sin(x)")}));

    QCOMPARE(core::inferGeoGebraAppForFormula(QStringLiteral("y = x^2")), core::GeoGebraApp::Graphing);
    QCOMPARE(core::inferGeoGebraAppForFormula(QStringLiteral("x^2 + y^2 = 1")), core::GeoGebraApp::Graphing);
    QCOMPARE(core::inferGeoGebraAppForFormula(QStringLiteral("z = x^2 + y^2")), core::GeoGebraApp::ThreeD);
    QCOMPARE(core::inferGeoGebraAppForFormula(QStringLiteral("f(x, y) = x^2 - y^2")), core::GeoGebraApp::ThreeD);

    // Smart paste wraps math equations & LaTeX wrappers, but ignores prose/config/code.
    QCOMPARE(core::tryWrapPastedFormula(QStringLiteral("y = x²"), QString(), 0, 0),
             std::optional<QString>(QStringLiteral("$$y = x^2$$")));
    QCOMPARE(core::tryWrapPastedFormula(QStringLiteral("y = x²"), QStringLiteral("График "), 7, 7),
             std::optional<QString>(QStringLiteral("$y = x^2$")));
    QCOMPARE(core::tryWrapPastedFormula(QStringLiteral("\\[\\frac{1}{x}\\]"), QString(), 0, 0),
             std::optional<QString>(QStringLiteral("$$\\frac{1}{x}$$")));
    QCOMPARE(core::tryWrapPastedFormula(QStringLiteral("width = 420"), QString(), 0, 0), std::nullopt);
    QCOMPARE(core::tryWrapPastedFormula(QStringLiteral("Hello world"), QString(), 0, 0), std::nullopt);
    QCOMPARE(core::tryWrapPastedFormula(QStringLiteral("https://example.com/y=x^2"), QString(), 0, 0), std::nullopt);
    QCOMPARE(core::tryWrapPastedFormula(QStringLiteral("y = x^2"), QStringLiteral("```cpp\n\n```"), 7, 7), std::nullopt);

    const auto applyEdit = [](QString text, const core::FormulaEdit &edit) {
        return text.replace(edit.position, edit.removed, edit.inserted);
    };

    // Display formula -> GeoGebra (3D auto-detected) -> back to LaTeX.
    {
        QString note = QStringLiteral("Заголовок\n\n$$z = x^2 + y^2$$\n\nДальше");
        bool toGgb = false;
        const auto pos = note.indexOf(QStringLiteral("x^2"));
        const auto toGgbEdit = core::buildToggleFormulaGeoGebraEdit(note, pos, pos, &toGgb);
        QVERIFY(toGgb);
        QVERIFY(toGgbEdit.isValid());
        note = applyEdit(note, toGgbEdit);
        QVERIFY(note.contains(QStringLiteral("```geogebra app=3d height=420")));
        QVERIFY(note.contains(QStringLiteral("# latex: z = x^2 + y^2")));

        QTextDocument doc;
        const auto map = core::MarkdownRenderer::renderDocument(doc, note);
        QCOMPARE(map.geogebraBlocks.size(), 1);
        QCOMPARE(map.geogebraBlocks.first().app, core::GeoGebraApp::ThreeD);
        QCOMPARE(map.geogebraBlocks.first().sourceLatex, QStringLiteral("z = x^2 + y^2"));

        const auto backEdit = core::buildGeoGebraToLatexEdit(note, map.geogebraBlocks.first());
        QVERIFY(backEdit.isValid());
        note = applyEdit(note, backEdit);
        QCOMPARE(note, QStringLiteral("Заголовок\n\n$$z = x^2 + y^2$$\n\nДальше"));
    }

    // Inline formula inside text -> GeoGebra fence -> clean round-trip back to inline $...$.
    {
        QString note = QStringLiteral("Текст $y = x^2$ конец");
        const auto pos = note.indexOf(QStringLiteral("x^2"));
        const auto toGgbEdit = core::buildToggleFormulaGeoGebraEdit(note, pos, pos);
        QVERIFY(toGgbEdit.isValid());
        note = applyEdit(note, toGgbEdit);
        QVERIFY(note.startsWith(QStringLiteral("Текст\n\n```geogebra app=graphing")));
        QVERIFY(note.contains(QStringLiteral("# latex: y = x^2\n# latex-inline: true\ny = x^2")));
        QVERIFY(note.endsWith(QStringLiteral("\n```\n\nконец")));

        bool toGgb = true;
        const auto insideFence = note.indexOf(QStringLiteral("y = x^2"));
        const auto backEdit = core::buildToggleFormulaGeoGebraEdit(note, insideFence, insideFence, &toGgb);
        QVERIFY(!toGgb);
        QVERIFY(backEdit.isValid());
        note = applyEdit(note, backEdit);
        QCOMPARE(note, QStringLiteral("Текст $y = x^2$ конец"));
    }

    // Live GeoGebra edits (e.g. sin -> cos + adding graphs & integrals) override stale # latex.
    {
        QString note = QStringLiteral("```geogebra app=graphing height=420\n# latex: f(x) = \\sin(x)\nf(x) = sin(x)\n```");
        QTextDocument doc;
        const auto map = core::MarkdownRenderer::renderDocument(doc, note);
        QCOMPARE(map.geogebraBlocks.size(), 1);

        auto editedSpec = map.geogebraBlocks.first();
        editedSpec.liveObjects = {
            {QStringLiteral("f"), QStringLiteral("function"), QString(), QStringLiteral("f(x) = cos(x)"), QString()},
            {QStringLiteral("g"), QStringLiteral("function"), QString(), QStringLiteral("g(x) = x² - 1"), QString()},
            {QStringLiteral("a"), QStringLiteral("numeric"), QStringLiteral("Integral(f, 0, pi / 2)"),
             QStringLiteral("a = 1"), QStringLiteral("Integral(f, 0, pi / 2)")}
        };
        const auto backEdit = core::buildGeoGebraToLatexEdit(note, editedSpec);
        QVERIFY(backEdit.isValid());
        const QString result = applyEdit(note, backEdit);
        QVERIFY2(!result.contains(QStringLiteral("\\sin(x)")), qPrintable(result));
        QVERIFY2(result.contains(QStringLiteral("\\begin{aligned}")), qPrintable(result));
        QVERIFY2(result.contains(QStringLiteral("f(x) = \\cos(x) \\\\")), qPrintable(result));
        QVERIFY2(result.contains(QStringLiteral("g(x) = x^2 - 1 \\\\")), qPrintable(result));
        QVERIFY2(result.contains(QStringLiteral("a = \\int_{0}^{\\frac{\\pi}{2}} \\cos(x)\\, dx = 1")), qPrintable(result));
        QVERIFY2(result.contains(QStringLiteral("\\end{aligned}")), qPrintable(result));

        const QString innerLatex = result.mid(2, result.size() - 4).trimmed();
        QVERIFY2(core::renderMath(innerLatex, QColor(Qt::white), 18).has_value(),
                 qPrintable(innerLatex));

        const auto roundTripCmds = core::latexToGeoGebraCommands(innerLatex);
        QCOMPARE(roundTripCmds.size(), 3);
        QCOMPARE(roundTripCmds[0], QStringLiteral("f(x) = cos(x)"));
        QCOMPARE(roundTripCmds[1], QStringLiteral("g(x) = x^2 - 1"));
        QCOMPARE(roundTripCmds[2], QStringLiteral("a = Integral(cos(x), 0, ((pi)/(2)))"));
    }

    // Indefinite integral formatting + round-trip.
    {
        const QString indef = core::geoGebraObjectsToLatex({
            {QStringLiteral("F"), QStringLiteral("function"), QStringLiteral("Integral(cos(x))"),
             QStringLiteral("F(x) = sin(x)"), QStringLiteral("Integral(cos(x))")}
        });
        QCOMPARE(indef, QStringLiteral("F = \\int \\cos(x)\\, dx"));
        QVERIFY(core::renderMath(indef, QColor(Qt::white), 18).has_value());
        QCOMPARE(core::latexToGeoGebraCommands(indef), QStringList({QStringLiteral("F = Integral(cos(x))")}));
    }
}

QTEST_MAIN(TestPreview)
#include "test_preview.moc"
