#include "ui/main_window.hpp"

#include "core/app_paths.hpp"
#include "core/atomic_file.hpp"
#include "sync/credential_store.hpp"
#include "sync/invite_link.hpp"
#include "ui/workspace_theme.hpp"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPushButton>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTabWidget>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>
#include <functional>
#include <memory>
#include <optional>

namespace ui {
namespace {

using Http = lotus_sync::HttpSyncTransport;

template <typename Call>
auto serverCall(QWidget *parent, Call call) {
    std::optional<decltype(call())> result;
    std::unique_ptr<QThread> thread(QThread::create([&] { result.emplace(call()); }));
    QProgressDialog progress(QObject::tr("Contacting server…"), {}, 0, 0, parent);
    progress.setWindowModality(Qt::ApplicationModal);
    progress.setCancelButton(nullptr);
    progress.setWindowFlag(Qt::WindowCloseButtonHint, false);
    progress.setMinimumDuration(200);
    QEventLoop loop;
    QObject::connect(thread.get(), &QThread::finished, &loop, &QEventLoop::quit, Qt::QueuedConnection);
    thread->start();
    loop.exec();
    thread->wait();
    return std::move(*result);
}

QString roleName(const QString &role) {
    if (role == u"owner") return QObject::tr("Owner");
    if (role == u"editor") return QObject::tr("Editor");
    return QObject::tr("Viewer");
}

bool validRole(const QString &role) {
    return role == u"owner" || role == u"editor" || role == u"viewer";
}

bool overlapsPersonalStorage(const QString &root) {
    if (root.isEmpty()) return false;
    const auto data = core::appDataDirectory();
    if (data.isEmpty()) return false;
    const auto storage = QDir::cleanPath(QDir(data).absoluteFilePath(QStringLiteral("personal-vaults")));
    auto ancestor = storage;
    while (!QFileInfo::exists(ancestor)) {
        const auto parent = QFileInfo(ancestor).path();
        if (parent.isEmpty() || parent == ancestor) break;
        ancestor = parent;
    }
    const auto canonical = QFileInfo(ancestor).canonicalFilePath();
    if (canonical.isEmpty()) return true;
    const auto location = QDir::cleanPath(QDir(canonical).absoluteFilePath(QDir(ancestor).relativeFilePath(storage)));
    const auto cleanRoot = QDir::cleanPath(root);
#ifdef Q_OS_WIN
    constexpr auto sensitivity = Qt::CaseInsensitive;
#else
    constexpr auto sensitivity = Qt::CaseSensitive;
#endif
    return cleanRoot.compare(location, sensitivity) == 0 ||
        cleanRoot.startsWith(location.endsWith(u'/') ? location : location + u'/', sensitivity) ||
        location.startsWith(cleanRoot.endsWith(u'/') ? cleanRoot : cleanRoot + u'/', sensitivity);
}

QString validateEmptyFolder(QWidget *parent, const QString &path) {
    if (path.isEmpty()) return {};
    const auto canonical = QFileInfo(path).canonicalFilePath();
    if (canonical.isEmpty() || !QFileInfo(canonical).isDir() || !QFileInfo(canonical).isWritable() ||
        overlapsPersonalStorage(canonical)) {
        QMessageBox::warning(parent, QObject::tr("Choose local folder"),
                             QObject::tr("Choose a writable folder outside the personal copy storage."));
        return {};
    }
    core::Vault candidate(canonical);
    QString legacyError;
    if (!candidate.checkLegacyMetadata(&legacyError)) {
        QMessageBox::warning(parent, QObject::tr("Choose local folder"), legacyError);
        return {};
    }
    if (!QDir(canonical).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
        QMessageBox::warning(parent, QObject::tr("Choose local folder"), QObject::tr("The shared vault needs an empty folder."));
        return {};
    }
    return canonical;
}

QString emptyFolder(QWidget *parent) {
    return validateEmptyFolder(parent, QFileDialog::getExistingDirectory(parent, QObject::tr("Choose an empty local folder")));
}

bool stillEmpty(QWidget *parent, const QString &folder) {
    if (QFileInfo(folder).canonicalFilePath() == folder &&
        QDir(folder).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) return true;
    QMessageBox::warning(parent, QObject::tr("Join shared vault"),
                         QObject::tr("The local folder changed. Choose an empty folder after signing in."));
    return false;
}

std::optional<Http::VaultAccess> invitedVault(const Http::SharingReply &reply) {
    const auto body = reply.data.object();
    Http::VaultAccess vault{body.value("vault_id").toString(), body.value("vault_name").toString(),
                            body.value("role").toString()};
    if (reply.status != 200 || QUuid(vault.id).isNull() || vault.name.isEmpty() || !validRole(vault.role))
        return std::nullopt;
    return vault;
}

QString failure(const Http::SharingReply &reply) {
    return reply.error.isEmpty() ? QObject::tr("The server returned an unexpected response.") : reply.error;
}

} // namespace

void MainWindow::refreshSharingActions() {
    if (auto *invite = findChild<QAction *>("liveInviteAction"))
        invite->setEnabled(m_server_role == u"owner" && !m_auth_token.isEmpty());
    if (auto *copy = findChild<QAction *>("editPersonalCopyAction"))
        copy->setEnabled(viewerVault() && m_active_view && !m_active_view->session->id.isEmpty());
}

void MainWindow::joinSharedVault(const QString &supplied) {
    auto link = supplied;
    if (link.isEmpty()) {
        bool ok = false;
        link = QInputDialog::getText(this, tr("Join shared vault"), tr("Invite link"),
                                    QLineEdit::Normal, {}, &ok);
        if (!ok || link.trimmed().isEmpty()) return;
    }
    connectVaultAccount(link);
}

void MainWindow::connectVaultAccount(const QString &link) {
    const bool joining = !link.isEmpty();
    const auto invitation = joining ? lotus_sync::parseInviteLink(link) : std::nullopt;
    if (joining && !invitation) {
        QMessageBox::warning(this, tr("Join shared vault"), tr("Invalid or insecure invite link."));
        return;
    }
    if (!joining && sharesPersonalStorage()) {
        QMessageBox::information(this, tr("Personal copies"), tr("This vault is kept locally."));
        return;
    }
    const auto initialGeneration = m_session_generation;
    QDialog login(this);
    login.setWindowTitle(joining ? tr("Join shared vault") : tr("Account & Synchronization"));
    login.setObjectName(QStringLiteral("vaultSignInDialog"));
    auto *form = new QFormLayout(&login);
    auto *url = new QLineEdit(invitation ? invitation->origin.toString() : m_server_url.toString(), &login);
    url->setObjectName(QStringLiteral("sharingServer"));
    if (url->text().isEmpty()) url->setText(QStringLiteral("http://127.0.0.1:8080"));
    url->setReadOnly(joining);
    auto *user = new QLineEdit(&login);
    user->setObjectName(QStringLiteral("sharingUsername"));
    auto *password = new QLineEdit(&login);
    password->setObjectName(QStringLiteral("sharingPassword"));
    password->setEchoMode(QLineEdit::Password);
    auto *signUp = new QCheckBox(tr("Register a new account"), &login);
    signUp->setObjectName(QStringLiteral("sharingRegister"));
    form->addRow(tr("Server"), url);
    form->addRow(tr("Username"), user);
    form->addRow(tr("Account password"), password);
    form->addRow(signUp);
    auto *loginButtons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &login);
    loginButtons->button(QDialogButtonBox::Ok)->setText(tr("Continue"));
    form->addRow(loginButtons);
    connect(loginButtons, &QDialogButtonBox::accepted, &login, &QDialog::accept);
    connect(loginButtons, &QDialogButtonBox::rejected, &login, &QDialog::reject);
    connect(signUp, &QCheckBox::toggled, &login, [password](bool registering) {
        password->setPlaceholderText(registering ? tr("8–256 bytes in UTF-8") : QString{});
    });
    user->setFocus();

