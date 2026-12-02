#include "core/app_paths.hpp"
#include "ui/geogebra_widget.hpp"
#include "ui/geogebra_scheme.hpp"
#include "ui/workspace_theme.hpp"

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDialog>
#include <QDir>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMouseEvent>
#include <QProcess>
#include <QPushButton>
#include <QResizeEvent>
#include <QScreen>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWebEnginePage>
#include <QWebEngineView>
#include <algorithm>
#include <functional>

namespace ui {
namespace {

class GeoGebraWebPage final : public QWebEnginePage {
public:
    GeoGebraWebPage(QWebEngineProfile *profile, std::function<void(const QString &)> onConsole, QObject *parent)
        : QWebEnginePage(profile, parent), m_onConsole(std::move(onConsole)) {}

protected:
    void javaScriptConsoleMessage(JavaScriptConsoleMessageLevel level, const QString &message,
                                  int lineNumber, const QString &sourceID) override {
        if (message.startsWith(QStringLiteral("__LOTUS_GGB_"))) {
            if (m_onConsole) m_onConsole(message);
            return;
        }
        QWebEnginePage::javaScriptConsoleMessage(level, message, lineNumber, sourceID);
    }

private:
    std::function<void(const QString &)> m_onConsole;
};

} // namespace

QString GeoGebraWidget::computeFingerprint(const core::GeoGebraSpec &spec, const QByteArray &attachmentBytes) {
    // Height and panel visibility are updated live without reloading the WebEngine applet.
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArray::number(int(spec.kind)));
    hash.addData(":");
    hash.addData(core::geoGebraAppName(spec.app).toUtf8());
    hash.addData(":");
    hash.addData(spec.materialId.toUtf8());
    hash.addData(":");
    hash.addData(spec.stateBase64.toUtf8());
    hash.addData(":");
    for (const auto &cmd : spec.commands) {
        hash.addData(cmd.toUtf8());
        hash.addData("\n");
    }
    hash.addData(":");
    hash.addData(spec.attachmentTarget.toUtf8());
    hash.addData(":");
    hash.addData(attachmentBytes);
    return QString::fromLatin1(hash.result().toHex());
}

GeoGebraWidget::GeoGebraWidget(QWidget *parent) : QFrame(parent) {
    setObjectName(QStringLiteral("geogebraWidget"));
    setFrameShape(QFrame::StyledPanel);
    setupUi();
}

GeoGebraWidget::~GeoGebraWidget() = default;

