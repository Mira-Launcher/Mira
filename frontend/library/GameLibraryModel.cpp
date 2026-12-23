#include "GameLibraryModel.h"

#include <QDateTime>
#include <QTimer>
#include <algorithm>
#include <iterator>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "../sources/Sources.h"
#include "GamePresentation.h"
#include "GameTileDelegate.h"
#include "LibrarySort.h"
#include "PlayChoices.h"

namespace mira_gui {

GameLibraryModel::GameLibraryModel(QObject* parent) : QAbstractListModel(parent) {
  launch_tick_ = new QTimer(this);
  launch_tick_->setInterval(400);
  connect(launch_tick_, &QTimer::timeout, this, &GameLibraryModel::TickLaunching);
}

void GameLibraryModel::Replace(const std::vector<GameSummary>& games) {
  std::unordered_map<std::string, bool> listed;
  for (const GameSummary& game : games) listed[game.id] = true;
  std::vector<std::string> gone;
  for (const GameSummary& game : games_) {
    if (!listed.contains(game.id)) gone.push_back(game.id);
  }
  Remove(gone);
  Upsert(games);
  // The first list says the library is known, even an empty one.
  if (!std::exchange(listed_, true)) NoteChanged();
}

void GameLibraryModel::Upsert(const std::vector<GameSummary>& games) {
  std::vector<const GameSummary*> added;
  std::unordered_map<std::string, std::size_t>
      added_at;  // an id repeated in one batch keeps its last copy
  bool changed = false;
  for (const GameSummary& game : games) {
    const auto found = rows_.find(game.id);
    if (found == rows_.end()) {
      const auto [slot, inserted] = added_at.try_emplace(game.id, added.size());
      if (inserted) {
        added.push_back(&game);
      } else {
        added[slot->second] = &game;
      }
      continue;
    }
    if (games_[found->second] == game) continue;
    if (games_[found->second].name != game.name) keys_[found->second] = MakeNameKeys(game.name);
    games_[found->second] = game;
    changed = true;
    emit dataChanged(index(found->second, 0), index(found->second, 0));
  }
  if (!added.empty()) {
    const int first = static_cast<int>(games_.size());
    beginInsertRows(QModelIndex(), first, first + static_cast<int>(added.size()) - 1);
    for (const GameSummary* game : added) {
      rows_[game->id] = static_cast<int>(games_.size());
      games_.push_back(*game);
      keys_.push_back(MakeNameKeys(game->name));
    }
    endInsertRows();
  }
  // A record sent again as it was (an echo, a replay) changes nothing the views show.
  if (changed || !added.empty()) NoteChanged();
}

void GameLibraryModel::Remove(const std::vector<std::string>& ids) {
  std::vector<int> rows;
  for (const std::string& id : ids) {
    if (const auto found = rows_.find(id); found != rows_.end()) rows.push_back(found->second);
  }
  if (rows.empty()) return;
  for (const std::string& id : ids) {
    launching_.erase(id);
    saves_doing_.erase(id);
  }
  if (launching_.empty()) launch_tick_->stop();
  std::ranges::sort(rows, std::greater{});
  rows.erase(std::ranges::unique(rows).begin(),
             rows.end());  // an id twice would remove its neighbour too
  // Each run of rows costs an index rebuild and a re-sort in every proxy, so rows scattered
  // across the library (a store's games removed) go in one reset instead.
  int runs = 0;
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if (i == 0 || rows[i] != rows[i - 1] - 1) ++runs;
  }
  if (rows.size() == games_.size() || runs > kMaxRemovedRuns) {
    beginResetModel();
    std::vector<bool> dropped(games_.size(), false);
    for (const int row : rows) dropped[row] = true;
    std::size_t kept = 0;
    for (std::size_t row = 0; row < games_.size(); ++row) {
      if (dropped[row]) continue;
      keys_[kept] = std::move(keys_[row]);
      games_[kept++] = std::move(games_[row]);
    }
    games_.resize(kept);
    keys_.erase(keys_.begin() + kept, keys_.end());
    RebuildIndex();
    endResetModel();
    NoteChanged();
    return;
  }
  // Highest first, one begin/end per contiguous run, with rows_ already true when the signal fires.
  for (std::size_t i = 0; i < rows.size();) {
    const int last = rows[i];
    int first = last;
    for (++i; i < rows.size() && rows[i] == first - 1; ++i) --first;
    beginRemoveRows(QModelIndex(), first, last);
    games_.erase(games_.begin() + first, games_.begin() + last + 1);
    keys_.erase(keys_.begin() + first, keys_.begin() + last + 1);
    RebuildIndex();
    endRemoveRows();
  }
  NoteChanged();
}

