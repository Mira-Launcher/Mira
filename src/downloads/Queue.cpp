#include "downloads/Queue.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <random>
#include <regex>
#include <stop_token>

#include "api/ErrorCodes.h"
#include "api/Http.h"
#include "core/GameClaims.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "downloads/Service.h"
#include "library/ArchiveExtractor.h"
#include "library/AutoInstall.h"
#include "library/Drives.h"
#include "library/Drops.h"
#include "library/Import.h"
#include "library/Relocate.h"
#include "library/SafeFs.h"
#include "model/Types.h"
#include "runner/Exec.h"

namespace mira::downloads {
namespace {

namespace fs = std::filesystem;

// The extension an archive with no name to go by ("get?id=1") has, from its first bytes.
const char* SniffedArchive(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  char head[6] = {};
  in.read(head, sizeof head);
  const std::string_view bytes(head, static_cast<size_t>(in.gcount()));
  if (bytes.starts_with("PK\x03\x04")) return ".zip";
  if (bytes.starts_with("Rar!\x1A\x07")) return ".rar";
  if (bytes.starts_with("7z\xBC\xAF\x27\x1C")) return ".7z";
  return nullptr;
}

using nlohmann::json;

constexpr const char* kQueueKey = "downloads.queue";
constexpr const char* kPasswordsKey = "downloads.passwords";
constexpr const char* kPlaced = ".placed";  // in a work folder whose game is in place
constexpr std::string_view kFinishedSuffix = ".finished";  // a work folder being removed

std::string NewId() {
  std::random_device random;
  return std::format("{:08x}{:08x}", random(), random());
}

// What a download is opened and extracted from: an archive's first volume, or a PC game's disc.
bool OpensLikeArchive(const fs::path& path) {
  return (library::LooksLikeArchive(path) && !library::IsLaterVolume(path)) ||
         library::IsPcDiscImage(path);
}

bool IsLive(const std::string& state) {
  return state == "resolving" || state == "service" || state == "downloading" ||
         state == "extracting";
}

constexpr int kServicePollTicks = 5;

// The network went away mid-download (a suspend, a dropped Wi-Fi): it's retried, not failed.
constexpr const char* kNetworkDown = "network_down";

bool IsNetworkFailure(const Error& error) {
  return error.code == kNetworkDown || error.code == "link_unreachable" ||
         error.code == "aria2_unreachable" || error.code == "service_unreachable";
}

// What a service may do better: not found, already exists, HTTP error, authorization failed.
bool IsPermanentError(int aria2_code) {
  return aria2_code == 3 || aria2_code == 13 || aria2_code == 22 || aria2_code == 24;
}

constexpr int kMaxRetries = 20;

// 15 s, doubling to 5 minutes.
std::int64_t RetryDelay(int retries) {
  return std::min<std::int64_t>(300, std::int64_t{15} << std::min(retries - 1, 5));
}

std::vector<std::string> Addresses(const QueuedFile& file) {
  std::vector<std::string> out = {file.url};
  out.insert(out.end(), file.mirrors.begin(), file.mirrors.end());
  return out;
}

Result<void> OnlyWebLinks(const std::vector<std::string>& links) {
  for (const std::string& link : links) {
    if (!IsWebLink(link))
      return Err("invalid_links", std::format("{} isn't a web link", link),
                 "Links start with http://, https:// or magnet:.");
  }
  return {};
}

Error ServiceNeeded() {
  return {"service_needed", "torrents need a download service",
          "Add one in Settings, under Downloads."};
}

// A link that can't be read doesn't matter when another link gives the same file: that's a mirror.
// Otherwise the first one that matters, or no error.
using DeadLink = std::pair<std::string, Error>;
Error FirstUnmirrored(const std::vector<DeadLink>& dead, const std::vector<std::string>& names) {
  for (const auto& [name, error] : dead) {
    if (!std::ranges::contains(names, name)) return error;
  }
  return {};
}

std::vector<std::string> ParseStrings(const std::string& text) {
  return core::JsonStrings(json::parse(text, nullptr, false));
}

// "a, b and c".
std::string JoinNames(const std::vector<std::string>& names) {
  std::string out;
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (i > 0) out += i + 1 == names.size() ? " and " : ", ";
    out += names[i];
  }
  return out;
}

}  // namespace

std::vector<QueuedFile> MergeMirrors(std::vector<QueuedFile> files) {
  std::vector<QueuedFile> out;
  for (QueuedFile& file : files) {
    const auto same_name = [&](const std::string& name) {
      return std::ranges::find(out, name, &QueuedFile::name);
    };
    const auto found = same_name(file.name);
    if (found == out.end()) {
      out.push_back(std::move(file));
      continue;
    }
    const std::int64_t a = found->status.total;
    const std::int64_t b = file.status.total;
    const std::string host = HostOf(file.url);
    bool other_host = HostOf(found->url) != host;
    for (const std::string& mirror : found->mirrors)
      other_host = other_host && HostOf(mirror) != host;
    if (other_host && (a <= 0 || b <= 0 || a == b)) {
      if (a <= 0) found->status.total = b;
      found->mirrors.push_back(std::move(file.url));
      continue;
    }
    const fs::path path(file.name);
    std::string name;
    for (int copy = 2; name.empty() || same_name(name) != out.end(); ++copy) {
      name = (path.parent_path() /
              std::format("{} ({}){}", path.stem().string(), copy, path.extension().string()))
                 .string();
    }
    file.name = std::move(name);
    out.push_back(std::move(file));
  }
  return out;
}

json ToJson(const Download& download) {
  json files = json::array();
  std::int64_t total = 0;
  std::int64_t done = 0;
  std::int64_t speed = 0;
  for (const QueuedFile& file : download.files) {
    total += file.status.total;
    done += file.status.done;
    speed += file.status.speed;
    files.push_back({{"name", file.name},
                     {"source", file.source},
                     {"total", file.status.total},
                     {"done", file.status.done},
                     {"state", file.status.state}});
  }
  json out = {{"id", download.id},
              {"name", download.name},
              {"folder", download.folder},
              {"destination", download.destination},
              {"links", download.links},
              {"game_id", download.game_id},
              {"target", download.target},
              {"page", download.page},
              {"state", download.state},
              {"files", files},
              {"total", total},
              {"done", done},
              {"speed", speed},
              {"password", download.password}};
  if (download.state == "retrying") out["retry_at"] = download.retry_at;
  if (download.state == "service")
    out["service"] = {{"name", download.service}, {"progress", download.service_progress}};
  out["unit"] = "bytes";
  out["message"] = download.error.message;
  out["cancellable"] = download.state != "extracting" && download.state != "done";
  if (!download.error.code.empty()) out["error"] = api::ErrorJson(download.error);
  if (!download.note.code.empty()) out["note"] = api::ErrorJson(download.note);
  return out;
}

Operation ToOperation(const Download& download) {
  const json shown = ToJson(download);
  const std::string& state = download.state;
  return {.id = download.id,
          .kind = "download",
          .game_id = download.game_id,
          .state = state == "queued"     ? "queued"
                   : state == "paused"   ? "paused"
                   : state == "password" ? "paused"
                   : state == "done"     ? "finished"
                   : state == "failed"   ? "failed"
                                         : "running",
          .done = shown["done"].get<std::int64_t>(),
          .total = shown["total"].get<std::int64_t>(),
          .unit = "bytes",
          .message = download.error.message,
          .cancellable = shown["cancellable"].get<bool>()};
}