void GeoGebraWidget::setupUi() {
    setStyleSheet(QStringLiteral(
        "QFrame#geogebraWidget { background: %1; border: 1px solid %2; border-radius: 6px; }"
        "QWidget#geogebraHeader { background: %3; border-bottom: 1px solid %2; border-top-left-radius: 6px; border-top-right-radius: 6px; }"
        "QLabel#geogebraBadge { color: %4; font-weight: 600; font-size: 12px; }"
        "QLabel#geogebraStatus { color: %5; font-size: 11px; }"
        "QComboBox#geogebraMode { background: %1; color: %4; border: 1px solid %2; border-radius: 5px; padding: 3px 8px; font-size: 11px; }"
        "QComboBox#geogebraMode:focus, QComboBox#geogebraMode:hover { border-color: %7; }"
        "QComboBox#geogebraMode QAbstractItemView { background: %3; color: %4; border: 1px solid %2; selection-background-color: %6; outline: none; }"
        "QToolButton { background: transparent; color: %5; border: 1px solid transparent; border-radius: 5px; padding: 3px 8px; font-size: 11px; }"
        "QToolButton:hover { background: %8; color: %4; }"
        "QToolButton:checked { background: %6; color: %7; }"
        "QToolButton[dirty=\"true\"] { background: %6; color: %7; border-color: %7; font-weight: 600; }"
        "QToolButton:disabled { color: %2; }"
        "QWidget#geogebraResizeHandle { background: %3; border-top: 1px solid %2; border-bottom-left-radius: 6px; border-bottom-right-radius: 6px; }"
        "QWidget#geogebraResizeHandle:hover { background: %6; }"
    ).arg(QLatin1String(WorkspaceTheme::canvas), QLatin1String(WorkspaceTheme::border),
          QLatin1String(WorkspaceTheme::sidebar), QLatin1String(WorkspaceTheme::text),
          QLatin1String(WorkspaceTheme::muted), QLatin1String(WorkspaceTheme::selection),
          QLatin1String(WorkspaceTheme::accent), QLatin1String(WorkspaceTheme::raised)));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *header = new QWidget(this);
    header->setObjectName(QStringLiteral("geogebraHeader"));
    header->setFixedHeight(core::GeoGebraSpec::headerBarHeight);
    auto *hbar = new QHBoxLayout(header);
    hbar->setContentsMargins(10, 4, 10, 4);
    hbar->setSpacing(6);

    auto *iconLabel = new QLabel(header);
    iconLabel->setPixmap(workspaceIcon(QStringLiteral("graph")).pixmap(15, 15));
    hbar->addWidget(iconLabel);

    auto *badge = new QLabel(QStringLiteral("GeoGebra"), header);
    badge->setObjectName(QStringLiteral("geogebraBadge"));
    hbar->addWidget(badge);

    auto styleComboPopup = [](QComboBox *combo) {
        if (auto *comboView = combo->view()) {
            QPalette p = comboView->palette();
            p.setColor(QPalette::Window, QColor(WorkspaceTheme::sidebar));
            p.setColor(QPalette::Base, QColor(WorkspaceTheme::sidebar));
            p.setColor(QPalette::AlternateBase, QColor(WorkspaceTheme::raised));
            p.setColor(QPalette::Text, QColor(WorkspaceTheme::text));
            p.setColor(QPalette::WindowText, QColor(WorkspaceTheme::text));
            p.setColor(QPalette::Button, QColor(WorkspaceTheme::sidebar));
            p.setColor(QPalette::ButtonText, QColor(WorkspaceTheme::text));
            p.setColor(QPalette::Highlight, QColor(WorkspaceTheme::selection));
            p.setColor(QPalette::HighlightedText, QColor(WorkspaceTheme::text));
            comboView->setPalette(p);
            if (auto *container = comboView->parentWidget()) {
                container->setPalette(p);
                container->setAutoFillBackground(true);
            }
        }
    };

    m_modeCombo = new QComboBox(header);
    m_modeCombo->setObjectName(QStringLiteral("geogebraMode"));
    m_modeCombo->addItem(tr("Graphing"), int(core::GeoGebraApp::Graphing));
    m_modeCombo->addItem(tr("Geometry"), int(core::GeoGebraApp::Geometry));
    m_modeCombo->addItem(tr("3D"), int(core::GeoGebraApp::ThreeD));
    m_modeCombo->addItem(tr("Classic"), int(core::GeoGebraApp::Classic));
    m_modeCombo->addItem(tr("CAS"), int(core::GeoGebraApp::Cas));
    styleComboPopup(m_modeCombo);
    connect(m_modeCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (index < 0) return;
        const auto app = static_cast<core::GeoGebraApp>(m_modeCombo->itemData(index).toInt());
        if (app == m_spec.app) return;
        m_spec.app = app;
        setDirty(true);
        loadApplet();
    });
    hbar->addWidget(m_modeCombo);

    m_panelButton = new QToolButton(header);
    m_panelButton->setObjectName(QStringLiteral("geogebraPanelButton"));
    m_panelButton->setText(tr("Panel"));
    m_panelButton->setToolTip(tr("Show or hide GeoGebra Algebra & Tools sidebar"));
    m_panelButton->setCheckable(true);
    m_panelButton->setChecked(true);
    connect(m_panelButton, &QToolButton::toggled, this, [this](bool checked) {
        togglePanelVisibility(checked);
    });
    hbar->addWidget(m_panelButton);

    m_statusLabel = new QLabel(header);
    m_statusLabel->setObjectName(QStringLiteral("geogebraStatus"));
    hbar->addWidget(m_statusLabel, 1);

    m_saveButton = new QToolButton(header);
    m_saveButton->setObjectName(QStringLiteral("geogebraSaveButton"));
    m_saveButton->setText(tr("Save"));
    m_saveButton->setToolTip(tr("Save changes from GeoGebra back to the note"));
    connect(m_saveButton, &QToolButton::clicked, this, [this] { requestExport(PendingAction::Save); });
    hbar->addWidget(m_saveButton);

    m_exportButton = new QToolButton(header);
    m_exportButton->setObjectName(QStringLiteral("geogebraExportButton"));
    m_exportButton->setText(tr("Export .ggb"));
    m_exportButton->setToolTip(tr("Save construction as a .ggb file in assets/ and link it"));
    connect(m_exportButton, &QToolButton::clicked, this, [this] { requestExport(PendingAction::Export); });
    hbar->addWidget(m_exportButton);

    m_latexButton = new QToolButton(header);
    m_latexButton->setObjectName(QStringLiteral("geogebraLatexButton"));
    m_latexButton->setText(tr("LaTeX"));
    m_latexButton->setToolTip(tr("Switch back to LaTeX formula (Ctrl+Shift+G)"));
    connect(m_latexButton, &QToolButton::clicked, this, [this] { triggerConvertToLatex(); });
    hbar->addWidget(m_latexButton);

    m_codeButton = new QToolButton(header);
    m_codeButton->setObjectName(QStringLiteral("geogebraCodeButton"));
    m_codeButton->setText(tr("Code"));
    m_codeButton->setToolTip(tr("Reveal raw Markdown for this GeoGebra block"));
    connect(m_codeButton, &QToolButton::clicked, this, [this] { emit revealCodeRequested(m_spec.sourceBegin); });
    hbar->addWidget(m_codeButton);

    m_reloadButton = new QToolButton(header);
    m_reloadButton->setObjectName(QStringLiteral("geogebraReloadButton"));
    m_reloadButton->setText(tr("Reset"));
    m_reloadButton->setToolTip(tr("Reload graph from note source"));
    connect(m_reloadButton, &QToolButton::clicked, this, [this] {
        setDirty(false);
        loadApplet();
    });
    hbar->addWidget(m_reloadButton);

    m_expandButton = new QToolButton(header);
    m_expandButton->setObjectName(QStringLiteral("geogebraExpandButton"));
    m_expandButton->setText(tr("Expand"));
    m_expandButton->setToolTip(tr("Open GeoGebra in a larger workspace window"));
    connect(m_expandButton, &QToolButton::clicked, this, &GeoGebraWidget::openExpandedModal);
    hbar->addWidget(m_expandButton);

    root->addWidget(header);

    m_stack = new QStackedWidget(this);
    m_webView = new QWebEngineView(m_stack);
    auto *page = new GeoGebraWebPage(sharedGeoGebraProfile(),
        [this](const QString &msg) { handleConsoleEvent(msg); }, m_webView);
    page->setBackgroundColor(QColor(WorkspaceTheme::canvas));
    m_webView->setPage(page);
    connect(page, &QWebEnginePage::loadFinished, this, [this](bool ok) {
        m_pageLoaded = ok;
        if (ok) injectConfiguration();
        else m_statusLabel->setText(tr("Failed to load GeoGebra page"));
    });
    m_stack->addWidget(m_webView);

    m_missingPanel = new QWidget(m_stack);
    auto *missingLayout = new QVBoxLayout(m_missingPanel);
    missingLayout->setAlignment(Qt::AlignCenter);
    missingLayout->setSpacing(10);
    m_missingLabel = new QLabel(
        tr("Offline GeoGebra bundle is not installed yet.\nExpected location: %1")
            .arg(core::geoGebraDataDirectory()),
        m_missingPanel);
    m_missingLabel->setAlignment(Qt::AlignCenter);
    m_missingLabel->setWordWrap(true);
    m_missingLabel->setStyleSheet(QStringLiteral("color: %1; padding: 8px;").arg(QLatin1String(WorkspaceTheme::muted)));
    missingLayout->addWidget(m_missingLabel);

    m_downloadButton = new QPushButton(tr("Download Offline GeoGebra Bundle (~33 MB)"), m_missingPanel);
    m_downloadButton->setStyleSheet(QStringLiteral(
        "QPushButton { background: %1; color: #16151c; font-weight: 600; border: none; border-radius: 6px; padding: 8px 14px; }"
        "QPushButton:disabled { opacity: 0.6; }"
    ).arg(QLatin1String(WorkspaceTheme::accent)));
    connect(m_downloadButton, &QPushButton::clicked, this, &GeoGebraWidget::onBundleDownloadClicked);
    missingLayout->addWidget(m_downloadButton, 0, Qt::AlignCenter);
    m_stack->addWidget(m_missingPanel);

    root->addWidget(m_stack, 1);

    m_resizeHandle = new QWidget(this);
    m_resizeHandle->setObjectName(QStringLiteral("geogebraResizeHandle"));
    m_resizeHandle->setFixedHeight(6);
    m_resizeHandle->setCursor(Qt::SizeVerCursor);
    m_resizeHandle->setToolTip(tr("Drag to resize graph height"));
    m_resizeHandle->installEventFilter(this);
    root->addWidget(m_resizeHandle);

    updateActionButtons();
}

