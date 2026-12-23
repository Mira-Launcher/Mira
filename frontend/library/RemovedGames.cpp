#include "RemovedGames.h"

#include <QTimer>
#include <algorithm>
#include <utility>

#include "../client/EventHub.h"
#include "../client/Events.h"
#include "../client/api/Games.h"

namespace mira_gui {

RemovedGames::RemovedGames(QObject* parent) : QObject(parent) {
  connect(EventHub::Instance(), &EventHub::Received, this,
          [this](const std::string& type, const std::string& data, bool live) {
            if (!live || queued_) return;
            if (type != "game.added" && type != "game.removed" && type != "games.removed" &&
                type != "removed_games.forgotten" && type != "hidden.changed" &&
                type != "stream.gap")
              return;
            // A game added that isn't a removed one coming back (most of a scan) leaves the list
            // as it is.
            if (type == "game.added" && listed_) {
              const std::string id = events::ParseGameId(data);
              if (std::ranges::none_of(result_.games,
                                       [&id](const RemovedGame& game) { return game.id == id; }))
                return;
            }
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
  api::GetRemovedGamesAsync(this, /*all=*/true, /*sizes=*/false, [this](RemovedGamesResult result) {
    loading_ = false;
    // Asked again meanwhile: only the newer answer is handed on.
    if (std::exchange(again_, false)) return Refresh();
    if (!result.ok && listed_) return;  // the last list stays
    result_ = std::move(result);
    listed_ = listed_ || result_.ok;
    emit Changed();
  });
}

}  // namespace mira_gui
