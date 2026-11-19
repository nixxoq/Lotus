#include "index/markdown_parser.hpp"
#include "core/frontmatter.hpp"

#include <QtTest>

using indexer::MarkdownParser;
using indexer::LinkCompletionKind;

class TestMarkdownLinks : public QObject {
    Q_OBJECT
private:
    static QString renamed(const QString &text, const QString &source, const QString &old_path,
                           const QString &new_path, const QStringList &paths) {
        QString result = text;
        const auto edits = MarkdownParser::renameLinkEdits(text, source, old_path, new_path, paths);
        qsizetype previous = -1;
        for (const auto &edit : edits) {
            if (edit.position <= previous || edit.length < 0) return QStringLiteral("INVALID EDIT ORDER");
            previous = edit.position;
        }
        for (auto it = edits.crbegin(); it != edits.crend(); ++it)
            result.replace(it->position, it->length, it->replacement);
        return result;
    }
private slots:
    void frontmatterEditPreservesUnmanagedYaml() {
        using namespace core;
        const QString source = QString::fromUtf8(
            "\xEF\xBB\xBF---\r\n"
            "# untouched 😀\r\nunknown: {quoted: ': value'}\r\n"
            "title: 'Текст 😀' # useful\r\naliases:\r\n  - \"One\"\r\n  - 'Two'\r\n"
            "tags: [Work, 'team/design']\r\n---\r\n# Body\r\n#work #other \x60#hidden\x60");
        const auto parsed = parseFrontmatter(source);
        QVERIFY2(parsed.error.isEmpty(), qPrintable(parsed.error));
        QCOMPARE(parsed.value(Property::Title).values, QStringList{QString::fromUtf8("Текст 😀")});
        QCOMPARE(parsed.value(Property::Aliases).values, (QStringList{"One", "Two"}));
        QCOMPARE(MarkdownParser::parse(source, {}).tags, (QStringList{"work", "team/design", "other"}));
        const auto titleEdit = editProperty(source, parsed, Property::Title, {"A: new title"});
        QVERIFY(titleEdit.has_value());
        auto edited = source;
        edited.replace(titleEdit->begin, titleEdit->end - titleEdit->begin, titleEdit->text);
        auto expected = source;
        expected.replace(QString::fromUtf8("'Текст 😀'"), QStringLiteral("\"A: new title\""));
        QCOMPARE(edited, expected);

        const auto malformed = parseFrontmatter(QStringLiteral("---\ntitle: [oops\n---\nbody"));
        QVERIFY(!malformed.error.isEmpty());
        QVERIFY(!editProperty(source, malformed, Property::Title, {"New"}));
        const auto complex = QStringLiteral("---\ntags:\n  - a # preserve\n  - b\n---\n");
        QVERIFY(!editProperty(complex, parseFrontmatter(complex), Property::Tags, {"c"}));
    }

    void findsOnlyPlainUnlinkedMentions() {
        const QString note = QString::fromUtf8(
            "---\ntitle: Example\n---\n😀 Example and alias. exampled\n"
            "`Example` [example](relative.md) [[example]] [Example][ref] %% alias %%\n"
            "<!-- alias -->\n~~~\nExample\n~~~\n");
        const auto mentions = MarkdownParser::unlinkedMentions(note, MarkdownParser::mentionPattern({"example", "alias"}));
        QCOMPARE(mentions.size(), 2);
        QCOMPARE(note.mid(mentions[0].first, mentions[0].second), QStringLiteral("Example"));
        QCOMPARE(note.mid(mentions[1].first, mentions[1].second), QStringLiteral("alias"));
    }

