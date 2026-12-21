#include "SystemNotifier.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QFileInfo>
#include <QObject>
#include <QStandardPaths>
#include <QStringList>
#include <QVariantMap>
#include <unordered_map>
#include <utility>

namespace mira_gui::notify::system_notifier {
namespace {

constexpr char kService[] = "org.freedesktop.Notifications";
constexpr char kPath[] = "/org/freedesktop/Notifications";

// Matches packaging/mira.desktop's basename, which lets the shell show Mira's own
// name and icon, and list it in per-application notification settings.
constexpr char kDesktopEntry[] = "mira";

// The GUI thread waits for an answer: a service that's only activatable (none running, as on a
// bare session) would otherwise take D-Bus's 25 s to fail.
constexpr int kTimeoutMs = 3000;

// Maps a sent notification's id to its action callback. The service reports
// a click as an ActionInvoked signal carrying only that id.
class ActionRouter : public QObject {
  Q_OBJECT

 public:
  // Parented to the app, not a function-local static: it has to go before
  // the D-Bus connection does at shutdown.
  static ActionRouter& Instance() {
    static auto* router = new ActionRouter(QCoreApplication::instance());
    return *router;
  }

  void Track(uint id, std::function<void()> on_action, std::function<void()> on_closed) {
    pending_[id] = {std::move(on_action), std::move(on_closed)};
  }

 public slots:
  void OnActionInvoked(uint id, const QString& /*key*/) {
    const auto it = pending_.find(id);
    if (it == pending_.end()) return;
    std::function<void()> on_action = std::move(it->second.first);
    pending_.erase(it);
    if (on_action) on_action();
  }

  // Dismissed or expired without its action.
  void OnClosed(uint id, uint /*reason*/) {
    const auto it = pending_.find(id);
    if (it == pending_.end()) return;
    std::function<void()> on_closed = std::move(it->second.second);
    pending_.erase(it);
    if (on_closed) on_closed();
  }

 private:
  explicit ActionRouter(QObject* parent) : QObject(parent) {
    QDBusConnection bus = QDBusConnection::sessionBus();
    bus.connect(kService, kPath, kService, "ActionInvoked", this,
                SLOT(OnActionInvoked(uint, QString)));
    bus.connect(kService, kPath, kService, "NotificationClosed", this, SLOT(OnClosed(uint, uint)));
  }

  std::unordered_map<uint, std::pair<std::function<void()>, std::function<void()>>> pending_;
};

}  // namespace

bool DesktopEntryInstalled() {
  static const bool installed = [] {
    const QString file = QString(kDesktopEntry) + ".desktop";
    QStringList roots = {QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)};
    roots += QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation);
    for (const QString& root : roots) {
      if (QFileInfo::exists(root + "/applications/" + file)) return true;
    }
    return false;
  }();
  return installed;
}

bool Available() {
  static const bool available = [] {
    const QDBusConnectionInterface* bus = QDBusConnection::sessionBus().interface();
    if (bus == nullptr) return false;
    return bus->isServiceRegistered(kService).value() ||
           bus->activatableServiceNames().value().contains(kService);
  }();
  return available;
}

void Send(Urgency urgency, const QString& summary, const QString& body, const QString& action_label,
          std::function<void()> on_action, std::function<void()> on_closed,
          std::function<void()> undelivered) {
  if (!Available()) {
    if (undelivered) undelivered();
    return;
  }

  const bool persistent = urgency == Urgency::Persistent;
  QVariantMap hints;
  // Spec urgency: 1 normal, 2 critical. KDE keeps a critical one on screen
  // until dismissed; a normal one goes to history after its timeout.
  hints["urgency"] = QVariant::fromValue(static_cast<uchar>(persistent ? 2 : 1));
  if (DesktopEntryInstalled()) hints["desktop-entry"] = QString(kDesktopEntry);

  // "default" is a click on the notification body; the second pair is the
  // visible button. Both run the same callback.
  QStringList actions;
  const bool has_action = !action_label.isEmpty() && on_action;
  if (has_action) actions = {"default", action_label, "open", action_label};

  // expire_timeout: 0 never expires, -1 is the desktop's own default.
  QDBusMessage notify = QDBusMessage::createMethodCall(kService, kPath, kService, "Notify");
  notify << QString("Mira") << 0U << QString(kDesktopEntry) << summary << body << actions << hints
         << (persistent ? 0 : -1);
  // Answered later: a busy notification service mustn't hold up the window.
  auto* watcher = new QDBusPendingCallWatcher(
      QDBusConnection::sessionBus().asyncCall(notify, kTimeoutMs), qApp);
  QObject::connect(watcher, &QDBusPendingCallWatcher::finished, qApp,
                   [has_action, on_action = std::move(on_action), on_closed = std::move(on_closed),
                    undelivered = std::move(undelivered)](QDBusPendingCallWatcher* call) {
                     call->deleteLater();
                     const QDBusPendingReply<uint> reply = *call;
                     if (reply.isError()) {
                       if (undelivered) undelivered();
                       return;
                     }
                     if (has_action)
                       ActionRouter::Instance().Track(reply.value(), on_action, on_closed);
                   });
}

}  // namespace mira_gui::notify::system_notifier

#include "SystemNotifier.moc"
