#include "ui/main_window.hpp"

#include "core/fuzzy_matcher.hpp"
#include "index/markdown_parser.hpp"
#include "ui/live_preview.hpp"
#include "ui/workspace_theme.hpp"

#include <QFrame>
#include <QDir>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QListWidget>
#include <QPointer>
#include <QTextBlock>
#include <QTimer>
#include <QVBoxLayout>

namespace ui {
namespace {
struct LinkChoice {
    QString value;
    QString title;
    QString detail;
};

QString highlighted(const QString &text, const QString &query) {
    QList<int> positions;
    core::FuzzyMatcher::match(query, text, &positions);
    QString result;
    for (int i = 0; i < text.size();) {
        const bool hit = positions.contains(i);
        const int begin = i++;
        while (i < text.size() && positions.contains(i) == hit) ++i;
        const auto part = text.mid(begin, i - begin).toHtmlEscaped();
        result += hit ? QStringLiteral("<b style=\"color:%1\">%2</b>").arg(QLatin1String(WorkspaceTheme::accent), part) : part;
    }
    return result;
}

} // namespace

void MainWindow::dismissLinkCompletion() {
    ++m_link_request;
    m_link_view_key.clear();
    if (m_link_popup) m_link_popup->hide();
}

bool MainWindow::filterLinkCompletion(WorkspaceView *view, QEvent *event) {
    if (m_active_view != view || view->mode == 2) return false;
    auto *doc = view->editor->document();
    const bool showing = m_link_popup && m_link_popup->isVisible() &&
        m_link_view_key == view->key && m_link_revision == doc->revision() &&
        m_link_caret == (view->mode == 3 ? view->live->sourcePosition() : view->editor->textCursor().position());
    if (event->type() == QEvent::FocusOut || event->type() == QEvent::MouseButtonPress) {
        dismissLinkCompletion();
        return false;
    }
    bool edits = false;
    if (event->type() == QEvent::KeyPress || event->type() == QEvent::ShortcutOverride) {
        auto *key = static_cast<QKeyEvent *>(event);
        const bool plain = !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier | Qt::ShiftModifier));
        const int code = key->key();
        if (showing && plain && (code == Qt::Key_Up || code == Qt::Key_Down || code == Qt::Key_Return ||
                                 code == Qt::Key_Enter || code == Qt::Key_Escape)) {
            key->accept();
            if (event->type() == QEvent::ShortcutOverride) return true;
            if (code == Qt::Key_Escape) dismissLinkCompletion();
            else if (code == Qt::Key_Return || code == Qt::Key_Enter) acceptLinkCompletion();
            else {
                const auto count = m_link_items->count();
                if (count > 0) m_link_items->setCurrentRow((m_link_items->currentRow() + count + (code == Qt::Key_Up ? -1 : 1)) % count);
            }
            return true;
        }
        if (event->type() == QEvent::ShortcutOverride) return false;
        const auto text = key->text();
        const bool insertsText = !(key->modifiers() & (Qt::ControlModifier | Qt::MetaModifier)) ||
                                 key->modifiers().testFlag(Qt::AltModifier);
        edits = code == Qt::Key_Backspace || code == Qt::Key_Delete || key->matches(QKeySequence::Paste) ||
            (insertsText && !text.isEmpty() && (text.front().isPrint() || text.front().isHighSurrogate()));
    } else if (event->type() == QEvent::InputMethod) {
        const auto *input = static_cast<QInputMethodEvent *>(event);
        edits = !input->commitString().isEmpty() || input->replacementLength() != 0;
    } else return false;

    dismissLinkCompletion();
    if (edits && !view->editor->isReadOnly()) {
        const auto request = m_link_request;
        const auto revision = doc->revision();
        QTimer::singleShot(0, view->page, [this, view, request, revision] {
            if (request == m_link_request && m_active_view == view && view->editor->document()->revision() != revision)
                refreshLinkCompletion(view);
        });
    }
    return false;
}