void GeoGebraWidget::setEditable(bool editable) {
    if (m_editable == editable) return;
    m_editable = editable;
    updateActionButtons();
}

void GeoGebraWidget::setLivePreviewMode(bool livePreview) {
    if (m_livePreviewMode == livePreview) return;
    m_livePreviewMode = livePreview;
    updateActionButtons();
}

void GeoGebraWidget::setSpec(const core::GeoGebraSpec &spec, const QByteArray &attachmentBytes) {
    const auto nextFingerprint = computeFingerprint(spec, attachmentBytes);
    const bool contentChanged = nextFingerprint != m_fingerprint;
    const bool panelChanged = spec.showPanel != m_spec.showPanel;
    const bool matchesLastExport =
        m_appletReady &&
        ((spec.kind == core::GeoGebraSpec::Kind::FencedBlock && !m_lastExportedBase64.isEmpty() &&
          spec.stateBase64 == m_lastExportedBase64) ||
         (spec.kind == core::GeoGebraSpec::Kind::Attachment && !m_lastExportedBytes.isEmpty() &&
          attachmentBytes == m_lastExportedBytes));

    m_spec = spec;
    m_attachmentBytes = attachmentBytes;

    {
        const QSignalBlocker blocker(m_panelButton);
        m_panelButton->setChecked(m_spec.showPanel);
    }
    if (!contentChanged) {
        if (panelChanged && m_pageLoaded && m_appletReady) {
            m_webView->page()->runJavaScript(
                QStringLiteral("if (window.lotusSetPanelVisible) window.lotusSetPanelVisible(%1);")
                    .arg(m_spec.showPanel ? QStringLiteral("true") : QStringLiteral("false")));
        }
        return;
    }

    m_fingerprint = nextFingerprint;
    {
        const QSignalBlocker blocker(m_modeCombo);
        const int idx = m_modeCombo->findData(int(m_spec.app));
        if (idx >= 0) m_modeCombo->setCurrentIndex(idx);
    }
    if (matchesLastExport) {
        m_lastExportedBase64.clear();
        m_lastExportedBytes.clear();
        setDirty(false);
        updateActionButtons();
        return;
    }
    m_lastExportedBase64.clear();
    m_lastExportedBytes.clear();
    setDirty(false);
    updateActionButtons();
    loadApplet();
}

