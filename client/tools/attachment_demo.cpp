#include "ui/main_window.hpp"
#include "core/atomic_file.hpp"

#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScreen>
#include <QTimer>
#include <QUrl>
#include <cstdio>

int main(int argc, char **argv) {
    QApplication application(argc, argv);
    application.setApplicationName(QStringLiteral("LocalFirstKB Attachment Demo"));
    if (argc != 2 && argc != 3) return 2;
    const auto root = QDir::cleanPath(QString::fromLocal8Bit(argv[1]));
    const auto client = argc == 3 ? QString::fromLocal8Bit(argv[2]) : QString();
    if (argc == 3 && client != QStringLiteral("CLIENT-A") && client != QStringLiteral("CLIENT-B")) return 2;
    const bool peer = client == QStringLiteral("CLIENT-B");
    const auto sessionFile = peer ? QStringLiteral("private/session-b.json") : QStringLiteral("private/session.json");
    QByteArray bytes;
    QString error;
    if (!core::AtomicFile::readMetadata(QDir(root).filePath(sessionFile), &bytes, &error)) {
        std::fprintf(stderr, "Cannot read private demo session\n"); return 1;
    }
    const auto session = QJsonDocument::fromJson(bytes).object();
    const QUrl endpoint(session.value("endpoint").toString());
    const auto token = session.value("token").toString(), vault = session.value("vault_id").toString();
    if (endpoint.scheme() != QStringLiteral("http") || endpoint.host() != QStringLiteral("127.0.0.1")
        || token.isEmpty() || vault.isEmpty()) return 2;
    const auto area = application.primaryScreen()->availableGeometry();
    const auto width = (area.width() - 36) / 2;
    if (!client.isEmpty()) {
        ui::MainWindow window;
        const QDir local(QDir(root).filePath(client));
        if (!window.openVault(local.path())) return 1;
        const auto note = local.filePath(QStringLiteral("Workspace demo/Projects/Launch checklist.md"));
        if (window.editor()->filePath().isEmpty() && QFileInfo(note).size() > 0) window.openFile(note);
        window.configureSync(endpoint, token, vault);
        window.setGeometry(area.x() + (peer ? width + 24 : 8), area.y() + 16, width, area.height() - 40);
        window.show();
        QTimer openGuide;
        QObject::connect(&openGuide, &QTimer::timeout, [&] {
            if (!window.editor()->filePath().isEmpty() ||
                (QFileInfo(note).size() > 0 && window.openFile(note))) openGuide.stop();
        });
        if (window.editor()->filePath().isEmpty()) openGuide.start(250);
        QTimer::singleShot(0, &window, &ui::MainWindow::triggerSync);
        return application.exec();
    }

    ui::MainWindow first, second;
    if (!first.openVault(QDir(root).filePath(QStringLiteral("CLIENT-A")))
        || !second.openVault(QDir(root).filePath(QStringLiteral("CLIENT-B")))) return 1;
    first.openFile(QDir(root).filePath(QStringLiteral("CLIENT-A/00-START-HERE.md")));
    first.configureSync(endpoint, token, vault);
    second.configureSync(endpoint, token, vault);
    first.setGeometry(area.x() + 8, area.y() + 16, width, area.height() - 40);
    second.setGeometry(area.x() + width + 24, area.y() + 16, width, area.height() - 40);
    first.show(); second.show();
    QTimer open_guide;
    QObject::connect(&open_guide, &QTimer::timeout, [&] {
        if (!second.editor()->filePath().isEmpty()) { open_guide.stop(); return; }
        const auto note = QDir(root).filePath(QStringLiteral("CLIENT-B/00-START-HERE.md"));
        if (QFileInfo(note).size() > 0 && second.openFile(note)) open_guide.stop();
    });
    open_guide.start(500);
    QTimer::singleShot(0, &first, &ui::MainWindow::triggerSync);
    QTimer::singleShot(0, &second, &ui::MainWindow::triggerSync);
    return application.exec();
}
