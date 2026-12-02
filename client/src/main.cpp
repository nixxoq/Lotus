#include "core/app_paths.hpp"
#include "sync/invite_link.hpp"
#include "ui/main_window.hpp"
#include "ui/geogebra_scheme.hpp"
#ifdef Q_OS_WIN
#include "sync/uri_handler_windows.hpp"
#endif

#include <QApplication>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTimer>
#include <cstdlib>
#include <cstdio>
#include <string>

namespace {
constexpr QStringView kApplicationName = u"Lotus";
constexpr QStringView kApplicationVersion = u"0.1.0";
constexpr QStringView kApplicationDescription = u"Lotus Native Desktop Client";
constexpr QStringView kOptionJoinUrl = u"join-url";
constexpr QStringView kOptionRegisterUri = u"register-uri";
constexpr QStringView kOptionUnregisterUri = u"unregister-uri";
constexpr QStringView kIpcNamePrefix = u"lotus-join-";
constexpr qsizetype kIpcHashHexLength = 24;
constexpr int kIpcConnectTimeoutMs = 250;
constexpr int kIpcProbeTimeoutMs = 100;
constexpr int kIpcWriteTimeoutMs = 500;
constexpr qint64 kIpcMaxPayloadBytes = 4096;
} // namespace

int main(int argc, char *argv[]) {
    #ifdef Q_OS_LINUX
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    const char *wld = getenv("WAYLAND_DISPLAY");
    bool has_wayland = false;
    if (xdg && wld) {
        QString sock = QString::fromUtf8(xdg) + QStringLiteral("/") + QString::fromUtf8(wld);
        has_wayland = QFile::exists(sock);
    }
    const char *dpy = getenv("DISPLAY");
    bool has_x11 = (dpy && *dpy != '\0');

    if (!has_wayland) {
        qunsetenv("WAYLAND_DISPLAY");
    }
    if (!has_wayland && !has_x11) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }

    #endif

    if (qEnvironmentVariableIsEmpty("QTWEBENGINE_CHROMIUM_FLAGS") &&
        (qEnvironmentVariableIsSet("WSL_DISTRO_NAME") || qEnvironmentVariableIsSet("WSL_INTEROP") ||
         QFile::exists(QStringLiteral("/mnt/wslg")))) {
        qputenv("QTWEBENGINE_CHROMIUM_FLAGS",
                QByteArrayLiteral("--enable-webgl --ignore-gpu-blocklist --use-gl=angle "
                                  "--use-angle=swiftshader --enable-unsafe-swiftshader --disable-gpu-compositing"));
    }

    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    ui::registerGeoGebraUrlScheme();

    QApplication app(argc, argv);
    app.setApplicationName(kApplicationName.toString());
    app.setApplicationVersion(kApplicationVersion.toString());

    QCommandLineParser parser;
    parser.setApplicationDescription(kApplicationDescription.toString());
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption(QCommandLineOption(kOptionJoinUrl.toString(), QStringLiteral("Open a Live Share invite."),
                                        QStringLiteral("url")));
    parser.addOption(QCommandLineOption(kOptionRegisterUri.toString(),
                                        QStringLiteral("Register the lotus:// invitation handler for the current user.")));
    parser.addOption(QCommandLineOption(kOptionUnregisterUri.toString(),
                                        QStringLiteral("Remove the lotus:// invitation handler for the current user.")));
    parser.addPositionalArgument(QStringLiteral("vault"), QStringLiteral("Optional initial vault directory to open."));

    parser.process(app);

#ifdef Q_OS_WIN
    if (parser.isSet(kOptionRegisterUri.toString()) || parser.isSet(kOptionUnregisterUri.toString())) {
        QString error;
        const bool ok = parser.isSet(kOptionUnregisterUri.toString())
            ? lotus_sync::unregisterJoinUriHandler(&error)
            : lotus_sync::registerJoinUriHandler(QCoreApplication::applicationFilePath(), &error);
        if (!ok) {
            std::fprintf(stderr, "%s\n", qPrintable(error));
            return 1;
        }
        return 0;
    }
#endif

    const QString joinUrl = parser.isSet(kOptionJoinUrl.toString())
        ? parser.value(kOptionJoinUrl.toString())
        : QString{};
    const auto parsedInvite = !joinUrl.isEmpty() ? lotus_sync::parseInviteLink(joinUrl) : std::nullopt;
    const QString ipcKey = QString::fromLatin1(
        QCryptographicHash::hash(core::appDataDirectory().toUtf8(), QCryptographicHash::Sha256)
            .toHex().left(kIpcHashHexLength));
    const QString ipcName = kIpcNamePrefix + ipcKey;
    if (parsedInvite) {
        QLocalSocket client;
        client.connectToServer(ipcName, QIODevice::WriteOnly);
        if (client.waitForConnected(kIpcConnectTimeoutMs)) {
            client.write(joinUrl.toUtf8() + '\n');
            client.flush();
            if (client.waitForBytesWritten(kIpcWriteTimeoutMs)) {
                return 0;
            }
        }
    }

    QString initial_vault;
    const QStringList args = parser.positionalArguments();
    if (!args.isEmpty()) {
        initial_vault = args.first();
    }

    ui::MainWindow window(initial_vault);
    QLocalServer ipcServer(&window);
    ipcServer.setSocketOptions(QLocalServer::UserAccessOption);
    if (!ipcServer.listen(ipcName)) {
        QLocalSocket probe;
        probe.connectToServer(ipcName, QIODevice::WriteOnly);
        if (!probe.waitForConnected(kIpcProbeTimeoutMs)) {
            QLocalServer::removeServer(ipcName);
            ipcServer.listen(ipcName);
        }
    }
    QObject::connect(&ipcServer, &QLocalServer::newConnection, &window, [&ipcServer, &window] {
        while (auto *connection = ipcServer.nextPendingConnection()) {
            QObject::connect(connection, &QLocalSocket::readyRead, &window, [connection, &window] {
                if (connection->bytesAvailable() > kIpcMaxPayloadBytes) {
                    connection->abort();
                    return;
                }
                const QString payload = QString::fromUtf8(connection->readAll()).trimmed();
                if (lotus_sync::parseInviteLink(payload)) {
                    window.show();
                    window.raise();
                    window.activateWindow();
                    window.joinSharedVault(payload);
                }
                connection->disconnectFromServer();
            });
            QObject::connect(connection, &QLocalSocket::disconnected, connection, &QObject::deleteLater);
        }
    });
    window.show();
    if (!joinUrl.isEmpty()) {
        QTimer::singleShot(0, &window, [&window, joinUrl] { window.joinSharedVault(joinUrl); });
    }

    return app.exec();
}