Queue::Queue(config::Config& config, store::GameStore& games, api::EventBus& events)
    : config_(config), games_(games), events_(events) {}

Queue::~Queue() {
  thread_ = {};
  work_.Stop();
}

void Queue::Start() {
  std::vector<std::string> extract_again;
  const json saved = json::parse(games_.Secret(kQueueKey), nullptr, false);
  {
    std::lock_guard lock(mutex_);
    if (saved.is_array()) {
      for (const json& item : saved) {
        Download download;
        download.id = item.value("id", std::string());
        download.name = item.value("name", std::string());
        download.name_guessed = item.value("name_guessed", false);
        download.folder = item.value("folder", std::string());
        download.destination = item.value("destination", std::string());
        download.game_id = item.value("game_id", std::string());
        download.target = item.value("target", std::string());
        download.page = item.value("page", std::string());
        download.state = item.value("state", std::string("queued"));
        download.password = item.value("password", std::string());
        download.use_service = item.value("use_service", false);
        // Waiting out a dropped network: keeps its time and count, so a restart neither retries
        // at once nor starts the 20 over.
        download.retry_at = item.value("retry_at", std::int64_t{0});
        download.retries = item.value("retries", 0);
        if (item.contains("links")) download.links = item["links"].get<std::vector<std::string>>();
        // Only shown until it runs again: a paused one keeps its numbers across a restart.
        if (item.contains("files") && item["files"].is_array()) {
          for (const json& file : item["files"]) {
            download.files.push_back({.url = "",
                                      .name = file.value("name", std::string()),
                                      .source = file.value("source", std::string()),
                                      .gid = "",
                                      .status = {.state = "paused",
                                                 .total = file.value("total", std::int64_t{0}),
                                                 .done = file.value("done", std::int64_t{0}),
                                                 .speed = 0,
                                                 .error = ""}});
          }
        }
        if (item.contains("error")) {
          download.error.code = item["error"].value("code", std::string());
          download.error.message = item["error"].value("message", std::string());
          download.error.hint = item["error"].value("hint", std::string());
        }
        // What was running starts over and continues what's on disk. One already fetched extracts
        // what's there; with no work folder left, it had finished.
        if (download.state == "extracting") {
          std::error_code ec;
          const fs::path work = WorkDir(download);
          work_.Post([left = work.string() + std::string(kFinishedSuffix)] {
            std::error_code ignored;
            fs::remove_all(left, ignored);
          });
          if (fs::exists(work, ec)) {
            extract_again.push_back(download.id);
          } else if (fs::is_directory(work.parent_path().parent_path(), ec)) {
            download.state = "done";
          } else {
            // Its Mira folder is gone (a drive unplugged): nothing was placed, so it's retried.
            download.state = "failed";
            download.error = {"download_failed",
                              std::format("{} isn't there, so it couldn't be extracted",
                                          work.parent_path().parent_path().string()),
                              "Plug its drive in, then retry.",
                              {}};
          }
        } else if (IsLive(download.state)) {
          download.state = "queued";
        }
        if (!download.id.empty() && download.state != "done")
          downloads_.push_back(std::move(download));
      }
    }
  }
  for (const std::string& id : extract_again) work_.Post([this, id] { Finish(id); });
  thread_ = std::jthread([this](std::stop_token stop) { Run(stop); });
}

void Queue::Run(std::stop_token stop) {
  // Whether Tick has anything to do: watch a transfer, retry, or start the next.
  const auto busy = [this] {
    return std::ranges::any_of(downloads_, [](const Download& download) {
      return download.state == "queued" || download.state == "retrying" || IsLive(download.state);
    });
  };
  while (!stop.stop_requested()) {
    Guarded("the download queue", [this] { Tick(); });
    std::unique_lock lock(mutex_);
    if (busy()) {
      changed_.wait_for(lock, stop, std::chrono::seconds(1), [] { return false; });
    } else {
      changed_.wait(lock, stop, busy);  // idle: no wakeups until a download comes or changes
    }
  }
}

void Queue::Tick() {
  // aria2 is asked outside the lock, so a slow answer doesn't hold up the routes.
  std::vector<std::pair<std::string, std::vector<std::string>>> polls;
  {
    std::lock_guard lock(mutex_);
    const std::int64_t now = model::NowSeconds();
    for (Download& download : downloads_) {
      if (download.state == "retrying" && download.retry_at <= now) SetState(download, "queued");
      if (download.state != "downloading") continue;
      std::vector<std::string> gids;
      for (const QueuedFile& file : download.files) gids.push_back(file.gid);
      polls.emplace_back(download.id, std::move(gids));
    }
  }
  // Every file of every download in one request.
  std::vector<std::string> all;
  for (const auto& poll : polls) all.insert(all.end(), poll.second.begin(), poll.second.end());
  std::vector<Result<FileStatus>> answers = aria2_.Statuses(all);
  std::vector<std::vector<Result<FileStatus>>> statuses;
  auto next = answers.begin();
  for (const auto& poll : polls) {
    statuses.emplace_back(std::make_move_iterator(next),
                          std::make_move_iterator(next + poll.second.size()));
    next += poll.second.size();
  }
  std::lock_guard lock(mutex_);
  for (size_t i = 0; i < polls.size(); ++i) {
    Download* download = FindLocked(polls[i].first);
    if (download == nullptr || download->state != "downloading" ||
        download->files.size() != polls[i].second.size())
      continue;
    const bool same =
        std::ranges::equal(download->files, polls[i].second, std::equal_to<>(), &QueuedFile::gid);
    if (same) PollFiles(*download, statuses[i]);
  }
  if (++ticks_ >= kServicePollTicks) {
    ticks_ = 0;
    for (Download& download : downloads_) {
      if (download.state != "service" || download.polling) continue;
      download.polling = true;
      work_.Post([this, id = download.id] { PollService(id); });
    }
  }
  StartNext();
}

bool Queue::HasRoom() const {
  const auto running = std::ranges::count_if(downloads_, [](const Download& download) {
    return download.state == "resolving" || download.state == "downloading";
  });
  return running < std::max<std::int64_t>(1, config_.GetInt("downloads.parallel"));
}

void Queue::StartNext() {
  const std::int64_t limit = config_.GetInt("downloads.speed_limit_mb") * 1000 * 1000;
  if (limit != applied_limit_ && aria2_.SetSpeedLimit(limit)) applied_limit_ = limit;
  for (Download& download : downloads_) {
    if (!HasRoom()) break;
    if (download.state != "queued") continue;
    SetState(download, "resolving");
    work_.Post([this, id = download.id] { Fetch(id); });
  }
}

