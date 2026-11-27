#include "ui/workspace_theme.hpp"

#include <QFontDatabase>
#include <QIconEngine>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QWidget>
#include <utility>

namespace ui {
namespace {

class WorkspaceIconEngine final : public QIconEngine {
public:
    explicit WorkspaceIconEngine(QString name) : m_name(std::move(name)) {}
    QIconEngine *clone() const override { return new WorkspaceIconEngine(m_name); }

    void paint(QPainter *painter, const QRect &rect, QIcon::Mode mode, QIcon::State state) override {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        const auto size = qMin(rect.width(), rect.height());
        painter->translate(rect.center().x() - size / 2.0, rect.center().y() - size / 2.0);
        painter->scale(size / 24.0, size / 24.0);
        QColor color(mode == QIcon::Selected || state == QIcon::On
                         ? WorkspaceTheme::accent : WorkspaceTheme::muted);
        if (mode == QIcon::Disabled) color.setAlpha(90);
        if (mode == QIcon::Active) color = QColor(WorkspaceTheme::text);
        painter->setPen(QPen(color, 1.65, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter->setBrush(Qt::NoBrush);
        const auto line = [painter](qreal x1, qreal y1, qreal x2, qreal y2) {
            painter->drawLine(QPointF(x1, y1), QPointF(x2, y2));
        };
        if (m_name == QStringLiteral("files")) {
            QPainterPath path;
            path.moveTo(4, 6); path.lineTo(10, 6); path.lineTo(12, 8);
            path.lineTo(20, 8); path.lineTo(20, 19); path.lineTo(4, 19); path.closeSubpath();
            painter->drawPath(path);
        } else if (m_name == QStringLiteral("search")) {
            painter->drawEllipse(QRectF(4, 4, 12, 12)); line(14, 14, 20, 20);
        } else if (m_name == QStringLiteral("graph")) {
            line(7, 7, 17, 8); line(7, 7, 10, 18); line(17, 8, 10, 18);
            painter->setBrush(QColor(WorkspaceTheme::sidebar));
            painter->drawEllipse(QPointF(7, 7), 2.5, 2.5);
            painter->drawEllipse(QPointF(17, 8), 2.5, 2.5);
            painter->drawEllipse(QPointF(10, 18), 2.5, 2.5);
        } else if (m_name == QStringLiteral("attachment")) {
            QPainterPath path;
            path.moveTo(9, 9); path.lineTo(9, 16);
            path.cubicTo(9, 20, 15, 20, 15, 16); path.lineTo(15, 6);
            path.cubicTo(15, 1, 6, 1, 6, 6); path.lineTo(6, 16);
            path.cubicTo(6, 24, 19, 24, 19, 16); path.lineTo(19, 8);
            painter->drawPath(path);
        } else if (m_name == QStringLiteral("sync")) {
            painter->drawArc(QRectF(4, 4, 16, 16), 35 * 16, 135 * 16);
            painter->drawArc(QRectF(4, 4, 16, 16), 215 * 16, 135 * 16);
            line(4, 5, 4, 10); line(4, 10, 9, 10);
            line(20, 14, 15, 14); line(20, 14, 20, 19);
        } else if (m_name == QStringLiteral("settings")) {
            painter->drawEllipse(QRectF(5, 5, 14, 14));
            painter->drawEllipse(QRectF(9, 9, 6, 6));
            for (int angle = 0; angle < 360; angle += 45) {
                painter->save(); painter->translate(12, 12); painter->rotate(angle);
                line(0, -7, 0, -10); painter->restore();
            }
        } else if (m_name == QStringLiteral("back") || m_name == QStringLiteral("forward")) {
            if (m_name == QStringLiteral("forward")) {
                painter->translate(24, 0); painter->scale(-1, 1);
            }
            line(14, 5, 7, 12); line(7, 12, 14, 19);
        } else if (m_name == QStringLiteral("source")) {
            line(8, 7, 3, 12); line(3, 12, 8, 17);
            line(16, 7, 21, 12); line(21, 12, 16, 17); line(14, 4, 10, 20);
        } else if (m_name == QStringLiteral("reading")) {
            QPainterPath path;
            path.moveTo(3, 5); path.cubicTo(6, 4, 9, 5, 12, 7);
            path.cubicTo(15, 5, 18, 4, 21, 5); path.lineTo(21, 19);
            path.cubicTo(18, 18, 15, 18, 12, 20);
            path.cubicTo(9, 18, 6, 18, 3, 19); path.closeSubpath();
            painter->drawPath(path); line(12, 7, 12, 20);
        } else if (m_name == QStringLiteral("edit")) {
            painter->drawRoundedRect(QRectF(3, 4, 18, 16), 2, 2);
            line(7, 9, 17, 9);
            line(7, 13, 15, 13);
            line(7, 17, 12, 17);
        } else if (m_name == QStringLiteral("outline")) {
            for (int y : {6, 12, 18}) {
                line(4, y, 5, y); line(9, y, y == 12 ? 17 : 20, y);
            }
        } else if (m_name == QStringLiteral("plus")) {
            line(12, 5, 12, 19); line(5, 12, 19, 12);
        } else if (m_name == QStringLiteral("close")) {
            line(7, 7, 17, 17); line(7, 17, 17, 7);
        } else {
            painter->drawRoundedRect(QRectF(3, 4, 18, 16), 2, 2);
            if (m_name == QStringLiteral("split-vertical")) line(3, 12, 21, 12);
            else if (m_name == QStringLiteral("split-horizontal")) line(12, 4, 12, 20);
            else line(9, 4, 9, 20);
        }
        painter->restore();
    }

    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State state) override {
        QPixmap result(size);
        result.fill(Qt::transparent);
        QPainter painter(&result);
        paint(&painter, QRect(QPoint(), size), mode, state);
        return result;
    }

private:
    QString m_name;
};

} // namespace

QIcon workspaceIcon(const QString &name) {
    return QIcon(new WorkspaceIconEngine(name));
}

void applyWorkspaceTheme(QWidget *root) {
    QPalette palette;
    palette.setColor(QPalette::Window, QColor(WorkspaceTheme::canvas));
    palette.setColor(QPalette::WindowText, QColor(WorkspaceTheme::text));
    palette.setColor(QPalette::Base, QColor(WorkspaceTheme::canvas));
    palette.setColor(QPalette::AlternateBase, QColor(WorkspaceTheme::raised));
    palette.setColor(QPalette::Text, QColor(WorkspaceTheme::text));
    palette.setColor(QPalette::Button, QColor(WorkspaceTheme::sidebar));
    palette.setColor(QPalette::ButtonText, QColor(WorkspaceTheme::text));
    palette.setColor(QPalette::ToolTipBase, QColor(WorkspaceTheme::raised));
    palette.setColor(QPalette::ToolTipText, QColor(WorkspaceTheme::text));
    palette.setColor(QPalette::Highlight, QColor(WorkspaceTheme::selection));
    palette.setColor(QPalette::HighlightedText, QColor(WorkspaceTheme::text));
    palette.setColor(QPalette::Link, QColor(WorkspaceTheme::accent));
    palette.setColor(QPalette::PlaceholderText, QColor(WorkspaceTheme::muted));
    palette.setColor(QPalette::Disabled, QPalette::Text, QColor(WorkspaceTheme::muted));
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(WorkspaceTheme::muted));
    root->setPalette(palette);
    auto font = QFontDatabase::systemFont(QFontDatabase::GeneralFont);
    font.setPixelSize(13);
    root->setFont(font);
    root->setStyleSheet(QStringLiteral(R"(
        QWidget { color: %1; }
        QMainWindow, QDialog { background: %2; }
        QWidget#workspaceRail { background: %3; border-right: 1px solid %5; }
        QWidget#workspaceSidebar, QWidget#workspaceInspector { background: %4; }
        QWidget#workspaceHeader { background: %2; border-bottom: 1px solid %5; }
        QLabel#noteTitle { color: %1; font-size: 24px; font-weight: 600; }
        QLabel#workspaceWarning { background: #422a30; color: #f6c9cc; padding: 8px 12px; }
        QLabel#workspaceEmpty { color: %6; font-size: 15px; }
        QLabel#breadcrumbs { color: %6; font-size: 12px; }
        QLabel#vaultName { font-weight: 600; padding: 10px 6px; }
        QToolBar { background: %3; border: none; spacing: 4px; padding: 4px; }
        QToolButton { border: 1px solid transparent; border-radius: 5px; padding: 5px; }
        QToolButton:hover, QPushButton:hover { background: %7; }
        QToolButton:checked { background: %8; color: %9; }
        QToolButton:disabled, QPushButton:disabled { color: %6; background: transparent; }
        QToolButton:focus, QPushButton:focus { border: 1px solid %9; }
        QPushButton { background: %7; border: 1px solid %5; border-radius: 5px; padding: 6px 12px; }
        QPushButton:default { border-color: %9; }
        QLineEdit, QComboBox, QSpinBox { background: %2; border: 1px solid %5; border-radius: 5px; padding: 6px; selection-background-color: %8; }
        QLineEdit:focus, QComboBox:focus, QSpinBox:focus { border-color: %9; }
        QTreeView, QListView, QListWidget { background: transparent; border: none; outline: none; selection-background-color: %8; }
        QTreeView::item, QListView::item { padding: 5px 6px; border-radius: 4px; }
        QTreeView::item:hover, QListView::item:hover { background: %7; }
        QTreeView::item:selected, QListView::item:selected { background: %8; color: %1; }
        QTreeView::item:focus, QListView::item:focus { border: 1px solid %9; }
        QTabWidget::pane { border: none; }
        QTabBar { background: %4; }
        QTabBar::tab { background: %4; color: %6; padding: 10px 16px; border: none; border-right: 1px solid %5; min-width: 80px; }
        QTabBar::tab:selected { background: %2; color: %1; border-top: 2px solid %9; padding-top: 8px; }
        QTabBar::tab:hover:!selected { background: %7; }
        QTabBar::tab:focus { border-bottom: 1px solid %9; }
        QPlainTextEdit, QTextBrowser { background: %2; color: %1; border: none; padding: 4px %10px; selection-background-color: %8; }
        QSplitter::handle { background: %4; }
        QSplitter::handle:hover { background: %5; }
        QStatusBar, QWidget#workspaceStatus { background: %4; color: %6; border-top: 1px solid %5; font-size: 11px; }
        QStatusBar::item { border: none; }
        QMenuBar { background: %3; color: %6; }
        QMenuBar::item:selected, QMenu::item:selected { background: %8; color: %1; }
        QMenu { background: %4; border: 1px solid %5; padding: 5px; }
        QMenu::item { padding: 6px 24px; }
        QMenu::item:disabled { color: %6; }
        QMenu::separator { height: 1px; background: %5; margin: 5px; }
        QScrollBar:vertical { width: 10px; background: transparent; margin: 2px; }
        QScrollBar:horizontal { height: 10px; background: transparent; margin: 2px; }
        QScrollBar::handle { background: %5; border-radius: 4px; min-width: 24px; min-height: 24px; }
        QScrollBar::handle:hover { background: %6; }
        QScrollBar::add-line, QScrollBar::sub-line { width: 0; height: 0; }
        QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }
        QToolTip { background: %7; color: %1; border: 1px solid %5; padding: 5px; }
    )").arg(QLatin1String(WorkspaceTheme::text), QLatin1String(WorkspaceTheme::canvas),
             QLatin1String(WorkspaceTheme::rail), QLatin1String(WorkspaceTheme::sidebar),
             QLatin1String(WorkspaceTheme::border), QLatin1String(WorkspaceTheme::muted),
             QLatin1String(WorkspaceTheme::raised), QLatin1String(WorkspaceTheme::selection),
             QLatin1String(WorkspaceTheme::accent)).arg(WorkspaceTheme::notePadding));
}

} // namespace ui
