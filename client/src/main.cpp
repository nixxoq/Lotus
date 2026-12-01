#include "ui/main_window.hpp"
#include "ui/geogebra_scheme.hpp"

#include <QApplication>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QFile>
#include <QTimer>
#include <cstdlib>
#include <string>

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
    app.setApplicationName(QStringLiteral("Lotus"));
    app.setApplicationVersion(QStringLiteral("0.1.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Lotus Native Desktop Client"));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption(QCommandLineOption(QStringLiteral("join-url"), QStringLiteral("Open a Live Share invite."),
                                        QStringLiteral("url")));
    parser.addPositionalArgument(QStringLiteral("vault"), QStringLiteral("Optional initial vault directory to open."));

    parser.process(app);

    QString initial_vault;
    const QStringList args = parser.positionalArguments();
    if (!args.isEmpty()) {
        initial_vault = args.first();
    }

    ui::MainWindow window(initial_vault);
    window.show();
    if (parser.isSet("join-url")) {
        const auto link = parser.value("join-url");
        QTimer::singleShot(0, &window, [&window, link] { window.joinSharedVault(link); });
    }

    return app.exec();
}