void Queue::Fetch(const std::string& id) {
  std::vector<std::string> links;
  fs::path dir;
  bool use_service = false;
  bool mirrors = false;
  std::string page;
  {
    std::lock_guard lock(mutex_);
    Download* download = FindLocked(id);
    if (download == nullptr || download->state != "resolving") return;
    links = download->links;
    dir = WorkDir(*download);
    use_service = download->use_service;
    mirrors = !download->target.empty();
    page = download->page;
  }
  const std::unique_ptr<Service> service = ActiveService(config_);
  const bool hosts_through_service = config_.GetBool("downloads.torbox_for_hosts");
  std::vector<QueuedFile> files;
  std::vector<std::string> jobs;
  Error failure;
  std::vector<DeadLink> dead;
  if (mirrors) FetchFirstMirror(links, use_service, files, jobs, failure);
  if (failure.code == "mirrors_failed" && !page.empty()) {
    failure.hint = "Its page has the same links, to download it from there.";
    failure.fix = Fix::Link(page);
  }
  for (const std::string& link : mirrors ? std::vector<std::string>() : links) {
    const bool service_only = Classify(link) == LinkKind::Torrent;
    if (service_only && service == nullptr) {
      failure = ServiceNeeded();
      break;
    }
    // The user's choice: a file host's link goes through the service even when it isn't ready
    // there, and only falls back to the host when the service can't take it.
    const bool host_first =
        hosts_through_service && !use_service && Classify(link) == LinkKind::Host;
    if (service != nullptr) {
      // Torrents always go through it; anything else only if it's ready there, unless direct
      // already failed.
      const auto job = service->Add(link, !service_only && !use_service && !host_first);
      if (job) {
        jobs.push_back(*job);
        continue;
      }
      if (service_only || use_service) {
        failure = job.error();
        break;
      }
      if (job.error().code != kNotCached) log::Warn("{}: {}", service->Name(), job.error().message);
    }
    const auto resolved = Resolve(link);
    if (!resolved) {
      // A page Mira can't read, such as Mega: the service may still manage it.
      const auto job = service != nullptr && !host_first
                           ? service->Add(link, false)
                           : Result<std::string>(std::unexpected(resolved.error()));
      if (job) {
        jobs.push_back(*job);
        continue;
      }
      dead.emplace_back(CleanFileName("", link), resolved.error());
      continue;
    }
    for (const LinkFile& file : *resolved) {
      files.push_back(
          {.url = file.url,
           .name = file.name,
           .source = file.source,
           .gid = "",
           .status = {.state = "waiting", .total = file.size, .done = 0, .speed = 0, .error = ""}});
    }
  }
  if (failure.code.empty()) {
    std::vector<std::string> names;
    for (const QueuedFile& file : files) names.push_back(file.name);
    failure = FirstUnmirrored(dead, names);
  }
  const Error note = failure.code.empty() ? NoteFor(id, files) : Error{};
  std::error_code ec;
  if (failure.code.empty()) {
    fs::create_directories(dir, ec);
    if (ec)
      failure = {"download_failed",
                 std::format("couldn't create {}: {}", dir.string(), ec.message()), kDiskHint};
  }
  std::lock_guard lock(mutex_);
  Download* download = FindLocked(id);
  if (download == nullptr) {
    fs::remove(dir, ec);  // removed meanwhile: the folder made above is empty
    return;
  }
  if (download->state != "resolving") return;
  if (!failure.code.empty()) return Fail(*download, failure);
  download->files = std::move(files);
  download->note = note;
  if (jobs.empty()) return StartFiles(*download);
  download->jobs = std::move(jobs);
  download->service = service->Name();
  download->service_progress = 0;
  download->polling = true;
  SetState(*download, "service");
  work_.Post([this, id] { PollService(id); });
}

void Queue::FetchFirstMirror(const std::vector<std::string>& links, bool use_service,
                             std::vector<QueuedFile>& files, std::vector<std::string>& jobs,
                             Error& failure) const {
  const std::unique_ptr<Service> service = ActiveService(config_);
  const bool hosts_through_service = config_.GetBool("downloads.torbox_for_hosts");
  std::vector<std::string> hosts;
  Error last;
  bool all_network = true;  // offline: retried later rather than failed
  const auto note = [&](const std::string& link, const Error& error) {
    if (!std::ranges::contains(hosts, HostOf(link))) hosts.push_back(HostOf(link));
    all_network = all_network && IsNetworkFailure(error);
    last = error;
  };
  // Through the service. A key it turns away ends the search: no other link would do better.
  enum class Taken { kYes, kNo, kKeyRejected };
  const auto take = [&](const std::string& link, bool only_if_cached) {
    auto job = service->Add(link, only_if_cached);
    if (job) {
      jobs.push_back(*job);
      return Taken::kYes;
    }
    if (job.error().code == kServiceKeyRejected) {
      last = job.error();
      return Taken::kKeyRejected;
    }
    if (job.error().code != kNotCached) note(link, job.error());
    return Taken::kNo;
  };
  for (const std::string& link : links) {
    const bool torrent = Classify(link) == LinkKind::Torrent;
    const bool host_first =
        hosts_through_service && !use_service && Classify(link) == LinkKind::Host;
    if (service != nullptr) {
      const Taken taken = take(link, !torrent && !use_service && !host_first);
      if (taken == Taken::kYes) return;
      if (taken == Taken::kKeyRejected) {
        failure = last;
        return;
      }
      if (torrent || use_service) continue;
    } else if (torrent) {
      note(link, ServiceNeeded());
      continue;
    }
    const auto resolved = Resolve(link);
    if (resolved) {
      for (const LinkFile& file : *resolved) {
        files.push_back(
            {.url = file.url,
             .name = file.name,
             .source = file.source,
             .gid = "",
             .status = {
                 .state = "waiting", .total = file.size, .done = 0, .speed = 0, .error = ""}});
      }
      return;
    }
    note(link, resolved.error());
    // A page Mira can't read, such as Mega: the service may still manage it.
    if (service != nullptr && !host_first) {
      const Taken taken = take(link, false);
      if (taken == Taken::kYes) return;
      if (taken == Taken::kKeyRejected) {
        failure = last;
        return;
      }
    }
  }
  // Offline: the network's own error, so it's tried again later.
  if (all_network && !hosts.empty()) {
    failure = last;
    return;
  }
  failure = {
      "mirrors_failed",
      std::format("couldn't download it from {}", hosts.empty() ? "its links" : JoinNames(hosts)),
      ""};
}

Error Queue::NoteFor(const std::string& id, const std::vector<QueuedFile>& files) const {
  std::int64_t from_pixeldrain = 0;
  for (const QueuedFile& file : files) {
    if (file.source == "Pixeldrain") from_pixeldrain += file.status.total - file.status.done;
  }
  if (from_pixeldrain == 0) return {};
  const std::optional<PixeldrainAllowance> allowance = PixeldrainLimits();
  if (!allowance) return {};
  const std::int64_t left = std::max<std::int64_t>(0, allowance->limit - allowance->used);
  if (from_pixeldrain <= left) return {};
  // Pixeldrain counts in decimal gigabytes ("6 GB").
  const auto gb = [](std::int64_t bytes) {
    return std::format("{:.1f} GB", static_cast<double>(bytes) / 1e9);
  };
  Error note{"host_daily_limit",
             std::format("Pixeldrain slows free downloads to about 1 MB/s after {} a day, and {} "
                         "of today's is left, so this one will slow down partway",
                         gb(allowance->limit), gb(left)),
             "Pixeldrain's limit resets the next day."};
  // Offered only to someone with TorBox set up.
  if (ActiveService(config_) != nullptr) {
    note.hint = "TorBox gets it without the limit.";
    note.fix = Fix::Download(id, "service");
  }
  return note;
}

void Queue::StartFiles(Download& download) {
  const fs::path dir = WorkDir(download);
  download.files = MergeMirrors(std::move(download.files));
  if (download.name_guessed && !download.files.empty()) {
    if (std::string name = GuessGameName(download.files.front().name);
        !strings::FolderName(name).empty()) {
      download.name = std::move(name);
      download.name_guessed = false;
      Announce(download);
    }
  }
  for (QueuedFile& file : download.files) {
    auto gid = aria2_.Add(Addresses(file), dir, file.name);
    if (!gid) return Fail(download, gid.error());
    file.gid = *gid;
  }
  SetState(download, "downloading");
}