void MainWindow::refreshLinkCompletion(WorkspaceView *view) {
    using indexer::LinkCompletionKind;
    using indexer::MarkdownParser;
    auto *editor = view->editor;
    const bool live = view->mode == 3;
    const int caret = live ? view->live->sourcePosition() : editor->textCursor().position();
    const int anchor = live ? view->live->sourceAnchor() : editor->textCursor().anchor();
    if (caret != anchor || !m_vault.isOpen()) return;
    QTextCursor atCaret(editor->document());
    atCaret.setPosition(caret);
    if (!QStringView(atCaret.block().text()).left(atCaret.positionInBlock()).contains(u'[')) return;
    const auto context = MarkdownParser::linkCompletion(editor->toPlainText(), caret);
    if (!context) return;
    const auto current = m_vault.relativePath(editor->filePath());
    if (current.isEmpty() || !m_index_db.notePaths(&m_link_paths)) return;
    for (const auto &session : m_sessions) {
        const auto path = m_vault.relativePath(session->owner->filePath());
        if (!path.isEmpty() && !m_link_paths.contains(path)) m_link_paths.append(path);
    }

    QList<LinkChoice> choices;
    if (context->kind == LinkCompletionKind::Target) {
        for (const auto &path : std::as_const(m_link_paths)) {
            const QFileInfo info(path);
            choices.append({path, info.completeBaseName(), info.path() == QStringLiteral(".") ? QString() : info.path()});
        }
    } else {
        const auto target = context->target.isEmpty() ? current :
            MarkdownParser::resolveNoteLink(context->target, current, m_link_paths, context->is_wikilink);
        if (target.isEmpty()) return;
        if (context->kind == LinkCompletionKind::Alias) {
            const auto label = context->query.trimmed().isEmpty() ? QFileInfo(target).completeBaseName() : context->query;
            choices.append({label, label, tr("Link label")});
        } else {
            QString body;
            const auto path = m_vault.absolutePath(target);
            const auto open = std::find_if(m_sessions.cbegin(), m_sessions.cend(),
                [&](const auto &session) { return session->owner->filePath() == path; });
            if (open != m_sessions.cend()) body = (*open)->owner->toPlainText();
            else {
                QByteArray bytes;
                QString error;
                if (!m_vault.readFile(target, &bytes, &error)) return;
                body = QString::fromUtf8(bytes);
            }
            const bool blocks = context->kind == LinkCompletionKind::Block;
            const auto anchors = MarkdownParser::noteAnchors(body);
            const auto key = [blocks](const QString &label) {
                const auto normalized = label.normalized(QString::NormalizationForm_C);
                return blocks ? normalized : normalized.toCaseFolded();
            };
            QHash<QString, int> counts;
            for (const auto &entry : anchors)
                if (entry.is_block == blocks) ++counts[key(entry.label)];
            for (const auto &entry : anchors) {
                if (entry.is_block != blocks || counts.value(key(entry.label)) != 1) continue;
                choices.append({entry.label, entry.label, blocks ? tr("Block") : tr("Heading")});
            }
        }
    }
    const bool choosingNote = context->kind == LinkCompletionKind::Target;
    QString needle = context->query;
    if (choosingNote && needle.startsWith(u'/')) needle.removeFirst();
    if (choosingNote && needle.startsWith(QStringLiteral("./"))) needle.remove(0, 2);
    const bool relative = choosingNote && (context->query.startsWith(QStringLiteral("./")) ||
                                           context->query.startsWith(QStringLiteral("../")));
    const QDir origin(QLatin1Char('/') + QFileInfo(current).path());
    const auto filtered = core::FuzzyMatcher::rank(needle, choices, [&](const auto &choice) {
        if (!choosingNote) return choice.title;
        return relative ? origin.relativeFilePath(QLatin1Char('/') + choice.value) : choice.value;
    });
    if (filtered.isEmpty()) return;
    const auto separator = choosingNote ? needle.lastIndexOf(u'/') : -1;
    const auto titleNeedle = separator < 0 ? needle : needle.mid(separator + 1);
    const auto detailNeedle = separator < 0 ? needle : needle.left(separator);

    if (!m_link_popup) {
        m_link_popup = new QFrame(this);
        m_link_popup->setObjectName(QStringLiteral("linkSuggestions"));
        m_link_popup->setFocusPolicy(Qt::NoFocus);
        m_link_popup->setStyleSheet(QStringLiteral(
            "QFrame#linkSuggestions {background:%1; border:1px solid %2; border-radius:7px;}"
            "QListWidget {background:transparent; border:0; outline:none;}"
            "QListWidget::item:selected {background:%3; border-radius:4px;}"
            "QLabel {background:transparent;}").arg(
            QLatin1String(WorkspaceTheme::raised), QLatin1String(WorkspaceTheme::border),
            QLatin1String(WorkspaceTheme::selection)));
        auto *layout = new QVBoxLayout(m_link_popup);
        layout->setContentsMargins(5, 5, 5, 5);
        layout->setSpacing(4);
        m_link_items = new QListWidget(m_link_popup);
        m_link_items->setObjectName(QStringLiteral("linkSuggestionItems"));
        m_link_items->setAccessibleName(tr("Link suggestions"));
        m_link_items->setFocusPolicy(Qt::NoFocus);
        m_link_items->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        m_link_items->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        layout->addWidget(m_link_items);
        auto *hint = new QLabel(tr("# heading   #^ block   | label"), m_link_popup);
        hint->setStyleSheet(QStringLiteral("color:%1; padding:1px 5px;").arg(QLatin1String(WorkspaceTheme::muted)));
        layout->addWidget(hint);
        connect(m_link_items, &QListWidget::itemClicked, this, &MainWindow::acceptLinkCompletion);
    }
    m_link_items->clear();
    const int popupWidth = qMin(365, width() - 16);
    const int rowWidth = qMax(80, popupWidth - 40);
    int listHeight = 0;
    for (qsizetype i = 0; i < qMin<qsizetype>(30, filtered.size()); ++i) {
        const auto &choice = filtered[i];
        auto *item = new QListWidgetItem(m_link_items);
        item->setData(Qt::UserRole, choice.value);
        item->setData(Qt::AccessibleTextRole, choice.title + QLatin1Char(' ') + choice.detail);
        const int rowHeight = choice.detail.isEmpty() ? 29 : 44;
        item->setSizeHint({0, rowHeight});
        auto *label = new QLabel(m_link_items);
        label->setTextFormat(Qt::RichText);
        label->setAttribute(Qt::WA_TransparentForMouseEvents);
        label->setContentsMargins(8, 1, 6, 1);
        auto html = highlighted(label->fontMetrics().elidedText(choice.title, Qt::ElideMiddle, rowWidth), titleNeedle);
        if (!choice.detail.isEmpty()) {
            html += QStringLiteral("<br/><small style=\"color:%1\">%2</small>").arg(
                QLatin1String(WorkspaceTheme::muted),
                highlighted(label->fontMetrics().elidedText(choice.detail, Qt::ElideMiddle, rowWidth), detailNeedle));
        }
        label->setText(html);
        m_link_items->setItemWidget(item, label);
        if (i < 6) listHeight += rowHeight;
    }
    m_link_items->setFixedHeight(listHeight);
    m_link_items->setCurrentRow(0);
    m_link_popup->resize(popupWidth, m_link_popup->sizeHint().height());
    auto *viewport = live ? view->live->viewport() : editor->viewport();
    const auto caretRect = live ? view->live->cursorRect() : editor->cursorRect();
    const auto below = viewport->mapTo(this, caretRect.bottomLeft() + QPoint(0, 5));
    const auto y = below.y() + m_link_popup->height() <= height() - 8
        ? below.y() : viewport->mapTo(this, caretRect.topLeft()).y() - m_link_popup->height() - 5;
    m_link_popup->move(qBound(8, below.x(), qMax(8, width() - popupWidth - 8)), qMax(8, y));
    m_link_view_key = view->key;
    m_link_revision = editor->document()->revision();
    m_link_caret = caret;
    m_link_popup->show();
    m_link_popup->raise();
}

