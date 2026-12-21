#pragma once

#include <QObject>
#include <functional>

namespace mira_gui::bigscreen {

// Writes ~/.config/autostart/mira.desktop when `on`, removes it otherwise.
// False when the autostart entry couldn't be written or removed.
bool ApplyStartOnLogin(bool on);

// "Suspend", "Reboot" or "PowerOff" through logind, without blocking while polkit asks for a
// password. `done(false)` when logind refused.
void Power(QObject* context, const char* action, std::function<void(bool)> done);

// Keeps the screen from blanking (org.freedesktop.ScreenSaver) until released, without waiting on
// the service: `done` gets the cookie while `context` lives (0 when unavailable), and one that
// lands after `context` is gone is released at once.
void InhibitScreenBlanking(QObject* context, std::function<void(unsigned)> done);
void ReleaseScreenBlanking(unsigned cookie);

// Tells when the computer wakes from suspend (logind's PrepareForSleep).
class SleepWatcher : public QObject {
  Q_OBJECT

 public:
  explicit SleepWatcher(QObject* parent);

 signals:
  void Woke();

 private slots:
  void OnPrepareForSleep(bool sleeping);
};

}  // namespace mira_gui::bigscreen