    std::optional<QUrl> origin;
    Http::AuthResult auth;
    while (login.exec() == QDialog::Accepted) {
        origin = lotus_sync::sharingOrigin(QUrl(url->text().trimmed(), QUrl::StrictMode));
        const auto username = user->text().trimmed();
        auto secret = password->text();
        password->clear();
        if (!origin || username.isEmpty() || secret.isEmpty()) {
            QMessageBox::warning(this, tr("Sign in"), tr("Enter the account credentials and an HTTPS server address. HTTP is available on loopback."));
            continue;
        }
        const bool create = signUp->isChecked();
        const auto passwordSize = secret.toUtf8().size();
        if (create && (passwordSize < 8 || passwordSize > 256)) {
            QMessageBox::warning(this, tr("Register"), tr("The account password must be 8–256 bytes in UTF-8."));
            continue;
        }
        auth = serverCall(this, [&] {
            Http http(*origin);
            return create ? http.registerUser(username, secret) : http.loginUser(username, secret);
        });
        secret.clear();
        if (m_session_generation != initialGeneration) return;
        if (auth.success) break;
        QMessageBox::warning(this, tr("Sign in"), auth.error_message);
    }
    if (!origin || !auth.success || m_session_generation != initialGeneration) return;

    Http http(*origin);
    Http::VaultAccess vault;
    QString folder;
    if (invitation) {
        const auto preview = serverCall(this, [&] {
            return http.sharingRequest("POST", "invites/inspect", auth.token, {{"token", invitation->token}});
        });
        const auto offer = invitedVault(preview);
        const auto requiresPassword = preview.data.object().value("requires_password");
        if (!offer || !requiresPassword.isBool()) {
            QMessageBox::warning(this, tr("Join shared vault"), failure(preview));
            return;
        }
        QDialog accept(this);
        accept.setObjectName(QStringLiteral("acceptInviteDialog"));
        accept.setWindowTitle(tr("Join shared vault"));
        auto *fields = new QFormLayout(&accept);
        const auto addText = [&](const QString &name, const QString &value) {
            auto *label = new QLabel(value, &accept);
            label->setTextFormat(Qt::PlainText);
            fields->addRow(name, label);
        };
        addText(tr("Server"), origin->toString());
        addText(tr("Vault"), offer->name);
        addText(tr("Role"), roleName(offer->role));
        auto *invitePassword = new QLineEdit(&accept);
        invitePassword->setObjectName(QStringLiteral("invitePassword"));
        invitePassword->setEchoMode(QLineEdit::Password);
        if (requiresPassword.toBool()) fields->addRow(tr("Invite password"), invitePassword);
        else invitePassword->hide();
        auto *folderRow = new QWidget(&accept);
        auto *folderLayout = new QHBoxLayout(folderRow);
        folderLayout->setContentsMargins(0, 0, 0, 0);
        auto *location = new QLineEdit(folderRow);
        location->setObjectName(QStringLiteral("inviteLocalFolder"));
        auto *browse = new QPushButton(tr("Browse…"), folderRow);
        folderLayout->addWidget(location, 1);
        folderLayout->addWidget(browse);
        fields->addRow(tr("Local folder"), folderRow);
        connect(browse, &QPushButton::clicked, &accept, [&, location] {
            const auto selected = emptyFolder(&accept);
            if (!selected.isEmpty()) location->setText(selected);
        });

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &accept);
        buttons->button(QDialogButtonBox::Ok)->setText(tr("Join"));
        buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
        connect(location, &QLineEdit::textChanged, &accept, [buttons](const QString &path) {
            buttons->button(QDialogButtonBox::Ok)->setEnabled(!path.trimmed().isEmpty());
        });
        fields->addRow(buttons);
        connect(buttons, &QDialogButtonBox::accepted, &accept, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &accept, &QDialog::reject);
        while (accept.exec() == QDialog::Accepted) {
            folder = validateEmptyFolder(this, location->text().trimmed());
            if (folder.isEmpty()) continue;
            if (!maybeSaveAll() || !stillEmpty(this, folder)) return;
            auto secret = invitePassword->text();
            invitePassword->clear();
            const auto redeem = serverCall(this, [&] {
                QJsonObject body{{"token", invitation->token}};
                if (!secret.isEmpty()) body.insert("password", secret);
                return http.sharingRequest("POST", "invites/redeem", auth.token, body);
            });
            secret.clear();
            const auto joined = invitedVault(redeem);
            if (joined && joined->id == offer->id) {
                vault = *joined;
                break;
            }
            if (redeem.status == 0) {
                if (QMessageBox::question(this, tr("Join shared vault"),
                    tr("The server response was lost. Retry with this account?"),
                    QMessageBox::Retry | QMessageBox::Cancel) == QMessageBox::Retry) continue;
                return;
            }
            QMessageBox::warning(this, tr("Join shared vault"), failure(redeem));
            if (redeem.status != 403 || !requiresPassword.toBool()) return;
        }
        if (vault.id.isEmpty() || !stillEmpty(this, folder)) return;
    } else {
        const auto accessible = serverCall(this, [&] { return http.listVaults(auth.token); });
        if (!accessible.error.isEmpty()) {
            QMessageBox::warning(this, tr("Account & Synchronization"), accessible.error);
            return;
        }
        QDialog choice(this);
        choice.setObjectName(QStringLiteral("remoteVaultDialog"));
        choice.setWindowTitle(tr("Choose remote vault"));
        auto *layout = new QVBoxLayout(&choice);
        auto *list = new QListWidget(&choice);
        list->setObjectName(QStringLiteral("accessibleVaults"));
        layout->addWidget(list);
        for (const auto &item : accessible.vaults)
            list->addItem(tr("%1 · %2").arg(item.name, roleName(item.role)));
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &choice);
        buttons->button(QDialogButtonBox::Ok)->setText(tr("Connect"));
        auto *create = buttons->addButton(tr("Create vault…"), QDialogButtonBox::ActionRole);
        create->setObjectName(QStringLiteral("createRemoteVault"));
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::accepted, &choice, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &choice, &QDialog::reject);
        connect(create, &QPushButton::clicked, &choice, [&] { choice.done(2); });
        connect(list, &QListWidget::currentRowChanged, &choice,
                [buttons](int row) { buttons->button(QDialogButtonBox::Ok)->setEnabled(row >= 0); });
        buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
        for (int i = 0; i < accessible.vaults.size(); ++i)
            if (accessible.vaults[i].id == m_server_vault_id) list->setCurrentRow(i);
        if (list->currentRow() < 0 && list->count()) list->setCurrentRow(0);
        const int selection = choice.exec();
        if (selection == 2) {
            bool ok = false;
            const auto name = QInputDialog::getText(this, tr("Create vault"), tr("Name"),
                QLineEdit::Normal, m_vault.isOpen() ? m_vault.name() : QString{}, &ok).trimmed();
            if (!ok || name.isEmpty()) return;
            if (m_vault.isOpen() && m_server_vault_id.isEmpty()) folder = m_vault.rootPath();
            else folder = QFileDialog::getExistingDirectory(this, tr("Choose local vault folder"));
            if (folder.isEmpty()) return;
            core::Vault candidate(folder);
            QString legacyError;
            if (!candidate.checkLegacyMetadata(&legacyError)) {
                QMessageBox::warning(this, tr("Choose local folder"), legacyError);
                return;
            }
            if (!maybeSaveAll()) return;
            if (folder != m_vault.rootPath()) {
                if (!openVault(folder)) return;
                folder = m_vault.rootPath();
            }
            if (!m_server_vault_id.isEmpty()) {
                QMessageBox::warning(this, tr("Create vault"), tr("This folder is already linked to a remote vault."));
                return;
            }
            const auto created = serverCall(this, [&] { return http.createVault(auth.token, name); });
            if (!created.success) {
                QMessageBox::warning(this, tr("Create vault"), created.error_message);
                return;
            }
            vault = {created.vault_id, name, QStringLiteral("owner")};
        } else if (selection == QDialog::Accepted && list->currentRow() >= 0) {
            vault = accessible.vaults[list->currentRow()];
            if (vault.id == m_server_vault_id && lotus_sync::sharingOrigin(m_server_url) == origin &&
                (m_account_id.isEmpty() || m_account_id == auth.user_id) &&
                (vault.role != u"viewer" || viewerVault() || m_change_queue.pendingCount() == 0)) {
                folder = m_vault.rootPath();
            } else folder = emptyFolder(this);
            if (folder.isEmpty()) return;
        } else return;
    }

    if (folder != m_vault.rootPath() && !openVault(folder)) return;
    if (!configureSync(*origin, auth.token, vault.id, auth.user_id, vault.role, vault.name)) return;
    triggerSync();
    const auto saved = serverCall(this, [&] {
        return lotus_sync::CredentialStore::store(origin->toString(), vault.id, auth.token, auth.user_id);
    });
    if (!saved) statusBar()->showMessage(tr("Connected for this session. System credential storage is unavailable."), 8000);
}