void Queue::PollService(const std::string& id) {
  std::vector<std::string> jobs;
  {
    std::lock_guard lock(mutex_);
    Download* download = FindLocked(id);
    if (download == nullptr) return;
    download->polling = false;
    if (download->state != "service") return;
    download->polling = true;
    jobs = download->jobs;
  }
  const auto finish = [&](const std::function<void(Download&)>& apply) {
    std::lock_guard lock(mutex_);
    Download* download = FindLocked(id);
    if (download == nullptr) return;
    download->polling = false;
    // Paused and resumed meanwhile: these answers are for the jobs from before.
    if (download->state == "service" && download->jobs == jobs) apply(*download);
  };
  const auto fail = [&](Error error) {
    finish([&](Download& download) { Fail(download, std::move(error)); });
  };
  const std::unique_ptr<Service> service = ActiveService(config_);
  if (service == nullptr) return fail(ServiceNeeded());

  std::vector<QueuedFile> files;
  double progress = 0;
  bool ready = true;
  for (const std::string& job : jobs) {
    const auto status = service->Status(job);
    if (!status) {
      if (status.error().code == kServiceKeyRejected) return fail(status.error());
      // The network or the service having a bad moment: ask again next time.
      log::Warn("{}: {}", service->Name(), status.error().message);
      return finish([](Download&) {});
    }
    if (!status->failure.empty())
      return fail({"service_failed",
                   std::format("{} couldn't get it: {}", service->Name(), status->failure), ""});
    progress += status->ready ? 1.0 : status->progress;
    // Listed as ready before its files are: wait for them.
    if (!status->ready || status->files.empty()) ready = false;
    if (!ready) continue;
    for (const ServiceFile& file : status->files) {
      const auto address = service->FileAddress(job, file.id);
      if (!address) return fail(address.error());
      files.push_back(
          {.url = *address,
           .name = file.path,
           .source = service->Name(),
           .gid = "",
           .status = {.state = "waiting", .total = file.size, .done = 0, .speed = 0, .error = ""}});
    }
  }
  finish([&](Download& download) {
    // Ready there, but the "at once" limit is full: it waits its turn, and the service answers at
    // once next time.
    if (ready && !HasRoom()) {
      download.jobs.clear();
      download.files.clear();
      return SetState(download, "queued");
    }
    if (ready) {
      download.files.insert(download.files.end(), std::make_move_iterator(files.begin()),
                            std::make_move_iterator(files.end()));
      download.jobs.clear();
      return StartFiles(download);
    }
    download.service_progress = jobs.empty() ? 0 : progress / static_cast<double>(jobs.size());
    Announce(download);
  });
}

void Queue::PollFiles(Download& download, const std::vector<Result<FileStatus>>& statuses) {
  bool all_done = !download.files.empty();
  for (size_t i = 0; i < download.files.size(); ++i) {
    QueuedFile& file = download.files[i];
    const Result<FileStatus>& status = statuses[i];
    const FileStatus previous = file.status;
    if (!status) {
      all_done = false;
      // A timeout or hiccup: ask again next tick. Only a gid aria2 forgot (it restarted) is added
      // again, continuing what's on disk.
      if (status.error().code != kUnknownGid) continue;
      auto gid = aria2_.Add(Addresses(file), WorkDir(download), file.name);
      if (!gid) return Fail(download, gid.error());
      file.gid = *gid;
      continue;
    }
    file.status = *status;
    // After a resume aria2 counts again from its last whole piece: what was shown stays shown.
    if (status->total == previous.total) file.status.done = std::max(status->done, previous.done);
    // Still paused while the download runs: the resume asking aria2 got lost.
    if (status->state == "paused") (void)aria2_.Resume(file.gid);
    if (status->speed > 0) download.retries = 0;
    if (status->state == "error") {
      Error error{"download_failed",
                  std::format("couldn't download {}: {}", file.name.empty() ? file.url : file.name,
                              status->error),
                  ""};
      if (IsNetworkError(status->error_code))
        return Fail(download, {kNetworkDown, error.message, ""});
      if (status->error_code == 9)  // aria2's "not enough disk space"
        return Fail(download, {"disk_full", error.message, kDiskHint});
      // The rest would keep downloading with nothing watching them. Retry continues what's on disk.
      if (!download.use_service && IsPermanentError(status->error_code) &&
          ActiveService(config_) != nullptr) {
        log::Info("download {}: {} failed, trying the download service", download.name, file.name);
        DropFiles(download);
        download.use_service = true;
        download.files.clear();
        return SetState(download, "queued");
      }
      return Fail(download, std::move(error));
    }
    if (status->state != "complete") all_done = false;
  }
  Announce(download);
  if (!all_done) return;
  for (QueuedFile& file : download.files) file.gid.clear();
  SetState(download, "extracting");
  work_.Post([this, id = download.id] { Finish(id); });
}

Result<void> Queue::ExtractInto(const Download& download, const std::vector<fs::path>& archives,
                                const fs::path& into) {
  std::vector<std::string> candidates;
  if (!download.password.empty()) candidates.push_back(download.password);
  for (std::string& saved : Passwords()) {
    if (!std::ranges::contains(candidates, saved)) candidates.push_back(std::move(saved));
  }
  std::vector<std::string> chosen;
  for (const fs::path& archive : archives) {
    const auto found = library::FindPassword(archive, candidates);
    if (!found) return std::unexpected(found.error());
    if (!*found) {
      // The typed password opened an earlier archive, so it wasn't a wrong one.
      const bool typed_opened =
          !download.password.empty() && std::ranges::contains(chosen, download.password);
      return Err(typed_opened ? "another_password_needed" : "password_needed",
                 std::format("{} needs a password", archive.filename().string()));
    }
    chosen.push_back(**found);
    // Kept now, so it isn't lost when a later archive still needs its own.
    if (!chosen.back().empty()) RememberPassword(chosen.back());
  }
  std::error_code ec;
  fs::create_directories(into, ec);
  if (ec) return Err("dest_dir_failed", ec.message(), kDiskHint);
  for (std::size_t i = 0; i < archives.size(); ++i) {
    if (auto done = runner::Extract(archives[i], into, chosen[i]); !done) return done;
  }
  library::RemoveEscapingLinks(into);
  return {};
}

// Archives of the game's own folder give that folder, and one packed twice under its name
// (Game/Game/Game.exe) the inner one.
static fs::path ContentOf(const fs::path& extracted) {
  fs::path content = library::OnlyFolderIn(extracted).value_or(extracted);
  while (const auto inner = library::OnlyFolderIn(content)) {
    if (inner->filename() != content.filename()) break;
    content = *inner;
  }
  return content;
}

