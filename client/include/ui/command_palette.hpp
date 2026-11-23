#pragma once

#include <QDialog>
#include <QLineEdit>
#include <QListWidget>
#include <QPointer>
#include <QString>
#include <QList>
#include <functional>

class QLabel;

namespace ui {

struct PaletteItem {
    enum class Kind {
        Note,
        Command
    };

    Kind kind{Kind::Note};
    QString id;       // Note path or command ID
    QString title;    // Display title
    QString detail;   // Relative path or shortcut key
    std::function<void()> action{nullptr};
    bool recent{false};
};

class CommandPalette : public QDialog {
    Q_OBJECT

public:
    enum class Activation { Open, NewTab, OpenRight, Create };

    explicit CommandPalette(PaletteItem::Kind kind, QWidget *parent = nullptr);

    void setNoteLinkMode();
    void setItems(const QList<PaletteItem> &items);

    const PaletteItem *selectedItem() const;
    Activation activation() const { return m_activation; }
    QString query() const { return m_search_input->text().trimmed(); }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void done(int result) override;

private:
    void updateList(const QString &query);
    void resizeToRows();
    void activate(int row, Activation activation = Activation::Open);

    PaletteItem::Kind m_kind;
    QPointer<QWidget> m_previous_focus;
    QLineEdit *m_search_input{nullptr};
    QListWidget *m_list{nullptr};
    QLabel *m_empty{nullptr};
    QLabel *m_hint{nullptr};
    int m_max_height{0};
    bool m_note_link_mode{false};

    QList<PaletteItem> m_all_items;
    QList<PaletteItem> m_filtered_items;
    int m_selected_index{-1};
    Activation m_activation{Activation::Open};
};

} // namespace ui
