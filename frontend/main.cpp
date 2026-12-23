#include <malloc.h>

#include <QApplication>
#include <QDir>
#include <QGuiApplication>
#include <QIcon>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QStandardPaths>
#include <QStringList>
#include <algorithm>
#include <string_view>
#include <vector>

#include "app/Appearance.h"
#include "app/DaemonSupervisor.h"
#include "app/Display.h"
#include "app/KeyBindings.h"
#include "app/Notify.h"
#include "app/SystemNotifier.h"
#include "app/Tray.h"
#include "bigscreen/Session.h"
#include "client/api/Config.h"
#include "components/FocusRing.h"
#include "components/OverlayScrollBar.h"
#include "components/Scrolling.h"
#include "components/SpatialNav.h"
#include "components/ToolTip.h"
#include "setup/SetupWindow.h"
#include "theme/DesktopPortal.h"
#include "theme/Theme.h"
#include "window/LibraryWindow.h"

int main(int argc, char** argv) {
  // Covers decode on worker threads. With glibc's per-thread arenas, the freed images stayed
  // resident in the tray (about 45 MB) even after malloc_trim; one arena gives them back.
  mallopt(M_ARENA_MAX, 1);
  mira_gui::display::Prepare(std::find(argv, argv + argc, std::string_view("--big-screen")) !=
                             argv + argc);
  // QApplication takes out the arguments it handles.
  std::vector<char*> arguments(argv, argv + argc + 1);
  // File pickers through xdg-desktop-portal: the desktop's own dialog, which the AppImage can't
  // bundle (it has no Plasma theme plugin). The portal theme keeps the desktop's theme for the
  // rest and falls back to it without a portal. Unset again so games and mirad don't inherit it.
  const bool portal_theme = qEnvironmentVariableIsEmpty("QT_QPA_PLATFORMTHEME");
  if (portal_theme) qputenv("QT_QPA_PLATFORMTHEME", "xdgdesktopportal");
  QApplication app(argc, argv);
  if (portal_theme) qunsetenv("QT_QPA_PLATFORMTHEME");
  mira_gui::display::FixX11Scale(arguments.data());
  mira_gui::display::ForgetEnv();
  QApplication::setApplicationName("Mira");
  QApplication::setOrganizationName("mira");
  mira_gui::theme::SetSeeThroughPopups(mira_gui::display::Composited());
  mira_gui::theme::KeepTextSize();
  mira_gui::theme::WriteUserCopies();
  mira_gui::SetUpSmoothWheel();
  mira_gui::SetUpOverlayScrollBars();

  // Mira closes to tray rather than quitting, so a second launch (another
  // double-click on the AppImage, another "Mira" from the app menu) must
  // not open a second window against the same daemon; it should just no-op.
  // QLockFile detects and clears a lock left by a crashed instance on its
  // own (it checks whether the PID that holds it is still alive).
  const QString runtime_dir =
      QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/mira";
  QDir().mkpath(runtime_dir);
  QLockFile single_instance_lock(runtime_dir + "/mira-gui.lock");
  // Big screen mode, for a TV and a controller (bigscreen/BigScreenWindow.h).
  const bool big_screen = app.arguments().contains("--big-screen");
  const bool desktop = app.arguments().contains("--desktop");
  // Started by `mira` with no Mira open: only mirad is wanted, so stay in the tray.
  const bool hidden = app.arguments().contains("--hidden");
  // Started at login: the tray too, unless big screen opens at start.
  const bool login = app.arguments().contains("--login");
  if (!single_instance_lock.tryLock(0)) {
    if (hidden || login) return 0;
    // Ask the instance already holding the lock to raise its own window
    // instead of just quietly doing nothing -- see the QLocalServer set up
    // below, alongside window creation.
    QLocalSocket socket;
    socket.connectToServer("mira-gui-activate");
    if (socket.waitForConnected(200)) {
      socket.write(big_screen ? "big-screen" : "activate");
      socket.waitForBytesWritten(200);
    }
    return 0;
  }
  // Matches packaging/mira.desktop, which is how the compositor and the
  // notification service work out which application this is. Only when
  // that file is actually installed: claiming an unresolvable app id
  // makes xdg-desktop-portal log a warning on every start.
  if (mira_gui::notify::system_notifier::DesktopEntryInstalled()) {
    QGuiApplication::setDesktopFileName("mira");
  }

  QIcon icon;
  for (int size : {16, 32, 48, 64, 128, 256}) {
    icon.addFile(QString(":/icons/%1x%1/apps/mira.png").arg(size), QSize(size, size));
  }
  QApplication::setWindowIcon(icon);

  // Before any window exists, so nothing is ever painted unthemed. "auto"
  // follows the desktop's light/dark preference until frontend.toml is read
  // below, once mirad answers.
  mira_gui::theme::portal::Watch();
  mira_gui::theme::Apply("auto");
  mira_gui::tooltip::Install();
  mira_gui::FocusRing::Install();
  mira_gui::spatial_nav::Install();

  // docs/backend.md's "frontend-managed" daemon path: start mirad
  // ourselves if nothing is already listening, so the AppImage works as one
  // self-contained app.
  auto* supervisor = new mira_gui::DaemonSupervisor(&app);
  mira_gui::display::SetInstanceLock(&single_instance_lock);
  mira_gui::display::SetDaemon([supervisor] { return supervisor->Pid(); },
                               [supervisor] { supervisor->HandOff(); });
  QObject::connect(
      supervisor, &mira_gui::DaemonSupervisor::Ready, &app, [big_screen, desktop, hidden, login] {
        // Read once and applied before the window exists, so it opens at its saved
        // size and look instead of changing once shown.
        const mira_gui::FrontendPrefsResult saved = mira_gui::api::GetFrontendPrefsBlocking();
        mira_gui::FrontendPrefs prefs = saved.ok ? saved.prefs : mira_gui::FrontendPrefs{};
        const bool tray =
            hidden || (login && !prefs.big_screen_at_start.value_or(false) &&
                       !prefs.login_opens_window.value_or(mira_gui::kLoginOpensWindow));
        // A frontend.toml that already has a window size is an existing install, not a new one.
        const bool first_launch = !tray && saved.ok && !prefs.onboarded.value_or(false) &&
                                  !prefs.window_width.has_value();
        if (first_launch) {
          mira_gui::FrontendPrefs onboarded;
          onboarded.onboarded = true;
          mira_gui::api::SaveFrontendPrefsBlocking(onboarded);
        }
        mira_gui::ApplyAppearance(prefs);
        mira_gui::bigscreen::ApplyStartOnLogin(
            prefs.start_on_login.value_or(mira_gui::kStartOnLogin));
        auto* window = new LibraryWindow(prefs);
        window->SeedAppliedPrefs(saved.fingerprint);
        window->setAttribute(Qt::WA_DeleteOnClose);
        // A no-op on a desktop with no tray (Tray.cpp): window->close() then
        // means exactly what it always did.
        mira_gui::tray::Attach(window);
        if (first_launch) {
          // Set up Mira opens instead of the main window, which shows once it closes.
          QObject::connect(window->OpenSetup(prefs), &mira_gui::SetupWindow::Finished, window,
                           [window](bool big_screen) {
                             if (mira_gui::tray::Quitting()) return;  // closed by Quit
                             if (big_screen) return window->OpenBigScreen();
                             window->show();
                           });
        } else if (tray) {
          // With no tray to come back from, the dock or taskbar.
          if (!mira_gui::tray::Available()) window->showMinimized();
        } else if (big_screen || (!desktop && prefs.big_screen_at_start.value_or(false))) {
          window->OpenBigScreen();
        } else {
          window->show();
        }

        // Raises this window when a second launch pings "activate". removeServer
        // clears a stale socket left by a crashed instance.
        QLocalServer::removeServer("mira-gui-activate");
        auto* activation_server = new QLocalServer(window);
        activation_server->listen("mira-gui-activate");
        mira_gui::display::SetActivationServer(activation_server);
        QObject::connect(
            activation_server, &QLocalServer::newConnection, window, [activation_server, window] {
              QLocalSocket* client = activation_server->nextPendingConnection();
              QObject::connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
              QObject::connect(client, &QLocalSocket::readyRead, window, [client, window] {
                if (client->readAll() == "big-screen") {
                  window->OpenBigScreen();
                } else {
                  if (window->isMinimized()) window->showNormal();
                  window->show();
                  window->raise();
                  window->activateWindow();
                }
                client->disconnectFromServer();
              });
            });
      });
  QObject::connect(supervisor, &mira_gui::DaemonSupervisor::Failed, &app, [](QString error) {
    mira_gui::notify::FailedWithHint(
        nullptr, "Could not start mirad", error,
        "Mira looks for \"mirad\" next to its own binary, then on PATH. Build it "
        "(cmake --build build --target mirad) or reinstall Mira.",
        mira_gui::notify::Lasts::UntilDismissed);
    QApplication::quit();
  });
  QObject::connect(supervisor, &mira_gui::DaemonSupervisor::Outdated, &app, [](int api) {
    mira_gui::notify::FailedWithHint(
        nullptr, "The running mirad doesn't match this version of Mira",
        QString("It speaks API %1; this app needs API %2")
            .arg(api)
            .arg(mira_gui::kExpectedApiVersion),
        "Quit Mira from the tray, or stop the mirad process, and start Mira again.",
        mira_gui::notify::Lasts::UntilDismissed);
    QApplication::quit();
  });
  supervisor->EnsureRunning();

  return QApplication::exec();
}
