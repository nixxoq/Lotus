#include "ui/editor_context_menu.hpp"
#include "core/geogebra_block.hpp"

#include <QColor>
#include <QIcon>
#include <QMenu>
#include <QPixmap>
#include <QRegularExpression>
#include <tuple>
#include "index/markdown_parser.hpp"

namespace ui {

namespace {

bool escapedAt(QStringView text, qsizetype position) {
    bool escaped = false;
    while (position > 0 && text[--position] == u'\\') escaped = !escaped;
    return escaped;
}

QString clearInlineFormatting(QStringView text, int depth = 0) {
    if (depth > 12) return text.toString();
    static const QRegularExpression colorMark(QStringLiteral(
        R"rx(^<mark data-color="(?:red|orange|yellow|green|blue|purple)">)rx"));
    const auto links = indexer::MarkdownParser::inlineLinks(text.toString());
    qsizetype linkIndex = 0;
    QString output;
    for (qsizetype offset = 0; offset < text.size();) {
        while (linkIndex < links.size() && links[linkIndex].position < offset) ++linkIndex;
        if (linkIndex < links.size() && links[linkIndex].position == offset) {
            const auto length = links[linkIndex++].length;
            output += text.mid(offset, length);
            offset += length;
            continue;
        }
        if (text[offset] == u'\\' && offset + 1 < text.size()) {
            output += text.mid(offset, 2);
            offset += 2;
            continue;
        }
        const auto symbol = text[offset];
        qsizetype openerSize = 0;
        QString closer;
        if (symbol == u'<') {
            const auto mark = colorMark.matchView(text.mid(offset));
            if (mark.hasMatch()) { openerSize = mark.capturedLength(); closer = QStringLiteral("</mark>"); }
        } else if (QStringView(u"*_~=%$`").contains(symbol)) {
            auto end = offset + 1;
            while (end < text.size() && text[end] == symbol) ++end;
            const auto length = end - offset;
            if (symbol == u'`' || ((symbol == u'*' || symbol == u'_') && length <= 3)
                || ((symbol == u'~' || symbol == u'=' || symbol == u'%') && length == 2)
                || (symbol == u'$' && length <= 2)) {
                openerSize = length;
                closer = text.mid(offset, length).toString();
            }
        }
        const auto body = offset + openerSize;
        const bool literal = symbol == u'`' || symbol == u'$' || symbol == u'%';
        const bool intraword = symbol == u'_' && offset > 0 && text[offset - 1].isLetterOrNumber();
        if (openerSize && body < text.size() && !intraword && (literal || !text[body].isSpace())) {
            auto close = text.indexOf(closer, body);
            while (close >= 0) {
                const auto after = close + closer.size();
                const bool wholeRun = symbol == u'<' ||
                    ((close == body || text[close - 1] != symbol) && (after == text.size() || text[after] != symbol));
                if (close > body && wholeRun && !escapedAt(text, close) &&
                    (literal || !text[close - 1].isSpace()) &&
                    (symbol == u'%' || symbol == u'$' || !text.mid(body, close - body).contains(u'\n'))) {
                    auto content = text.mid(body, close - body);
                    if (symbol == u'`' && content.size() >= 2 && content.startsWith(u' ') && content.endsWith(u' ') &&
                        !content.trimmed().isEmpty()) content = content.mid(1, content.size() - 2);
                    output += literal ? content.toString() : clearInlineFormatting(content, depth + 1);
                    offset = after;
                    break;
                }
                close = text.indexOf(closer, close + 1);
            }
            if (close >= 0) continue;
        }
        output += text.mid(offset, qMax(qsizetype(1), openerSize));
        offset += qMax(qsizetype(1), openerSize);
    }
    return output;
}

} // namespace

void addMarkdownActions(QMenu &menu, const QString &source, qsizetype begin, qsizetype end,
                        const SubmitMarkdownEdit &submit, std::function<void(bool)> chooseLink) {
    const auto selected = source.mid(begin, end - begin);
    const auto replace = [=](const QString &value, qsizetype caret) {
        if (value != selected) submit({{{begin, end - begin, value}}, begin + caret});
    };
    const auto wrap = [=](const QString &left, const QString &right) {
        if (!selected.isEmpty() && selected.size() >= left.size() + right.size()
            && selected.startsWith(left) && selected.endsWith(right)) {
            const auto inner = selected.mid(left.size(), selected.size() - left.size() - right.size());
            replace(inner, inner.size());
        } else if (!selected.isEmpty() && begin >= left.size() &&
                   QStringView(source).mid(begin - left.size(), left.size()) == left &&
                   QStringView(source).mid(end, right.size()) == right) {
            submit({{{begin - left.size(), end - begin + left.size() + right.size(), selected}},
                    end - left.size()});
        } else {
            replace(left + selected + right, left.size() + selected.size());
        }
    };
    menu.addAction(QObject::tr("Add link"), &menu, [chooseLink] { chooseLink(false); });
    menu.addAction(QObject::tr("Add external link"), &menu, [chooseLink] { chooseLink(true); });
    menu.addSeparator();

    auto *format = menu.addMenu(QObject::tr("Format"));
    const auto style = [&](QMenu *group, const QString &label, const QString &left,
                           const QString &right, const QColor &color = {}) {
        auto *action = group->addAction(label, group, [=] { wrap(left, right); });
        if (color.isValid()) {
            QPixmap swatch(12, 12);
            swatch.fill(color);
            action->setIcon(QIcon(swatch));
        }
    };
    style(format, QObject::tr("Bold"), "**", "**");
    style(format, QObject::tr("Italic"), "*", "*");
    style(format, QObject::tr("Strikethrough"), "~~", "~~");
    auto *highlight = format->addMenu(QObject::tr("Highlight"));
    style(highlight, QObject::tr("Default"), "==", "==");
    for (const auto &[name, label, color] : {
             std::tuple{"red", QT_TR_NOOP("Red"), "#dc6969"}, {"orange", QT_TR_NOOP("Orange"), "#e19b55"},
             {"yellow", QT_TR_NOOP("Yellow"), "#d8c96a"}, {"green", QT_TR_NOOP("Green"), "#66b27c"},
             {"blue", QT_TR_NOOP("Blue"), "#6a9be0"}, {"purple", QT_TR_NOOP("Purple"), "#ac89e4"}}) {
        style(highlight, QObject::tr(label), QStringLiteral("<mark data-color=\"%1\">").arg(QLatin1String(name)),
              QStringLiteral("</mark>"), QColor(QString::fromLatin1(color)));
    }
    format->addSeparator();
    format->addAction(QObject::tr("Code"), format, [=] {
        static const QRegularExpression ticks(QStringLiteral("`+"));
        qsizetype length = 1;
        auto matches = ticks.globalMatch(selected);
        while (matches.hasNext()) length = qMax(length, matches.next().capturedLength() + 1);
        const QString delimiter(length, u'`');
        const auto padding = selected.startsWith(u'`') || selected.endsWith(u'`') ? QStringLiteral(" ") : QString();
        wrap(delimiter + padding, padding + delimiter);
    });
    style(format, QObject::tr("Math"), "$", "$");
    style(format, QObject::tr("Comment"), "%%", "%%");
    format->addSeparator();
    format->addAction(QObject::tr("Clear formatting"), format, [=] {
        const auto text = clearInlineFormatting(selected);
        replace(text, text.size());
    })->setEnabled(!selected.isEmpty());

    static const QRegularExpression prefix(QStringLiteral(
        R"(^([ \t]*)(?:(#{1,6}|[-+*][ \t]+\[[ xX]\]|[-+*]|\d+[.)]|>)(?:[ \t]+|$))?)"));
    const auto lineBegin = begin ? source.lastIndexOf(u'\n', begin - 1) + 1 : 0;
    const auto lastSelected = end > begin ? end - 1 : end;
    auto lineEnd = source.indexOf(u'\n', lastSelected);
    if (lineEnd < 0) lineEnd = source.size();
    const auto lines = source.mid(lineBegin, lineEnd - lineBegin).split(u'\n');
    const auto current = prefix.match(lines.first()).captured(2);
    auto *paragraph = menu.addMenu(QObject::tr("Paragraph"));
    const auto paragraphAction = [&](const QString &label, const QString &marker, const QString &active) {
        auto *action = paragraph->addAction(label, paragraph, [=] {
            core::TableEdit edit;
            auto offset = lineBegin;
            qsizetype shift = 0;
            for (int i = 0; i < lines.size(); ++i) {
                const auto match = prefix.match(lines[i]);
                const auto indent = match.capturedLength(1);
                const auto removed = match.capturedLength() - indent;
                const auto insertion = marker == QStringLiteral("1.") ? QString::number(i + 1) + u'.' : marker;
                if (!lines[i].trimmed().isEmpty() || lines.size() == 1) {
                    const auto value = insertion.isEmpty() ? QString{} : insertion + u' ';
                    if (value != lines[i].mid(indent, removed)) {
                        edit.edits.append({offset + indent, removed, value});
                        shift += value.size() - removed;
                    }
                }
                offset += lines[i].size() + 1;
            }
            edit.caret = lineEnd + shift;
            if (!edit.edits.isEmpty()) submit(edit);
        });
        action->setCheckable(true);
        action->setChecked(current.contains(QRegularExpression(active)));
    };
    paragraphAction(QObject::tr("Bullet list"), "-", QStringLiteral("^[-+*]$"));
    paragraphAction(QObject::tr("Numbered list"), "1.", QStringLiteral("^\\d+[.)]$"));
    paragraphAction(QObject::tr("Task list"), "- [ ]", QStringLiteral("\\["));
    paragraph->addSeparator();
    for (int level = 1; level <= 6; ++level) {
        const QString marker(level, u'#');
        paragraphAction(QObject::tr("Heading %1").arg(level), marker, u'^' + marker + u'$');
    }
    paragraphAction(QObject::tr("Body"), {}, QStringLiteral("^$"));
    paragraph->addSeparator();
    paragraphAction(QObject::tr("Quote"), ">", QStringLiteral("^>$"));

    auto *insert = menu.addMenu(QObject::tr("Insert"));
    const auto block = [=](QString value, qsizetype caret) {
        QString left, right;
        if (begin > 0) {
            if (source[begin - 1] != u'\n') left = QStringLiteral("\n\n");
            else if (begin > 1 && source[begin - 2] != u'\n') left = QStringLiteral("\n");
        }
        if (end < source.size()) {
            if (source[end] != u'\n') right = QStringLiteral("\n\n");
            else if (end + 1 < source.size() && source[end + 1] != u'\n') right = QStringLiteral("\n");
        }
        replace(left + value + right, left.size() + caret);
    };
    insert->addAction(QObject::tr("Footnote"), insert, [=] {
        int id = 1;
        while (source.contains(QStringLiteral("[^%1]").arg(id))) ++id;
        const auto note = QStringLiteral("[^%1]").arg(id);
        const auto gap = source.endsWith(u"\n\n") ? QString{} : source.endsWith(u'\n')
            ? QStringLiteral("\n") : QStringLiteral("\n\n");
        const auto definition = gap + note + QStringLiteral(": ");
        const auto reference = selected + note;
        if (end == source.size()) replace(reference + definition, reference.size() + definition.size());
        else submit({{{begin, end - begin, reference}, {source.size(), 0, definition}},
                     source.size() + note.size() + definition.size()});
    });
    insert->addAction(QObject::tr("Table"), insert, [=] {
        QString cell;
        bool escaped = false;
        for (const auto character : selected) {
            if (character == u'\n') cell += QStringLiteral("<br>");
            else {
                if (character == u'|' && !escaped) cell += u'\\';
                cell += character;
            }
            escaped = character == u'\\' && !escaped;
        }
        if (escaped) cell += u'\\';
        block(QStringLiteral("| ") + cell + QStringLiteral(" | Column 2 |\n| --- | --- |\n| | |"), 2);
    });
    insert->addAction(QObject::tr("Callout"), insert, [=] {
        QString quote = selected;
        quote.replace(u'\n', QStringLiteral("\n> "));
        const auto prefix = QStringLiteral("> [!note]\n> ");
        block(prefix + quote, prefix.size());
    });
    insert->addAction(QObject::tr("Horizontal rule"), insert, [=] {
        block(selected.isEmpty() ? QStringLiteral("---") : selected + QStringLiteral("\n\n---"),
              selected.isEmpty() ? 3 : selected.size() + 5);
    });
    insert->addSeparator();
    insert->addAction(QObject::tr("Code block"), insert, [=] {
        QString fence = QStringLiteral("```");
        while (selected.contains(fence)) fence += u'`';
        block(fence + u'\n' + selected + u'\n' + fence, fence.size() + 1);
    });
    insert->addAction(QObject::tr("Math block"), insert, [=] {
        block(QStringLiteral("$$\n") + selected + QStringLiteral("\n$$"), 3);
    });
    insert->addAction(QObject::tr("GeoGebra graph"), insert, [=] {
        const auto body = selected.trimmed().isEmpty() ? QStringLiteral("f(x) = sin(x)") : selected.trimmed();
        const auto text = QStringLiteral("```geogebra app=graphing height=420\n") + body + QStringLiteral("\n```");
        block(text, text.size());
    });
    if (const auto formulaMatch = core::findFormulaOrGeoGebraAt(source, begin, end)) {
        const bool toGeoGebra = formulaMatch->kind != core::FormulaSpanMatch::Kind::GeoGebraFence;
        menu.addAction(toGeoGebra ? QObject::tr("Convert formula to GeoGebra graph")
                                  : QObject::tr("Convert GeoGebra block to LaTeX formula"),
                       &menu, [=] {
            const auto fEdit = core::buildToggleFormulaGeoGebraEdit(source, begin, end);
            if (fEdit.isValid()) {
                submit({{{fEdit.position, fEdit.removed, fEdit.inserted}}, fEdit.caret});
            }
        });
    }
    menu.addSeparator();
}

void addTableActions(QMenu &menu, const QString &source, const core::MarkdownTableSpan &table,
                     int row, int column, const SubmitMarkdownEdit &submit) {
    using enum core::TableCommand;
    const auto action = [&](QMenu *group, const QString &label, core::TableCommand command, bool available = true) {
        if (available) group->addAction(label, group, [&, row, column, command, submit] {
            const auto edit = core::editTable(source, table, row, column, command);
            if (!edit.edits.isEmpty()) submit(edit);
        });
    };
    const bool body = row > 0;
    auto *rows = menu.addMenu(QObject::tr("Row"));
    action(rows, QObject::tr("Add row above"), RowAbove, body);
    action(rows, QObject::tr("Add row below"), RowBelow);
    rows->addSeparator();
    action(rows, QObject::tr("Move row up"), RowUp, row > 1);
    action(rows, QObject::tr("Move row down"), RowDown, body && row + 2 < table.rows.size());
    rows->addSeparator();
    action(rows, QObject::tr("Duplicate row"), RowDuplicate, body);
    action(rows, QObject::tr("Delete row"), RowDelete, body);
    auto *columns = menu.addMenu(QObject::tr("Column"));
    action(columns, QObject::tr("Add column to the left"), ColumnLeft);
    action(columns, QObject::tr("Add column to the right"), ColumnRight);
    columns->addSeparator();
    action(columns, QObject::tr("Move column left"), ColumnMoveLeft, column > 0);
    action(columns, QObject::tr("Move column right"), ColumnMoveRight, column + 1 < table.columns);
    columns->addSeparator();
    action(columns, QObject::tr("Align left"), AlignLeft);
    action(columns, QObject::tr("Align center"), AlignCenter);
    action(columns, QObject::tr("Align right"), AlignRight);
    columns->addSeparator();
    action(columns, QObject::tr("Duplicate column"), ColumnDuplicate);
    action(columns, QObject::tr("Delete column"), ColumnDelete, table.columns > 1);
    menu.addSeparator();
    action(&menu, QObject::tr("Sort by column (A to Z)"), SortAscending, table.rows.size() > 3);
    action(&menu, QObject::tr("Sort by column (Z to A)"), SortDescending, table.rows.size() > 3);
}

} // namespace ui