void GeoGebraWidget::setDirty(bool dirty) {
    m_dirty = dirty;
    updateActionButtons();
}

void GeoGebraWidget::updateActionButtons() {
    const bool bundleReady = isGeoGebraBundleAvailable();
    m_saveButton->setVisible(m_editable);
    m_saveButton->setEnabled(m_editable && bundleReady && m_appletReady);
    m_saveButton->setText(m_dirty ? tr("Save •") : tr("Save"));
    if (m_saveButton->property("dirty").toBool() != m_dirty) {
        m_saveButton->setProperty("dirty", m_dirty);
        m_saveButton->style()->unpolish(m_saveButton);
        m_saveButton->style()->polish(m_saveButton);
    }
    m_exportButton->setVisible(m_editable && m_spec.kind == core::GeoGebraSpec::Kind::FencedBlock);
    m_exportButton->setEnabled(m_editable && bundleReady && m_appletReady);
    const bool isFenced = m_spec.kind == core::GeoGebraSpec::Kind::FencedBlock;
    const bool hasFormula = !m_spec.sourceLatex.trimmed().isEmpty() || !m_spec.commands.isEmpty();
    m_latexButton->setVisible(m_editable && isFenced);
    m_latexButton->setEnabled(m_editable && isFenced && hasFormula);
    m_codeButton->setVisible(m_livePreviewMode && m_editable);
    m_panelButton->setEnabled(bundleReady && m_appletReady);
    m_expandButton->setEnabled(bundleReady);
    m_modeCombo->setEnabled(bundleReady);
    m_reloadButton->setEnabled(bundleReady);
    if (m_spec.kind == core::GeoGebraSpec::Kind::Attachment && !m_spec.attachmentTarget.isEmpty()) {
        m_statusLabel->setText(QFileInfo(m_spec.attachmentTarget).fileName());
    } else if (!m_spec.materialId.isEmpty()) {
        m_statusLabel->setText(tr("Material: %1").arg(m_spec.materialId));
    } else {
        m_statusLabel->clear();
    }
}