Result<void> Queue::ExtractAndPlace(const Download& download, const fs::path& dir) {
  std::vector<fs::path> entries;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    const std::string name = entry.path().filename().string();
    if (!name.starts_with("extracted") && name != "staged") entries.push_back(entry.path());
  }
  for (fs::path& path : entries) {
    if (path.has_extension() || !fs::is_regular_file(path, ec)) continue;
    const char* ext = SniffedArchive(path);
    if (ext == nullptr) continue;
    fs::path named = path;
    named += ext;
    if (fs::exists(named, ec)) continue;  // not over another file
    if (fs::rename(path, named, ec); !ec) path = std::move(named);
  }
  std::vector<fs::path> archives;
  for (const fs::path& path : entries) {
    if (OpensLikeArchive(path)) archives.push_back(path);
  }
  const fs::path extracted = dir / "extracted";

  // Nothing to extract: an installer, a ROM or a folder of files.
  if (archives.empty()) {
    // Placed already by a run that ended before marking it: nothing left to do.
    if (entries.empty()) return {};
    if (entries.size() == 1) return Place(download, dir, entries.front());
    fs::remove_all(extracted, ec);
    fs::create_directories(extracted, ec);
    for (const fs::path& path : entries) {
      fs::rename(path, extracted / path.filename(), ec);
      if (ec) break;
    }
    if (ec) return Err("move_failed", ec.message(), kDiskHint);
    auto placed = Place(download, dir, extracted);
    // Back where a retry's aria2 finds them complete, instead of downloading them again.
    if (!placed) {
      const fs::path staged = dir / "staged" / strings::FolderName(download.name);
      for (const fs::path& path : entries) {
        fs::rename(extracted / path.filename(), path, ec);
        if (ec) fs::rename(staged / path.filename(), path, ec);
      }
    }
    return placed;
  }

  fs::remove_all(extracted, ec);
  if (auto done = ExtractInto(download, archives, extracted); !done) return done;
  fs::path level = extracted;
  fs::path content = ContentOf(level);
  // A service's zip of a release's .rar: when all that came out is one archive (in however many
  // volumes), it's extracted too.
  for (int depth = 1; depth <= 3; ++depth) {
    std::vector<fs::path> archives_in;
    bool only_archive = true;
    for (const auto& entry : fs::directory_iterator(content, ec)) {
      if (library::IsLaterVolume(entry.path())) continue;
      if (!OpensLikeArchive(entry.path())) only_archive = false;
      archives_in.push_back(entry.path());
    }
    if (archives_in.size() != 1) break;
    // Named by the archive's own contents, as a downloaded file with no extension is.
    if (fs::path& path = archives_in.front();
        !only_archive && !path.has_extension() && fs::is_regular_file(path, ec)) {
      if (const char* ext = SniffedArchive(path)) {
        fs::path named = path;
        named += ext;
        fs::rename(path, named, ec);
        if (!ec) {
          path = std::move(named);
          only_archive = true;
        }
      }
    }
    if (!only_archive) break;
    const fs::path next = dir / std::format("extracted-{}", depth);
    fs::remove_all(next, ec);
    if (auto done = ExtractInto(download, archives_in, next); !done) return done;
    fs::remove_all(level, ec);  // the inner archive, not kept on disk twice
    level = next;
    content = ContentOf(level);
  }
  for (const fs::path& path : entries) {
    if (std::ranges::contains(archives, path) || library::IsLaterVolume(path)) continue;
    const fs::path dest = content / path.filename();
    // Named like an extracted file: kept beside it, not lost with the work folder.
    fs::rename(path, fs::exists(dest, ec) ? library::FreeName(dest) : dest, ec);
    if (ec) return Err("move_failed", ec.message(), kDiskHint);
  }
  return Place(download, dir, content);
}

Result<void> Queue::Extract(const Download& download, const fs::path& dir) {
  // Placed before a restart: what's left is only to keep the archives.
  if (std::error_code ec; !fs::exists(dir / kPlaced, ec)) {
    if (auto placed = ExtractAndPlace(download, dir); !placed) return placed;
    std::ofstream(dir / kPlaced).flush();
  }
  if (config_.GetBool("downloads.keep_archives")) {
    const fs::path kept = HomeOf(download) / "Archives" / strings::FolderName(download.name);
    std::error_code ec;
    fs::create_directories(kept, ec);
    std::vector<fs::path> archives;  // all that's left beside the placed game
    for (const auto& entry : fs::directory_iterator(dir, ec))
      if (entry.path().filename() != kPlaced && !entry.is_directory(ec))
        archives.push_back(entry.path());
    for (const fs::path& path : archives) {
      // Beside one kept from an earlier download of the same name, not over it.
      fs::path dest = kept / path.filename();
      if (fs::exists(dest, ec)) dest = library::FreeName(dest);
      fs::rename(path, dest, ec);
      // Another disk.
      if (ec) fs::copy_file(path, dest, ec);
      // The game is placed already: a failure only costs the kept archive.
      if (ec) {
        log::Warn("couldn't keep the archive {} of {}: {}", path.filename().string(), download.name,
                  ec.message());
        std::error_code ignored;
        fs::remove(dest, ignored);
        continue;
      }
      fs::remove(path, ec);
    }
  }
  return {};
}

// The Mira folder can be on another disk than the work folder.
static Result<void> MoveToLibrary(const library::safefs::Roots& roots, const fs::path& from,
                                  const fs::path& to) {
  auto moved = library::MovePath(from, to, roots);
  if (!moved) return Err("move_failed", moved.error().message, kDiskHint);
  return {};
}

// The game found at `placed` keeps the links, so it can be downloaded again once removed.
void Queue::NoteOrigin(const Download& download, const fs::path& placed) {
  if (auto noted =
          games_.NoteDownload(placed.lexically_normal().string(), download.links, download.game_id);
      !noted)
    log::Warn("couldn't note where {} came from: {}", download.name, noted.error().message);
}

// A program goes straight to the library under the name the user confirmed, since they asked for it
// to be added. A ROM or anything else goes to the Mira folder, for the usual sorting.
Result<void> Queue::Place(const Download& download, const fs::path& dir, const fs::path& content) {
  if (!download.target.empty()) return PlaceInTarget(download, content);
  const bool picked = !download.destination.empty();
  const fs::path home = picked ? fs::path(download.destination) : HomeOf(download);
  std::error_code ec;
  const bool program = library::IsProgram(config_, content);
  const bool is_file = fs::is_regular_file(content, ec);
  // Left for the usual sorting.
  // Where it went.
  const auto move_to_home = [&](const fs::path& from, const fs::path& name) -> Result<fs::path> {
    const fs::path target = library::FreeName(home / name);
    library::safefs::Roots roots = config::LibraryRoots(config_);
    roots.push_back(home);
    if (auto moved = MoveToLibrary(roots, from, target); !moved)
      return std::unexpected(moved.error());
    NoteOrigin(download, target);
    return target;
  };
  const auto placed = [](const Result<fs::path>& moved) -> Result<void> {
    if (!moved) return std::unexpected(moved.error());
    return {};
  };
  if (!program && is_file) return placed(move_to_home(content, content.filename()));
  const std::string name = strings::FolderName(download.name);
  const fs::path staged_dir = dir / "staged";
  fs::remove_all(staged_dir, ec);
  fs::create_directories(staged_dir, ec);
  fs::path staged = staged_dir / name;
  if (is_file) {
    fs::create_directories(staged, ec);
    fs::rename(content, staged / content.filename(), ec);
  } else {
    fs::rename(content, staged, ec);
  }
  if (ec) return Err("move_failed", ec.message(), kDiskHint);
  if (!program) return placed(move_to_home(staged, name));
  // Where the user put it, set up from there.
  if (picked) {
    const Result<fs::path> moved = move_to_home(staged, name);
    if (moved && config_.GetBool("downloads.auto_install")) library::RequestAutoInstall(*moved);
    return placed(moved);
  }
  const library::ImportKind kind = library::ClassifyImport(staged).kind == library::ImportKind::kApp
                                       ? library::ImportKind::kApp
                                       : library::ImportKind::kGame;
  // The same name in the library already: this one is kept beside it.
  auto imported = library::ImportUnderFreeName(config_, staged, kind);
  if (!imported) {
    if (imported.error().code == "move_failed" && imported.error().hint.empty())
      imported.error().hint = kDiskHint;
    return std::unexpected(imported.error());
  }
  NoteOrigin(download, *imported);
  if (config_.GetBool("downloads.auto_install")) library::RequestAutoInstall(*imported);
  return {};
}

