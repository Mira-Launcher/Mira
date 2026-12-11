#include "OwnedTitles.h"

#include <QHash>
#include <algorithm>
#include <map>
#include <set>

#include "../client/EventHub.h"
#include "../client/Events.h"
#include "../client/api/Stores.h"

namespace mira_gui {
namespace {

constexpr qint64 kStaleSeconds = 10 * 60;

// One game's name across stores: "The Outer Worlds: Spacer’s Choice Edition"
// on GOG and "...Spacer's Choice Edition" on Epic are the same game.
QString SameGameKey(const QString& title) {
  QString key;
  for (const QChar c : title.toLower()) {
    if (c.isLetterOrNumber()) key += c;
  }
  return key;
}

}  // namespace

std::vector<OwnedMatch> MatchOwned(const std::vector<StoreTitle>& titles, const QString& query) {
  if (query.trimmed().isEmpty()) return {};
  std::vector<OwnedMatch> matches = GroupOwned(titles, query);
  std::ranges::sort(matches, [](const OwnedMatch& a, const OwnedMatch& b) {
    return QString::localeAwareCompare(a.title, b.title) < 0;
  });
  return matches;
}

std::vector<OwnedMatch> GroupOwned(const std::vector<StoreTitle>& titles, const QString& query) {
  const QString needle = query.trimmed();
  std::vector<OwnedMatch> matches;
  std::map<QString, std::size_t> by_key;
  std::set<QString> installed;  // a game installed from any store is already in the library
  for (const StoreTitle& title : titles) {
    const QString name = QString::fromStdString(title.title);
    if (!title.owned || !name.contains(needle, Qt::CaseInsensitive)) continue;
    // Asked of the same ~10k titles on every refresh and search, so each key is worked out once.
    static QHash<QString, QString> keys;
    if (keys.size() > 100000) keys.clear();
    auto cached = keys.find(name);
    if (cached == keys.end()) cached = keys.insert(name, SameGameKey(name));
    const QString& key = *cached;
    if (title.installed) {
      installed.insert(key);
      continue;
    }
    auto [found, added] = by_key.try_emplace(key, matches.size());
    if (added) matches.emplace_back().title = name;
    OwnedMatch& match = matches[found->second];
    match.copies.emplace_back(QString::fromStdString(title.source),
                              QString::fromStdString(title.ref));
    if (match.copies.size() == 1) match.host = title.host;
    if (!title.store_url.empty())
      match.store_urls.emplace_back(QString::fromStdString(title.source),
                                    QString::fromStdString(title.store_url));
    // The same game's ratings, from whichever copy has them.
    if (match.protondb_tier.empty()) match.protondb_tier = title.protondb_tier;
    if (match.review_summary.empty()) match.review_summary = title.review_summary;
    if (match.review_percent < 0) match.review_percent = title.review_percent;
  }
  std::erase_if(matches, [&](const OwnedMatch& match) {
    return installed.contains(SameGameKey(match.title));
  });
  return matches;
}

OwnedTitles::OwnedTitles(QObject* parent) : QObject(parent) {
  // A store's list changed behind the stored one mirad answered with.
  connect(EventHub::Instance(), &EventHub::Received, this,
          [this](const std::string& type, const std::string& data, bool live) {
            if (CatalogCheckEvent check; live && fetched_.isValid() &&
                                         events::ParseCatalogCheck(type, data, &check) &&
                                         check.changed) {
              Refresh();
            }
            if (std::string source;
                live && fetched_.isValid() && events::ParseHiddenChanged(type, data, &source)) {
              Refresh();
            }
            if (events::HiddenStateEvent state;
                live && fetched_.isValid() && events::ParseHiddenState(type, data, &state)) {
              Refresh();
            }
          });
}

void OwnedTitles::Refresh(bool fresh) {
  if (loading_) {
    again_ = true;  // what's in flight may predate the change
    again_fresh_ = again_fresh_ || fresh;
    return;
  }
  loading_ = true;
  api::GetStoreLibraryAsync(this, std::string(), fresh, [this](StoreLibraryResult result) {
    loading_ = false;
    // Older than a change (hidden games locked): the next reply is shown instead.
    if (std::exchange(again_, false)) return Refresh(std::exchange(again_fresh_, false));
    failed_ = !result.ok;
    if (failed_) {
      // The last list stays; a store that's down isn't worth a notice, but a first list that never
      // came is.
      if (!Listed()) emit Changed();
      return;
    }
    titles_ = std::move(result.titles);
    fetched_ = QDateTime::currentDateTimeUtc();
    emit Changed();
  });
}

bool ApplyInstalled(std::vector<StoreTitle>& titles, const std::vector<GameSummary>& games) {
  std::map<std::string, const GameSummary*> by_id;
  for (const GameSummary& game : games) by_id.emplace(game.id, &game);
  bool changed = false;
  for (StoreTitle& title : titles) {
    const auto found = by_id.find(title.source + "-" + title.ref);
    const bool installed = found != by_id.end();
    if (installed == title.installed) continue;
    title.installed = installed;
    if (installed) title.hidden = IsHidden(*found->second);
    changed = true;
  }
  return changed;
}

void OwnedTitles::SyncInstalled(const std::vector<GameSummary>& games) {
  if (!Listed()) return;
  if (loading_) again_ = true;  // what's in flight may predate the change
  if (ApplyInstalled(titles_, games)) emit Changed();
}

void OwnedTitles::RefreshIfStale() {
  if (!fetched_.isValid() || fetched_.secsTo(QDateTime::currentDateTimeUtc()) > kStaleSeconds)
    Refresh();
}

}  // namespace mira_gui