void GameLibraryModel::RemoveSource(const std::string& source) {
  std::vector<std::string> ids;
  for (const GameSummary& game : games_) {
    if (game.source == source) ids.push_back(game.id);
  }
  Remove(ids);
}

void GameLibraryModel::SetLaunching(const std::string& id, bool launching) {
  if (launching) {
    launching_[id] = QDateTime::currentMSecsSinceEpoch();
    launch_tick_->start();
  } else if (launching_.erase(id) == 0) {
    return;
  }
  Touch(id);
}

void GameLibraryModel::TickLaunching() {
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  std::vector<std::string> ids;
  for (const auto& [id, since] : launching_) ids.push_back(id);
  for (const std::string& id : ids) {
    if (saves_doing_.contains(id)) continue;  // the launch waits; its time starts once they're done
    if (now - launching_[id] >= kLaunchingMs) launching_.erase(id);
    Touch(id);
  }
  if (launching_.empty()) launch_tick_->stop();
}

void GameLibraryModel::ClearSavesDoing() {
  std::vector<std::string> ids;
  for (const auto& [id, doing] : saves_doing_) ids.push_back(id);
  for (const std::string& id : ids) SetSavesDoing(id, {});
}

void GameLibraryModel::SetSavesDoing(const std::string& id, const std::string& doing) {
  if (SavesDoing(id) == doing) return;
  if (doing.empty()) {
    saves_doing_.erase(id);
    if (const auto launching = launching_.find(id); launching != launching_.end())
      launching->second = QDateTime::currentMSecsSinceEpoch();
  } else {
    saves_doing_[id] = doing;
  }
  Touch(id);
}

std::string GameLibraryModel::SavesDoing(const std::string& id) const {
  const auto found = saves_doing_.find(id);
  return found != saves_doing_.end() ? found->second : std::string();
}

void GameLibraryModel::SetRunning(const std::string& id, bool running) {
  if (!running) SetLaunching(id, false);
  const auto found = rows_.find(id);
  if (found == rows_.end() || games_[found->second].running == running) return;
  games_[found->second].running = running;
  emit dataChanged(index(found->second, 0), index(found->second, 0));
  NoteChanged();
}

void GameLibraryModel::Touch(const std::string& id) {
  if (const auto found = rows_.find(id); found != rows_.end()) {
    // Art and progress only: naming a role the proxies neither sort nor filter by spares them a
    // re-sort and re-filter of the row each time a cover lands or a frame or tick passes.
    emit dataChanged(index(found->second, 0), index(found->second, 0), {Qt::DecorationRole});
  }
}

const NameKeys* GameLibraryModel::KeysOf(const GameSummary& game) const {
  if (games_.empty() || &game < games_.data() || &game >= games_.data() + games_.size())
    return nullptr;
  return &keys_[&game - games_.data()];
}

const GameSummary* GameLibraryModel::Find(const std::string& id) const {
  const auto found = rows_.find(id);
  return found != rows_.end() ? &games_[found->second] : nullptr;
}

void GameLibraryModel::SetShowingHidden(bool showing) {
  if (showing == showing_hidden_) return;
  showing_hidden_ = showing;
  emit ShowingHiddenChanged(showing);
}

void GameLibraryModel::SetSourcesOffLibrary(std::set<std::string> sources) {
  if (sources == sources_off_library_) return;
  sources_off_library_ = std::move(sources);
  emit SourcesOffLibraryChanged();
}

bool GameLibraryModel::InLibrary(const GameSummary& game) const {
  return sources_off_library_.empty() || !sources_off_library_.contains(SourceIdOf(game));
}

std::vector<const GameSummary*> GameLibraryModel::RecentlyPlayed(int count, bool hidden) const {
  std::vector<const GameSummary*> running;
  std::vector<const GameSummary*> played;
  for (const GameSummary& game : games_) {
    if (IsHidden(game) != hidden || !InLibrary(game)) continue;
    if (game.running || !game.tools.empty()) {  // anything open shows, apps and tools included
      running.push_back(&game);
    } else if (!IsApp(game) && game.last_played_at) {
      played.push_back(&game);
    }
  }
  std::ranges::sort(played, [](const GameSummary* a, const GameSummary* b) {
    return *a->last_played_at > *b->last_played_at;
  });
  played.resize(std::min(
      played.size(), static_cast<size_t>(std::max(0, count - static_cast<int>(running.size())))));
  played.insert(played.begin(), running.begin(), running.end());
  return played;
}

