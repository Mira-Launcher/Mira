#include <httplib.h>

#include "api/Http.h"
#include "api/Routes.h"
#include "api/Services.h"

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
    const auto added = s.downloads.Add(body->value("name", std::string()), *links,
                                       body->value("password", std::string()),
                                       body->value("folder", std::string()));
    if (!added) return SendError(res, 400, added.error());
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
  http.Delete(R"(/v1/downloads/([^/]+))", [&s](const Request& req, Response& res) {
    SendDone(res, s.downloads.Remove(req.matches[1]));
  });
}

}  // namespace mira::api
