#include <httplib.h>

#include "api/Http.h"
#include "api/Routes.h"
#include "api/Services.h"
#include "itch/Itch.h"
#include "itch/ItchKeyless.h"
#include "library/SourceRegistry.h"

namespace mira::api {
namespace {
using httplib::Request;
using httplib::Response;
using nlohmann::json;

void SendDone(Response& res, const Result<void>& result) {
  if (!result) {
    const bool unknown = result.error().code == "unknown_download";
    return SendError(res, unknown ? 404 : 409, result.error());
  }
  SendJson(res, json::object());
}

// The itch.io game pages `links` are, when every one is one: those install as games.
std::vector<itch::PageRef> ItchPages(const std::vector<std::string>& links) {
  std::vector<itch::PageRef> pages;
  for (const std::string& link : links) {
    const auto page = link.contains(".itch.io/") ? itch::ParsePageRef(link) : std::nullopt;
    if (!page) return {};
    pages.push_back(*page);
  }
  return pages;
}

// What a free itch.io game downloads: its Linux build, else its Windows one, else one for no
// system.
const itch::KeylessUpload* BestUpload(const itch::FreePage& page) {
  for (const bool linux_build : {true, false}) {
    for (const itch::KeylessUpload& upload : page.uploads)
      if (linux_build ? upload.on_linux : upload.on_windows) return &upload;
  }
  // One not marked for any system often holds a build for each.
  const auto unmarked = std::ranges::find_if(page.uploads, [](const itch::KeylessUpload& upload) {
    return !upload.on_linux && !upload.on_windows && !upload.on_mac;
  });
  return unmarked == page.uploads.end() ? nullptr : &*unmarked;
}

// Free itch.io games: through the itch.io account when signed in (listed under itch.io), else
// downloaded without one, as any link is.
void AddItchGames(Services& s, const Request& req, Response& res,
                  const std::vector<itch::PageRef>& pages, const std::string& name,
                  const std::string& folder) {
  library::ILibrarySource* source = library::FindSource("itch");
  if (source != nullptr && itch::Status(s.config).authenticated) {
    json added = json::array();
    for (const itch::PageRef& page : pages) {
      const auto game = itch::AddGameByLink(s.config, page.Url());
      if (!game) return SendError(res, 400, game.error());
      added.push_back(
          {{"source", "itch"}, {"ref", std::to_string(game->id)}, {"title", game->title}});
    }
    // One job per game; only the last answers the request.
    Response ignored;
    for (std::size_t i = 0; i < added.size(); ++i) {
      StartLibraryInstall(s, req, i + 1 == added.size() ? res : ignored, *source, "itch",
                          added[i]["ref"].get<std::string>(), /*is_update=*/false);
    }
    return;
  }
  std::vector<std::string> links;
  std::string title;
  for (const itch::PageRef& page : pages) {
    const auto free = itch::ReadFreePage(page);
    if (!free) return SendError(res, 400, free.error());
    const itch::KeylessUpload* upload = BestUpload(*free);
    if (upload == nullptr) {
      return SendError(res, 400, "itch_no_downloads",
                       free->title + " has no Linux or Windows download" +
                           (free->web_player.empty() ? "" : "; it plays in a browser on itch.io"));
    }
    const auto url = itch::KeylessDownloadUrl(page, upload->id);
    if (!url) return SendError(res, 400, url.error());
    links.push_back(*url);
    if (title.empty()) title = free->title;
  }
  const auto added = s.downloads.Add(name.empty() ? title : name, links, {}, folder);
  if (!added) return SendError(res, StatusFor(added.error()), added.error());
  SendJson(res, *added, 201);
}

}  // namespace

void RegisterDownloadRoutes(Router& http, Services& s) {
  http.Get("/v1/downloads", [&s](const Request&, Response& res) {
    json list = s.downloads.List();
    if (list.is_array())
      std::erase_if(list.get_ref<json::array_t&>(), [&](const json& item) {
        return item.is_object() && s.Conceals(item.value("game_id", std::string()));
      });
    SendJson(res, list);
  });

  http.Get("/v1/downloads/passwords",
           [&s](const Request&, Response& res) { SendJson(res, s.downloads.Passwords()); });

  http.Put("/v1/downloads/passwords", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"passwords": ["..."]})");
    if (!body) return;
    const auto passwords = StringList(*body, "passwords");
    if (!passwords)
      return SendError(res, 400, "invalid_body", "passwords must be a list of strings");
    SendDone(res, s.downloads.SetPasswords(*passwords));
  });

  http.Post("/v1/downloads/check", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"links": ["..."]})");
    if (!body) return;
    const auto links = StringList(*body, "links");
    if (!links) return SendError(res, 400, "invalid_body", "links must be a list of strings");
    if (const auto pages = ItchPages(*links); !pages.empty()) {
      json files = json::array();
      for (const itch::PageRef& page : pages) {
        const auto free = itch::ReadFreePage(page);
        if (!free) return SendError(res, 400, free.error());
        files.push_back({{"name", free->title}, {"size", 0}, {"source", "itch.io"}});
      }
      return SendJson(res, json{{"files", files}});
    }
    const auto checked = s.downloads.Check(*links);
    if (!checked) return SendError(res, 400, checked.error());
    SendJson(res, *checked);
  });

  http.Post("/v1/downloads", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(
        req, res, R"({"name"?: "...", "links": ["..."], "password"?: "...", "folder"?: "..."})");
    if (!body) return;
    const auto links = StringList(*body, "links");
    if (!links) return SendError(res, 400, "invalid_body", "links must be a list of strings");
    if (const auto pages = ItchPages(*links); !pages.empty()) {
      return AddItchGames(s, req, res, pages, body->value("name", std::string()),
                          body->value("folder", std::string()));
    }
    const auto added = s.downloads.Add(body->value("name", std::string()), *links,
                                       body->value("password", std::string()),
                                       body->value("folder", std::string()));
    if (!added) return SendError(res, StatusFor(added.error()), added.error());
    SendJson(res, *added, 201);
  });

  http.Post(R"(/v1/downloads/([^/]+)/pause)", [&s](const Request& req, Response& res) {
    SendDone(res, s.downloads.Pause(req.matches[1]));
  });
  http.Post(R"(/v1/downloads/([^/]+)/resume)", [&s](const Request& req, Response& res) {
    SendDone(res, s.downloads.Resume(req.matches[1]));
  });
  http.Post(R"(/v1/downloads/([^/]+)/retry)", [&s](const Request& req, Response& res) {
    SendDone(res, s.downloads.Retry(req.matches[1]));
  });
  http.Post(R"(/v1/downloads/([^/]+)/service)", [&s](const Request& req, Response& res) {
    SendDone(res, s.downloads.UseService(req.matches[1]));
  });
  http.Post(R"(/v1/downloads/([^/]+)/front)", [&s](const Request& req, Response& res) {
    SendDone(res, s.downloads.MoveToFront(req.matches[1]));
  });
  http.Post(R"(/v1/downloads/([^/]+)/password)", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"password": "..."})");
    if (!body) return;
    const std::string password = body->value("password", std::string());
    if (password.empty()) return SendError(res, 400, "invalid_password", "enter a password");
    SendDone(res, s.downloads.SubmitPassword(req.matches[1], password));
  });
  http.Patch(R"(/v1/downloads/([^/]+))", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"name"?: "...", "destination"?: "..."})");
    if (!body) return;
    const auto text = [&](const char* key) -> std::optional<std::string> {
      if (!body->contains(key) || !(*body)[key].is_string()) return std::nullopt;
      return (*body)[key].get<std::string>();
    };
    SendDone(res, s.downloads.Edit(req.matches[1], text("name"), text("destination")));
  });
  http.Delete(R"(/v1/downloads/([^/]+))", [&s](const Request& req, Response& res) {
    SendDone(res, s.downloads.Remove(req.matches[1]));
  });
}

}  // namespace mira::api
