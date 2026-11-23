#include "ui/peer_overlay.hpp"

#include <QAbstractScrollArea>
#include <QHelpEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QTextEdit>
#include <QTimer>
#include <QToolTip>

namespace ui {

PeerOverlay::PeerOverlay(QAbstractScrollArea *view, QTextDocument *document,
                         std::function<int(int)> position, std::function<QRect(const QTextCursor &)> rect)
    : QWidget(view->viewport()), m_view(view), m_document(document), m_position(std::move(position)), m_rect(std::move(rect)) {
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    setObjectName(QStringLiteral("peerCarets"));
    setGeometry(view->viewport()->rect());
    view->viewport()->installEventFilter(this);
    connect(view->verticalScrollBar(), &QScrollBar::valueChanged, this, qOverload<>(&QWidget::update));
    connect(view->horizontalScrollBar(), &QScrollBar::valueChanged, this, qOverload<>(&QWidget::update));
    connect(document, &QTextDocument::contentsChanged, this, [this] {
        if (!m_marks.isEmpty()) QTimer::singleShot(0, this, &PeerOverlay::refresh);
    });
    hide();
}

void PeerOverlay::setMarks(const QList<PeerMark> &marks) {
    if (marks.isEmpty() && m_marks.isEmpty()) return;
    m_marks = marks;
    QStringList names;
    for (const auto &mark : marks) names.append(mark.name);
    names.removeDuplicates();
    m_view->setAccessibleDescription(names.isEmpty() ? QString() : tr("Collaborators: %1").arg(names.join(QStringLiteral(", "))));
    refresh();
}

void PeerOverlay::refresh() {
    QList<QTextEdit::ExtraSelection> highlights;
    const int end = m_document->characterCount() - 1;
    for (const auto &mark : m_marks) {
        if (mark.anchor == mark.head) continue;
        QTextEdit::ExtraSelection selection;
        selection.cursor = QTextCursor(m_document);
        selection.cursor.setPosition(qBound(0, m_position(mark.anchor), end));
        selection.cursor.setPosition(qBound(0, m_position(mark.head), end), QTextCursor::KeepAnchor);
        auto color = mark.color;
        color.setAlpha(75);
        selection.format.setBackground(color);
        highlights.append(selection);
    }
    highlights.append(m_find_selections);
    if (auto *source = qobject_cast<QPlainTextEdit *>(m_view)) source->setExtraSelections(highlights);
    else if (auto *rich = qobject_cast<QTextEdit *>(m_view)) rich->setExtraSelections(highlights);
    setVisible(!m_marks.isEmpty());
    update();
}

void PeerOverlay::setFindSelections(QList<QTextEdit::ExtraSelection> selections) {
    if (m_find_selections.isEmpty() && selections.isEmpty()) return;
    m_find_selections = std::move(selections);
    refresh();
}

QRect PeerOverlay::caret(int position) const {
    QTextCursor cursor(m_document);
    cursor.setPosition(qBound(0, m_position(position), m_document->characterCount() - 1));
    auto rect = m_rect(cursor);
    rect.setWidth(2);
    return rect;
}

void PeerOverlay::paintEvent(QPaintEvent *) {
    QPainter painter(this);
    for (const auto &mark : m_marks) painter.fillRect(caret(mark.head), mark.color);
}

bool PeerOverlay::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_view->viewport()) {
        if (event->type() == QEvent::Resize) {
            setGeometry(m_view->viewport()->rect());
        } else if (event->type() == QEvent::ToolTip) {
            const auto *help = static_cast<QHelpEvent *>(event);
            for (const auto &mark : m_marks) {
                const auto rect = caret(mark.head).adjusted(-4, 0, 4, 0);
                if (!rect.contains(help->pos())) continue;
                QToolTip::showText(help->globalPos(), mark.name.toHtmlEscaped(), m_view->viewport(), rect);
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

} // namespace ui
