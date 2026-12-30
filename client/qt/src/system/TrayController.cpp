#include "system/TrayController.hpp"

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDebug>
#include <QIcon>
#include <QMenu>
#include <QSystemTrayIcon>
#include <QWindow>

#include "i18n/Translator.hpp"

namespace pulse::client
{

namespace
{

/// Fallback resource icon when the application icon has not been set (unit
/// tests construct TrayController directly without main()).
constexpr auto kFallbackIcon =
    ":/qt/qml/Pulse/Client/resources/icons/app.svg";

/// Menu labels use an explicit context so the translator catalog and the
/// runtime lookup stay independent of this class's C++ namespace.
QString trayText(const char* source)
{
    return QCoreApplication::translate("Tray", source);
}

} // namespace

TrayController::TrayController(QWindow* window,
                               bool forceTrayAvailable,
                               QObject* parent)
    : QObject(parent)
    , m_window(window)
    , m_forceTrayAvailable(forceTrayAvailable)
{
    // 1. Without a window there is nothing to intercept.
    if (nullptr == m_window)
    {
        return;
    }

    // 2. Watch the main window's close requests. Qt delivers QCloseEvent
    //    through the event filter before the window's own handler.
    m_window->installEventFilter(this);

    // 3. Probe the desktop tray. A real desktop without a tray must fall back
    //    to the normal close-exits behaviour; otherwise the process would
    //    become unreachable. Tests may force availability under offscreen.
    const bool available =
        m_forceTrayAvailable || QSystemTrayIcon::isSystemTrayAvailable();
    if (!available)
    {
        qWarning() << "TrayController: system tray unavailable;"
                   << "accepting normal window close";
        return;
    }

    // 4. Build the tray icon. The application icon is the same SVG used by
    //    the dock; fall back to the resource path in unit tests.
    QIcon icon = QApplication::windowIcon();
    if (icon.isNull())
    {
        icon = QIcon(QString::fromLatin1(kFallbackIcon));
    }
    m_tray = new QSystemTrayIcon(icon, this);

    // 5. Context menu. A QMenu is not parentable to a QSystemTrayIcon (it is a
    //    QWidget), so the controller owns it and deletes it explicitly.
    m_menu = new QMenu();
    m_showAction = m_menu->addAction(QString());
    QObject::connect(m_showAction, &QAction::triggered, this,
                     &TrayController::restoreWindow);

    m_menu->addSeparator();

    m_quitAction = m_menu->addAction(QString());
    QObject::connect(m_quitAction, &QAction::triggered, this,
                     &TrayController::exitApplication);

    m_tray->setContextMenu(m_menu);

    // 6. A left click or double click on the tray icon restores the window.
    //    The context menu remains the only route to the Exit action.
    QObject::connect(
        m_tray, &QSystemTrayIcon::activated, this,
        [this](QSystemTrayIcon::ActivationReason reason)
        {
            if (QSystemTrayIcon::Trigger == reason
                || QSystemTrayIcon::DoubleClick == reason)
            {
                restoreWindow();
            }
        });

    // 7. Keep the tooltip in sync with the window title (it carries the active
    //    market mode, e.g. "pulseTrader · LIVE").
    QObject::connect(m_window, &QWindow::windowTitleChanged, this,
                     [this](const QString&) { updateTooltip(); });

    // 8. Retranslate the native menu when the operator switches language in
    //    the QML settings. The translator is created in main() before this
    //    controller; instance() returns that same object.
    QObject::connect(Translator::instance(), &Translator::languageChanged,
                     this, &TrayController::retranslate);

    retranslate();
    m_tray->show();
    m_trayActive = true;
    qInfo() << "TrayController: close-to-tray armed";
}

TrayController::~TrayController()
{
    // 1. Stop intercepting the window before either object disappears.
    if (m_window)
    {
        m_window->removeEventFilter(this);
    }

    // 2. Hide and detach the tray icon; the menu is deleted explicitly because
    //    QMenu is a QWidget and not an owned QObject child of the tray icon.
    if (m_tray)
    {
        m_tray->hide();
        m_tray->setContextMenu(nullptr);
    }
    delete m_menu;
    m_menu = nullptr;
    m_showAction = nullptr;
    m_quitAction = nullptr;
}

bool TrayController::isTrayActive() const
{
    return m_trayActive;
}

bool TrayController::isQuitRequested() const
{
    return m_quitRequested;
}

QAction* TrayController::showAction() const
{
    return m_showAction;
}

QAction* TrayController::quitAction() const
{
    return m_quitAction;
}

void TrayController::restoreWindow()
{
    if (nullptr == m_window)
    {
        return;
    }

    // 1. Clear Minimized state first: a window that the yellow minimize
    //    button sent to the taskbar must come back normally, not minimised.
    //    windowStates() keeps other flags (for example Maximized) intact.
    Qt::WindowStates states = m_window->windowStates();
    if (QWindow::Minimized == m_window->visibility()
        || states.testFlag(Qt::WindowMinimized))
    {
        states.setFlag(Qt::WindowMinimized, false);
        m_window->setWindowStates(states);
    }

    // 2. Show (no-op if visible), then raise/activate. Wayland compositors may
    //    ignore activation, but the window still becomes visible.
    m_window->show();
    m_window->raise();
    m_window->requestActivate();
}

void TrayController::exitApplication()
{
    // Idempotent: a second activation must not emit a duplicate quit signal.
    if (m_quitRequested)
    {
        return;
    }

    // 1. Approve the close for our own event filter, then remove the tray so
    //    the desktop does not keep a stale icon during shutdown.
    m_quitRequested = true;
    if (m_tray)
    {
        m_tray->hide();
    }

    // 2. Close the window for real (accepted because m_quitRequested is set).
    //    This runs any QML closing hooks before the event loop exits.
    if (m_window)
    {
        m_window->close();
    }

    // 3. Let main() call QCoreApplication::quit(). Keeping the actual quit in
    //    the owner makes the controller testable without an event loop.
    emit quitRequested();
}

void TrayController::retranslate()
{
    if (m_showAction)
    {
        m_showAction->setText(trayText("Show"));
    }
    if (m_quitAction)
    {
        m_quitAction->setText(trayText("Exit"));
    }
    updateTooltip();
}

void TrayController::updateTooltip()
{
    if (nullptr == m_tray)
    {
        return;
    }

    QString title;
    if (m_window)
    {
        title = m_window->title().trimmed();
    }
    if (title.isEmpty())
    {
        title = QStringLiteral("pulseTrader");
    }
    m_tray->setToolTip(title);
}

bool TrayController::eventFilter(QObject* watched, QEvent* event)
{
    // 1. Only close requests on the main window are candidates.
    if (watched != m_window.data() || QEvent::Close != event->type())
    {
        return QObject::eventFilter(watched, event);
    }

    // 2. When the tray is unavailable, or after the tray's Exit action, let
    //    the close proceed. main() leaves quitOnLastWindowClosed true only in
    //    the unavailable case; the Exit case emits quitRequested() itself.
    if (!m_trayActive || m_quitRequested)
    {
        return QObject::eventFilter(watched, event);
    }

    // 3. Convert the close request into hiding the window. Ignoring the event
    //    keeps the QWindow (and the engine it owns) alive; hidden windows are
    //    not treated as closed by the application.
    if (auto* closeEvent = static_cast<QCloseEvent*>(event))
    {
        closeEvent->ignore();
    }
    if (m_window)
    {
        m_window->hide();
    }
    emit hiddenToTray();
    return true;
}

} // namespace pulse::client
