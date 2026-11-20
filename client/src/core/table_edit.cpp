#include "core/table_edit.hpp"

#include <algorithm>
#include <QTextCursor>
#include <QTextDocument>

namespace core {
namespace {
// Append immediately after the visible cells. Keep any extra source cells
// beyond the rendered grid as well as the line's original trailing spaces.
MarkdownEdit appendCells(const QString &source, const MarkdownTableRow &row, int count, const QString &body) {
    const auto end = row.cells[qMin(count, int(row.cells.size())) - 1].end;
    const bool pipe = end < source.size() && source[end] == u'|';
    return {end + int(pipe), 0, pipe ? body : u'|' + body};
}

qsizetype shiftBefore(qsizetype offset, const QList<MarkdownEdit> &edits) {
    const auto original = offset;
    for (const auto &edit : edits)
        if (edit.position < original) offset += edit.inserted.size() - edit.removed;
    return offset;
}
} // namespace

qsizetype markdownBreakLength(QStringView source) {
    for (const auto marker : {QStringView(u"<br>"), QStringView(u"<br/>"), QStringView(u"<br />")})
        if (source.startsWith(marker, Qt::CaseInsensitive)) return marker.size();
    return 0;
}

TableEdit appendTableRow(const MarkdownTableSpan &table, int column) {
    const auto end = table.rows.last().source.end;
    return {{{end, 0, QStringLiteral("\n|") + QStringLiteral(" |").repeated(table.columns)}},
            end + 3 + 2 * qBound(0, column, table.columns - 1)};
}

TableEdit appendTableColumn(const QString &source, const MarkdownTableSpan &table, int row) {
    TableEdit result;
    row = qBound(0, row, int(table.rows.size()) - 2);
    const int selected = row == 0 ? 0 : row + 1;
    qsizetype shift = 0;
    for (int i = 0; i < table.rows.size(); ++i) {
        const auto &line = table.rows[i];
        const auto missing = qMax(0, table.columns - int(line.cells.size()));
        auto edit = appendCells(source, line, table.columns,
                                QStringLiteral(" |").repeated(missing) +
                                (i == 1 ? QStringLiteral(" --- |") : QStringLiteral(" |")));
        if (i == selected) result.caret = edit.position + shift + edit.inserted.size() - 1;
        shift += edit.inserted.size();
        result.edits.append(std::move(edit));
    }
    return result;
}

TableEdit moveTableColumn(const QString &source, const MarkdownTableSpan &table, int from, int to) {
    if (from < 0 || to < 0 || from >= table.columns || to >= table.columns || from == to) return {};
    TableEdit result;
    QList<int> order;
    for (int i = 0; i < table.columns; ++i) order.append(i);
    order.move(from, to);
    for (const auto &row : table.rows) {
        const int actual = qMin(table.columns, int(row.cells.size()));
        const auto value = [&](int i) {
            return i < actual ? source.mid(row.cells[i].begin, row.cells[i].end - row.cells[i].begin)
                              : QStringLiteral(" ");
        };
        int needed = actual;
        for (int i = actual; i < table.columns; ++i)
            if (!value(order[i]).trimmed().isEmpty()) needed = i + 1;
        for (int i = 0; i < actual; ++i) {
            auto replacement = value(order[i]);
            const auto cell = row.cells[i];
            if (replacement.trimmed().isEmpty()) {
                const bool leadingPipe = cell.begin > row.source.begin && source[cell.begin - 1] == u'|';
                const bool trailingPipe = cell.end < row.source.end && source[cell.end] == u'|';
                if (i == 0 && !leadingPipe) replacement.prepend(u'|');
                if (i == actual - 1 && !trailingPipe && needed == actual) replacement.append(u'|');
            }
            if (replacement != value(i))
                result.edits.append({cell.begin, cell.end - cell.begin, std::move(replacement)});
        }
        if (needed > actual) {
            QString suffix;
            for (int i = actual; i < needed; ++i) suffix += value(order[i]) + u'|';
            result.edits.append(appendCells(source, row, table.columns, suffix));
        }
    }
    result.caret = shiftBefore(table.rows.first().cells[to].begin, result.edits);
    return result;
}

TableEdit editTable(const QString &source, const MarkdownTableSpan &table,
                    int row, int column, TableCommand command) {
    using enum TableCommand;
    const int rowIndex = row == 0 ? 0 : row + 1;
    if (row < 0 || rowIndex >= table.rows.size() || column < 0 || column >= table.columns) return {};
    const auto &line = table.rows[rowIndex];
    const auto lineText = [&](const MarkdownTableRow &item) {
        return source.mid(item.source.begin, item.source.end - item.source.begin);
    };
    if (command == RowAbove || command == RowBelow || command == RowDuplicate) {
        if (row == 0 && command != RowBelow) return {};
        const auto value = command == RowDuplicate ? lineText(line)
            : QStringLiteral("|") + QStringLiteral(" |").repeated(table.columns);
        if (command == RowAbove)
            return {{{line.source.begin, 0, value + u'\n'}}, line.source.begin + 1};
        const auto end = (row == 0 ? table.rows[1] : line).source.end;
        return {{{end, 0, u'\n' + value}}, end + 2};
    }
    if (command == RowDelete) {
        if (row == 0) return {};
        return {{{line.source.begin - 1, line.source.end - line.source.begin + 1, {}}},
                 line.source.begin - 1};
    }
    if (command == RowUp || command == RowDown) {
        const int target = rowIndex + (command == RowUp ? -1 : 1);
        if (row == 0 || target < 2 || target >= table.rows.size()) return {};
        const auto &other = table.rows[target];
        const auto &first = target < rowIndex ? other : line;
        const auto &last = target < rowIndex ? line : other;
        auto replacement = lineText(last) + u'\n' + lineText(first);
        return {{{first.source.begin, last.source.end - first.source.begin, replacement}},
                first.source.begin + (target < rowIndex ? 0 : lineText(last).size() + 1)};
    }
    if (command == SortAscending || command == SortDescending) {
        if (table.rows.size() < 4) return {};
        const auto start = table.rows.first().source.begin;
        QTextDocument display;
        const auto map = MarkdownRenderer::renderDocument(display, source.mid(start, table.rows.last().source.end - start));
        struct SortRow {
            int index;
            QString key;
        };
        QList<SortRow> rows;
        for (int i = 2; i < table.rows.size(); ++i) rows.append(SortRow{i, {}});
        for (const auto &cell : map.cells) {
            if (cell.table != 0 || cell.row == 0 || cell.column != column || cell.row > rows.size()) continue;
            QTextCursor cursor(&display);
            cursor.setPosition(cell.documentBegin);
            cursor.setPosition(cell.documentEnd, QTextCursor::KeepAnchor);
            auto text = cursor.selectedText();
            text.remove(QChar::ObjectReplacementCharacter);
            rows[cell.row - 1].key = text.simplified();
        }
        std::stable_sort(rows.begin(), rows.end(), [&](const SortRow &left, const SortRow &right) {
            if (left.key.isEmpty() != right.key.isEmpty()) return !left.key.isEmpty();
            const auto compared = left.key.compare(right.key, Qt::CaseInsensitive);
            return command == SortAscending ? compared < 0 : compared > 0;
        });
        TableEdit result;
        result.caret = line.source.begin;
        for (int i = 0; i < rows.size(); ++i) {
            const auto &old = table.rows[i + 2];
            const auto value = lineText(table.rows[rows[i].index]);
            if (value != lineText(old)) result.edits.append({old.source.begin, old.source.end - old.source.begin, value});
        }
        return result;
    }
    if (command == ColumnMoveLeft || command == ColumnMoveRight)
        return moveTableColumn(source, table, column, column + (command == ColumnMoveLeft ? -1 : 1));
    if (command == AlignLeft || command == AlignCenter || command == AlignRight) {
        const auto cell = table.rows[1].cells[column];
        const auto raw = source.mid(cell.begin, cell.end - cell.begin);
        const auto inner = raw.trimmed();
        if (inner.isEmpty()) return {};
        const auto start = raw.indexOf(inner);
        const auto dashes = QStringLiteral("-").repeated(qMax(3, int(inner.count(u'-'))));
        const auto aligned = (command == AlignRight ? QString{} : QStringLiteral(":")) +
            dashes + (command == AlignLeft ? QString{} : QStringLiteral(":"));
        return {{{cell.begin + start, inner.size(), aligned}}, line.source.begin};
    }
    if (command == ColumnDelete && table.columns <= 1) return {};
    TableEdit result;
    result.caret = line.source.begin;
    for (int i = 0; i < table.rows.size(); ++i) {
        const auto &item = table.rows[i];
        QStringList cells;
        for (const auto &cell : item.cells) cells.append(source.mid(cell.begin, cell.end - cell.begin));
        while (cells.size() < table.columns) cells.append(QStringLiteral(" "));
        if (command == ColumnDelete) cells.removeAt(column);
        else if (command == ColumnDuplicate) cells.insert(column + 1, cells[column]);
        else cells.insert(column + (command == ColumnRight),
                          i == 1 ? QStringLiteral(" --- ") : QStringLiteral(" "));
        const auto first = item.cells.first().begin;
        const auto last = item.cells.last().end;
        auto replacement = cells.join(u'|');
        if ((first == item.source.begin || source[first - 1] != u'|') && cells.first().trimmed().isEmpty())
            replacement.prepend(u'|');
        if ((last == item.source.end || source[last] != u'|') && cells.last().trimmed().isEmpty())
            replacement.append(u'|');
        if (command == ColumnDelete && cells.size() == 1) {
            if (first == item.source.begin || source[first - 1] != u'|') {
                if (!replacement.startsWith(u'|')) replacement.prepend(u'|');
            }
            if (last == item.source.end || source[last] != u'|') {
                if (!replacement.endsWith(u'|')) replacement.append(u'|');
            }
        }
        result.edits.append({first, last - first, replacement});
    }
    result.caret = shiftBefore(result.caret, result.edits);
    return result;
}

TableEdit moveTable(const QString &source, const MarkdownRenderMap &map, int table, qsizetype destination) {
    if (table < 0 || table >= map.tables.size() || destination < 0 || destination > source.size() ||
        !map.tableDropOffsets.contains(destination)) return {};
    const auto &rows = map.tables[table].rows;
    const auto begin = rows.first().source.begin, end = rows.last().source.end;
    if (destination >= begin && destination <= end + 1) return {};
    QString prefix, suffix;
    if (destination > 0) {
        if (source[destination - 1] != u'\n') prefix = QStringLiteral("\n\n");
        else if (destination > 1 && source[destination - 2] != u'\n') prefix = QStringLiteral("\n");
    }
    if (destination < source.size()) {
        if (source[destination] != u'\n') suffix = QStringLiteral("\n\n");
        else if (destination + 1 < source.size() && source[destination + 1] != u'\n') suffix = QStringLiteral("\n");
    } else if (source.endsWith(u'\n')) suffix = QStringLiteral("\n");
    const MarkdownEdit remove{begin, end - begin, {}};
    const MarkdownEdit insert{destination, 0, prefix + source.mid(begin, end - begin) + suffix};
    const bool forward = destination > end;
    return {forward ? QList<MarkdownEdit>{remove, insert} : QList<MarkdownEdit>{insert, remove},
            destination + prefix.size() - (forward ? remove.removed : 0) +
                (rows.first().cells.first().begin - begin)};
}

} // namespace core
