#pragma once

#include "core/markdown_renderer.hpp"

namespace core {

struct MarkdownEdit {
    qsizetype position;
    qsizetype removed;
    QString inserted;
};

struct TableEdit {
    QList<MarkdownEdit> edits;
    qsizetype caret{};
};

enum class TableCommand { RowAbove, RowBelow, RowUp, RowDown, RowDuplicate, RowDelete,
                         ColumnLeft, ColumnRight, ColumnMoveLeft, ColumnMoveRight, ColumnDuplicate,
                         ColumnDelete, AlignLeft, AlignCenter, AlignRight, SortAscending, SortDescending };
[[nodiscard]] TableEdit editTable(const QString &source, const MarkdownTableSpan &table,
                                  int row, int column, TableCommand command);
[[nodiscard]] TableEdit appendTableRow(const MarkdownTableSpan &table, int column);
[[nodiscard]] TableEdit appendTableColumn(const QString &source, const MarkdownTableSpan &table, int row);
[[nodiscard]] TableEdit moveTableColumn(const QString &source, const MarkdownTableSpan &table, int from, int to);
[[nodiscard]] TableEdit moveTable(const QString &source, const MarkdownRenderMap &map, int table, qsizetype destination);
[[nodiscard]] qsizetype markdownBreakLength(QStringView source);

} // namespace core
