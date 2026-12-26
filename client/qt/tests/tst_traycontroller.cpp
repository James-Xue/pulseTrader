#include <QAction>
#include <QApplication>
#include <QSettings>
#include <QSignalSpy>
#include <QSystemTrayIcon>
#include <QTemporaryDir>
#include <QWindow>
#include <QtTest>

#include "i18n/Translator.hpp"
#include "system/TrayController.hpp"

using pulse::client::TrayController;
using pulse::client::Translator;

/// Close-to-tray policy for the main window.
///
/// The test runs with the offscreen QPA plugin so it never registers an icon
/// in the operator's real desktop panel. Tray availability is forced through
/// the documented test seam, which exercises the exact same event filter,
/// menu actions and quit signal as the production path.
class TstTrayController : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void closeHidesWindowWhenTrayIsActive();
    void showActionRestoresWindow();
    void quitActionClosesForRealAndEmitsOnce();
    void retranslateUpdatesMenuLabels();
    void missingTrayKeepsNormalClose();

private:
    QTemporaryDir m_settingsDir;
};

void TstTrayController::initTestCase()
{
    // 1. Keep QSettings away from the operator's real appearance settings:
    //    Translator::instance() reads and writes the saved interface language.
    QVERIFY(m_settingsDir.isValid());
    QCoreApplication::setOrganizationName(QStringLiteral("pulseTrader-tests"));
    QCoreApplication::setApplicationName(QStringLiteral("pulseTrader-tests"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                       m_settingsDir.path());
    QSettings settings;
    settings.beginGroup(QStringLiteral("appearance"));
    settings.setValue(QStringLiteral("language"), QStringLiteral("en"));
    settings.sync();
}

void TstTrayController::closeHidesWindowWhenTrayIsActive()
{
    QWindow window;
    window.setTitle(QStringLiteral("pulseTrader · TEST"));
    window.resize(320, 200);
    window.show();
    QCoreApplication::processEvents();
    QVERIFY(window.isVisible());

    TrayController controller(&window, /*forceTrayAvailable=*/true);
    QVERIFY(controller.isTrayActive());
    QVERIFY(!controller.isQuitRequested());
    QVERIFY(nullptr != controller.showAction());
    QVERIFY(nullptr != controller.quitAction());

    QSignalSpy hiddenSpy(&controller, &TrayController::hiddenToTray);
    QSignalSpy quitSpy(&controller, &TrayController::quitRequested);

    // Closing the main window must hide it, not exit the process.
    window.close();
    QCoreApplication::processEvents();

    QVERIFY(!window.isVisible());
    QCOMPARE(hiddenSpy.count(), 1);
    QCOMPARE(quitSpy.count(), 0);
    QVERIFY(!controller.isQuitRequested());
}

void TstTrayController::showActionRestoresWindow()
{
    QWindow window;
    window.setTitle(QStringLiteral("pulseTrader · TEST"));
    window.resize(320, 200);
    window.show();
    QCoreApplication::processEvents();
    QVERIFY(window.isVisible());

    TrayController controller(&window, /*forceTrayAvailable=*/true);
    window.close();
    QCoreApplication::processEvents();
    QVERIFY(!window.isVisible());

    controller.showAction()->trigger();
    QCoreApplication::processEvents();

    QVERIFY(window.isVisible());
    QCOMPARE(window.visibility(), QWindow::Windowed);
}

void TstTrayController::quitActionClosesForRealAndEmitsOnce()
{
    QWindow window;
    window.resize(320, 200);
    window.show();
    QCoreApplication::processEvents();
    QVERIFY(window.isVisible());

    TrayController controller(&window, /*forceTrayAvailable=*/true);
    QSignalSpy quitSpy(&controller, &TrayController::quitRequested);

    // First hide like a normal close, then exit from the tray menu.
    window.close();
    QCoreApplication::processEvents();
    QVERIFY(!window.isVisible());

    controller.quitAction()->trigger();
    QCoreApplication::processEvents();

    QVERIFY(controller.isQuitRequested());
    QCOMPARE(quitSpy.count(), 1);
    QVERIFY(!window.isVisible());

    // Activating Exit again must not emit a duplicate quit request.
    controller.quitAction()->trigger();
    QCOMPARE(quitSpy.count(), 1);
}

void TstTrayController::retranslateUpdatesMenuLabels()
{
    QWindow window;
    window.resize(320, 200);
    window.show();
    QCoreApplication::processEvents();

    TrayController controller(&window, /*forceTrayAvailable=*/true);
    QCOMPARE(controller.showAction()->text(), QStringLiteral("Show"));
    QCOMPARE(controller.quitAction()->text(), QStringLiteral("Exit"));

    Translator* translator = Translator::instance();
    translator->setLanguage(QStringLiteral("zh"));
    QCOMPARE(controller.showAction()->text(), QStringLiteral("显示窗口"));
    QCOMPARE(controller.quitAction()->text(), QStringLiteral("退出"));

    translator->setLanguage(QStringLiteral("en"));
    QCOMPARE(controller.showAction()->text(), QStringLiteral("Show"));
    QCOMPARE(controller.quitAction()->text(), QStringLiteral("Exit"));
}

void TstTrayController::missingTrayKeepsNormalClose()
{
    // The offscreen QPA plugin has no system tray. The controller must stay
    // inactive and the window's close request must pass through untouched so
    // the normal quit-on-last-window-closed path can run.
    QVERIFY(!QSystemTrayIcon::isSystemTrayAvailable());

    QWindow window;
    window.resize(320, 200);
    window.show();
    QCoreApplication::processEvents();
    QVERIFY(window.isVisible());

    TrayController controller(&window, /*forceTrayAvailable=*/false);
    QVERIFY(!controller.isTrayActive());
    QVERIFY(nullptr == controller.showAction());
    QVERIFY(nullptr == controller.quitAction());

    window.close();
    QCoreApplication::processEvents();

    QVERIFY(!window.isVisible());
}

/// Custom main: force offscreen before QApplication is constructed so the
/// test never talks to the live desktop tray, and disable the automatic
/// last-window-closed quit because the tests manage windows explicitly.
int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    QApplication app(argc, argv);
    QApplication::setQuitOnLastWindowClosed(false);
    TstTrayController test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_traycontroller.moc"