void GeoGebraWidget::togglePanelVisibility(bool visible) {
    if (m_spec.showPanel == visible) return;
    m_spec.showPanel = visible;
    if (m_pageLoaded && m_appletReady) {
        m_webView->page()->runJavaScript(
            QStringLiteral("if (window.lotusSetPanelVisible) window.lotusSetPanelVisible(%1);")
                .arg(visible ? QStringLiteral("true") : QStringLiteral("false")));
    }
    if (m_editable && m_spec.kind == core::GeoGebraSpec::Kind::FencedBlock) {
        emit specMetadataChanged(m_spec);
    }
}

void GeoGebraWidget::openExpandedModal() {
    if (!isGeoGebraBundleAvailable() || m_expandedDialog) return;

    QWidget *hostWindow = window();
    QDialog dialog(hostWindow);
    m_expandedDialog = &dialog;
    dialog.setObjectName(QStringLiteral("geogebraExpandedDialog"));
    dialog.setWindowTitle(tr("GeoGebra — %1").arg(core::geoGebraAppDisplayName(m_spec.app)));
    ui::applyWorkspaceTheme(&dialog);

    const QSize refSize = hostWindow ? hostWindow->size() : QSize(1280, 840);
    const QSize avail = screen() ? screen()->availableSize() : QSize(1600, 1000);
    const int targetW = std::min(avail.width() - 48, std::max(980, int(refSize.width() * 0.92)));
    const int targetH = std::min(avail.height() - 48, std::max(640, int(refSize.height() * 0.90)));
    dialog.resize(targetW, targetH);

    auto *layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto *bar = new QWidget(&dialog);
    bar->setObjectName(QStringLiteral("geogebraHeader"));
    bar->setFixedHeight(42);
    bar->setStyleSheet(QStringLiteral(
        "QWidget#geogebraHeader { background: %1; border-bottom: 1px solid %2; }"
        "QToolButton { background: transparent; color: %3; border: 1px solid transparent; border-radius: 5px; padding: 4px 10px; font-size: 12px; }"
        "QToolButton:hover { background: %4; color: %5; }"
        "QToolButton:checked { background: %6; color: %7; }"
    ).arg(QLatin1String(WorkspaceTheme::sidebar), QLatin1String(WorkspaceTheme::border),
          QLatin1String(WorkspaceTheme::muted), QLatin1String(WorkspaceTheme::raised),
          QLatin1String(WorkspaceTheme::text), QLatin1String(WorkspaceTheme::selection),
          QLatin1String(WorkspaceTheme::accent)));
    auto *hbar = new QHBoxLayout(bar);
    hbar->setContentsMargins(12, 4, 12, 4);
    hbar->setSpacing(8);

    auto *iconLabel = new QLabel(bar);
    iconLabel->setPixmap(workspaceIcon(QStringLiteral("graph")).pixmap(16, 16));
    hbar->addWidget(iconLabel);

    auto *title = new QLabel(tr("GeoGebra Workspace"), bar);
    title->setStyleSheet(QStringLiteral("font-weight: 600; color: %1;").arg(QLatin1String(WorkspaceTheme::text)));
    hbar->addWidget(title);

    auto *modeCombo = new QComboBox(bar);
    modeCombo->addItem(tr("Graphing"), int(core::GeoGebraApp::Graphing));
    modeCombo->addItem(tr("Geometry"), int(core::GeoGebraApp::Geometry));
    modeCombo->addItem(tr("3D"), int(core::GeoGebraApp::ThreeD));
    modeCombo->addItem(tr("Classic"), int(core::GeoGebraApp::Classic));
    modeCombo->addItem(tr("CAS"), int(core::GeoGebraApp::Cas));
    if (auto *comboView = modeCombo->view()) {
        QPalette p = comboView->palette();
        p.setColor(QPalette::Window, QColor(WorkspaceTheme::sidebar));
        p.setColor(QPalette::Base, QColor(WorkspaceTheme::sidebar));
        p.setColor(QPalette::Text, QColor(WorkspaceTheme::text));
        p.setColor(QPalette::WindowText, QColor(WorkspaceTheme::text));
        p.setColor(QPalette::Highlight, QColor(WorkspaceTheme::selection));
        p.setColor(QPalette::HighlightedText, QColor(WorkspaceTheme::text));
        comboView->setPalette(p);
        if (auto *container = comboView->parentWidget()) {
            container->setPalette(p);
            container->setAutoFillBackground(true);
        }
    }
    modeCombo->setCurrentIndex(m_modeCombo->currentIndex());
    connect(modeCombo, qOverload<int>(&QComboBox::currentIndexChanged), &dialog, [this](int index) {
        m_modeCombo->setCurrentIndex(index);
    });
    hbar->addWidget(modeCombo);

    auto *panelBtn = new QToolButton(bar);
    panelBtn->setText(tr("Panel"));
    panelBtn->setCheckable(true);
    panelBtn->setChecked(m_panelButton->isChecked());
    connect(panelBtn, &QToolButton::toggled, &dialog, [this](bool checked) {
        m_panelButton->setChecked(checked);
    });
    hbar->addWidget(panelBtn);

    hbar->addStretch(1);

    if (m_editable) {
        auto *saveBtn = new QToolButton(bar);
        saveBtn->setText(m_dirty ? tr("Save •") : tr("Save"));
        saveBtn->setStyleSheet(m_dirty
            ? QStringLiteral("QToolButton { background: %1; color: %2; border: 1px solid %2; font-weight: 600; }")
                .arg(QLatin1String(WorkspaceTheme::selection), QLatin1String(WorkspaceTheme::accent))
            : QString());
        connect(saveBtn, &QToolButton::clicked, &dialog, [this] { requestExport(PendingAction::Save); });
        connect(this, &GeoGebraWidget::saveRequested, &dialog, [saveBtn](const core::GeoGebraSpec &, const QByteArray &) {
            saveBtn->setText(tr("Save"));
            saveBtn->setStyleSheet({});
        });
        hbar->addWidget(saveBtn);
    }

    auto *doneBtn = new QToolButton(bar);
    doneBtn->setText(tr("Collapse"));
    doneBtn->setStyleSheet(QStringLiteral(
        "QToolButton { background: %1; color: %2; border: 1px solid %3; font-weight: 600; }")
        .arg(QLatin1String(WorkspaceTheme::raised), QLatin1String(WorkspaceTheme::text),
             QLatin1String(WorkspaceTheme::border)));
    connect(doneBtn, &QToolButton::clicked, &dialog, &QDialog::accept);
    hbar->addWidget(doneBtn);

    layout->addWidget(bar);

    // Reparent the live QWebEngineView into the dialog without reloading the applet.
    m_stack->removeWidget(m_webView);
    m_webView->setParent(&dialog);
    layout->addWidget(m_webView, 1);
    m_webView->show();
    QTimer::singleShot(50, &dialog, [this] {
        if (m_pageLoaded && m_appletReady) {
            m_webView->page()->runJavaScript(QStringLiteral("if (window.lotusResize) window.lotusResize();"));
        }
    });

    const QPointer<GeoGebraWidget> self(this);
    dialog.exec();
    if (!self) return;

    // Restore the live QWebEngineView back into the inline note widget.
    layout->removeWidget(m_webView);
    m_webView->setParent(m_stack);
    m_stack->insertWidget(0, m_webView);
    m_stack->setCurrentWidget(m_webView);
    m_webView->show();
    m_expandedDialog.clear();
    QTimer::singleShot(50, this, [this] {
        if (m_pageLoaded && m_appletReady) {
            m_webView->page()->runJavaScript(QStringLiteral("if (window.lotusResize) window.lotusResize();"));
        }
    });
}