QModelIndex GameLibraryModel::IndexOf(const std::string& id) const {
  const auto found = rows_.find(id);
  return found != rows_.end() ? index(found->second, 0) : QModelIndex();
}

int GameLibraryModel::rowCount(const QModelIndex& parent) const {
  return parent.isValid() ? 0 : static_cast<int>(games_.size());
}

QVariant GameLibraryModel::data(const QModelIndex& index, int role) const {
  if (!index.isValid() || index.row() >= static_cast<int>(games_.size())) return {};
  const GameSummary& game = games_[index.row()];
  switch (role) {
    case GameTileDelegate::IdRole:
      return QString::fromStdString(game.id);
    case Qt::DisplayRole:
    case GameTileDelegate::NameRole:
      return QString::fromStdString(game.name);
    case GameTileDelegate::StatusRole:
      return QString::fromStdString(game.status);
    case GameTileDelegate::RunningRole:
      return game.running;
    case GameTileDelegate::StatusTextRole:
    case GameTileDelegate::ProgressRole:
    case GameTileDelegate::ProgressDetailRole: {
      const auto installing = install_progress ? install_progress(game.id) : std::nullopt;
      if (!installing) {
        // Saves work draws an install's moving rail, with a launch waiting for it said under it.
        if (const auto doing = saves_doing_.find(game.id); doing != saves_doing_.end()) {
          if (role == GameTileDelegate::ProgressRole) return -1.0;
          if (role == GameTileDelegate::StatusTextRole) return SavesDoingLabel(doing->second);
          return launching_.contains(game.id) ? QString("Starts once they're done") : QString();
        }
        if (role != GameTileDelegate::StatusTextRole) return {};
        const auto launching = launching_.find(game.id);
        if (launching == launching_.end()) {
          // Playing says more while it runs.
          if ((!game.store_update.empty() || game.update_waiting) && !game.running)
            return QString("Update ready");
          return {};
        }
        const qint64 dots = (QDateTime::currentMSecsSinceEpoch() - launching->second) / 400 % 4;
        return "Launching" + QString(".").repeated(static_cast<int>(dots));
      }
      if (role == GameTileDelegate::StatusTextRole) return installing->status;
      if (role == GameTileDelegate::ProgressDetailRole) return installing->detail;
      return installing->fraction;
    }
    case GameTileDelegate::SourceRole:
      return QString::fromStdString(game.source);
    case GameTileDelegate::AppRole:
      return IsApp(game);
    case GameTileDelegate::HostRole:
      return game.stream.only ? ServerLine(game) : QString();
    case GameTileDelegate::ToolsRole:
      return QString::fromStdString(OpenToolsLabel(game));
    default:
      return {};
  }
}

void GameLibraryModel::RebuildIndex() {
  rows_.clear();
  for (int row = 0; row < static_cast<int>(games_.size()); ++row) rows_[games_[row].id] = row;
}

void GameLibraryModel::NoteChanged() {
  if (change_pending_) return;
  change_pending_ = true;
  QTimer::singleShot(0, this, [this] {
    change_pending_ = false;
    emit Changed();
  });
}

GameFilterProxy::GameFilterProxy(GameLibraryModel* library, QObject* parent)
    : QSortFilterProxyModel(parent), library_(library) {
  setSourceModel(library);
  // Re-sorted and re-filtered as rows change, moving them rather than resetting.
  setDynamicSortFilter(true);
  QSortFilterProxyModel::sort(0, Qt::AscendingOrder);
  connect(library, &GameLibraryModel::ShowingHiddenChanged, this, [this] { ChangeFilter([] {}); });
  connect(library, &GameLibraryModel::SourcesOffLibraryChanged, this,
          [this] { ChangeFilter([] {}); });
}

