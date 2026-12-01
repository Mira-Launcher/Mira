#pragma once

#include <QObject>

#include "../client/Types.h"

namespace mira_gui {

// Every removed game (GET /v1/removed-games?all=true), shared by Local's page and the sidebar's
// count. Fetched once at start and again when games come, go or are forgotten.
class RemovedGames : public QObject {
  Q_OBJECT

 public:
  explicit RemovedGames(QObject* parent = nullptr);

  // Fetches again; one already running is followed by another, since it may predate the change.
  void Refresh();
  // The last answer; not ok until the first arrives.
  const RemovedGamesResult& Result() const { return result_; }
  bool Listed() const { return listed_; }

 signals:
  void Changed();

 private:
  RemovedGamesResult result_;
  bool listed_ = false;
  bool loading_ = false;
  bool again_ = false;   // asked again while loading
  bool queued_ = false;  // a burst of events (a scan adding many games) asks once
};

}  // namespace mira_gui