QString GeoGebraWidget::detectCodebaseUrl() const {
    const auto root = findGeoGebraBundleRoot();
    if (root.isEmpty()) return {};
    const QStringList candidates = {
        QStringLiteral("GeoGebra/HTML5/5.0/web3d"),
        QStringLiteral("HTML5/5.0/web3d"),
        QStringLiteral("GeoGebra/HTML5/5.0/web"),
        QStringLiteral("HTML5/5.0/web")
    };
    for (const auto &rel : candidates) {
        if (QFileInfo::exists(QDir(root).filePath(rel))) {
            return QStringLiteral("geogebra-app://localhost/") + rel + QLatin1Char('/');
        }
    }
    return {};
}

void GeoGebraWidget::loadApplet() {
    m_appletReady = false;
    updateActionButtons();
    if (!isGeoGebraBundleAvailable()) {
        m_stack->setCurrentWidget(m_missingPanel);
        return;
    }
    m_stack->setCurrentWidget(m_webView);
    m_pageLoaded = false;
    m_webView->load(QUrl(QStringLiteral("geogebra-app://localhost/applet.html")));
}

void GeoGebraWidget::injectConfiguration() {
    if (!m_pageLoaded || !isGeoGebraBundleAvailable()) return;
    QJsonObject config;
    config.insert(QStringLiteral("appName"), core::geoGebraAppName(m_spec.app));
    config.insert(QStringLiteral("width"), m_webView->width());
    config.insert(QStringLiteral("height"), m_webView->height());
    config.insert(QStringLiteral("showPanel"), m_spec.showPanel);
    config.insert(QStringLiteral("codebase"), detectCodebaseUrl());
    if (!m_spec.materialId.isEmpty()) {
        config.insert(QStringLiteral("materialId"), m_spec.materialId);
    }
    if (m_spec.kind == core::GeoGebraSpec::Kind::Attachment && !m_attachmentBytes.isEmpty()) {
        config.insert(QStringLiteral("stateBase64"), QString::fromLatin1(m_attachmentBytes.toBase64()));
    } else if (!m_spec.stateBase64.isEmpty()) {
        config.insert(QStringLiteral("stateBase64"), m_spec.stateBase64);
    }
    QJsonArray commands;
    for (const auto &cmd : m_spec.commands) commands.append(cmd);
    config.insert(QStringLiteral("commands"), commands);

    const auto json = QString::fromUtf8(QJsonDocument(config).toJson(QJsonDocument::Compact));
    m_webView->page()->runJavaScript(QStringLiteral("window.lotusInitApplet(%1);").arg(json));
}