void MainWindow::showSharing() {
    if (m_server_role != u"owner" || m_auth_token.isEmpty()) return;
    const auto auth = m_auth_token;
    const auto vaultId = m_server_vault_id;
    const auto generation = m_session_generation;
    const auto base = QStringLiteral("vaults/") + vaultId;
    Http http(m_server_url);

    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("liveInviteDialog"));
    dialog.setWindowTitle(tr("Invite to Live Share"));
    dialog.resize(580, 520);
    const auto send = [&](const QByteArray &method, const QString &path, const QJsonObject &body = {}) {
        if (generation != m_session_generation)
            return Http::SharingReply{{}, tr("The shared vault has changed."), 0};
        return serverCall(&dialog, [&] { return http.sharingRequest(method, base + path, auth, body); });
    };
    const auto vaultName = m_server_vault_name.isEmpty() ? m_vault.name() : m_server_vault_name;

    auto *layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(20, 18, 20, 14);
    layout->setSpacing(10);
    auto *title = new QLabel(vaultName, &dialog);
    title->setObjectName(QStringLiteral("inviteVaultName"));
    title->setTextFormat(Qt::PlainText);
    title->setToolTip(vaultName);
    title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    auto titleFont = title->font();
    titleFont.setPixelSize(20);
    titleFont.setWeight(QFont::DemiBold);
    title->setFont(titleFont);
    layout->addWidget(title);

    auto *tabs = new QTabWidget(&dialog);
    tabs->setObjectName(QStringLiteral("liveInviteTabs"));
    layout->addWidget(tabs, 1);
    auto *invitePage = new QWidget(tabs);
    auto *memberPage = new QWidget(tabs);
    tabs->addTab(invitePage, tr("&Invite"));
    tabs->addTab(memberPage, tr("&Members"));
    auto *inviteLayout = new QVBoxLayout(invitePage);
    auto *memberLayout = new QVBoxLayout(memberPage);
    for (auto *pageLayout : {inviteLayout, memberLayout}) {
        pageLayout->setContentsMargins(0, 12, 0, 0);
        pageLayout->setSpacing(10);
    }

    auto *description = new QLabel(tr("An invitation grants access to the entire vault."), invitePage);
    description->setWordWrap(true);
    inviteLayout->addWidget(description);
    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    auto *role = new QComboBox(invitePage);
    role->setObjectName(QStringLiteral("inviteRole"));
    role->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    role->addItem(tr("Viewer"), "viewer");
    role->addItem(tr("Editor"), "editor");
    auto *roleDescription = new QLabel(invitePage);
    roleDescription->setWordWrap(true);
    roleDescription->setStyleSheet(QStringLiteral("color: %1").arg(WorkspaceTheme::muted));
    const auto describeRole = [=] {
        const auto details = role->currentData().toString() == u"editor"
            ? tr("Can read and edit the shared vault.")
            : tr("Can read the shared vault and edit a personal copy.");
        roleDescription->setText(details);
        role->setAccessibleDescription(details);
    };
    connect(role, &QComboBox::currentIndexChanged, &dialog, describeRole);
    describeRole();
    form->addRow(tr("&Role"), role);
    form->addRow(QString{}, roleDescription);

    auto *protection = new QWidget(invitePage);
    auto *protectionLayout = new QHBoxLayout(protection);
    protectionLayout->setContentsMargins(0, 0, 0, 0);
    auto *mode = new QComboBox(protection);
    mode->setObjectName(QStringLiteral("inviteMode"));
    mode->setAccessibleName(tr("Invitation protection"));
    auto *defaultPassword = new QToolButton(protection);
    defaultPassword->setObjectName(QStringLiteral("inviteVaultPassword"));
    defaultPassword->setText(tr("Vault password…"));
    defaultPassword->setFocusPolicy(Qt::StrongFocus);
    protectionLayout->addWidget(mode, 1);
    protectionLayout->addWidget(defaultPassword);
    form->addRow(tr("Protection"), protection);
    auto *custom = new QLineEdit(invitePage);
    custom->setObjectName(QStringLiteral("customInvitePassword"));
    custom->setEchoMode(QLineEdit::Password);
    form->addRow(tr("Link &password"), custom);
    form->setRowVisible(custom, false);
    connect(mode, &QComboBox::currentIndexChanged, &dialog, [=] {
        const bool separate = mode->currentData().toString() == u"custom";
        form->setRowVisible(custom, separate);
        if (!separate) custom->clear();
    });
    inviteLayout->addLayout(form);

    auto *generate = new QPushButton(tr("Create and &copy link"), invitePage);
    generate->setObjectName(QStringLiteral("generateInvite"));
    generate->setDefault(true);
    generate->setStyleSheet(QStringLiteral(
        "QPushButton { background: %1; border-color: %2; }"
        "QPushButton:hover, QPushButton:focus { background: %3; }")
        .arg(WorkspaceTheme::selection, WorkspaceTheme::accent, WorkspaceTheme::raised));
    inviteLayout->addWidget(generate, 0, Qt::AlignLeft);
    auto *copyStatus = new QLabel(invitePage);
    copyStatus->setObjectName(QStringLiteral("inviteCopyStatus"));
    copyStatus->setTextFormat(Qt::PlainText);
    copyStatus->setWordWrap(true);
    copyStatus->setStyleSheet(QStringLiteral("color: %1").arg(WorkspaceTheme::accent));
    copyStatus->hide();
    inviteLayout->addWidget(copyStatus);
    auto *pendingHeader = new QLabel(tr("Pending invitations"), invitePage);
    auto headerFont = pendingHeader->font();
    headerFont.setBold(true);
    pendingHeader->setFont(headerFont);
    inviteLayout->addWidget(pendingHeader);

    const auto table = [&dialog](QVBoxLayout *onPage, const QStringList &columns, const QString &name,
                                 const QString &emptyText) {
        auto *pages = new QStackedWidget;
        auto *empty = new QLabel(emptyText, pages);
        empty->setAlignment(Qt::AlignCenter);
        empty->setStyleSheet(QStringLiteral("color: %1").arg(WorkspaceTheme::muted));
        auto *rows = new QTreeWidget(pages);
        rows->setObjectName(name);
        rows->setHeaderLabels(columns);
        rows->setRootIsDecorated(false);
        rows->setItemsExpandable(false);
        rows->setUniformRowHeights(true);
        rows->setTextElideMode(Qt::ElideRight);
        rows->setContextMenuPolicy(Qt::CustomContextMenu);
        const int actionColumn = int(columns.size()) - 1;
        auto *header = rows->header();
        header->setStretchLastSection(false);
        header->setSectionResizeMode(QHeaderView::ResizeToContents);
        header->setSectionResizeMode(0, QHeaderView::Stretch);
        header->setSectionResizeMode(actionColumn, QHeaderView::Fixed);
        header->resizeSection(actionColumn, 42);
        QObject::connect(rows, &QTreeWidget::customContextMenuRequested, &dialog, [=](const QPoint &point) {
            auto *item = rows->itemAt(point);
            if (!item) item = rows->currentItem();
            if (!item) return;
            if (auto *button = qobject_cast<QToolButton *>(rows->itemWidget(item, actionColumn)))
                button->showMenu();
        });
        pages->addWidget(empty);
        pages->addWidget(rows);
        onPage->addWidget(pages, 1);
        return rows;
    };
    auto *invites = table(inviteLayout, {tr("Role"), tr("Protection"), tr("Expires"), {}},
                          QStringLiteral("pendingInvitesList"), tr("No pending invitations"));
    invites->setAccessibleName(tr("Pending invitations"));
    invites->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    invites->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    auto *members = table(memberLayout, {tr("Account"), tr("Role"), {}},
                           QStringLiteral("inviteMembersList"), tr("No members"));
    members->setAccessibleName(tr("Vault members"));

    const auto updateRows = [](QTreeWidget *rows) {
        static_cast<QStackedWidget *>(rows->parentWidget())->setCurrentIndex(rows->topLevelItemCount() ? 1 : 0);
    };
    const auto rowAction = [&dialog](QTreeWidget *rows, QTreeWidgetItem *item, const QString &buttonName,
                                      const QString &accessibleName, const QString &actionName, const QString &label,
                                      auto execute) {
        auto *button = new QToolButton(rows);
        button->setObjectName(buttonName);
        button->setAccessibleName(accessibleName);
        button->setToolTip(accessibleName);
        button->setText(QStringLiteral("⋯"));
        button->setFocusPolicy(Qt::StrongFocus);
        button->setPopupMode(QToolButton::InstantPopup);
        auto *menu = new QMenu(button);
        auto *action = menu->addAction(label);
        action->setObjectName(actionName);
        QObject::connect(action, &QAction::triggered, &dialog, std::move(execute));
        button->setMenu(menu);
        const int column = rows->columnCount() - 1;
        item->setSizeHint(column, {38, button->sizeHint().height()});
        rows->setItemWidget(item, column, button);
    };
    auto *close = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    close->button(QDialogButtonBox::Close)->setAutoDefault(false);
    layout->addWidget(close);
    connect(close, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    bool protectedByDefault = false;
    const auto refreshPolicy = [&] {
        const auto policy = send("GET", "/invite-password");
        const auto enabled = policy.data.object().value("enabled");
        if (policy.status != 200 || !enabled.isBool()) {
            QMessageBox::warning(&dialog, tr("Live Share"), failure(policy));
            return false;
        }
        const auto selection = mode->currentData();
        protectedByDefault = enabled.toBool();
        mode->clear();
        if (protectedByDefault) mode->addItem(tr("Use vault password"), "default");
        else mode->addItem(tr("Open link"), "open");
        mode->addItem(tr("Use a separate password"), "custom");
        mode->setCurrentIndex(qMax(0, mode->findData(selection)));
        defaultPassword->setToolTip(protectedByDefault ? tr("Change or remove the vault password")
                                                      : tr("Set the vault password"));
        return true;
    };
    const auto expiryText = [](const QJsonObject &object) {
        const auto expires = QDateTime::fromSecsSinceEpoch(object.value("expires_at").toInteger()).toLocalTime();
        return QLocale().toString(expires, QLocale::ShortFormat);
    };
    const auto revokeInvite = [&, this](const QString &id) {
        const auto reply = send("DELETE", "/invites/" + id);
        if (reply.status != 204) {
            QMessageBox::warning(&dialog, tr("Revoke invitation"), failure(reply));
            return false;
        }
        return true;
    };
    const auto removeMember = [&, this](const QString &id, const QString &username) {
        QMessageBox confirm(QMessageBox::Question, tr("Remove member"),
            tr("Remove %1 from the shared vault?").arg(username), QMessageBox::Yes | QMessageBox::No, &dialog);
        confirm.setTextFormat(Qt::PlainText);
        confirm.setDefaultButton(QMessageBox::No);
        if (confirm.exec() != QMessageBox::Yes) return false;
        const auto reply = send("DELETE", "/members/" + id);
        if (reply.status != 204) {
            QMessageBox::warning(&dialog, tr("Remove member"), failure(reply));
            return false;
        }
        return true;
    };

    QString copiedInviteId;
    std::function<bool()> refreshInvites;
    refreshInvites = [&] {
        const auto pending = send("GET", "/invites");
        if (pending.status != 200 || !pending.data.isArray()) {
            QMessageBox::warning(&dialog, tr("Live Share"), failure(pending));
            return false;
        }
        bool copiedInviteIsPending = false;
        invites->clear();
        for (const auto &value : pending.data.array()) {
            const auto entry = value.toObject();
            const auto id = entry.value("id").toString();
            if (QUuid(id).isNull()) continue;
            if (id == copiedInviteId) copiedInviteIsPending = true;
            const auto protectionMode = entry.value("mode").toString();
            const auto protectionName = protectionMode == u"default" ? tr("Vault password") :
                protectionMode == u"custom" ? tr("Separate password") : tr("Open link");
            const auto roleLabel = roleName(entry.value("role").toString());
            auto *item = new QTreeWidgetItem(invites, {roleLabel, protectionName, expiryText(entry)});
            item->setToolTip(2, item->text(2));
            rowAction(invites, item, QStringLiteral("inviteRowMenu"), tr("Invitation actions for %1").arg(roleLabel),
                QStringLiteral("revokeInviteAction"), tr("Revoke invitation"), [&, id] {
                    if (revokeInvite(id)) QTimer::singleShot(0, &dialog, [&] { refreshInvites(); });
                });
        }
        if (!copiedInviteIsPending) copyStatus->hide();
        updateRows(invites);
        return true;
    };
    std::function<bool()> refreshMembers;
    refreshMembers = [&] {
        const auto current = send("GET", "/members");
        if (current.status != 200 || !current.data.isArray()) {
            QMessageBox::warning(&dialog, tr("Live Share"), failure(current));
            return false;
        }
        members->clear();
        for (const auto &value : current.data.array()) {
            const auto member = value.toObject();
            const auto id = member.value("user_id").toString(), access = member.value("role").toString();
            if (QUuid(id).isNull() || !validRole(access)) continue;
            const auto username = member.value("username").toString();
            auto *item = new QTreeWidgetItem(members, {username, roleName(access)});
            item->setToolTip(0, username);
            if (access != u"owner") rowAction(members, item, QStringLiteral("inviteMemberRowMenu"),
                tr("Member actions for %1").arg(username), QStringLiteral("removeInviteMemberAction"),
                tr("Remove member"), [&, id, username] {
                    if (removeMember(id, username)) QTimer::singleShot(0, &dialog, [&] { refreshMembers(); });
                });
        }
        updateRows(members);
        return true;
    };
    if (!refreshPolicy() || !refreshInvites() || !refreshMembers() || generation != m_session_generation) return;

    connect(generate, &QPushButton::clicked, &dialog, [&] {
        const auto protectionMode = mode->currentData().toString();
        QJsonObject body{{"role", role->currentData().toString()}, {"mode", protectionMode}};
        if (protectionMode == u"custom") body.insert("password", custom->text());
        custom->clear();
        const auto result = send("POST", "/invites", body);
        const auto entry = result.data.object();
        const auto link = entry.value("url").toString();
        if (result.status != 201 || !lotus_sync::parseInviteLink(link)) {
            QMessageBox::warning(&dialog, tr("Create invitation"), failure(result));
            return;
        }
        QApplication::clipboard()->setText(link);
        copiedInviteId = entry.value("id").toString();
        copyStatus->setText(protectionMode == u"open" ? tr("Link copied. Expires %1.").arg(expiryText(entry))
            : tr("Link copied. Expires %1. Share the password separately.").arg(expiryText(entry)));
        copyStatus->show();
        refreshInvites();
    });
    connect(defaultPassword, &QToolButton::clicked, &dialog, [&] {
        bool ok = false;
        const auto password = QInputDialog::getText(&dialog, tr("Vault invite password"),
            protectedByDefault ? tr("New password. Leave empty to remove it.") : tr("Password for new invites"),
            QLineEdit::Password, {}, &ok);
        if (!ok || (password.isEmpty() && !protectedByDefault)) return;
        const auto result = send("PUT", "/invite-password", {{"password", password.isEmpty() ? QJsonValue::Null : QJsonValue(password)}});
        if (result.status != 200) QMessageBox::warning(&dialog, tr("Vault invite password"), failure(result));
        else {
            refreshPolicy();
            refreshInvites();
        }
    });
    role->setFocus();
    dialog.exec();
}

