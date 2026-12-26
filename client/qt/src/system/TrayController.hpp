#pragma once

#include <QObject>
#include <QPointer>

class QAction;
class QEvent;
class QMenu;
class QSystemTrayIcon;
class QWindow;

namespace pulse::client
{

/// Close-to-tray policy for the main pulseTrader window.
///
/// The client runs a trading engine, so hiding the window must not stop it.
/// When the desktop exposes a system tray, a close request on the main window
/// (the frameless red traffic-light button, Alt+F4, or the window manager's
/// close action) is intercepted and the window is hidden instead. The process
/// and its engine keep running, exposed through a tray icon whose context menu
/// offers Show and Exit. Only the Exit action performs a real shutdown: it
/// marks the close as approved, closes the window for real and emits
/// quitRequested(), which main() connects to QCoreApplication::quit().
///
/// Fallback: when no system tray is available, the controller installs no
/// tray icon and leaves close events untouched. main() keeps Qt's default
/// quit-on-last-window-closed behaviour in that case, so the application still
/// exits normally instead of becoming a hidden orphan process.
///
/// Thread affinity: the GUI thread only.
///
/// Lifetime: construct after the QML root window exists and keep the
/// controller alive until the event loop returns. The controller owns its tray
/// icon and menu; its destructor removes the event filter and the tray icon.
class TrayController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool trayActive READ isTrayActive CONSTANT)

public:
    /// Install close-to-tray handling for \a window.
    ///
    /// Parameters:
    ///   1. window              — the main application window to intercept;
    ///                            null disables the controller safely.
    ///   2. forceTrayAvailable  — test seam only. Production callers leave it
    ///                            false so the real desktop tray is probed.
    ///   3. parent              — optional QObject parent.
    explicit TrayController(QWindow* window,
                            bool forceTrayAvailable = false,
                            QObject* parent = nullptr);
    ~TrayController() override;

    /// True when the tray icon is armed and close requests hide the window.
    [[nodiscard]] bool isTrayActive() const;
    /// True once the user chose Exit from the tray menu.
    [[nodiscard]] bool isQuitRequested() const;
    /// Menu actions; non-null only when the tray is active.
    [[nodiscard]] QAction* showAction() const;
    [[nodiscard]] QAction* quitAction() const;

public slots:
    /// Restore, un-minimise, raise and activate the main window.
    void restoreWindow();
    /// Perform the real exit requested by the tray Exit action.
    void exitApplication();
    /// Refresh the translated menu labels and tooltip after a language switch.
    void retranslate();

signals:
    /// Emitted after exitApplication() has closed the window. main() connects
    /// this to QCoreApplication::quit() so the normal shutdown hooks run.
    void quitRequested();

    /// Emitted whenever a close request is converted into hiding the window.
    void hiddenToTray();

protected:
    /// Intercepts QEvent::Close on the main window and hides it to the tray.
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    /// Re-read the window title for the tray tooltip and menu labels.
    void updateTooltip();

    QPointer<QWindow> m_window;
    QSystemTrayIcon* m_tray = nullptr;
    QMenu* m_menu = nullptr;
    QAction* m_showAction = nullptr;
    QAction* m_quitAction = nullptr;
    bool m_forceTrayAvailable = false;
    bool m_trayActive = false;
    bool m_quitRequested = false;
};

} // namespace pulse::client