bool GameFilterProxy::MatchesKey(const GameSummary& game, const QString& key, AppsIn apps) {
  // Store launchers (Battle.net, ...) live on their source pages, not here; Creative Cloud is an
  // app.
  if (game.source == "launcher" && !IsApp(game)) return false;
  if (apps == AppsIn::Search && IsApp(game)) return false;
  if (key == "all") return apps == AppsIn::All || !IsApp(game);
  if (key == "running") return game.running;
  if (key == "games") return !IsApp(game);
  if (key == "apps") return IsApp(game);
  if (key == "never") return !game.last_played_at.has_value() && !IsApp(game);
  if (key == "streamed") return !game.stream.server.empty();
  if (key == "attention") {
    return game.status == "not_set_up" || game.status == "missing";
  }
  if (key == "ready" && game.stream.only) return false;  // not installed here
  return key == QLatin1StringView(game.status.data(), static_cast<qsizetype>(game.status.size()));
}

namespace {

bool AnyTagStartsWith(const GameSummary& game, const QString& prefix) {
  return std::ranges::any_of(game.tags, [&](const std::string& tag) {
    return !IsMeaningTag(tag) &&
           QString::fromStdString(tag).startsWith(prefix, Qt::CaseInsensitive);
  });
}

}  // namespace

// Equal for the tags SameTag calls the same, so a large library isn't compared tag by tag.
static std::string TagKey(std::string tag) {
  for (char& c : tag)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return tag;
}

std::vector<std::string> TagOrder(const std::vector<GameSummary>& games) {
  struct Tally {
    std::string name;
    int count = 0;
  };
  std::vector<std::string> folders;
  std::unordered_set<std::string> folder_keys;
  for (const GameSummary& game : games) {
    for (const std::string& folder : game.folder_tags.value_or(std::vector<std::string>())) {
      if (folder_keys.insert(TagKey(folder)).second) folders.push_back(folder);
    }
  }
  std::vector<Tally> others;
  std::unordered_map<std::string, size_t> other_at;
  for (const GameSummary& game : games) {
    for (const std::string& tag : game.tags) {
      if (IsMeaningTag(tag)) continue;
      std::string k = TagKey(tag);
      if (folder_keys.contains(k)) continue;
      const auto [at, added] = other_at.try_emplace(std::move(k), others.size());
      if (added) others.push_back({tag, 0});
      ++others[at->second].count;
    }
  }
  // As GET /v1/tags ranks them, so the Tags page agrees.
  std::ranges::stable_sort(others, [](const Tally& a, const Tally& b) {
    return a.count != b.count ? a.count > b.count : a.name < b.name;
  });
  for (const Tally& tag : others) folders.push_back(tag.name);
  return folders;
}

std::vector<LibraryTag> TagsUnder(const std::vector<GameSummary>& games, const QString& key,
                                  AppsIn apps, bool hidden) {
  std::unordered_set<std::string> folder_tags;
  for (const GameSummary& game : games)
    if (game.folder_tags)
      for (const std::string& tag : *game.folder_tags) folder_tags.insert(TagKey(tag));
  std::vector<LibraryTag> tags;
  std::unordered_map<std::string, std::size_t> at;
  for (const std::string& tag : TagOrder(games)) {
    std::string tag_key = TagKey(tag);
    tags.push_back({QString::fromStdString(tag), 0, folder_tags.contains(tag_key)});
    at.emplace(std::move(tag_key), tags.size() - 1);
  }
  for (const GameSummary& game : games) {
    if (IsHidden(game) != hidden || !GameFilterProxy::MatchesKey(game, key, apps)) continue;
    std::set<std::size_t> had;  // a game with a tag twice over counts once
    for (const std::string& tag : game.tags)
      if (const auto found = at.find(TagKey(tag)); found != at.end()) had.insert(found->second);
    for (const std::size_t i : had) ++tags[i].count;
  }
  // A tag no game under the filter has is left out, unless it's a folder tag.
  std::erase_if(tags, [](const LibraryTag& t) { return t.count == 0 && !t.folder; });
  return tags;
}

bool GameFilterProxy::MatchesSearch(const GameSummary& game, const QString& search,
                                    const NameKeys* keys) {
  const QString name =
      keys != nullptr ? keys->folded : FoldedName(QString::fromStdString(game.name));
  const QStringList words = search.split(QChar(' '), Qt::SkipEmptyParts);
  return std::ranges::all_of(words, [&](const QString& word) {
    if (word.startsWith(QChar('#'))) return AnyTagStartsWith(game, word.mid(1));
    return name.contains(FoldedName(word)) || AnyTagStartsWith(game, word);
  });
}