void MainWindow::acceptLinkCompletion() {
    using indexer::MarkdownParser;
    auto *view = m_active_view;
    const auto *item = m_link_items ? m_link_items->currentItem() : nullptr;
    if (!view || !item || !m_link_popup->isVisible() || m_link_view_key != view->key ||
        view->editor->isReadOnly() || m_link_revision != view->editor->document()->revision()) {
        dismissLinkCompletion();
        return;
    }
    const bool live = view->mode == 3;
    const auto sourceCursor = view->editor->textCursor();
    const int caret = live ? view->live->sourcePosition() : sourceCursor.position();
    const int anchor = live ? view->live->sourceAnchor() : sourceCursor.anchor();
    const auto context = caret == m_link_caret && caret == anchor ?
        MarkdownParser::linkCompletion(view->editor->toPlainText(), caret) : std::nullopt;
    if (!context) { dismissLinkCompletion(); return; }
    const auto replacement = MarkdownParser::completeLink(*context, item->data(Qt::UserRole).toString(),
        m_vault.relativePath(view->editor->filePath()), m_link_paths);
    dismissLinkCompletion();
    if (replacement.isEmpty()) return;
    const QPointer<QWidget> page(view->page);
    QTextCursor cursor(view->editor->document());
    cursor.setPosition(context->position);
    cursor.setPosition(context->position + context->length, QTextCursor::KeepAnchor);
    cursor.insertText(replacement);
    if (!page || m_active_view != view) return;
    if (live) view->live->setSourceSelection(cursor.position(), cursor.position());
    else view->editor->setTextCursor(cursor);
}

} // namespace ui
