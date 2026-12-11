#pragma once

#include <QDateTime>
#include <QObject>
#include <QString>
#include <utility>
#include <vector>

#include "../client/Types.h"

namespace mira_gui {

// One game you own but haven't installed, as a search shows it: one entry
// even when several stores sell it, with each store's copy.
struct OwnedMatch {
  QString title;
  std::vector<std::pair<QString, QString>> copies;      // (source, ref), in store order
  std::vector<std::pair<QString, QString>> store_urls;  // (source, page), for copies that have one
  std::string protondb_tier;                            // from the first copy that has one
  std::string review_summary;                           // Steam's review label, likewise
  int review_percent = -1;
  std::string host;  // the first copy's StoreTitle::host
};

// The not-installed titles whose name contains `query` (as the library search
// matches), one entry per game across stores, by name. Empty for an empty query.
std::vector<OwnedMatch> MatchOwned(const std::vector<StoreTitle>& titles, const QString& query);
// The same, in the stores' own order, and every title for an empty query.
std::vector<OwnedMatch> GroupOwned(const std::vector<StoreTitle>& titles, const QString& query);

// Marks each title installed exactly when `games` has the id "source-ref" (as mirad does), taking
// a newly installed title's hidden flag from its game. Titles with no such game are left alone
// otherwise; ids of games with no title are ignored. True if any title changed.
bool ApplyInstalled(std::vector<StoreTitle>& titles, const std::vector<GameSummary>& games);

// Every store's owned titles, fetched in the background so a search and the
// Not installed tab never wait on a store. Small (one entry per title),
// replaced on each refresh, and fetched again when mirad finds a store's list changed.
class OwnedTitles : public QObject {
  Q_OBJECT

 public:
  explicit OwnedTitles(QObject* parent = nullptr);

  // Fetches again; one already running is left to finish. `fresh` waits for every store's own
  // answer rather than the lists mirad stored, for a refresh the user asked for.
  void Refresh(bool fresh = false);
  // Refresh(), unless the last one is recent.
  void RefreshIfStale();
  // ApplyInstalled to the list, emitting Changed if a title moved, instead of fetching it again.
  void SyncInstalled(const std::vector<GameSummary>& games);
  const std::vector<StoreTitle>& Titles() const { return titles_; }
  // A list arrived at least once.
  bool Listed() const { return fetched_.isValid(); }
  // The last fetch failed.
  bool Failed() const { return failed_; }

 signals:
  void Changed();

 private:
  std::vector<StoreTitle> titles_;
  QDateTime fetched_;
  bool loading_ = false;
  bool failed_ = false;
  bool again_ = false;  // asked again while loading
  bool again_fresh_ = false;
};

}  // namespace mira_gui