void GeoGebraWidget::triggerConvertToLatex() {
    if (!m_editable) return;
    if (m_appletReady && m_spec.kind == core::GeoGebraSpec::Kind::FencedBlock) {
        requestExport(PendingAction::ConvertToLatex);
    } else {
        emit convertToLatexRequested(m_spec);
    }
}

void GeoGebraWidget::requestExport(PendingAction action) {
    if (!m_appletReady) return;
    m_pendingAction = action;
    m_pendingExportId = ++m_exportRequestCounter;
    m_webView->page()->runJavaScript(QStringLiteral("window.lotusExportState(%1);").arg(m_pendingExportId));
}

void GeoGebraWidget::handleConsoleEvent(const QString &message) {
    const int colon = message.indexOf(u':');
    if (colon < 0) return;
    const auto tag = message.left(colon);
    const auto payload = QJsonDocument::fromJson(message.mid(colon + 1).toUtf8()).object();

    if (tag == QStringLiteral("__LOTUS_GGB_READY__")) {
        m_appletReady = true;
        updateActionButtons();
    } else if (tag == QStringLiteral("__LOTUS_GGB_DIRTY__")) {
        setDirty(true);
    } else if (tag == QStringLiteral("__LOTUS_GGB_EXPORT__")) {
        if (payload.value(QStringLiteral("requestId")).toInt() != m_pendingExportId) return;
        const auto action = m_pendingAction;
        m_pendingAction = PendingAction::None;
        const auto base64 = payload.value(QStringLiteral("base64")).toString();
        const auto ggbBytes = QByteArray::fromBase64(base64.toLatin1());
        if (base64.isEmpty() || ggbBytes.isEmpty()) {
            if (action == PendingAction::ConvertToLatex) {
                emit convertToLatexRequested(m_spec);
            } else {
                m_statusLabel->setText(tr("Export failed"));
            }
            return;
        }
        auto updated = m_spec;
        updated.stateBase64 = base64;

        QList<core::GeoGebraObjectInfo> liveObjects;
        const auto objArray = payload.value(QStringLiteral("objects")).toArray();
        for (const auto &item : objArray) {
            const auto obj = item.toObject();
            core::GeoGebraObjectInfo info;
            info.name = obj.value(QStringLiteral("name")).toString().trimmed();
            info.type = obj.value(QStringLiteral("type")).toString().trimmed();
            info.definition = obj.value(QStringLiteral("definition")).toString().trimmed();
            info.value = obj.value(QStringLiteral("value")).toString().trimmed();
            info.command = obj.value(QStringLiteral("command")).toString().trimmed();
            if (!info.name.isEmpty() || !info.value.isEmpty() || !info.definition.isEmpty()) {
                liveObjects.append(std::move(info));
            }
        }

        QStringList liveCommands;
        const auto cmdArray = payload.value(QStringLiteral("commands")).toArray();
        for (const auto &item : cmdArray) {
            const auto cmd = item.toString().trimmed();
            if (!cmd.isEmpty()) liveCommands.append(cmd);
        }
        if (!liveCommands.isEmpty()) {
            updated.commands = liveCommands;
        }

        const bool edited = m_dirty || (!liveCommands.isEmpty() && liveCommands != m_spec.commands);
        if (!liveObjects.isEmpty() && (edited || updated.sourceLatex.trimmed().isEmpty())) {
            updated.liveObjects = liveObjects;
            updated.sourceLatex.clear();
            const QString freshLatex = core::geoGebraCommandsToLatex(updated);
            if (!freshLatex.isEmpty()) {
                updated.sourceLatex = freshLatex;
                if (freshLatex.contains(u'\n')) updated.latexInline = false;
            }
        }

        if (action == PendingAction::ConvertToLatex) {
            emit convertToLatexRequested(updated);
            return;
        }

        setDirty(false);
        m_lastExportedBase64 = base64;
        m_lastExportedBytes = ggbBytes;
        if (action == PendingAction::Save) emit saveRequested(updated, ggbBytes);
        else if (action == PendingAction::Export) emit exportToAttachmentRequested(updated, ggbBytes);
    }
}