// Moves `from` over `to`: a file replaces the one there, a folder's files go into the one there,
// and what only `to` had stays.
static Result<void> MoveOver(const library::safefs::Roots& roots, const fs::path& from,
                             const fs::path& to) {
  std::error_code ec;
  if (!fs::is_directory(from, ec) || !fs::is_directory(to, ec)) {
    // symlink_status, as a dangling link counts too; a missing path is no error here.
    if (fs::symlink_status(to, ec).type() != fs::file_type::not_found) {
      if (auto deleted = library::safefs::Delete(to, roots); !deleted)
        return Err("move_failed", deleted.error().message, kDiskHint);
    }
    return MoveToLibrary(roots, from, to);
  }
  for (const auto& entry : fs::directory_iterator(from, ec)) {
    if (auto moved = MoveOver(roots, entry.path(), to / entry.path().filename()); !moved)
      return moved;
  }
  if (ec) return Err("move_failed", ec.message(), kDiskHint);
  fs::remove(from, ec);
  return {};
}

// A store's game goes into its own folder; an update goes over the version there, as unpacking it
// by hand would.
Result<void> Queue::PlaceInTarget(const Download& download, const fs::path& content) {
  const fs::path target = download.target;
  // Downloaded beside where it goes, in the folder the caller picked.
  const library::safefs::Roots roots = {target.parent_path()};
  std::error_code ec;
  if (fs::is_regular_file(content, ec))
    return MoveOver(roots, content, target / content.filename());
  if (!fs::exists(target, ec)) return MoveToLibrary(roots, content, target);
  return MoveOver(roots, content, target);
}

void Queue::Finish(const std::string& id) {
  Download copy;
  {
    std::lock_guard lock(mutex_);
    Download* download = FindLocked(id);
    if (download == nullptr || download->state != "extracting") return;
    copy = *download;
  }
  const fs::path dir = WorkDir(copy);
  // No launch, move or delete of the game while its files are written. A store install's job
  // already holds it for the whole install.
  std::optional<GameClaims::Hold> hold;
  if (!copy.game_id.empty()) {
    if (auto taken = GameClaims::Shared().Take(copy.game_id, "extracted"))
      hold.emplace(std::move(*taken));
  }
  const std::string held_for =
      hold || copy.game_id.empty() ? std::string() : GameClaims::Shared().HeldFor(copy.game_id);
  Result<void> extracted;
  if (hold || copy.game_id.empty() || held_for == "installed" || held_for == "updated")
    extracted = Extract(copy, dir);
  else
    extracted = std::unexpected(api::GameBusyError(copy.game_id, held_for));
  hold.reset();
  std::error_code ec;
  std::lock_guard lock(mutex_);
  Download* download = FindLocked(id);
  if (download == nullptr) return;
  // Stopped by shutdown: stays "extracting", extracted again at the next start.
  if (!extracted && extracted.error().code == "shutting_down") return;
  if (!extracted) {
    const bool another = extracted.error().code == "another_password_needed";
    const bool needs_password = another || extracted.error().code == "password_needed";
    // Back to waiting; `error` says a tried password was wrong.
    if (needs_password && !download->password.empty()) {
      download->password.clear();
      if (another) return SetState(*download, "password", extracted.error());
      return SetState(*download, "password",
                      {"wrong_password", "That password didn't open it.", ""});
    }
    if (needs_password) return SetState(*download, "password");
    // A corrupt archive from a direct link would only be resumed as it is: Retry downloads it
    // whole. A torrent's pieces were checked, and a full disk says nothing about the archives.
    const bool verified = std::ranges::any_of(download->links, [](const std::string& link) {
      return Classify(link) == LinkKind::Torrent;
    });
    if (extracted.error().code == "extract_failed" && !verified) fs::remove_all(dir, ec);
    return SetState(*download, "failed", extracted.error());
  }
  // Renamed first: with no work folder left, a restart knows it's done, however much of it is
  // still to remove.
  const fs::path finished = dir.string() + std::string(kFinishedSuffix);
  fs::rename(dir, finished, ec);
  fs::remove_all(ec ? dir : finished, ec);
  download->password.clear();
  // Listed still, as what it got.
  for (QueuedFile& file : download->files) {
    file.gid.clear();
    file.status.state = "complete";
    file.status.done = file.status.total;
  }
  SetState(*download, "done");
}

Result<nlohmann::json> Queue::Check(const std::vector<std::string>& links) const {
  if (auto valid = OnlyWebLinks(links); !valid) return std::unexpected(valid.error());
  json files = json::array();
  std::vector<std::string> names;
  std::vector<DeadLink> dead;
  const std::unique_ptr<Service> service = ActiveService(config_);
  const auto add_file = [&files, &names](const LinkFile& file) {
    names.push_back(file.name);
    // The same file from another host is a mirror, not one more file. A size of 0 is unknown.
    for (json& seen : files) {
      const std::int64_t size = seen["size"];
      if (seen["name"] == file.name && (size == file.size || size == 0 || file.size == 0)) {
        seen["size"] = std::max(size, file.size);
        return;
      }
    }
    files.push_back({{"name", file.name}, {"size", file.size}, {"source", file.source}});
  };
  for (const std::string& link : links) {
    if (Classify(link) == LinkKind::Torrent) {
      if (service == nullptr) {
        const Error error = ServiceNeeded();
        return Err(error.code, error.message, error.hint);
      }
      const std::vector<LinkFile> known = service->Peek(link);
      std::ranges::for_each(known, add_file);
      if (known.empty())
        add_file({.url = "", .name = "Torrent", .size = 0, .source = service->Name()});
      continue;
    }
    const auto resolved = Resolve(link);
    if (!resolved && service != nullptr) {
      add_file({.url = "", .name = CleanFileName("", link), .size = 0, .source = service->Name()});
      continue;
    }
    if (!resolved) {
      dead.emplace_back(CleanFileName("", link), resolved.error());
      continue;
    }
    std::ranges::for_each(*resolved, add_file);
  }
  if (const Error error = FirstUnmirrored(dead, names); !error.code.empty())
    return Err(error.code, error.message, error.hint);
  return json{{"files", files}};
}

std::optional<nlohmann::json> Queue::ForGame(const std::string& game_id) {
  std::string id;
  bool failed = false;
  {
    std::lock_guard lock(mutex_);
    const auto found = std::ranges::find_if(downloads_, [&](const Download& download) {
      return download.game_id == game_id && download.state != "done";
    });
    if (found == downloads_.end()) return std::nullopt;
    id = found->id;
    failed = found->state == "failed";
  }
  if (failed) {
    if (auto retried = Retry(id); !retried)
      log::Warn("couldn't start the download of {} again: {}", game_id, retried.error().message);
  }
  std::lock_guard lock(mutex_);
  const Download* download = FindLocked(id);
  return download != nullptr ? std::optional(ToJson(*download)) : std::nullopt;
}

