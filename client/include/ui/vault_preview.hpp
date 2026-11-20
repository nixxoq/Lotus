#pragma once

#include "core/vault.hpp"
#include "core/markdown_renderer.hpp"
#include <QHash>
#include <QTextBrowser>

namespace ui {

class VaultPreviewBrowser : public QTextBrowser {
    Q_OBJECT

public:
    explicit VaultPreviewBrowser(QWidget *parent = nullptr);
    core::MarkdownRenderMap renderMarkdown(const QString &markdown, qsizetype reveal = -1);

signals:
    void calloutFoldChanged();

public:
    void setNote(const QString &root, const QString &relative_path);

protected:
    void resizeEvent(QResizeEvent *event) override;
    QVariant loadResource(int type, const QUrl &name) override;

private:
    core::Vault m_vault;
    QString m_note;
    QHash<QString, bool> m_callouts;
};

} // namespace ui
