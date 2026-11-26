#pragma once

#include "core/geogebra_block.hpp"
#include <QFrame>
#include <QPointer>

class QComboBox;
class QDialog;
class QLabel;
class QPushButton;
class QStackedWidget;
class QToolButton;
class QWebEngineView;

namespace ui {

class GeoGebraWidget final : public QFrame {
    Q_OBJECT

public:
    explicit GeoGebraWidget(QWidget *parent = nullptr);
    ~GeoGebraWidget() override;

    void setEditable(bool editable);
    void setLivePreviewMode(bool livePreview);
    void setSpec(const core::GeoGebraSpec &spec, const QByteArray &attachmentBytes = {});
    void triggerConvertToLatex();
    const core::GeoGebraSpec &spec() const { return m_spec; }
    bool isDirty() const { return m_dirty; }
    bool isResizing() const { return m_resizing; }
    QString contentFingerprint() const { return m_fingerprint; }

    static QString computeFingerprint(const core::GeoGebraSpec &spec, const QByteArray &attachmentBytes);

signals:
    void saveRequested(const core::GeoGebraSpec &updatedSpec, const QByteArray &ggbBytes);
    void exportToAttachmentRequested(const core::GeoGebraSpec &updatedSpec, const QByteArray &ggbBytes);
    void revealCodeRequested(qsizetype sourceBegin);
    void specMetadataChanged(const core::GeoGebraSpec &updatedSpec);
    void convertToLatexRequested(const core::GeoGebraSpec &spec);

protected:
    void resizeEvent(QResizeEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void onBundleDownloadClicked();

private:
    enum class PendingAction { None, Save, Export, ConvertToLatex };

    void setupUi();
    void loadApplet();
    void injectConfiguration();
    void requestExport(PendingAction action);
    void handleConsoleEvent(const QString &message);
    void setDirty(bool dirty);
    void updateActionButtons();
    void togglePanelVisibility(bool visible);
    void openExpandedModal();
    QString detectCodebaseUrl() const;

    core::GeoGebraSpec m_spec;
    QByteArray m_attachmentBytes;
    QString m_fingerprint;
    QString m_lastExportedBase64;
    QByteArray m_lastExportedBytes;
    bool m_editable{true};
    bool m_livePreviewMode{false};
    bool m_dirty{false};
    bool m_pageLoaded{false};
    bool m_appletReady{false};
    bool m_downloading{false};
    bool m_resizing{false};
    int m_dragStartY{0};
    int m_dragStartHeight{0};
    int m_exportRequestCounter{0};
    PendingAction m_pendingAction{PendingAction::None};
    int m_pendingExportId{0};

    QComboBox *m_modeCombo{};
    QToolButton *m_panelButton{};
    QToolButton *m_expandButton{};
    QToolButton *m_saveButton{};
    QToolButton *m_exportButton{};
    QToolButton *m_latexButton{};
    QToolButton *m_codeButton{};
    QToolButton *m_reloadButton{};
    QLabel *m_statusLabel{};
    QStackedWidget *m_stack{};
    QWebEngineView *m_webView{};
    QWidget *m_missingPanel{};
    QLabel *m_missingLabel{};
    QPushButton *m_downloadButton{};
    QWidget *m_resizeHandle{};
    QPointer<QDialog> m_expandedDialog;
};

} // namespace ui