Result<nlohmann::json> Queue::Add(const std::string& name, const std::vector<std::string>& links,
                                  const std::string& password, const std::string& folder,
                                  const std::string& game_id) {
  if (links.empty()) return Err("invalid_links", "there are no links to download");
  if (auto valid = OnlyWebLinks(links); !valid) return std::unexpected(valid.error());
  if (!folder.empty() && !config::IsMiraFolder(config_, folder))
    return Err("invalid_folder", std::format("{} isn't one of the Mira folders", folder));
  std::lock_guard lock(mutex_);
  for (const Download& other : downloads_) {
    if (other.links == links && other.state != "done" && other.state != "failed")
      return Err("already_downloading", std::format("{} is already downloading", other.name));
  }
  Download download;
  download.id = NewId();
  download.name = name;
  // Fixed now, so a later change of the default doesn't strand what's half downloaded.
  download.folder =
      (folder.empty() ? config::DefaultMiraFolder(config_) : paths::Expand(folder)).string();
  if (strings::FolderName(name).empty()) {
    download.name = GuessGameName(CleanFileName("", Unwrapped(links.front())));
    download.name_guessed = true;
  }
  if (strings::FolderName(download.name).empty()) download.name = "Download";
  download.links = links;
  download.game_id = game_id;
  download.state = "queued";
  download.password = password;
  downloads_.push_back(download);
  Announce(download);
  Save();
  StartNext();
  return ToJson(downloads_.back());
}

Result<nlohmann::json> Queue::AddInto(const std::string& name,
                                      const std::vector<std::string>& mirrors,
                                      const std::string& game_id, const fs::path& target,
                                      const std::string& page) {
  if (mirrors.empty()) return Err("invalid_links", "there are no links to download");
  if (auto valid = OnlyWebLinks(mirrors); !valid) return std::unexpected(valid.error());
  Download download;
  download.id = NewId();
  download.name = strings::FolderName(name).empty() ? game_id : name;
  // Downloaded beside where it goes, so placing it is a rename.
  download.folder = target.parent_path().string();
  download.links = mirrors;
  download.game_id = game_id;
  download.target = target.string();
  download.page = page;
  download.state = "queued";
  std::lock_guard lock(mutex_);
  downloads_.push_back(download);
  Announce(download);
  Save();
  StartNext();
  return ToJson(downloads_.back());
}

std::optional<nlohmann::json> Queue::Get(const std::string& id) const {
  std::lock_guard lock(mutex_);
  const auto found = std::ranges::find(downloads_, id, &Download::id);
  return found == downloads_.end() ? std::nullopt : std::optional(ToJson(*found));
}

Result<void> Queue::Pause(const std::string& id) {
  // aria2 is asked outside the lock, so a slow answer doesn't hold up the routes.
  std::vector<std::string> gids;
  {
    std::lock_guard lock(mutex_);
    Download* download = FindLocked(id);
    if (download == nullptr) return Err("unknown_download", "no such download");
    if (download->state == "queued" || download->state == "retrying") {
      SetState(*download, "paused");
      return {};
    }
    // The service keeps fetching; resuming asks it again.
    if (download->state == "service") {
      download->jobs.clear();
      SetState(*download, "paused");
      return {};
    }
    if (download->state != "downloading")
      return Err(codes::kNotRunning, "that download can't be paused now");
    for (const QueuedFile& file : download->files) {
      if (file.status.state != "complete") gids.push_back(file.gid);
    }
  }
  for (const std::string& gid : gids) {
    if (auto paused = aria2_.Pause(gid); !paused) return paused;
  }
  std::lock_guard lock(mutex_);
  Download* download = FindLocked(id);
  if (download == nullptr || download->state != "downloading") return {};
  for (QueuedFile& file : download->files) {
    if (file.status.state == "complete") continue;
    // Still downloading, so not called paused.
    file.status.speed = 0;
    file.status.state = "paused";
  }
  SetState(*download, "paused");
  return {};
}

Result<void> Queue::Resume(const std::string& id) {
  std::vector<std::string> gids;
  {
    std::lock_guard lock(mutex_);
    Download* download = FindLocked(id);
    if (download == nullptr) return Err("unknown_download", "no such download");
    if (download->state != "paused") return Err("not_paused", "that download isn't paused");
    const bool live = std::ranges::any_of(download->files,
                                          [](const QueuedFile& file) { return !file.gid.empty(); });
    // Over the "at once" limit it waits its turn; aria2 continues what's on disk when it's added
    // again.
    if (!live || !HasRoom()) {
      DropFiles(*download);
      SetState(*download, "queued");
      StartNext();
      return {};
    }
    for (const QueuedFile& file : download->files) {
      if (file.status.state != "complete") gids.push_back(file.gid);
    }
  }
  for (const std::string& gid : gids) {
    // One aria2 lost is added again by PollFiles.
    if (auto resumed = aria2_.Resume(gid); !resumed) log::Warn("{}", resumed.error().message);
  }
  std::lock_guard lock(mutex_);
  Download* download = FindLocked(id);
  if (download != nullptr && download->state == "paused") SetState(*download, "downloading");
  return {};
}

Result<void> Queue::Remove(const std::string& id) {
  std::vector<std::string> gids;
  {
    std::lock_guard lock(mutex_);
    const auto found = std::ranges::find(downloads_, id, &Download::id);
    if (found == downloads_.end()) return Err("unknown_download", "no such download");
    if (found->state == "extracting")
      return Err("download_busy", "wait for it to finish extracting");
    for (const QueuedFile& file : found->files) {
      if (!file.gid.empty()) gids.push_back(file.gid);
    }
  }
  // Kept listed if aria2 can't stop it, so it isn't left fetching into a deleted folder.
  for (const std::string& gid : gids) {
    if (const auto removed = aria2_.Remove(gid); !removed)
      return Err("download_busy", "couldn't stop the download: " + removed.error().message);
  }
  std::lock_guard lock(mutex_);
  const auto found = std::ranges::find(downloads_, id, &Download::id);
  if (found == downloads_.end()) return {};
  if (found->state == "extracting") return Err("download_busy", "wait for it to finish extracting");
  // Started while aria2 was asked to stop the rest: still fetching.
  for (const QueuedFile& file : found->files) {
    if (!file.gid.empty() && !std::ranges::contains(gids, file.gid))
      return Err("download_busy", "it just started: remove it again");
  }
  std::error_code ec;
  fs::remove_all(WorkDir(*found), ec);
  downloads_.erase(found);
  events_.Publish("download.removed", {{"id", id}});
  Save();
  return {};
}

void Queue::CancelForGame(const std::string& game_id) {
  if (game_id.empty()) return;
  std::vector<std::string> ids;
  {
    std::lock_guard lock(mutex_);
    for (const Download& download : downloads_) {
      if (download.game_id == game_id && download.state != "extracting" && download.state != "done")
        ids.push_back(download.id);
    }
  }
  for (const std::string& id : ids) {
    if (auto removed = Remove(id); !removed)
      log::Warn("couldn't cancel the download of {}: {}", game_id, removed.error().message);
  }
}

