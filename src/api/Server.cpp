#include "api/Server.h"

#include <httplib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <regex>

#include "api/ErrorCodes.h"
#include "api/Http.h"
#include "api/Routes.h"
#include "core/Lane.h"
#include "core/Log.h"

namespace mira::api {
namespace {

// httplib's ThreadPool starts every thread at once and keeps them; a Lane starts them as requests
// come and lets idle ones go.
class LaneQueue final : public httplib::TaskQueue {
 public:
  bool enqueue(std::function<void()> fn) override {
    lane_.Post(std::move(fn));
    return true;
  }
  void shutdown() override { lane_.Stop(); }

 private:
  Lane lane_{"http", 64};
};

using nlohmann::json;

// Whether a request names a game or store title that locked hidden games conceal: in its path
// (/v1/games/{id}), its query (source and ref) or its body (ids, id, source with ref, refs or
// titles).
bool NamesConcealed(Services& s, const httplib::Request& req) {
  static const std::regex game_path(R"(^/v1/games/([^/]+))");
  if (std::smatch match;
      std::regex_search(req.path, match, game_path) && s.Conceals(match[1].str()))
    return true;
  if (req.has_param("source") && req.has_param("ref") &&
      s.Conceals(req.get_param_value("source") + "-" + req.get_param_value("ref"))) {
    return true;
  }
  if (req.body.empty()) return false;
  const json body = json::parse(req.body, nullptr, /*allow_exceptions=*/false);
  if (!body.is_object()) return false;
  const auto names = [&](const json& value, const std::string& prefix) {
    return value.is_string() && s.Conceals(prefix + value.get<std::string>());
  };
  if (body.contains("id") && names(body["id"], "")) return true;
  if (body.contains("ids") && body["ids"].is_array() &&
      std::ranges::any_of(body["ids"], [&](const json& id) { return names(id, ""); })) {
    return true;
  }
  if (!body.contains("source") || !body["source"].is_string()) return false;
  const std::string prefix = body["source"].get<std::string>() + "-";
  if (body.contains("ref") && names(body["ref"], prefix)) return true;
  if (body.contains("refs") && body["refs"].is_array() &&
      std::ranges::any_of(body["refs"], [&](const json& ref) { return names(ref, prefix); })) {
    return true;
  }
  return body.contains("titles") && body["titles"].is_array() &&
         std::ranges::any_of(body["titles"], [&](const json& title) {
           return title.is_object() && title.contains("ref") && names(title["ref"], prefix);
         });
}

}  // namespace

Server::Server(Services& services) : s_(services), http_(std::make_unique<httplib::Server>()) {}

Server::~Server() = default;

Result<void> Server::Serve(const std::filesystem::path& socket_path,
                           const std::function<void()>& on_listening) {
  std::error_code ec;
  const std::filesystem::path dir = socket_path.parent_path();
  std::filesystem::create_directories(dir, ec);
  // A folder another user made, or can write to, would let them swap in a socket of their own.
  struct stat st{};
  if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid()) {
    return Err("socket_dir_unsafe", std::format("{} isn't a folder of this user's", dir.string()));
  }
  if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) ::chmod(dir.c_str(), st.st_mode & 0755);
  std::filesystem::remove(socket_path, ec);  // clear a stale socket from an unclean shutdown
  s_.runtime_dir = dir;

  RegisterRoutes();

  // Every event stream and every long request (a scan, a move) holds a thread for its whole length.
  http_->new_task_queue = [] { return new LaneQueue; };
  http_->set_address_family(AF_UNIX);
  http_->set_payload_max_length(40 << 20);  // room for the 32 MB art upload
  // Owner-only from the moment it exists.
  const mode_t mask = ::umask(077);
  const bool bound = http_->bind_to_port(socket_path.string(), 80);
  ::umask(mask);
  if (!bound) return Err("socket_bind_failed", std::format("cannot bind {}", socket_path.string()));

  log::Info("listening on {}", socket_path.string());
  if (on_listening) on_listening();
  if (s_.stopping) return {};  // Stop() came before listening, where it would have done nothing
  s_.StartExternalWatch();
  if (!http_->listen_after_bind() && !s_.stopping) {
    return Err("socket_listen_failed", "httplib server exited unexpectedly");
  }
  return {};
}

void Server::Stop() {
  s_.BeginStopping();
  http_->decommission();  // stop() does nothing to one that isn't listening yet
  http_->stop();
}

