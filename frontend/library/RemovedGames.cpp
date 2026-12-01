#include "RemovedGames.h"

#include <QTimer>
#include <utility>

#include "../client/EventHub.h"
#include "../client/api/Games.h"

namespace mira_gui {

RemovedGames::RemovedGames(QObject* parent) : QObject(parent) {
  connect(EventHub::Instance(), &EventHub::Received, this,
          [this](const std::string& type, const std::string&, bool live) {
            if (!live || queued_) return;
            if (type != "game.added" && type != "game.removed" && type != "games.removed" &&
                type != "removed_games.forgotten" && type != "hidden.changed")
              return;
            queued_ = true;
            QTimer::singleShot(300, this, [this] {
              queued_ = false;
              Refresh();
            });
          });
  Refresh();
}

void RemovedGames::Refresh() {
  if (loading_) {
    again_ = true;
    return;
  }
  loading_ = true;
  api::GetRemovedGamesAsync(this, /*all=*/true, [this](RemovedGamesResult result) {
    loading_ = false;
    if (std::exchange(again_, false)) Refresh();
    result_ = std::move(result);
    listed_ = listed_ || result_.ok;
    emit Changed();
  });
}

}  // namespace mira_gui
