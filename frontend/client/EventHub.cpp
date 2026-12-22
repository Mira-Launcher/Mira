#include "EventHub.h"

#include <QCoreApplication>
#include <QDebug>
#include <exception>

namespace mira_gui {

EventHub* EventHub::Instance() {
  static auto* hub = new EventHub(QCoreApplication::instance());
  return hub;
}

EventHub::EventHub(QObject* parent) : QObject(parent) {}

void EventHub::Start() {
  if (started_) return;
  started_ = true;
  stream_.Start(
      this,
      [this](std::string type, std::string data) {
        if (type == "stream.live") live_ = true;
        // Listeners run inside these emits. One that can't read an event (a mirad of another
        // version) loses that event, not the app.
        try {
          emit Received(type, data, live_);
          if (live_ && (type == "runners.removed" || type == "runners.download.finished"))
            emit RunnersChanged();
        } catch (const std::exception& e) {
          qWarning("Dropped a %s event that failed: %s", type.c_str(), e.what());
        }
      },
      [this](bool connected) { emit ConnectionChanged(connected); },
      [this] { emit Unreachable(); });
}

}  // namespace mira_gui