bool GameFilterProxy::HasTags(const GameSummary& game, const QStringList& tags) {
  return std::ranges::all_of(tags, [&](const QString& wanted) {
    return std::ranges::any_of(game.tags, [&](const std::string& tag) {
      return QString::fromStdString(tag).compare(wanted, Qt::CaseInsensitive) == 0;
    });
  });
}

void GameFilterProxy::SetTags(const QStringList& tags) {
  if (tags == tags_) return;
  ChangeFilter([&] { tags_ = tags; });
}

void GameFilterProxy::ChangeFilter(const std::function<void()>& change) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
  beginFilterChange();
  change();
  endFilterChange(Direction::Rows);
#else
  change();
  invalidateFilter();
#endif
}

void GameFilterProxy::SetFilterKey(const QString& key) {
  if (key == key_) return;
  ChangeFilter([&] { key_ = key; });
}

void GameFilterProxy::SetSearch(const QString& text) {
  const QString trimmed = text.trimmed();
  if (trimmed == search_) return;
  ChangeFilter([&] { search_ = trimmed; });
}

void GameFilterProxy::SetAppsIn(AppsIn apps) {
  if (apps == apps_) return;
  ChangeFilter([&] { apps_ = apps; });
}

void GameFilterProxy::SetSource(const std::string& source) {
  ChangeFilter([&] { source_ = source; });
}

void GameFilterProxy::SetOnly(std::optional<std::set<std::string>> ids) {
  ChangeFilter([&] { only_ = std::move(ids); });
}

void GameFilterProxy::SetSort(const std::string& key, bool descending) {
  if (key == sort_key_ && descending == descending_) return;
  sort_key_ = key;
  descending_ = descending;
  invalidate();
}

const GameSummary* GameFilterProxy::GameAt(const QModelIndex& index) const {
  if (!index.isValid()) return nullptr;
  const QModelIndex source = mapToSource(index);
  return source.isValid() && source.row() < static_cast<int>(library_->Games().size())
             ? &library_->Games()[source.row()]
             : nullptr;
}

void GameFilterProxy::SetOutsideOf(const GameFilterProxy* filtered) {
  if (outside_of_ != nullptr) disconnect(outside_of_, nullptr, this, nullptr);
  ChangeFilter([&] { outside_of_ = filtered; });
  if (filtered == nullptr) return;
  // Whatever changes what the other lists changes what this one does.
  OnRowsChanged(filtered, this, [this] { ChangeFilter([] {}); });
}

bool GameFilterProxy::filterAcceptsRow(int source_row, const QModelIndex&) const {
  // The list this one is the outside of hears of a reset first, and asks before this one's own
  // rows are up to date.
  if (source_row >= static_cast<int>(library_->Games().size())) return false;
  const GameSummary& game = library_->Games()[source_row];
  if (outside_of_ == nullptr) return Accepts(game);
  return !search_.isEmpty() && Accepts(game) && !outside_of_->Accepts(game);
}

bool GameFilterProxy::Accepts(const GameSummary& game) const {
  if (!library_->Shown(game)) return false;
  if (only_ && !only_->contains(game.id)) return false;
  if (!search_.isEmpty() && !MatchesSearch(game, search_, library_->KeysOf(game))) return false;
  if (!HasTags(game, tags_)) return false;
  if (!source_.empty()) return InSource(game, source_);
  if (!library_->InLibrary(game)) return false;
  // Apps kept out of the library still turn up in a search.
  if (apps_ == AppsIn::Search && IsApp(game) && !search_.isEmpty())
    return key_ == "all" || MatchesKey(game, key_, AppsIn::All);
  return MatchesKey(game, key_, apps_);
}

bool GameFilterProxy::lessThan(const QModelIndex& left, const QModelIndex& right) const {
  const auto& games = library_->Games();
  return GameLess(games[left.row()], games[right.row()], sort_key_, descending_,
                  library_->KeysAt(left.row()), library_->KeysAt(right.row()));
}

void OnRowsChanged(const QAbstractItemModel* model, QObject* context,
                   std::function<void()> changed) {
  for (const auto signal : {&QAbstractItemModel::rowsInserted, &QAbstractItemModel::rowsRemoved})
    QObject::connect(model, signal, context, changed);
  QObject::connect(model, &QAbstractItemModel::modelReset, context, changed);
  QObject::connect(model, &QAbstractItemModel::layoutChanged, context, changed);
}

}  // namespace mira_gui