Result<void> Queue::MoveToFront(const std::string& id) {
  std::lock_guard lock(mutex_);
  const auto found = std::ranges::find(downloads_, id, &Download::id);
  if (found == downloads_.end()) return Err("unknown_download", "no such download");
  if (found->state != "queued") return Err("not_queued", "only a queued download can move");
  const auto first = std::ranges::find(downloads_, std::string("queued"), &Download::state);
  std::rotate(first, found, found + 1);
  Save();
  return {};
}

Result<void> Queue::SubmitPassword(const std::string& id, const std::string& password) {
  if (password.empty()) return Err("invalid_password", "enter a password");
  std::lock_guard lock(mutex_);
  Download* download = FindLocked(id);
  if (download == nullptr) return Err("unknown_download", "no such download");
  if (download->state == "extracting" || download->state == "done")
    return Err("not_waiting", "that download can't take a password now");
  download->password = password;
  // Not there yet: tried once it's downloaded.
  if (download->state != "password") {
    Announce(*download);
    Save();
    return {};
  }
  SetState(*download, "extracting");
  work_.Post([this, id] { Finish(id); });
  return {};
}

Result<void> Queue::Edit(const std::string& id, const std::optional<std::string>& name,
                         const std::optional<std::string>& destination) {
  if (name && strings::FolderName(*name).empty()) return Err("invalid_name", "enter a name");
  std::optional<fs::path> picked;
  if (destination && !destination->empty()) {
    const fs::path path = paths::Expand(*destination);
    std::vector<fs::path> roots = config::LibraryRoots(config_);
    for (const fs::path& folder : config_.GetPathArray("mira_folders")) roots.push_back(folder);
    roots.push_back(config::DefaultMiraFolder(config_));
    if (!path.is_absolute() || !paths::IsWithin(path, roots, /*allow_equal=*/true))
      return Err("invalid_destination", "pick one of your library folders, or a folder in one");
    picked = path;
  }
  std::lock_guard lock(mutex_);
  Download* download = FindLocked(id);
  if (download == nullptr) return Err("unknown_download", "no such download");
  if (download->state == "extracting" || download->state == "done")
    return Err("download_busy", "it's already being put in place");
  if (destination && !download->target.empty())
    return Err("store_download", "a store's install goes where the store keeps it");
  if (name) {
    download->name = *name;
    download->name_guessed = false;
  }
  if (destination) download->destination = picked ? picked->string() : std::string();
  Announce(*download);
  Save();
  return {};
}

Result<void> Queue::Retry(const std::string& id) {
  std::lock_guard lock(mutex_);
  Download* download = FindLocked(id);
  if (download == nullptr) return Err("unknown_download", "no such download");
  if (download->state != "failed" && download->state != "retrying")
    return Err("not_failed", "that download hasn't failed");
  DropFiles(*download);
  download->files.clear();
  download->use_service = false;
  download->retries = 0;
  SetState(*download, "queued");
  StartNext();
  return {};
}

Result<void> Queue::UseService(const std::string& id) {
  if (ActiveService(config_) == nullptr) {
    return std::unexpected(Error{"service_needed", "no download service is set up",
                                 ServiceNeeded().hint, Fix::Setting("downloads.torbox_key")});
  }
  std::lock_guard lock(mutex_);
  Download* download = FindLocked(id);
  if (download == nullptr) return Err("unknown_download", "no such download");
  if (download->use_service || download->state == "service")
    return Err("already_through_service", "that download already goes through the service");
  // While resolving, the lookup under way would put its direct files back.
  if (download->state == "resolving")
    return Err("download_busy", "that download is looking up its files; try again in a moment");
  if (download->state == "extracting" || download->state == "password" || download->state == "done")
    return Err("already_downloaded", "that download has finished downloading");
  DropFiles(*download);
  download->files.clear();
  download->note = {};
  download->use_service = true;
  download->retries = 0;
  SetState(*download, "queued");
  StartNext();
  return {};
}

std::vector<std::string> Queue::Passwords() const {
  return ParseStrings(games_.Secret(kPasswordsKey));
}

Result<void> Queue::SetPasswords(const std::vector<std::string>& passwords) {
  return games_.SetSecret(kPasswordsKey, core::Dump(json(passwords)));
}

// Most recently working first.
void Queue::RememberPassword(const std::string& password) {
  std::vector<std::string> passwords = Passwords();
  std::erase(passwords, password);
  passwords.insert(passwords.begin(), password);
  if (passwords.size() > 20) passwords.resize(20);
  if (auto saved = SetPasswords(passwords); !saved) log::Warn("{}", saved.error().message);
}

json Queue::List() const {
  std::lock_guard lock(mutex_);
  json out = json::array();
  for (const Download& download : downloads_) out.push_back(ToJson(download));
  return out;
}

std::vector<Operation> Queue::Running() const {
  std::lock_guard lock(mutex_);
  std::vector<Operation> out;
  for (const Download& download : downloads_)
    if (download.state != "done" && download.state != "failed")
      out.push_back(ToOperation(download));
  return out;
}

Download* Queue::FindLocked(const std::string& id) {
  const auto found = std::ranges::find(downloads_, id, &Download::id);
  return found == downloads_.end() ? nullptr : &*found;
}

void Queue::SetState(Download& download, std::string state, Error error) {
  if (state != "downloading") {
    for (QueuedFile& file : download.files) file.status.speed = 0;
  }
  download.state = std::move(state);
  download.error = std::move(error);
  if (!download.error.code.empty())
    log::Warn("download {}: {}", download.name, download.error.message);
  Announce(download);
  Save();
}

void Queue::Fail(Download& download, Error error) {
  DropFiles(download);
  // About an hour and a half of tries: a server gone for good fails in the end.
  if (!IsNetworkFailure(error) || download.retries >= kMaxRetries)
    return SetState(download, "failed", std::move(error));
  ++download.retries;
  download.retry_at = model::NowSeconds() + RetryDelay(download.retries);
  error.hint = "Mira tries again by itself and continues where it stopped.";
  SetState(download, "retrying", std::move(error));
}

void Queue::DropFiles(Download& download) {
  for (QueuedFile& file : download.files) {
    if (!file.gid.empty()) {
      if (const auto removed = aria2_.Remove(file.gid); !removed)
        log::Warn("{}", removed.error().message);
    }
    file.gid.clear();
    file.status.speed = 0;
  }
}

void Queue::Announce(const Download& download) {
  events_.Publish("download.changed", ToJson(download));
  changed_.notify_all();
}

void Queue::Save() {
  json saved = json::array();
  for (const Download& download : downloads_) {
    json item = ToJson(download);
    item.erase("service");
    item["use_service"] = download.use_service;
    item["name_guessed"] = download.name_guessed;
    item["retries"] = download.retries;
    saved.push_back(std::move(item));
  }
  if (auto done = games_.SetSecret(kQueueKey, core::Dump(saved)); !done)
    log::Warn("couldn't save the download queue: {}", done.error().message);
}

fs::path Queue::HomeOf(const Download& download) const {
  // One removed from the list since: the default instead.
  if (config::IsMiraFolder(config_, download.folder)) return download.folder;
  return config::DefaultMiraFolder(config_);
}

fs::path Queue::WorkDir(const Download& download) const {
  // The files stay where they were started, even if that folder left the list since.
  const fs::path home =
      download.folder.empty() ? config::DefaultMiraFolder(config_) : fs::path(download.folder);
  return home / ".mira-downloads" / download.id;
}

}  // namespace mira::downloads
