#pragma once

#include "core/table_edit.hpp"
#include <functional>

class QMenu;

namespace ui {

using SubmitMarkdownEdit = std::function<void(const core::TableEdit &)>;
void addMarkdownActions(QMenu &menu, const QString &source, qsizetype begin, qsizetype end,
                        const SubmitMarkdownEdit &submit, std::function<void(bool)> chooseLink);
void addTableActions(QMenu &menu, const QString &source, const core::MarkdownTableSpan &table,
                     int row, int column, const SubmitMarkdownEdit &submit);

} // namespace ui
