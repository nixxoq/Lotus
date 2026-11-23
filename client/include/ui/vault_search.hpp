#pragma once

#include "index/database.hpp"

#include <QThreadPool>
#include <QTimer>
#include <QWidget>
#include <atomic>

class QLabel;
class QLineEdit;
class QTreeWidget;
class QTreeWidgetItem;

namespace ui {

class VaultSearch : public QWidget {
    Q_OBJECT

public:
    explicit VaultSearch(QWidget *parent = nullptr);
    ~VaultSearch() override;

    void setVault(const QString &indexPath);
    void setOpenNotesProvider(std::function<QList<indexer::SearchBuffer>()> provider);
    void refresh();
    void focusQuery();
    QString query() const;
    void setQuery(const QString &query);

signals:
    void hitActivated(const QString &path, const QString &query, qsizetype offset);

protected:
    bool eventFilter(QObject *object, QEvent *event) override;

private:
    void startSearch();
    void showResults(const QString &query, const indexer::VaultSearchResults &results);
    void activate(QTreeWidgetItem *item);

    QString m_indexPath;
    QString m_resultsQuery;
    quint64 m_resultsGeneration{};
    QLineEdit *m_input{};
    QTreeWidget *m_tree{};
    QLabel *m_status{};
    QTimer m_debounce;
    std::function<QList<indexer::SearchBuffer>()> m_openNotes;
    std::atomic<quint64> m_generation{0};
    QThreadPool m_worker;
};

} // namespace ui
