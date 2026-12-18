#include "DownloadTracker.h"

#include <QLocale>
#include <QStringList>
#include <QTimer>
#include <algorithm>
#include <json.hpp>

#include "../client/Events.h"
#include "../client/Jobs.h"
#include "../client/JsonMapping.h"
#include "../client/Transport.h"
#include "../client/api/Games.h"
#include "../client/api/Stores.h"
#include "../components/Format.h"
#include "ErrorCodes.h"

namespace mira_gui {
namespace {

bool ToState(const std::string& state, DownloadTracker::State* out) {
  if (state == "started") {
    *out = DownloadTracker::State::Running;
  } else if (state == "finished") {
    *out = DownloadTracker::State::Finished;
  } else if (state == "failed") {
    *out = DownloadTracker::State::Failed;
  } else if (state == "paused") {
    *out = DownloadTracker::State::Paused;
  } else {
    return false;
  }
  return true;
}

// The helper a setup downloads.
QString ToolName(const QString& source) {
  if (source == "umu") return "umu-launcher";
  return source;
}

}  // namespace

DownloadTracker::DownloadTracker(QObject* parent) : QObject(parent) {}

QString DownloadTracker::KeyFor(Kind kind, const QString& source, const QString& ref) {
  switch (kind) {
    case Kind::Game:
      return "game:" + ref;
    case Kind::Title:
      return source + ":" + ref;
    case Kind::Launcher:
      return "launcher:" + source;
    case Kind::Tool:
      return "tool:" + source;
    case Kind::Runner:
      return "runner:" + source + "/" + ref;
    case Kind::Job:
      return "job:" + ref;
    case Kind::Link:
      return "link:" + ref;
    case Kind::Archive:
      return "archive:" + ref;
    case Kind::Notice:
      return "notice:" + ref;
  }
  return QString();
}

QString DownloadTracker::LogChannelFor(const Entry& entry) {
  switch (entry.kind) {
    case Kind::Game:
      return "game:" + entry.ref;
    case Kind::Title:
      return entry.source == "steam" ? QString("daemon")
                                     : "install:" + entry.source + ":" + entry.ref;
    case Kind::Launcher:
    case Kind::Tool:
      return "setup:" + entry.source;
    case Kind::Runner:
      return "runner:" + entry.source + ":" + entry.ref;
    case Kind::Job:
    case Kind::Link:
    case Kind::Archive:
    case Kind::Notice:
      return "daemon";
  }
  return "daemon";
}

bool DownloadTracker::CanPause(const Entry& entry) {
  return entry.kind == Kind::Title &&
         (entry.source == "epic" || entry.source == "gog" || entry.source == "amazon");
}

QString DownloadTracker::CancelLoses(const Entry& entry) const {
  const auto it = cancel_loses_.find(JobFor(entry));
  return it != cancel_loses_.end() ? it->second : QString();
}

QString DownloadTracker::JobFor(const Entry& entry) const {
  if (entry.state != State::Running) return {};
  QString target;  // the target mirad started the job with
  switch (entry.kind) {
    case Kind::Title:
      target = entry.source + "-" + entry.ref;
      break;
    case Kind::Game:
      target = entry.ref;
      break;
    case Kind::Launcher:
    case Kind::Tool:
      target = entry.source;
      break;
    case Kind::Runner:
      target = entry.source + ":" + entry.ref;
      break;
    case Kind::Job:
    case Kind::Link:
    case Kind::Archive:
    case Kind::Notice:
      return {};
  }
  const auto found = job_by_target_.find(target);
  return found == job_by_target_.end() ? QString() : found->second;
}

QString DownloadTracker::SizeProgressText(const Entry& entry) {
  if (entry.total_bytes <= 0) return {};
  // An installer's total is a guess from Steam's requirements.
  if (entry.kind == Kind::Game)
    return SizeText(entry.bytes) + " of about " + SizeText(entry.total_bytes);
  if (entry.downloaded_bytes < 0) return SizeText(entry.total_bytes);
  return SizeText(entry.downloaded_bytes) + " of " + SizeText(entry.total_bytes);
}

QString DownloadTracker::ProgressText(const Entry& entry, bool short_form) {
  if (entry.progress < 0) return {};
  QStringList parts{QString("%1%").arg(qRound(entry.progress * 100))};
  if (const QString size = SizeProgressText(entry); !short_form && !size.isEmpty()) parts << size;
  if (!short_form && entry.bytes_per_second > 0) {
    parts << SizeText(static_cast<qint64>(entry.bytes_per_second)) + "/s";
  }
  if (entry.eta_seconds > 0) {
    const qint64 minutes = (entry.eta_seconds + 59) / 60;
    parts << (minutes >= 60 ? QString("%1 h %2 min left").arg(minutes / 60).arg(minutes % 60)
                            : QString("%1 min left").arg(minutes));
  }
  return parts.join(" · ");
}

DownloadTracker::TileProgress DownloadTracker::TileProgressFor(const Entry& entry) {
  TileProgress tile;
  tile.fraction = entry.progress;
  const QString doing = entry.kind == Kind::Link
                            ? (entry.message.isEmpty() ? QString("Downloading…") : entry.message)
                        : entry.source == "humble" ? "Downloading…"
                        : entry.update             ? "Updating…"
                                                   : "Installing…";
  tile.status = entry.progress >= 0 ? ProgressText(entry, /*short_form=*/true) : doing;
  QStringList detail;
  if (const QString size = SizeProgressText(entry); !size.isEmpty()) detail << size;
  if (entry.bytes_per_second > 0)
    detail << SizeText(static_cast<qint64>(entry.bytes_per_second)) + "/s";
  if (!detail.isEmpty()) {
    tile.detail = detail.join(" · ");
  } else if (entry.bytes > 0) {
    tile.detail = SizeText(entry.bytes) + " written";
  }
  return tile;
}

bool DownloadTracker::HandleJobEvent(const std::string& type, const std::string& data) {
  if (!type.starts_with("job.")) return false;
  const nlohmann::json event = nlohmann::json::parse(data, nullptr, false);
  if (!event.is_object()) return true;
  // Jobs whose work already has its own row: installs and updates (library.,
  // launcher. and game.install.*), runner downloads (runners.download.*) and
  // runner tool setups (umu./winetricks./rclone./whisper.setup.*). A store's own setup is only a
  // job.
  const std::string kind = mapping::Str(event, "kind");
  const std::string target = mapping::Str(event, "target");
  const QString id = QString::fromStdString(mapping::Str(event, "id"));
  // Achievements refresh quietly behind the game card, which shows the result.
  if (kind == "achievements") return true;
  if (kind == "install" || kind == "update" || kind == "runner" ||
      (kind == "setup" &&
       (target == "umu" || target == "winetricks" || target == "rclone" || target == "whisper"))) {
    // Kept so that row can cancel it; progress names it too, for a start missed in a reconnect.
    const QString on = QString::fromStdString(target);
    const auto known = job_by_target_.find(on);
    if (type == "job.started" ||
        (type == "job.progress" && (known == job_by_target_.end() || known->second != id))) {
      job_by_target_[on] = id;
      emit Changed(QString());  // its row can offer Cancel now
    }
    if (type == "job.progress" && event.contains("cancel_loses")) {
      cancel_loses_[id] = QString::fromStdString(mapping::Str(event, "cancel_loses"));
    } else if (type == "job.finished" || type == "job.failed") {
      std::erase_if(job_by_target_, [&id](const auto& entry) { return entry.second == id; });
      cancel_loses_.erase(id);
    }
    return true;
  }
  const QString key = KeyFor(Kind::Job, QString(), id);
  // Progress for a job whose start this stream never saw has no name to show.
  if (type != "job.started" && Find(key) == nullptr) return true;
  Entry& entry = Upsert(Kind::Job, QString::fromStdString(mapping::Str(event, "kind")), id,
                        /*raise=*/type != "job.progress");
  if (type == "job.started") {
    entry.state = State::Running;
    NoteTitle("job", id, QString::fromStdString(mapping::Str(event, "label")));
  } else if (type == "job.progress") {
    const int total = mapping::Int(event, "total");
    entry.progress = total > 0 ? static_cast<double>(mapping::Int(event, "done")) / total : -1;
    entry.message = QString::fromStdString(mapping::Str(event, "message"));
    if (entry.state == State::Running) {
      emit Progressed(entry.key);
      return true;
    }
  } else if (type == "job.finished") {
    // A job without steps (a scan, an import) is routine: its caller reports
    // the outcome, and a "Done" row per startup scan would only pile up.
    if (entry.progress < 0) {
      std::erase_if(entries_, [&key](const Entry& e) { return e.key == key; });
      emit Changed(key);
      return true;
    }
    entry.state = State::Finished;
  } else if (type == "job.failed") {
    entry.state = State::Failed;
    const nlohmann::json error =
        event.contains("error") ? event["error"] : nlohmann::json::object();
    entry.error = mapping::ToApiError(error);
  }
  emit Changed(entry.key);
  return true;
}

DownloadTracker::Entry DownloadTracker::FromLink(const DownloadInfo& download) {
  Entry entry;
  entry.kind = Kind::Link;
  entry.ref = QString::fromStdString(download.id);
  entry.key = KeyFor(Kind::Link, QString(), entry.ref);
  entry.link_password = QString::fromStdString(download.password);
  entry.link_state = QString::fromStdString(download.state);
  entry.link_game = QString::fromStdString(download.game_id);
  entry.error = download.error;
  // Only while it's still to come.
  if (download.state == "queued" || download.state == "downloading" || download.state == "paused" ||
      download.state == "retrying")
    entry.note = download.note;
  entry.changed = QDateTime::currentDateTime();
  const std::string& state = download.state;
  if (state == "paused" || state == "password") {
    entry.state = State::Paused;
  } else if (state == "failed") {
    entry.state = State::Failed;
  } else if (state == "done") {
    entry.state = State::Finished;
  }
  if (state == "queued") entry.message = "Queued";
  if (state == "resolving") entry.message = "Checking links…";
  if (state == "service") {
    entry.message = QString("%1 is getting it…").arg(QString::fromStdString(download.service));
    entry.progress = download.service_progress;
  }
  if (state == "extracting") entry.message = "Extracting…";
  if (state == "password") entry.message = "Waiting for a password";
  if (state == "retrying") {
    entry.message = QString("Connection lost · trying again at %1")
                        .arg(QDateTime::fromSecsSinceEpoch(download.retry_at)
                                 .toString(QLocale().timeFormat(QLocale::ShortFormat)));
  }
  if ((state == "downloading" || state == "paused" || state == "retrying") && download.total > 0) {
    entry.progress = static_cast<double>(download.done) / static_cast<double>(download.total);
    entry.downloaded_bytes = download.done;
    entry.total_bytes = download.total;
    if (download.speed > 0) {
      entry.bytes_per_second = static_cast<double>(download.speed);
      entry.eta_seconds = (download.total - download.done) / download.speed;
    }
  }
  return entry;
}

void DownloadTracker::SetArchives(const std::vector<FoundArchive>& archives) {
  if (std::erase_if(entries_, [](const Entry& entry) { return entry.kind == Kind::Archive; }) > 0)
    emit Changed(QString());
  for (const FoundArchive& archive : archives) SetArchive(archive);
}

void DownloadTracker::SetArchive(const FoundArchive& archive) {
  const QString ref = QString::fromStdString(archive.path);
  NoteTitle("archive", ref, QString::fromStdString(archive.name));
  Entry& entry = Upsert(Kind::Archive, QString(), ref);
  const bool taken = !archive.taken_by.empty();
  entry.state = taken ? State::Running : State::Paused;
  entry.message = taken ? QString(
                              "Another app is extracting it (%1). Mira sets up its folder when "
                              "it's done.")
                              .arg(QString::fromStdString(archive.taken_by))
                        : QString("Not extracted yet");
  emit Changed(entry.key);
}

void DownloadTracker::RemoveArchive(const QString& path) {
  const QString key = KeyFor(Kind::Archive, QString(), path);
  if (std::erase_if(entries_, [&](const Entry& entry) { return entry.key == key; }) > 0)
    emit Changed(key);
}

void DownloadTracker::SetLink(const DownloadInfo& download) {
  Entry entry = FromLink(download);
  const QString key = entry.key;
  NoteTitle("link", entry.ref, QString::fromStdString(download.name));
  // In place: rows ticking every second would otherwise keep trading places.
  const auto found = std::ranges::find(entries_, key, &Entry::key);
  if (found == entries_.end()) {
    entries_.insert(entries_.begin(), std::move(entry));
  } else {
    *found = std::move(entry);
  }
  emit Changed(key);
}

const DownloadTracker::Entry* DownloadTracker::LinkForGame(const QString& game_id) const {
  const auto found = std::ranges::find_if(entries_, [&game_id](const Entry& entry) {
    return entry.kind == Kind::Link && !game_id.isEmpty() && entry.link_game == game_id &&
           entry.state != State::Finished;
  });
  return found == entries_.end() ? nullptr : &*found;
}

void DownloadTracker::RemoveLink(const QString& id) {
  const QString key = KeyFor(Kind::Link, QString(), id);
  if (std::erase_if(entries_, [&key](const Entry& e) { return e.key == key; }) > 0)
    emit Changed(key);
}

void DownloadTracker::AddNotice(const QString& text, const QString& detail, bool error,
                                const ApiError& cause) {
  // The key is the text alone, so a warning repeated as an error is still one row.
  Entry& entry = Upsert(Kind::Notice, QString(), text);
  entry.source = error ? "error" : "warning";
  entry.state = State::Failed;
  entry.message = detail;
  entry.error = cause;
  emit Changed(entry.key);
}

void DownloadTracker::LoadPaused() {
  const auto request = paused_request_.Next();  // only the newest reply counts
  cancelled_since_load_.clear();
  api::ListPausedInstallsAsync(this, [this, request](PausedInstallsResult result) {
    if (!result.ok || !request.Current()) return;
    for (const PausedInstall& install : result.installs) {
      const QString source = QString::fromStdString(install.source);
      const QString ref = QString::fromStdString(install.ref);
      // Cancelled while the reply was on its way.
      if (cancelled_since_load_.contains(KeyFor(Kind::Title, source, ref))) continue;
      Entry& entry = Upsert(Kind::Title, source, ref);
      // Running, or finished while the reply was on its way: the newer state stays.
      if (entry.state != State::Running && entry.state != State::Finished) {
        entry.state = State::Paused;
        entry.update = install.update;
      }
      if (NameFor(entry) == ref) ResolveNames(source);
    }
    emit Changed(QString());
  });
}

void DownloadTracker::RecheckJobs() {
  // Jobs started before this stream (or while it was down) have no row yet.
  async::Run(
      this, [] { return transport::Get("/v1/jobs"); },
      std::function<void(transport::Reply)>([this](transport::Reply reply) {
        if (!reply.ok || !reply.body.is_object() || !reply.body["jobs"].is_array()) return;
        for (const nlohmann::json& job : reply.body["jobs"]) {
          if (!job.is_object() ||
              Find(KeyFor(Kind::Job, QString(), QString::fromStdString(mapping::Str(job, "id")))))
            continue;
          HandleJobEvent("job.started", job.dump());
          HandleJobEvent("job.progress", job.dump());
        }
      }));
  // A store, launcher, tool or runner install has nothing to ask about: its row goes, and comes
  // back with its next progress event or as paused (LoadPaused) if it's still under way.
  const auto stale = std::erase_if(entries_, [](const Entry& entry) {
    return entry.state == State::Running &&
           (entry.kind == Kind::Title || entry.kind == Kind::Launcher || entry.kind == Kind::Tool ||
            entry.kind == Kind::Runner);
  });
  if (stale > 0) emit Changed(QString());
  for (const Entry& entry : entries_) {
    if (entry.kind != Kind::Job || entry.state != State::Running) continue;
    const QString key = entry.key;
    jobs::Check(this, entry.ref.toStdString(), [this, key](jobs::Outcome outcome) {
      const auto found = std::find_if(entries_.begin(), entries_.end(),
                                      [&key](const Entry& e) { return e.key == key; });
      if (found == entries_.end() || found->state != State::Running) return;
      // A job without steps goes when it's done, as on job.finished.
      if (outcome.ok && found->progress < 0) {
        entries_.erase(found);
        emit Changed(key);
        return;
      }
      found->state = outcome.ok ? State::Finished : State::Failed;
      found->error = outcome.error;
      emit Changed(key);
    });
  }
}

bool DownloadTracker::HandleEvent(const std::string& type, const std::string& data) {
  if (HandleJobEvent(type, data)) return true;
  State state;
  if (InstallEvent install; events::ParseInstallEvent(type, data, &install)) {
    if (!ToState(install.state, &state)) return true;
    Entry& entry = Upsert(Kind::Game, QString(), QString::fromStdString(install.id));
    entry.state = state;
    entry.error = install.error;
    if (state == State::Running) {
      entry.bytes = 0;
      entry.progress = -1;
      entry.total_bytes = -1;
    }
    if (DropIfCancelled(entry)) return true;
    emit Changed(entry.key);
    return true;
  }
  if (RunnerDownloadEvent runner; events::ParseRunnerDownload(type, data, &runner)) {
    const bool progress = runner.state == "progress";
    if (progress) {
      state = State::Running;
    } else if (!ToState(runner.state, &state)) {
      return true;
    }
    // Kron4ek's variants share a tag, so key by the release's name.
    const std::string& ref = runner.name.empty() ? runner.tag : runner.name;
    const QString key =
        KeyFor(Kind::Runner, QString::fromStdString(runner.kind), QString::fromStdString(ref));
    const Entry* before = Find(key);
    const bool ticked = progress && before != nullptr && before->state == State::Running;
    Entry& entry = Upsert(Kind::Runner, QString::fromStdString(runner.kind),
                          QString::fromStdString(ref), /*raise=*/!ticked);
    if (!runner.label.empty())
      NoteTitle("runner:" + entry.source, entry.ref, QString::fromStdString(runner.label));
    entry.state = state;
    entry.error = runner.error;
    entry.progress = progress ? runner.progress : -1;
    if (DropIfCancelled(entry)) return true;
    if (ticked) {
      emit Progressed(entry.key);
      return true;
    }
    emit Changed(entry.key);
    return true;
  }
  StoreEvent store;
  if (!events::ParseStoreEvent(type, data, &store)) return false;
  if (store.state == "progress") {
    // A launcher's install reports how far along it is too (Office's own figure); it has no title.
    const bool launcher = store.kind == "setup" && type.starts_with("launcher.");
    const Kind kind = launcher ? Kind::Launcher : Kind::Title;
    const Entry* before =
        Find(KeyFor(kind, QString::fromStdString(store.source), QString::fromStdString(store.ref)));
    const bool ticked = before != nullptr && before->state == State::Running;
    Entry& entry = Upsert(kind, QString::fromStdString(store.source),
                          QString::fromStdString(store.ref), /*raise=*/!ticked);
    entry.state = State::Running;
    entry.progress = store.progress;
    entry.eta_seconds = store.eta_seconds;
    entry.bytes_per_second = store.bytes_per_second;
    entry.downloaded_bytes = store.downloaded_bytes;
    entry.total_bytes = store.total_bytes;
    if (ticked)
      emit Progressed(entry.key);
    else
      emit Changed(entry.key);
    return true;
  }
  if (store.state == "handed") {
    // Left to Steam: no longer followed, so its finish is a hand-over, not an install.
    Entry& entry = Upsert(Kind::Title, QString::fromStdString(store.source),
                          QString::fromStdString(store.ref));
    entry.progress = -1;
    emit Changed(entry.key);
    return true;
  }
  if (!ToState(store.state, &state)) return true;
  const QString source = QString::fromStdString(store.source);
  const QString ref = QString::fromStdString(store.ref);
  Kind kind = Kind::Title;
  if (store.kind == "setup") {
    kind = type.starts_with("launcher.") ? Kind::Launcher : Kind::Tool;
  }
  Entry& entry = Upsert(kind, source, ref);
  entry.state = state;
  entry.update = store.update;
  entry.error = store.error;
  if (state == State::Running) {
    entry.progress = -1;
    entry.eta_seconds = -1;
    entry.bytes_per_second = -1;
    entry.downloaded_bytes = -1;
    entry.total_bytes = -1;
  }
  if (DropIfCancelled(entry)) return true;
  const QString key = entry.key;
  if (kind == Kind::Title && NameFor(entry) == ref) ResolveNames(source);
  emit Changed(key);
  return true;
}

bool DownloadTracker::DropIfCancelled(const Entry& entry) {
  if (entry.state != State::Failed || entry.error.code != mira::codes::kCancelled) return false;
  cancelled_since_load_.insert(entry.key);
  const QString key = entry.key;
  std::erase_if(entries_, [&key](const Entry& e) { return e.key == key; });
  emit Changed(key);
  return true;
}

DownloadTracker::Entry& DownloadTracker::Upsert(Kind kind, const QString& source,
                                                const QString& ref, bool raise) {
  const QString key = KeyFor(kind, source, ref);
  auto found = std::find_if(entries_.begin(), entries_.end(),
                            [&key](const Entry& e) { return e.key == key; });
  if (found == entries_.end()) {
    Entry entry;
    entry.key = key;
    entry.kind = kind;
    entry.source = source;
    entry.ref = ref;
    entries_.insert(entries_.begin(), std::move(entry));
    found = entries_.begin();
  } else if (found != entries_.begin() && raise) {
    // Newest activity first; a progress tick isn't news, so running ones don't trade places.
    std::rotate(entries_.begin(), found, found + 1);
    found = entries_.begin();
  }
  found->changed = QDateTime::currentDateTime();

  // Only game installers can say how far along they are.
  if (kind == Kind::Game) {
    if (poll_ == nullptr) {
      poll_ = new QTimer(this);
      poll_->setInterval(2000);
      connect(poll_, &QTimer::timeout, this, &DownloadTracker::Poll);
    }
    poll_->start();
  }
  return *found;
}

const DownloadTracker::Entry* DownloadTracker::Find(const QString& key) const {
  for (const Entry& entry : entries_) {
    if (entry.key == key) return &entry;
  }
  return nullptr;
}

const DownloadTracker::Entry* DownloadTracker::LiveInstall(const QString& source, QString ref,
                                                           const QString& game_id) const {
  // A store game updates as its store title.
  if (ref.isEmpty() && !source.isEmpty() && game_id.startsWith(source + "-"))
    ref = game_id.mid(source.size() + 1);
  const Entry* entry = ref.isEmpty() ? nullptr : Find(KeyFor(Kind::Title, source, ref));
  if (entry == nullptr && !game_id.isEmpty()) entry = Find(KeyFor(Kind::Game, {}, game_id));
  if (entry == nullptr) return nullptr;
  return entry->state == State::Running || entry->state == State::Paused ? entry : nullptr;
}

int DownloadTracker::RunningCount() const {
  return static_cast<int>(std::count_if(entries_.begin(), entries_.end(),
                                        [](const Entry& e) { return e.state == State::Running; }));
}

// A link's row leaves when LinkDownloads removes it, so the two never disagree.
static bool Clearable(const DownloadTracker::Entry& e) {
  return e.kind != DownloadTracker::Kind::Link && e.state != DownloadTracker::State::Running &&
         e.state != DownloadTracker::State::Paused;
}

bool DownloadTracker::AnyClearable() const {
  return std::ranges::any_of(entries_, Clearable);
}

void DownloadTracker::ClearFinished() {
  std::erase_if(entries_, Clearable);
  emit Changed(QString());
}

QString DownloadTracker::NameFor(const Entry& entry) const {
  const auto game = [this](const QString& id) {
    return game_name ? game_name(id.toStdString()) : QString();
  };
  const auto source = [this](const QString& id) { return source_name ? source_name(id) : id; };
  switch (entry.kind) {
    case Kind::Game: {
      const QString name = game(entry.ref);
      return name.isEmpty() ? entry.ref : name;
    }
    case Kind::Title: {
      if (const QString title = titles_.value(entry.source + ":" + entry.ref); !title.isEmpty())
        return title;
      const QString name = game(entry.source + "-" + entry.ref);
      return name.isEmpty() ? entry.ref : name;
    }
    case Kind::Launcher:
      return source(entry.source);
    case Kind::Tool:
      return ToolName(entry.source);
    case Kind::Runner: {
      const QString label = titles_.value("runner:" + entry.source + ":" + entry.ref);
      return label.isEmpty() ? entry.ref : label;
    }
    case Kind::Job: {
      const QString label = titles_.value("job:" + entry.ref);
      return label.isEmpty() ? entry.ref : label;
    }
    case Kind::Link: {
      const QString label = titles_.value("link:" + entry.ref);
      return label.isEmpty() ? entry.ref : label;
    }
    case Kind::Archive: {
      const QString label = titles_.value("archive:" + entry.ref);
      return label.isEmpty() ? entry.ref : label;
    }
    case Kind::Notice:
      return entry.ref;
  }
  return entry.ref;
}

void DownloadTracker::NoteTitle(const QString& source, const QString& ref, const QString& title) {
  titles_.insert(source + ":" + ref, title);
}

QString DownloadTracker::GameIdFor(const Entry& entry) {
  if (entry.kind == Kind::Game) return entry.ref;
  // Steam's dialog takes the install over, and the game is scanned in later; one Mira followed
  // to the end is there.
  if (entry.kind == Kind::Title && (entry.source != "steam" || entry.progress >= 0))
    return entry.source + "-" + entry.ref;
  return QString();
}

void DownloadTracker::Poll() {
  bool any = false;
  for (const Entry& entry : entries_) {
    if (entry.kind != Kind::Game || entry.state != State::Running) continue;
    any = true;
    const QString key = entry.key;
    if (progress_pending_.contains(key)) continue;
    progress_pending_.insert(key);
    api::GetInstallProgressAsync(
        this, entry.ref.toStdString(), [this, key](InstallProgressResult progress) {
          progress_pending_.remove(key);
          auto found = std::find_if(entries_.begin(), entries_.end(),
                                    [&key](const Entry& e) { return e.key == key; });
          if (!progress.ok || found == entries_.end() || found->state != State::Running) return;
          found->bytes = progress.done;
          // Kept under 1 while it runs, since the guess can be low.
          found->progress =
              progress.total > 0 && progress.state == "running"
                  ? std::min(0.99, static_cast<double>(progress.done) / progress.total)
                  : -1;
          found->total_bytes = progress.total > 0 ? progress.total : -1;
          // In case the event was missed.
          if (progress.state == "finished") found->state = State::Finished;
          if (progress.state == "failed") found->state = State::Failed;
          if (found->state == State::Running)
            emit Progressed(key);
          else
            emit Changed(key);
        });
  }
  if (!any) poll_->stop();
}

void DownloadTracker::ResolveNames(const QString& source) {
  if (asked_sources_.contains(source)) return;
  asked_sources_.insert(source);
  api::GetStoreLibraryAsync(
      this, source.toStdString(), false, [this, source](StoreLibraryResult result) {
        if (!result.ok)
          return void(asked_sources_.remove(source));  // asked again on the next change
        for (const StoreTitle& title : result.titles) {
          NoteTitle(source, QString::fromStdString(title.ref), QString::fromStdString(title.title));
        }
        emit Changed(QString());
      });
}

}  // namespace mira_gui
