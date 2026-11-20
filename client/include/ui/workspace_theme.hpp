#pragma once

#include <QIcon>
#include <QString>

class QWidget;

namespace ui {

struct WorkspaceTheme {
    static constexpr int noteWidth = 848;
    static constexpr int notePadding = 24;
    static constexpr int documentMargin = 12;
    static constexpr auto canvas = "#202126";
    static constexpr auto sidebar = "#191a1f";
    static constexpr auto rail = "#15161a";
    static constexpr auto raised = "#292b33";
    static constexpr auto border = "#343640";
    static constexpr auto text = "#e2e3e9";
    static constexpr auto muted = "#a4a7b5";
    static constexpr auto accent = "#b6a0f5";
    static constexpr auto selection = "#44395f";
    static constexpr auto code = "#dfb88a";
    static constexpr auto quote = "#9fbaa8";
    static constexpr auto error = "#f39a9a";
};

void applyWorkspaceTheme(QWidget *root);
QIcon workspaceIcon(const QString &name);

} // namespace ui
