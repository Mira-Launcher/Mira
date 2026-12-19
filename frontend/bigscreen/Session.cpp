#include "Session.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDir>
#include <QFile>
#include <QPointer>
#include <QStandardPaths>

#include "../app/Display.h"

namespace mira_gui::bigscreen {

bool ApplyStartOnLogin(bool on) {
  const QString dir =
      QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/autostart";
  const QString path = dir + "/mira.desktop";
  if (!on) return !QFile::exists(path) || QFile::remove(path);
  QDir().mkpath(dir);
  // Inside Exec's quotes ", `, $ and \ take a backslash, which the key's string escaping doubles.
  QString exec;
  for (const QChar c : display::Program()) {
    if (c == '"' || c == '`' || c == '$') exec += "\\\\";
    if (c == '\\') exec += "\\\\\\";
    if (c == '%') exec += '%';
    exec += c;
  }
  const QByteArray entry = "[Desktop Entry]\nType=Application\nName=Mira\nIcon=mira\nExec=\"" +
                           exec.toUtf8() + "\" --login\nX-GNOME-Autostart-enabled=true\n";
  QFile file(path);
  if (file.open(QIODevice::ReadOnly) && file.readAll() == entry) return true;
  file.close();
  return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(entry) == entry.size();
}

SleepWatcher::SleepWatcher(QObject* parent) : QObject(parent) {
  QDBusConnection::systemBus().connect("org.freedesktop.login1", "/org/freedesktop/login1",
                                       "org.freedesktop.login1.Manager", "PrepareForSleep", this,
                                       SLOT(OnPrepareForSleep(bool)));
}

void SleepWatcher::OnPrepareForSleep(bool sleeping) {
  if (!sleeping) emit Woke();
}

void Power(QObject* context, const char* action, std::function<void(bool)> done) {
  // Set by test sandboxes, which share the real system bus.
  if (qEnvironmentVariableIsSet("MIRA_NO_POWER")) return done(false);
  QDBusInterface logind("org.freedesktop.login1", "/org/freedesktop/login1",
                        "org.freedesktop.login1.Manager", QDBusConnection::systemBus());
  // interactive: polkit may ask for a password when another user is logged in.
  auto* watcher = new QDBusPendingCallWatcher(logind.asyncCall(action, true), context);
  QObject::connect(watcher, &QDBusPendingCallWatcher::finished, context,
                   [watcher, done = std::move(done)] {
                     watcher->deleteLater();
                     done(!watcher->isError());
                   });
}

namespace {

QDBusMessage ScreenSaverCall(const char* method) {
  return QDBusMessage::createMethodCall("org.freedesktop.ScreenSaver",
                                        "/org/freedesktop/ScreenSaver",
                                        "org.freedesktop.ScreenSaver", method);
}

}  // namespace

void InhibitScreenBlanking(QObject* context, std::function<void(unsigned)> done) {
  QDBusMessage inhibit = ScreenSaverCall("Inhibit");
  inhibit << QString("Mira") << QString("Big screen is open");
  auto* watcher =
      new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(inhibit), qApp);
  QObject::connect(watcher, &QDBusPendingCallWatcher::finished, qApp,
                   [watcher, guard = QPointer<QObject>(context), done = std::move(done)] {
                     watcher->deleteLater();
                     const QDBusPendingReply<unsigned> reply = *watcher;
                     const unsigned cookie = reply.isError() ? 0 : reply.value();
                     if (guard)
                       done(cookie);
                     else
                       ReleaseScreenBlanking(cookie);
                   });
}

void ReleaseScreenBlanking(unsigned cookie) {
  if (cookie == 0) return;
  QDBusMessage release = ScreenSaverCall("UnInhibit");
  release << cookie;
  QDBusConnection::sessionBus().asyncCall(release);
}

}  // namespace mira_gui::bigscreen