bool MainWindow::sharesPersonalStorage() const {
    return m_vault.isOpen() && overlapsPersonalStorage(m_vault.rootPath());
}

void MainWindow::editPersonalCopy() {
    if (!viewerVault() || !m_active_view || sharesPersonalStorage()) return;
    const auto record = m_change_queue.document(m_active_view->session->id);
    if (!record || record->deleted || QUuid(record->server_id).isNull() || QUuid(m_account_id).isNull()) return;
    const auto parent = core::appDataDirectory();
    if (parent.isEmpty()) return;
    const auto key = QCryptographicHash::hash(
        (m_server_url.toString() + u'\n' + m_server_vault_id + u'\n' + m_account_id).toUtf8(),
        QCryptographicHash::Sha256).toHex();
    const auto localRoot = QDir(parent).filePath(QStringLiteral("personal-vaults/") + QString::fromLatin1(key));
    const auto documentDir = QDir(localRoot).filePath(record->server_id);
    // Keep the original filename for display and find the folder by the server's stable document ID.
    const auto earlier = QDir(documentDir).entryList({QStringLiteral("*.md"), QStringLiteral("*.markdown")},
                                                    QDir::Files | QDir::NoSymLinks, QDir::Name);
    auto path = QDir(documentDir).filePath(earlier.isEmpty() ? QFileInfo(record->relative_path).fileName() : earlier.first());
    if (earlier.isEmpty()) {
        QByteArray bytes;
        QString error;
        const auto expected = m_change_queue.getDocumentFileHash(record->local_id);
        if (expected.isEmpty() || !m_vault.readFile(record->relative_path, &bytes, &error) ||
            QCryptographicHash::hash(bytes, QCryptographicHash::Sha256) != expected) {
            QMessageBox::warning(this, tr("Personal copy"), tr("Wait for the shared note to finish synchronizing."));
            return;
        }
        const auto saved = core::AtomicFile::writeAtomicPreserving(path, bytes,
            QDir(localRoot).filePath(".lotus/recovery"), {}, false);
        if (!saved.success) {
            QMessageBox::warning(this, tr("Personal copy"), saved.error_message);
            return;
        }
    }
    core::Vault local;
    if (!local.open(localRoot) ||
        !local.resolvePath(local.relativePath(path), &path) || !QFileInfo(path).isFile()) return;
    const auto sharedRoot = m_vault.rootPath();
    if (local.rootPath() == sharedRoot || local.rootPath().startsWith(sharedRoot + u'/')) return;
    auto window = std::make_unique<MainWindow>(local.rootPath());
    if (!window->openFile(path)) {
        QMessageBox::warning(this, tr("Personal copy"), tr("Cannot open the local personal vault."));
        return;
    }
    window->setAttribute(Qt::WA_DeleteOnClose);
    window.release()->show();
}

} // namespace ui
