#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QFont>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QQmlApplicationEngine>
#include <QQmlEngine>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>
#include <QWindow>

#include <memory>

#include "engine/EmbeddedEngine.hpp"
#include "i18n/Translator.hpp"
#include "rpc/RpcClient.hpp"
#include "system/TrayController.hpp"

#ifdef PULSE_EMBEDDED_CLIENT
#include "mcp/McpHttpServer.hpp"
#endif

/// Application entry point.
///
/// The QML module `Pulse.Client` is compiled into the executable by
/// qt_add_qml_module, so no import path or resource registration is needed
/// here. EngineController is a QML_ELEMENT in that module and is instantiated
/// from Main.qml, which keeps the C++ side free of view wiring.
///
/// Besides the normal interactive launch it supports a headless capture mode
/// (`--screenshot <path>`), which renders the loaded window to a PNG and exits.
/// That is what produces the images used in the README; it also gives CI a way
/// to prove the UI still renders.
int main(int argc, char* argv[])
{
    // QApplication (not QGuiApplication) because the system tray uses
    // QSystemTrayIcon/QMenu from Qt Widgets. The UI itself is still Qt Quick;
    // QApplication is the Qt-recommended base for mixed Widgets/Quick apps.
    QApplication app(argc, argv);

    // 1. Identity. The desktop file name is what links the Wayland window to
    //    its .desktop entry; GNOME resolves the dock icon from that file, not
    //    from setWindowIcon(). It must match packaging/linux/pulsetrader.desktop.
    QGuiApplication::setApplicationName(QStringLiteral("pulseTrader"));
    QGuiApplication::setApplicationDisplayName(QStringLiteral("pulseTrader"));
    QGuiApplication::setOrganizationName(QStringLiteral("pulseTrader"));
    QGuiApplication::setDesktopFileName(QStringLiteral("pulsetrader"));

    // 2. Window icon for X11 and for the compositor's fallback path. The path
    //    is the QML module resource prefix plus the RESOURCES entry, not the
    //    bare "qrc:/resources/..." form.
    QGuiApplication::setWindowIcon(
        QIcon(QStringLiteral(":/qt/qml/Pulse/Client/resources/icons/app.svg")));

    // 3. Command line.
    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("pulseTrader read-only control console"));
    parser.addHelpOption();

    const QCommandLineOption screenshotOption(
        QStringLiteral("screenshot"),
        QStringLiteral("Render the window to <path> (PNG) and exit."),
        QStringLiteral("path"));
    const QCommandLineOption delayOption(
        QStringLiteral("screenshot-delay"),
        QStringLiteral("Milliseconds to wait before capturing (default 1500)."),
        QStringLiteral("ms"), QStringLiteral("1500"));
    const QCommandLineOption darkOption(
        QStringLiteral("dark"),
        QStringLiteral("Force the dark colour scheme for this run."));
    const QCommandLineOption lightOption(
        QStringLiteral("light"),
        QStringLiteral("Force the light colour scheme for this run."));
    const QCommandLineOption pageOption(
        QStringLiteral("page"),
        QStringLiteral("Open the shell on the 0-based sidebar page <index>."),
        QStringLiteral("index"));
    const QCommandLineOption selectOption(
        QStringLiteral("select-strategy"),
        QStringLiteral("Select a strategy instance by id after loading."),
        QStringLiteral("id"));
    const QCommandLineOption sizeOption(
        QStringLiteral("window-size"),
        QStringLiteral("Resize the window to <width>x<height> for this run."),
        QStringLiteral("WxH"));
    parser.addOption(screenshotOption);
    parser.addOption(delayOption);
    parser.addOption(darkOption);
    parser.addOption(lightOption);
    parser.addOption(pageOption);
    parser.addOption(selectOption);
    parser.addOption(sizeOption);
    parser.process(app);

    // 4. Basic is the neutral base style: it draws almost nothing, so the QML
    //    layer owns the entire macOS-like look. Material/Fusion would fight
    //    the custom palette on every control.
    QQuickStyle::setStyle(QStringLiteral("Basic"));

    // One application font so controls and text share the same metrics. Noto
    // Sans is the closest neutral grotesque installed here; Qt falls back to
    // Noto Sans CJK for Chinese glyphs.
    QFont font(QStringLiteral("Noto Sans"), 13);
    QGuiApplication::setFont(font);

    // 5. Interface language. The singleton must exist (and have installed its
    //    catalogue) before the first QML binding runs: otherwise the first
    //    frame would render English strings that only retranslate on click.
    //    The QML singleton factory later returns this same instance.
    pulse::client::Translator::instance();

    // Single-process builds never dial a control socket. Controllers created
    // by Main.qml go straight into "waiting for the embedded backend" and flip
    // to Ready when the engine reports its stacks.
    if (pulse::client::EmbeddedEngine::available())
    {
        pulse::client::RpcClient::setEmbeddedMode(true);
    }

    QQmlApplicationEngine engine;

    // A failed load is fatal: without this the process would sit with an empty
    // window and no explanation.
    QObject::connect(
        &engine, &QQmlApplicationEngine::objectCreationFailed, &app,
        []() { QCoreApplication::exit(-1); }, Qt::QueuedConnection);

    engine.loadFromModule(QStringLiteral("Pulse.Client"), QStringLiteral("Main"));

    // 5b. Close-to-tray. The root ApplicationWindow's close request is
    //     intercepted by TrayController and hidden instead of ending the
    //     process; only the tray context menu's Exit action quits. Captures
    //     (--screenshot) stay headless and never create a tray icon.
    //
    //     When the desktop has no tray, TrayController stays inactive and
    //     Qt's default quit-on-last-window-closed behaviour is preserved so
    //     closing the window still exits normally.
    std::unique_ptr<pulse::client::TrayController> trayController;
    if (!parser.isSet(screenshotOption))
    {
        QQuickWindow* mainWindow = nullptr;
        for (QObject* rootObject : engine.rootObjects())
        {
            if (auto* window = qobject_cast<QQuickWindow*>(rootObject))
            {
                mainWindow = window;
                break;
            }
        }
        if (nullptr != mainWindow)
        {
            trayController = std::make_unique<pulse::client::TrayController>(
                mainWindow);
            if (trayController->isTrayActive())
            {
                QApplication::setQuitOnLastWindowClosed(false);
                QObject::connect(
                    trayController.get(),
                    &pulse::client::TrayController::quitRequested,
                    &app,
                    [&app]() { app.quit(); });
            }
            else
            {
                // No tray: drop the controller so the window's close event is
                // not intercepted, and keep Qt's last-window-closed exit.
                trayController.reset();
            }
        }
    }

    // 6. Theme override for captures. Main.qml restores the saved preference in
    //    Component.onCompleted, which has already run by now, so an explicit
    //    flag wins without being overwritten. Mark the window first so the
    //    capture-only flip does not write back to the saved appearance setting;
    //    otherwise a light-mode screenshot would silently switch the operator's
    //    next launch to light.
    if (parser.isSet(darkOption) || parser.isSet(lightOption))
    {
        for (QObject* rootObject : engine.rootObjects())
        {
            rootObject->setProperty("captureThemeOverride", true);
        }
        if (auto* style = engine.singletonInstance<QObject*>(
                QStringLiteral("Pulse.Client"), QStringLiteral("Style")))
        {
            style->setProperty("dark", parser.isSet(darkOption));
        }
    }

    // 6b. Optional start page. Index 5 is Gold Traders in the current sidebar
    //     order. The shell is built at load time even while hidden, so the
    //     stack exists for a capture that runs before any user interaction.
    if (parser.isSet(pageOption))
    {
        bool ok = false;
        const int index = parser.value(pageOption).toInt(&ok);
        if (ok && index >= 0)
        {
            for (QObject* rootObject : engine.rootObjects())
            {
                if (auto* stack = rootObject->findChild<QObject*>(
                        QStringLiteral("pagesStack")))
                {
                    stack->setProperty("currentIndex", index);
                    break;
                }
            }
        }
    }

    // 6c. Optional preselection for captures. The controller defers the
    //     parameter fetch until the control socket is ready, so this is safe
    //     before the first poll completes.
    if (parser.isSet(selectOption))
    {
        const QString strategyId = parser.value(selectOption);
        for (QObject* rootObject : engine.rootObjects())
        {
            if (auto* controller = rootObject->findChild<QObject*>(
                    QStringLiteral("engineController")))
            {
                QMetaObject::invokeMethod(controller, "selectStrategy",
                                          Q_ARG(QString, strategyId));
                break;
            }
        }
    }

    // 6d. Optional capture size. The default window is 1100x720, which shows only
    //     the top of a long page; a taller window lets a single grab include
    //     every card.
    if (parser.isSet(sizeOption))
    {
        const QStringList parts = parser.value(sizeOption).split(QLatin1Char('x'));
        if (2 == parts.size())
        {
            const int width = parts.at(0).toInt();
            const int height = parts.at(1).toInt();
            if (width > 0 && height > 0)
            {
                for (QObject* rootObject : engine.rootObjects())
                {
                    if (auto* window = qobject_cast<QQuickWindow*>(rootObject))
                    {
                        window->resize(width, height);
                        break;
                    }
                }
            }
        }
    }

    // 7. Headless capture. The delay lets the first frame, the poll responses
    //    and any layout settle before the grab.
    if (parser.isSet(screenshotOption))
    {
        const QString path = parser.value(screenshotOption);
        const int delayMs = parser.value(delayOption).toInt();

        QTimer::singleShot(delayMs, &app, [&engine, path]()
        {
            if (engine.rootObjects().isEmpty())
            {
                QCoreApplication::exit(2);
                return;
            }
            auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().first());
            if (nullptr == window)
            {
                QCoreApplication::exit(3);
                return;
            }
            const QImage frame = window->grabWindow();
            QCoreApplication::exit(frame.isNull() || !frame.save(path) ? 4 : 0);
        });
    }

#ifdef PULSE_EMBEDDED_CLIENT
    // Embedded MCP for Claude Code. Loopback only; the protocol layer is the
    // same one the headless `mcp` subcommand serves over stdio. 8095 avoids
    // the engine (8081/8082), the DataServer (8090) and taskPilot (8091).
    pulse::client::McpHttpServer mcpServer;
    bool mcpPortValid = false;
    const int configuredMcpPort =
        qEnvironmentVariableIntValue("PULSE_MCP_PORT", &mcpPortValid);
    const quint16 mcpPort =
        (mcpPortValid && configuredMcpPort > 0)
            ? static_cast<quint16>(configuredMcpPort)
            : static_cast<quint16>(8095);

    if (!mcpServer.listen(mcpPort))
    {
        qWarning("MCP HTTP server could not bind 127.0.0.1:%u", mcpPort);
    }
#endif

    return app.exec();
}
