#include <httplib.h>

#include "api/ErrorCodes.h"
#include "api/Http.h"
#include "api/Routes.h"
#include "api/Services.h"
#include "config/Schema.h"
#include "display/Display.h"
#include "runner/GameMode.h"
#include "stream/Moonlight.h"
#include "system/Packages.h"
#include "updates/Updates.h"

namespace mira::api {
namespace {
using httplib::Request;
using httplib::Response;
using nlohmann::json;

// The computers paired in Moonlight, as an enum; one value that says why when there are none.
// `saved` is offered even when it's no longer paired, so it shows and can be turned off.
void OfferComputers(json& entry, const std::string& saved) {
  stream::Setup setup = stream::ReadSetup();
  std::vector<std::string> labels = setup.computers;
  if (!saved.empty() && !std::ranges::contains(setup.computers, saved)) {
    setup.computers.push_back(saved);
    labels.push_back(saved + (setup.installed ? " (not paired)" : " (Moonlight isn't installed)"));
  }
  labels.insert(labels.begin(), !labels.empty()   ? "Off"
                                : setup.installed ? "No computer paired in Moonlight"
                                                  : "Moonlight isn't installed");
  setup.computers.insert(setup.computers.begin(), "");
  entry["one_of"] = setup.computers;
  entry["option_labels"] = labels;
}

}  // namespace

void RegisterConfigRoutes(Router& http, Services& s) {
  http.Get("/v1/operations", [&s](const Request&, Response& res) {
    SendJson(res, {{"operations", s.OperationsJson()}});
  });

  http.Get("/v1/jobs", [&s](const Request&, Response& res) {
    SendJson(res, {{"running", s.jobs.RunningCount()}, {"jobs", s.jobs.Running()}});
  });

  http.Get("/v1/jobs/([A-Za-z0-9_-]+)", [&s](const Request& req, Response& res) {
    const auto job = s.jobs.Find(req.matches[1].str());
    if (!job)
      return SendError(res, 404, codes::kJobNotFound, "no such job, or it finished too long ago");
    SendJson(res, *job);
  });

  http.Post("/v1/jobs/([A-Za-z0-9_-]+)/cancel", [&s](const Request& req, Response& res) {
    if (auto cancelled = s.jobs.Cancel(req.matches[1].str()); !cancelled) {
      return SendError(res, codes::StatusOf(cancelled.error().code, 409), cancelled.error());
    }
    SendJson(res, {{"status", "cancelling"}});
  });

  http.Get("/v1/health", [&s](const Request&, Response& res) {
    SendJson(res, {{"status", "ok"},
                   {"api", kApiVersion},
                   {"version", updates::BuiltVersion()},
                   {"commit", updates::BuiltCommit()},
                   {"settings_problems", s.config.LoadProblems()}});
  });

  // ?for=wine|winetricks|archives|performance|controllers|vulkan; every tool without it.
  http.Get("/v1/system/packages", [&s](const Request& req, Response& res) {
    const std::string feature = Param(req, "for");
    if (!feature.empty() && system::ToolsFor(feature).empty()) {
      return SendError(
          res, 400, "invalid_feature",
          "?for= must be core, wine, winetricks, archives, performance, controllers or vulkan");
    }
    const json report = system::Report(feature);
    system::RecordOffered(s.config.File().parent_path() / "offered-packages.json", feature, report);
    SendJson(res, report);
  });

  http.Get("/v1/gamemode/status", [](const Request&, Response& res) {
    SendJson(res, {{"installed", gamemode::IsInstalled()},
                   {"daemon_running", gamemode::IsDaemonRunning()}});
  });

  // The primary monitor, for a game's HDR and resolution settings.
  http.Get("/v1/display", [](const Request&, Response& res) {
    const std::optional<display::Output> output = display::Primary();
    if (!output) return SendJson(res, {{"supported", false}});
    SendJson(res, {{"supported", true},
                   {"output", output->name},
                   {"hdr", output->hdr.has_value()},
                   {"modes", display::ModeChoices(*output)}});
  });

  // --- settings -----------------------------------------------------------

  http.Get("/v1/config", [&s](const Request& req, Response& res) {
    json body = s.config.Document();
    // A secret reads as "" unless asked for, so a dump of the config (a client's log, a bug
    // report) never carries it; secrets_set says which are set.
    const bool reveal = BoolParam(req, "reveal");
    json set = json::array();
    for (const config::Entry& entry : config::Schema::Instance().Entries()) {
      const json::json_pointer pointer = config::Schema::Pointer(entry.key);
      if (!entry.is_secret || !body.contains(pointer)) continue;
      if (body[pointer].is_string() && !body[pointer].get<std::string>().empty())
        set.push_back(entry.key);
      if (!reveal) body[pointer] = "";
    }
    body["secrets_set"] = std::move(set);
    body["library_folders"] = config::LibraryRootTexts(s.config);
    body["frontend"] = s.config.FrontendSettings();
    SendJson(res, std::move(body));
  });

  http.Get("/v1/config/schema", [&s](const Request&, Response& res) {
    json entries = json::array();
    for (const config::Entry& entry : config::Schema::Instance().Entries()) {
      entries.push_back({
          {"key", entry.key},
          {"label", entry.label},
          {"type", config::ToString(entry.type)},
          {"default", entry.default_value},
          {"scope", config::ToString(entry.scope)},
          {"doc", entry.doc},
          {"category", entry.category},
          {"group", entry.group},
          {"group_label", entry.group_label},
      });
      // Present only when there's a shape to describe.
      if (!entry.constraint.one_of.empty()) entries.back()["one_of"] = entry.constraint.one_of;
      if (entry.key == "stream.server")
        OfferComputers(entries.back(), s.config.GetString("stream.server"));
      for (const config::Choice& choice : entry.constraint.choices) {
        json item = {{"value", choice.value}, {"label", choice.label}, {"doc", choice.doc}};
        if (!choice.pair.empty()) item["pair"] = choice.pair;
        if (choice.needs_pair) item["needs_pair"] = true;
        entries.back()["choices"].push_back(std::move(item));
      }
      if (!entry.shown_in.empty()) entries.back()["shown_in"] = entry.shown_in;
      if (!entry.paired_key.empty()) entries.back()["paired_key"] = entry.paired_key;
      if (!entry.constraint.option_labels.empty())
        entries.back()["option_labels"] = entry.constraint.option_labels;
      if (!entry.unit.empty()) entries.back()["unit"] = entry.unit;
      if (!entry.zero_text.empty()) entries.back()["zero_text"] = entry.zero_text;
      if (!entry.warning.empty()) entries.back()["warning"] = entry.warning;
      if (!entry.item.empty()) {
        entries.back()["item"] = entry.item;
        entries.back()["item_label"] = entry.item_label;
      }
      if (!entry.applies.Empty()) {
        json& applies = entries.back()["applies_to"] = json::object();
        const auto list = [&](const char* name, const std::vector<std::string>& values) {
          if (!values.empty()) applies[name] = values;
        };
        list("sources", entry.applies.sources);
        list("except_sources", entry.applies.except_sources);
        list("platforms", entry.applies.platforms);
        list("runners", entry.applies.runners);
      }
      if (!entry.depends_on.Empty()) {
        json& depends = entries.back()["depends_on"] = {{"key", entry.depends_on.key}};
        if (!entry.depends_on.value.is_null()) depends["value"] = entry.depends_on.value;
        if (entry.depends_on.fold) depends["fold"] = true;
      }
      if (entry.constraint.minimum) entries.back()["minimum"] = *entry.constraint.minimum;
      if (entry.constraint.maximum) entries.back()["maximum"] = *entry.constraint.maximum;
      if (!entry.game_doc.empty()) entries.back()["game_doc"] = entry.game_doc;
      if (entry.is_secret) entries.back()["is_secret"] = true;
      if (entry.is_runner_ref) entries.back()["is_runner_ref"] = true;
      if (!entry.runner_kinds.empty()) entries.back()["runner_kinds"] = entry.runner_kinds;
      if (!entry.link.empty()) entries.back()["link"] = entry.link;
      if (!entry.keywords.empty()) entries.back()["keywords"] = entry.keywords;
      if (entry.group_window) entries.back()["group_window"] = true;
      if (entry.group_resettable) entries.back()["group_resettable"] = true;
      if (entry.config_only) entries.back()["config_only"] = true;
      if (!entry.source.empty()) entries.back()["source"] = entry.source;
      if (entry.path != config::PathKind::None) {
        entries.back()["path"] = entry.path == config::PathKind::Folder ? "folder" : "file";
      }
    }
    SendJson(res, std::move(entries));
  });

  http.Patch("/v1/config", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, "a JSON object");
    if (!body) return;
    Result<void> result = s.config.Patch(*body);
    if (result) {
      std::vector<std::string> keys;
      for (const config::Entry& entry : config::Schema::Instance().Entries()) {
        if (body->contains(config::Schema::Pointer(entry.key))) keys.push_back(entry.key);
      }
      if (body->contains("frontend")) keys.push_back("frontend");
      s.SettingsChanged(keys);
    }
    SendResult(res, result);
  });

  http.Post("/v1/config/reset", [&s](const Request& req, Response& res) {
    Result<void> result;
    std::vector<std::string> keys;
    if (auto it = req.params.find("key"); it != req.params.end()) {
      result = s.config.Reset(it->second);
      keys.push_back(it->second);
    } else {
      result = s.config.ResetAll();
      for (const config::Entry& entry : config::Schema::Instance().Entries())
        keys.push_back(entry.key);
    }
    if (result) s.SettingsChanged(keys);
    SendResult(res, result);
  });
}

}  // namespace mira::api
