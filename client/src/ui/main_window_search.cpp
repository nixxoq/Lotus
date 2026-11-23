#include "ui/main_window.hpp"
#include "ui/live_preview.hpp"
#include "ui/peer_overlay.hpp"
#include "ui/vault_search.hpp"
#include "ui/workspace_theme.hpp"

#include <QCheckBox>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QToolButton>
#include <algorithm>

namespace ui {
namespace {

using Match = QPair<int, int>;

QList<Match> literalMatches(const QString &text, const QString &query, Qt::CaseSensitivity sensitivity) {
    QList<Match> matches;
    if (query.isEmpty()) return matches;
    qsizetype from = 0;
    while (from <= text.size()) {
        const auto start = text.indexOf(query, from, sensitivity);
        if (start < 0) break;
        from = start + query.size();
        matches.append({int(start), int(from)});
    }
    return matches;
}

QList<QTextEdit::ExtraSelection> highlights(QTextDocument *doc, const QList<Match> &matches, qsizetype active) {
    QList<QTextEdit::ExtraSelection> selections;
    selections.reserve(matches.size());
    const int end = doc->characterCount() - 1;
    for (qsizetype i = 0; i < matches.size(); ++i) {
        const auto [begin, stop] = matches[i];
        if (begin < 0 || stop > end || stop <= begin) continue;
        QTextEdit::ExtraSelection selection;
        selection.cursor = QTextCursor(doc);
        selection.cursor.setPosition(begin);
        selection.cursor.setPosition(stop, QTextCursor::KeepAnchor);
        selection.format.setBackground(i == active ? QColor("#e1b765") : QColor("#654b2d"));
        if (i == active) selection.format.setForeground(QColor("#201810"));
        selections.append(std::move(selection));
    }
    return selections;
}

template<class Editor>
void scrollTo(Editor *editor, int position) {
    QTextCursor target(editor->document());
    target.setPosition(qBound(0, position, editor->document()->characterCount() - 1));
    const auto old = editor->textCursor();
    const QSignalBlocker block(editor);
    editor->setTextCursor(target);
    editor->ensureCursorVisible();
    const auto vertical = editor->verticalScrollBar()->value();
    const auto horizontal = editor->horizontalScrollBar()->value();
    editor->setTextCursor(old);
    editor->verticalScrollBar()->setValue(vertical);
    editor->horizontalScrollBar()->setValue(horizontal);
}

} // namespace

QWidget *MainWindow::createFindBar(WorkspaceView *view) {
    auto *bar = new QWidget(view->page);
    bar->setObjectName(QStringLiteral("noteFindBar"));
    auto *container = new QHBoxLayout(bar);
    container->setContentsMargins(0, 0, 0, 0);
    auto *row = new QWidget(bar);
    row->setMaximumWidth(WorkspaceTheme::noteWidth);
    container->addStretch();
    container->addWidget(row, 1);
    container->addStretch();
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(12, 4, 12, 4);
    layout->setSpacing(6);
    view->findQuery = new QLineEdit(bar);
    view->findQuery->setObjectName(QStringLiteral("noteFindQuery"));
    view->findQuery->setPlaceholderText(tr("Find in note…"));
    view->findQuery->setAccessibleName(tr("Find in note"));
    view->findQuery->installEventFilter(this);
    layout->addWidget(view->findQuery, 1);
    view->findCount = new QLabel(bar);
    view->findCount->setObjectName(QStringLiteral("noteFindCount"));
    layout->addWidget(view->findCount);
    view->findCase = new QCheckBox(QStringLiteral("Aa"), bar);
    view->findCase->setObjectName(QStringLiteral("noteFindCase"));
    view->findCase->setToolTip(tr("Match case"));
    view->findCase->setAccessibleName(tr("Match case"));
    layout->addWidget(view->findCase);

    const auto button = [bar, layout](const QString &symbol, const QString &name) {
        auto *item = new QToolButton(bar);
        item->setText(symbol);
        item->setToolTip(name);
        item->setAccessibleName(name);
        item->setAutoRaise(true);
        layout->addWidget(item);
        return item;
    };
    const auto close = [this, view] {
        if (view->findBar->isHidden()) return;
        view->findBar->hide();
        view->findEscape->setEnabled(false);
        refreshFind(view);
        focusView(view);
    };
    connect(button(QStringLiteral("↑"), tr("Previous match")), &QToolButton::clicked, bar, [this, view] { refreshFind(view, -1, true); });
    connect(button(QStringLiteral("↓"), tr("Next match")), &QToolButton::clicked, bar, [this, view] { refreshFind(view, 1, true); });
    connect(button(QStringLiteral("×"), tr("Close find bar")), &QToolButton::clicked, bar, close);
    connect(view->findQuery, &QLineEdit::textChanged, bar, [this, view] {
        view->findAnchor = {};
        refreshFind(view, 0, true);
    });
    connect(view->findCase, &QCheckBox::toggled, bar, [this, view] { refreshFind(view, 0, true); });
    for (auto key : {Qt::Key_Return, Qt::Key_Enter}) {
        new QShortcut(QKeySequence(key), view->findQuery, view->findQuery, [this, view] { refreshFind(view, 1, true); }, Qt::WidgetShortcut);
        new QShortcut(QKeySequence(QKeyCombination(Qt::ShiftModifier, key)), view->findQuery, view->findQuery,
            [this, view] { refreshFind(view, -1, true); }, Qt::WidgetShortcut);
    }
    view->findEscape = new QShortcut(QKeySequence(Qt::Key_Escape), view->page, bar, close, Qt::WidgetWithChildrenShortcut);
    view->findEscape->setEnabled(false);
    bar->hide();
    return bar;
}

void MainWindow::onActionFind() {
    if (!m_active_view) return;
    auto *view = m_active_view;
    view->findBar->show();
    view->findEscape->setEnabled(true);
    view->findQuery->setFocus();
    view->findQuery->selectAll();
    if (view->mode == 3) view->live->refresh();
    refreshFind(view, 0, true);
}

void MainWindow::refreshFind(WorkspaceView *view, int step, bool scroll) {
    if (!view->findBar) return;
    const QString query = view->findBar->isHidden() ? QString() : view->findQuery->text();
    if (query.isEmpty()) {
        view->sourcePeers->setFindSelections({});
        view->readingPeers->setFindSelections({});
        view->livePeers->setFindSelections({});
        view->findCount->setText(view->findBar->isHidden() ? QString() : tr("0 / 0"));
        return;
    }
    const auto sensitivity = view->findCase->isChecked() ? Qt::CaseSensitive : Qt::CaseInsensitive;
    auto *editor = view->editor;
    const auto sourceDoc = editor->document();
    auto *doc = view->mode == 3 ? view->live->document() : view->mode == 2 ? view->preview->document() : sourceDoc;
    const auto matches = literalMatches(doc->toPlainText(), query, sensitivity);
    const auto sourcePosition = [view](int offset) {
        if (view->mode == 3) return view->live->sourcePositionForRendered(offset);
        if (view->mode == 2) return view->readingMap.sourcePosition(offset);
        return qsizetype(offset);
    };
    qsizetype active = -1;
    if (!matches.isEmpty()) {
        const auto previous = view->findAnchor.isNull() ? -1 : view->findAnchor.position();
        auto current = std::lower_bound(matches.cbegin(), matches.cend(), previous,
            [&](const Match &match, int offset) { return sourcePosition(match.first) < offset; });
        active = current == matches.cend() ? 0 : current - matches.cbegin();
        if (step != 0 && previous >= 0) {
            if (sourcePosition(matches[active].first) != previous && step > 0) step = 0;
            active = (active + step + matches.size()) % matches.size();
        }
        view->findAnchor = QTextCursor(sourceDoc);
        view->findAnchor.setPosition(qBound(0, int(sourcePosition(matches[active].first)), sourceDoc->characterCount() - 1));
    }
    view->findCount->setText(tr("%1 / %2").arg(active + 1).arg(matches.size()));
    const auto through = [&](PeerOverlay *overlay, int mode) {
        overlay->setFindSelections(view->mode == mode ? highlights(doc, matches, active) : QList<QTextEdit::ExtraSelection>{});
    };
    view->sourcePeers->setFindSelections(view->mode < 2 ? highlights(doc, matches, active) : QList<QTextEdit::ExtraSelection>{});
    through(view->livePeers, 3);
    if (view->mode == 1) {
        const auto visible = view->preview->document()->toPlainText();
        QList<Match> projected;
        qsizetype projectedActive = -1;
        for (qsizetype i = 0; i < matches.size(); ++i) {
            const int begin = view->readingMap.documentPosition(matches[i].first);
            const int end = view->readingMap.documentPosition(matches[i].second);
            if (end - begin != query.size() || QStringView(visible).mid(begin, end - begin).compare(query, sensitivity) != 0) continue;
            if (i == active) projectedActive = projected.size();
            projected.append({begin, end});
        }
        view->readingPeers->setFindSelections(highlights(view->preview->document(), projected, projectedActive));
    } else through(view->readingPeers, 2);
    if (scroll && active >= 0) {
        const int offset = matches[active].first;
        if (view->mode == 3) scrollTo(view->live, offset);
        else if (view->mode == 2) scrollTo(view->preview, offset);
        else {
            scrollTo(editor, offset);
            if (view->mode == 1) scrollTo(view->preview, view->readingMap.documentPosition(offset));
        }
    }
}

void MainWindow::jumpToVaultHit(const QString &path, const QString &query, qsizetype offset) {
    if (!openFile(m_vault.absolutePath(path)) || !m_active_view || offset < 0) return;
    auto *view = m_active_view;
    const auto source = view->session->owner->toPlainText();
    if (offset > source.size() || QStringView(source).mid(offset, query.size()).compare(query, Qt::CaseInsensitive) != 0) {
        refreshVaultSearch();
        return;
    }
    view->findBar->show();
    view->findEscape->setEnabled(true);
    view->findQuery->setFocus();
    if (view->mode >= 2) {
        if (view->mode == 3) view->live->refresh();
        auto *doc = view->mode == 3 ? view->live->document() : view->preview->document();
        const auto position = view->mode == 3 ? view->live->renderedPosition(offset) : view->readingMap.documentPosition(offset);
        const auto mapped = view->mode == 3 ? view->live->sourcePositionForRendered(position) : view->readingMap.sourcePosition(position);
        if (mapped != offset || doc->toPlainText().mid(position, query.size()).compare(query, Qt::CaseInsensitive) != 0)
            setViewMode(view, 0);
    }
    {
        const QSignalBlocker suppressQuery(view->findQuery);
        const QSignalBlocker suppressCase(view->findCase);
        view->findQuery->setText(query);
        view->findCase->setChecked(false);
    }
    view->findAnchor = QTextCursor(view->editor->document());
    view->findAnchor.setPosition(offset);
    view->findQuery->setFocus();
    refreshFind(view, 0, true);
}

void MainWindow::refreshVaultSearch() {
    queueEmbedRefresh();
    if (m_vault_search) m_vault_search->refresh();
    scheduleNoteInspectorRefresh();
}

} // namespace ui