void Server::RegisterRoutes() {
  // A body field of the wrong type throws out of a route; answer in the JSON envelope instead of a
  // bare 500.
  http_->set_exception_handler(
      [](const httplib::Request& req, httplib::Response& res, std::exception_ptr error) {
        try {
          std::rethrow_exception(error);
        } catch (const nlohmann::json::parse_error& e) {
          log::Warn("unreadable body for {}: {}", req.path, e.what());
          SendError(res, 400, "invalid_body", "the request body isn't valid JSON");
        } catch (const nlohmann::json::type_error& e) {
          // A body field read as the wrong type; stored data is read without throwing.
          log::Warn("invalid body for {}: {}", req.path, e.what());
          SendError(res, 400, "invalid_body", "a field in the request has the wrong type");
        } catch (const std::exception& e) {
          log::Warn("{} failed: {}", req.path, e.what());
          SendError(res, 500, "internal_error", e.what());
        } catch (...) {
          log::Warn("{} failed", req.path);
          SendError(res, 500, "internal_error", "an unknown error");
        }
      });
  // Unknown paths and wrong methods arrive with no body.
  http_->set_error_handler([](const httplib::Request&, httplib::Response& res) {
    if (!res.body.empty()) return;
    SendError(res, res.status, res.status == 405 ? "method_not_allowed" : "not_found",
              res.status == 405 ? "that method isn't supported here" : "no such endpoint");
  });
  // While hidden games are locked, a request naming one is answered as if it weren't there.
  Router router(
      *http_,
      [this](const httplib::Request& req, httplib::Response& res) {
        if (!s_.hidden.Locked()) return false;
        if (NamesConcealed(s_, req)) {
          SendError(res, 404, codes::kGameNotFound, "no such game");
          return true;
        }
        static const std::regex job_path(R"(^/v1/jobs/([^/]+))");
        if (std::smatch match; std::regex_search(req.path, match, job_path)) {
          const auto job = s_.jobs.Find(match[1].str());
          if (job && s_.Conceals(job->value("target", std::string()))) {
            SendError(res, 404, codes::kJobNotFound, "no such job, or it finished too long ago");
            return true;
          }
        }
        return false;
      },
      routes_);
  // httplib tries each pattern in order, so the most requested go first: art for every tile
  // shown, then the games and job polls. No pattern of one area matches another's paths.
  RegisterMetadataRoutes(router, s_);
  RegisterGameRoutes(router, s_);
  RegisterConfigRoutes(router, s_);
  RegisterLaunchRoutes(router, s_);
  RegisterLibraryRoutes(router, s_);
  RegisterTagsRoutes(router, s_);
  RegisterHiddenRoutes(router, s_);
  RegisterStoreRoutes(router, s_);
  RegisterLauncherRoutes(router, s_);
  RegisterEmulatorRoutes(router, s_);
  RegisterModManagerRoutes(router, s_);
  RegisterUpdateRoutes(router, s_);
  RegisterDownloadRoutes(router, s_);
  RegisterAchievementRoutes(router, s_);
  RegisterSaveRoutes(router, s_);
  RegisterRunnerRoutes(router, s_);
  RegisterEventRoutes(router, s_);
  RegisterLogRoutes(router, s_);
  RegisterVoiceRoutes(router, s_);
}

Router::Handler Router::Gated(const char* method, const std::string& pattern, Handler handler) {
  registered_.push_back(std::string(method) + " " + pattern);
  return [gate = gate_, handler = std::move(handler)](const httplib::Request& req,
                                                      httplib::Response& res) {
    if (!gate(req, res)) handler(req, res);
  };
}

void Router::Get(const std::string& pattern, Handler handler) {
  http_.Get(pattern, Gated("GET", pattern, std::move(handler)));
}
void Router::Post(const std::string& pattern, Handler handler) {
  http_.Post(pattern, Gated("POST", pattern, std::move(handler)));
}
void Router::Put(const std::string& pattern, Handler handler) {
  http_.Put(pattern, Gated("PUT", pattern, std::move(handler)));
}
void Router::Patch(const std::string& pattern, Handler handler) {
  http_.Patch(pattern, Gated("PATCH", pattern, std::move(handler)));
}
void Router::Delete(const std::string& pattern, Handler handler) {
  http_.Delete(pattern, Gated("DELETE", pattern, std::move(handler)));
}

}  // namespace mira::api
