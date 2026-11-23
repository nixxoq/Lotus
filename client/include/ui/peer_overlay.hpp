#pragma once

#include <QColor>
#include <QTextEdit>
#include <QWidget>
#include <functional>

class QAbstractScrollArea;
class QTextDocument;
class QTextCursor;

namespace ui {

struct PeerMark {
    QString name;
    QColor color;
    int anchor;
    int head;
};

class PeerOverlay final : public QWidget {
public:
    PeerOverlay(QAbstractScrollArea *view, QTextDocument *document,
                std::function<int(int)> position, std::function<QRect(const QTextCursor &)> rect);
    void setMarks(const QList<PeerMark> &marks);
    void setFindSelections(QList<QTextEdit::ExtraSelection> selections);
    static constexpr auto description = "Collaborators";

protected:
    void paintEvent(QPaintEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QRect caret(int position) const;
    void refresh();
    QAbstractScrollArea *m_view;
    QTextDocument *m_document;
    std::function<int(int)> m_position;
    std::function<QRect(const QTextCursor &)> m_rect;
    QList<PeerMark> m_marks;
    QList<QTextEdit::ExtraSelection> m_find_selections;
};

} // namespace ui