void GeoGebraWidget::resizeEvent(QResizeEvent *event) {
    QFrame::resizeEvent(event);
    if (m_pageLoaded && m_appletReady && !m_expandedDialog) {
        m_webView->page()->runJavaScript(QStringLiteral("if (window.lotusResize) window.lotusResize();"));
    }
}

bool GeoGebraWidget::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_resizeHandle) {
        if (event->type() == QEvent::MouseButtonPress) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() == Qt::LeftButton) {
                if (m_webView) m_webView->setFocus();
                m_resizing = true;
                m_dragStartY = qRound(mouse->globalPosition().y());
                m_dragStartHeight = m_spec.height;
                return true;
            }
        } else if (event->type() == QEvent::MouseMove && m_resizing) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            const int delta = qRound(mouse->globalPosition().y()) - m_dragStartY;
            const int nextHeight = std::clamp(m_dragStartHeight + delta,
                                              core::GeoGebraSpec::minHeight,
                                              core::GeoGebraSpec::maxHeight);
            if (nextHeight != m_spec.height) {
                m_spec.height = nextHeight;
                resize(width(), nextHeight + core::GeoGebraSpec::headerBarHeight);
            }
            return true;
        } else if (event->type() == QEvent::MouseButtonRelease && m_resizing) {
            m_resizing = false;
            if (m_spec.height != m_dragStartHeight && m_editable) {
                emit specMetadataChanged(m_spec);
            }
            return true;
        }
    }
    return QFrame::eventFilter(watched, event);
}

void GeoGebraWidget::onBundleDownloadClicked() {
    if (m_downloading) return;
    m_downloading = true;
    m_downloadButton->setEnabled(false);
    m_downloadButton->setText(tr("Downloading…"));

    const auto installDir = core::geoGebraDataDirectory();
    auto *proc = new QProcess(this);
    const QString script = QStringLiteral(
        "set -eu; mkdir -p \"$1\"; "
        "TMP=$(mktemp /tmp/geogebra-XXXXXX.zip); trap 'rm -f \"$TMP\"' EXIT; "
        "curl -fsSL --retry 2 -o \"$TMP\" https://download.geogebra.org/package/geogebra-math-apps-bundle; "
        "python3 -c \"import sys,zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])\" \"$TMP\" \"$1\"; "
        "touch \"$1/.bundle-ready\""
    );
    connect(proc, &QProcess::finished, this, [this, proc](int exitCode, QProcess::ExitStatus status) {
        m_downloading = false;
        const QString err = QString::fromUtf8(proc->readAllStandardError());
        proc->deleteLater();
        if (status == QProcess::NormalExit && exitCode == 0 && isGeoGebraBundleAvailable()) {
            m_downloadButton->setText(tr("Download Offline GeoGebra Bundle (~33 MB)"));
            m_downloadButton->setEnabled(true);
            loadApplet();
        } else {
            m_downloadButton->setText(tr("Retry Download"));
            m_downloadButton->setEnabled(true);
            m_missingLabel->setText(tr("Download failed. Check your connection or run tools/fetch_geogebra.sh.\n%1").arg(err));
        }
    });
    proc->start(QStringLiteral("sh"), {QStringLiteral("-c"), script, QStringLiteral("sh"), installDir});
}

} // namespace ui