    void demoRename() {
        const QString text = QString::fromUtf8("😀 [[02-rename-me]]\r\n![[02-rename-me#Heading|label]]\r\n[read](02-rename-me.md#^block \"title\")\n");
        QCOMPARE(renamed(text, "01-edit-unicode.md", "02-rename-me.md", "02-rename-m22e.md",
                         {"01-edit-unicode.md", "02-rename-me.md"}),
                 QString::fromUtf8("😀 [[02-rename-m22e]]\r\n![[02-rename-m22e#Heading|label]]\r\n[read](02-rename-m22e.md#^block \"title\")\n"));
    }
    void nestedUnicodeAndRelativeTargets() {
        const QStringList paths{"notes/source.md", "old/Заметка.md", "other.md"};
        const QString text = "[[old/Заметка|alias]] [relative](../old/Заметка.md#part) ![image](<../old/Заметка.md> 'title')";
        const auto result = renamed(text, "notes/source.md", "old/Заметка.md", "new/Новое имя.md", paths);
        QCOMPARE(result, QString("[[new/Новое имя|alias]] [relative](../new/%D0%9D%D0%BE%D0%B2%D0%BE%D0%B5%20%D0%B8%D0%BC%D1%8F.md#part) ![image](<../new/Новое имя.md> 'title')"));
        QCOMPARE(MarkdownParser::resolveNoteLink("../new/%D0%9D%D0%BE%D0%B2%D0%BE%D0%B5%20%D0%B8%D0%BC%D1%8F.md", "notes/source.md", {"new/Новое имя.md"}, false), QString("new/Новое имя.md"));
    }
    void preserveIgnoredText() {
        const QString text = "---\ntitle: '[[old]]'\n---\n"
            "`[[old]]` ``[x](old.md)``\n```markdown\n[[old]]\n```\n"
            "~~~\n[old](old.md)\n~~~\n<!-- [[old]] -->\n\\[[old]] \\[old](old.md)\n"
            "[web](https://example.com/old.md) [mail](mailto:old) [[missing]]\n[[old]]";
        auto expected = text;
        expected.replace(expected.lastIndexOf("[[old]]"), 7, "[[new]]");
        QCOMPARE(renamed(text, "source.md", "old.md", "new.md", {"source.md", "old.md"}), expected);
        const auto parsed = MarkdownParser::parse(text, "default");
        QVERIFY(parsed.has_frontmatter);
        QCOMPARE(parsed.title, QString("[[old]]"));
        QCOMPARE(parsed.links.size(), std::size_t(4));
        QCOMPARE(parsed.links.back().target, QString("old"));
    }
    void ambiguousBasenamesRemainUnchanged() {
        const QStringList paths{"a/old.md", "b/old.md", "source.md"};
        QCOMPARE(MarkdownParser::resolveNoteLink("old", "source.md", paths, true), QString());
        QCOMPARE(renamed("[[old]] [[a/old]] [exact](a/old.md)", "source.md", "a/old.md", "a/new.md", paths),
                 QString("[[old]] [[a/new]] [exact](a/new.md)"));
    }
    void movingSourceKeepsOutgoingLinks() {
        const QStringList paths{"a/old.md", "a/sibling.md", "root.md"};
        QCOMPARE(renamed("[sibling](sibling.md) [root](../root.md) [[a/old#self]]", "a/old.md", "a/old.md", "b/deep/new.md", paths),
                 QString("[sibling](../../a/sibling.md) [root](../../root.md) [[b/deep/new#self]]"));
    }
    void movingSourceKeepsRelativeAttachments() {
        const QStringList paths{"guide.md", "assets/report.pdf", "assets/image one.png"};
        const QString text = "[pdf](assets/report.pdf#page=2 \"Report\") ![image](<assets/image one.png#detail> 'Caption')\n"
                             "![[assets/report.pdf#page=3|alias]] ![[/assets/image one.png|100]]\n"
                             "`[code](assets/report.pdf)`\n```\n![code](assets/image.png)\n```\n";
        const QString expected = "[pdf](../assets/report.pdf#page=2 \"Report\") ![image](<../assets/image one.png#detail> 'Caption')\n"
                                 "![[assets/report.pdf#page=3|alias]] ![[/assets/image one.png|100]]\n"
                                 "`[code](assets/report.pdf)`\n```\n![code](assets/image.png)\n```\n";
        QCOMPARE(renamed(text,"guide.md","guide.md","notes/guide.md",paths),expected);
        QCOMPARE(MarkdownParser::resolveNoteLink("../assets/report.pdf","notes/guide.md",paths,false),QString("assets/report.pdf"));
        QVERIFY(MarkdownParser::resolveNoteLink("../assets/report.pdf","notes/guide.md",{"guide.md"},false).isEmpty());
        QVERIFY(MarkdownParser::resolveNoteLink("assets/report.pdf","guide.md",paths,true).isEmpty());
    }
    void localResolutionIsContained() {
        const QStringList paths{"a/source.md", "a/note.md", "note.md", "a/space name.md", "a/a(b).md"};
        QCOMPARE(MarkdownParser::resolveNoteLink("note.md", "a/source.md", paths, false), QString("a/note.md"));
        QCOMPARE(MarkdownParser::resolveNoteLink("../note", "a/source.md", paths, false), QString("note.md"));
        QCOMPARE(MarkdownParser::resolveNoteLink("space%20name.md", "a/source.md", paths, false), QString("a/space name.md"));
        QCOMPARE(MarkdownParser::resolveNoteLink("a\\(b\\).md", "a/source.md", paths, false), QString("a/a(b).md"));
        for (const auto &target : {"../../note.md", "/note.md", "https://example.com/note.md", "file:note.md", "%2Fnote.md", "..%2F..%2Fnote.md", "note.md?x=1"})
            QVERIFY2(MarkdownParser::resolveNoteLink(target, "a/source.md", paths, false).isEmpty(), target);
    }
    void parserSharesSupportedLinkScanner() {
        const auto parsed = MarkdownParser::parse("# Title\n`[[literal]]`\n[real](real.md#heading) ![[wiki#^block|alias]]\n#tag", "default");
        QCOMPARE(parsed.title, QString("Title"));
        QCOMPARE(parsed.links.size(), std::size_t(2));
        QCOMPARE(parsed.links[0].target, QString("real.md"));
        QCOMPARE(parsed.links[0].anchor, QString("heading"));
        QVERIFY(!parsed.links[0].is_wikilink);
        QCOMPARE(parsed.links[1].alias, QString("alias"));
        QCOMPARE(parsed.links[1].anchor, QString("^block"));
        QVERIFY(parsed.links[1].is_embed);
        QVERIFY(parsed.links[1].is_wikilink);
        QVERIFY(parsed.tags.contains("tag"));
    }
    void explicitRootAvoidsNewBasenameCollision() {
        const QStringList paths{"old.md", "folder/new.md", "source.md"};
        QCOMPARE(renamed("[[old#^block|label]] [[old.md]]", "source.md", "old.md", "new.md", paths),
                 QString("[[/new#^block|label]] [[/new.md]]"));
        QCOMPARE(MarkdownParser::resolveNoteLink("/new#^block", "source.md", {"new.md", "folder/new.md"}, true), QString("new.md"));
    }
    void markdownExtensionAndBomFrontmatter() {
        const QStringList paths{"old.markdown", "source.md"};
        const QString text = QString(QChar(0xfeff)) + "---\nexample: [[old]]\n---\n[[old]] [x](old.markdown#^block)\n    [[old]]\n\t[old](old.markdown)\n";
        const QString expected = QString(QChar(0xfeff)) + "---\nexample: [[old]]\n---\n[[new]] [x](new.markdown#^block)\n    [[old]]\n\t[old](old.markdown)\n";
        QCOMPARE(renamed(text, "source.md", "old.markdown", "new.markdown", paths), expected);
        QCOMPARE(MarkdownParser::resolveNoteLink("old", "source.md", paths, true), QString("old.markdown"));
        QVERIFY(MarkdownParser::resolveNoteLink("old", "source.md", {"old.md", "old.markdown"}, true).isEmpty());
    }
    void escapedFilenamePunctuationRoundtrips() {
        const QStringList paths{"old.md", "source.md"};
        const auto result = renamed("[[old#section|alias]] [x](old.md)", "source.md", "old.md", "new#[]|?.md", paths);
        QCOMPARE(result, QString("[[new\\#\\[\\]\\|?#section|alias]] [x](new%23%5B%5D%7C%3F.md)"));
        QCOMPARE(MarkdownParser::resolveNoteLink("new\\#\\[\\]\\|?", "source.md", {"new#[]|?.md"}, true), QString("new#[]|?.md"));
        const auto parsed = MarkdownParser::parse(result, "default");
        QCOMPARE(parsed.links.size(), std::size_t(2));
        QCOMPARE(parsed.links[0].target, QString("new#[]|?"));
        QCOMPARE(parsed.links[0].anchor, QString("section"));
        QCOMPARE(MarkdownParser::resolveNoteLink("new%23%5B%5D%7C%3F.md", "source.md", {"new#[]|?.md"}, false), QString("new#[]|?.md"));
    }
    void targetOnlyEditsPreserveMarkdownSyntax() {
        const QStringList paths{"old.md", "source.md"};
        const QString text = "[nested [label]](old.md \"a title\") [x](old) [[ old#heading | alias ]] ![x](old.md)";
        QCOMPARE(renamed(text, "source.md", "old.md", "new.md", paths),
                 QString("[nested [label]](new.md \"a title\") [x](new) [[ new#heading | alias ]] ![x](new.md)"));
    }
    void completionReplacesOnlyTheActiveFragment() {
        const QString table = QString::fromUtf8("| 😀 ![[a/Nope#Глава|read]] | preserve |");
        const auto caret = table.indexOf(QStringLiteral("pe"));
        auto context = MarkdownParser::linkCompletion(table, caret);
        QVERIFY(context);
        QCOMPARE(context->kind, LinkCompletionKind::Target);
        QVERIFY(context->is_wikilink);
        QVERIFY(context->is_embed);
        QCOMPARE(context->query, QString("a/No"));
        QCOMPARE(table.mid(context->position, context->length), QString("a/Nope"));
        QVERIFY(!context->needs_closer);
        auto edited = table;
        const QStringList paths{"source.md", "b/Notes.md", "a/Notes.md"};
        edited.replace(context->position, context->length,
            MarkdownParser::completeLink(*context, "a/Notes.md", "source.md", paths));
        QCOMPARE(edited, QString::fromUtf8("| 😀 ![[a/Notes#Глава|read]] | preserve |"));

        context = MarkdownParser::linkCompletion(edited, edited.indexOf(QStringLiteral("read")) + 2);
        QVERIFY(context);
        QCOMPARE(context->kind, LinkCompletionKind::Alias);
        QCOMPARE(context->target, QString("a/Notes"));
        QCOMPARE(context->query, QString("re"));
        edited.replace(context->position, context->length,
            MarkdownParser::completeLink(*context, "read | later", "source.md", paths));
        QCOMPARE(MarkdownParser::wikiLinks(edited).first().alias, QString("read | later"));

        const QString draft = QString::fromUtf8("| 😀 [[#^Бл | other |");
        context = MarkdownParser::linkCompletion(draft, draft.indexOf(QStringLiteral(" | other")));
        QVERIFY(context);
        QCOMPARE(context->kind, LinkCompletionKind::Block);
        QCOMPARE(context->query, QString::fromUtf8("Бл"));
        QVERIFY(context->target.isEmpty());
        QVERIFY(context->needs_closer);
        QCOMPARE(MarkdownParser::completeLink(*context, QString::fromUtf8("Блок-1"), "source.md", paths),
                 QString::fromUtf8("Блок-1]]"));
    }
    void markdownCompletionUsesRelativeEncodedDestinations() {
        const QString draft = QString::fromUtf8("[nested [label]](../Н");
        const QString path = QString::fromUtf8("Новое имя#.md");
        auto context = MarkdownParser::linkCompletion(draft, draft.size());
        QVERIFY(context);
        QVERIFY(!context->is_wikilink);
        QCOMPARE(context->query, QString::fromUtf8("../Н"));
        auto edited = draft;
        edited.replace(context->position, context->length,
            MarkdownParser::completeLink(*context, path, "folder/source.md", {path}));
        const auto links = MarkdownParser::parse(edited, "source").links;
        QCOMPARE(links.size(), std::size_t(1));
        QCOMPARE(links.front().target, QString::fromUtf8("../Новое имя#.md"));
        const QString title_link = QStringLiteral("[text](doc.md#old \"keep title\")");
        context = MarkdownParser::linkCompletion(title_link, title_link.indexOf(QStringLiteral("old")) + 1);
        QVERIFY(context);
        QCOMPARE(context->kind, LinkCompletionKind::Heading);
        edited = title_link;
        edited.replace(context->position, context->length,
            MarkdownParser::completeLink(*context, QString::fromUtf8("Раздел #1"), "source.md", {}));
        QCOMPARE(edited, QStringLiteral("[text](doc.md#%D0%A0%D0%B0%D0%B7%D0%B4%D0%B5%D0%BB%20%231 \"keep title\")"));
    }
    void completionSkipsCodeAndEscapedOpeners() {
        for (const QString &input : {QStringLiteral("`[[draft"), QStringLiteral("~~~md\n[[draft"),
             QStringLiteral("    [[draft"), QStringLiteral("<!-- [[draft"), QStringLiteral("\\[[draft"),
             QStringLiteral("\\[label](draft"), QStringLiteral("[link](https://example.test"),
             QStringLiteral("plain ](text")}) {
            QVERIFY2(!MarkdownParser::linkCompletion(input, input.size()), qPrintable(input));
        }
        const QString after_code = QStringLiteral("`[[hidden]]` [[visible");
        const auto completion = MarkdownParser::linkCompletion(after_code, after_code.size());
        QVERIFY(completion);
        QCOMPARE(completion->query, QString("visible"));
    }
    void resolveHeadingsAndExplicitBlocks() {
        const QString note = QString::fromUtf8("---\ntitle: test\n---\n"
            "```markdown\n# Hidden\nline ^fake\n```\n"
            "## **Заголовок** 😀 ##\nFirst paragraph\ncontinued line ^Блок-1\n\n"
            "Setext heading\n-------------\n"
            "The referenced paragraph\n\n^separate\n\n# Repeat\n## repeat\n");
        const auto heading = MarkdownParser::resolveNoteAnchor(note, QString::fromUtf8("Заголовок 😀"), true);
        QCOMPARE(heading, std::optional<qsizetype>(note.indexOf(QString::fromUtf8("Заголовок"))));
        QCOMPARE(MarkdownParser::resolveNoteAnchor(note, "setext-heading", false),
                 std::optional<qsizetype>(note.indexOf(QStringLiteral("Setext heading"))));
        QCOMPARE(MarkdownParser::resolveNoteAnchor(note, QString::fromUtf8("^Блок-1"), true),
                 std::optional<qsizetype>(note.indexOf(QStringLiteral("First paragraph"))));
        QCOMPARE(MarkdownParser::resolveNoteAnchor(note, "^separate", true),
                 std::optional<qsizetype>(note.indexOf(QStringLiteral("The referenced paragraph"))));
        bool ambiguous = false;
        QVERIFY(!MarkdownParser::resolveNoteAnchor(note, "repeat", true, &ambiguous));
        QVERIFY(ambiguous);
        QVERIFY(!MarkdownParser::resolveNoteAnchor(note, "missing", true, &ambiguous));
        QVERIFY(!ambiguous);
        QVERIFY(!MarkdownParser::resolveNoteAnchor(note, "Hidden", true));
        QVERIFY(!MarkdownParser::resolveNoteAnchor(note, "^fake", true));
    }
};

QTEST_GUILESS_MAIN(TestMarkdownLinks)
#include "test_markdown_links.moc"
