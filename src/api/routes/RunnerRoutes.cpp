#include <httplib.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <set>

#include "api/Http.h"
#include "api/Routes.h"
#include "api/Services.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "library/SafeFs.h"
#include "library/SourceRemoval.h"
#include "runner/Downloader.h"
#include "runner/ProtonRunner.h"
#include "runner/RunnerRegistry.h"
#include "runner/RunnerUpdates.h"
#include "runner/Winetricks.h"
#include "saves/remote/Rclone.h"
#include "voice/Voice.h"

namespace mira::api {
namespace {
using httplib::Request;
using httplib::Response;
using nlohmann::json;
}  // namespace

void RegisterRunnerRoutes(Router& http, Services& s) {
  // --- runners --------------------------------------------------------------

  http.Get("/v1/runners", [&s](const Request&, Response& res) {
    const runner::RunnerRegistry registry(s.config);
    json out = json::array();
    for (const model::RunnerBuild& build : runner::InAutoOrder(s.config, registry.DiscoverAll())) {
      json entry = model::ToJson(build);
      entry["label"] = runner::BuildLabel(build.kind, build.release);
      if (build.kind == "proton" || build.kind == "wine") {
        const std::filesystem::path dir = runner::BuildDir(build);
        entry["removable"] = paths::IsWithin(dir, runner::RunnerRoots(s.config, build.kind));
        const auto family =
            runner::FamilyOfBuild(s.config, build.kind, build.release, dir.filename().string());
        entry["source"] = family ? family->id : "";
      }
      out.push_back(std::move(entry));
    }
    SendJson(res, std::move(out));
  });

  http.Get("/v1/runners/sources", [&s](const Request& req, Response& res) {
    const std::string kind = Param(req, "kind");
    json out = json::array();
    for (const runner::RunnerFamily& family : runner::Families(s.config, kind)) {
      out.push_back({{"id", family.id}, {"kind", family.kind}, {"label", family.label}});
    }
    SendJson(res, std::move(out));
  });

  http.Get("/v1/runners/catalog", [&s](const Request& req, Response& res) {
    const std::string kind = Param(req, "kind", "proton");
    auto family = runner::FamilyFor(s.config, kind, Param(req, "source"));
    if (!family) return SendError(res, 404, family.error());
    auto releases = runner::ListFamilyReleases(*family, /*every=*/true);
    if (!releases) return SendError(res, 502, releases.error());
    const runner::RunnerRegistry registry(s.config);
    const std::vector<model::RunnerBuild> installed = runner::BuildsOfKind(registry, kind);
    json out = json::array();
    for (const auto& r : *releases) {
      out.push_back({{"tag", r.tag},
                     {"name", runner::ReleaseName(kind, r)},
                     {"label", runner::BuildLabel(kind, runner::ReleaseName(kind, r))},
                     {"source", family->id},
                     {"asset_name", r.asset_name},
                     {"size_bytes", r.size_bytes},
                     {"published_at", r.published_at},
                     {"has_checksum", !r.checksum_url.empty()},
                     {"installed", runner::HasInstalled(installed, r)}});
    }
    SendJson(res, std::move(out));
  });

  http.Post("/v1/runners/download", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape =
        R"({"kind": "proton"|"wine", "tag": "...", "source": "<optional source id>"})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const json& b = *body;
    if (!b.contains("kind") || !b.contains("tag")) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    const std::string kind = b["kind"];
    const std::string tag = b["tag"];
    auto family = runner::FamilyFor(s.config, kind, b.value("source", std::string()), tag);
    if (!family) return SendError(res, 404, family.error());

    auto releases = runner::ListFamilyReleases(*family, /*every=*/true);
    if (!releases) return SendError(res, 502, releases.error());
    const auto match = std::ranges::find(*releases, tag, &runner::ReleaseAsset::tag);
    if (match == releases->end()) {
      return SendError(res, 404, "release_not_found",
                       std::format("no {} release tagged \"{}\"", family->label, tag));
    }
    s.InstallRunner(req, res, kind, family->id, *match, /*replacing=*/"");
  });

  // Only removable builds; the distro updates its own packages.
  http.Get("/v1/runners/updates", [&s](const Request&, Response& res) {
    const runner::RunnerRegistry registry(s.config);
    json out = json::array();
    for (const auto& update : runner::FindRunnerUpdates(s.config, registry)) {
      out.push_back(
          {{"reference", update.build.Reference()},
           {"source", update.family.id},
           {"tag", update.latest.tag},
           {"name", runner::ReleaseName(update.build.kind, update.latest)},
           {"label", runner::BuildLabel(update.build.kind,
                                        runner::ReleaseName(update.build.kind, update.latest))}});
    }
    SendJson(res, std::move(out));
  });

  http.Post("/v1/runners/update", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"reference": "kind:name", "games"?: ["id"]})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const json& b = *body;
    const bool games_ok =
        !b.contains("games") ||
        (b["games"].is_array() &&
         std::ranges::all_of(b["games"], [](const json& id) { return id.is_string(); }));
    if (!b.contains("reference") || !b["reference"].is_string() || !games_ok) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    std::set<std::string> also_move;
    for (const json& id : b.value("games", json::array())) also_move.insert(id.get<std::string>());
    const std::string reference = b["reference"];
    const runner::RunnerRegistry registry(s.config);
    for (const auto& update : runner::FindRunnerUpdates(s.config, registry)) {
      if (update.build.Reference() != reference) continue;
      return s.InstallRunner(req, res, update.build.kind, update.family.id, update.latest,
                             reference, std::move(also_move));
    }
    SendError(res, 409, "no_update", std::format("no newer release for \"{}\"", reference));
  });

  // The games set to a build, and whether Mira picked it for them ("auto") or the user ("user").
  http.Get(R"(/v1/runners/([^:/]+):([^/]+)/games)", [&s](const Request& req, Response& res) {
    const std::string reference = std::string(req.matches[1]) + ":" + std::string(req.matches[2]);
    json out = json::array();
    for (const model::Game& game : s.games.All()) {
      if (game.runner_ref != reference) continue;
      out.push_back(
          {{"id", game.id},
           {"name", game.name},
           {"picked", game.runner_config.contains(runner::kAutoPicked) ? "auto" : "user"}});
    }
    SendJson(res, std::move(out));
  });

  http.Get("/v1/runners/tools", [](const Request&, Response& res) {
    const std::string umu = runner::UmuRunPath();
    const std::string winetricks = runner::WinetricksPath();
    SendJson(
        res,
        json::array({
            {{"id", "umu"},
             {"label", "umu-launcher"},
             {"installed", !umu.empty()},
             {"path", umu},
             {"doc", "Runs Proton builds outside Steam. Without it no Proton build can be used."}},
            {{"id", "winetricks"},
             {"label", "winetricks"},
             {"installed", !winetricks.empty()},
             {"path", winetricks},
             {"doc", "Installs runtimes and fixes into a game's prefix."}},
        }));
  });

  http.Post(R"(/v1/runners/tools/(umu|winetricks|rclone|whisper)/setup)", [&s](const Request& req,
                                                                               Response& res) {
    const std::string id = req.matches[1];
    s.StartJob(
        req, res, "setup", id, id == "whisper" ? "Setting up voice typing" : "Setting up " + id,
        [&s, id](JobRegistry::Progress& progress) -> Result<json> {
          s.events.Publish(id + ".setup.started", json::object());  // only once a job runs
          Result<void> installed;
          if (id == "umu") {
            const auto releases = runner::ListReleases(s.config, "umu");
            if (!releases) {
              installed = std::unexpected(releases.error());
            } else if (releases->empty()) {
              installed = Err("no_release_found", "no umu-launcher release found");
            } else if (auto path =
                           runner::InstallToolBinary(s.config, "umu", releases->front(), "umu-run");
                       !path) {
              installed = std::unexpected(path.error());
            }
          } else if (id == "rclone") {
            installed = saves::remote::InstallRclone(s.config);
          } else if (id == "whisper") {
            // Set up again once it's there: whisper.cpp's newest build, keeping the model.
            installed = voice::SetUp(s.config, !voice::ManagedServerPath(s.config).empty(),
                                     [&progress](int percent, const std::string& message) {
                                       progress.Report(percent, 100, message);
                                     });
          } else {
            installed = runner::InstallWinetricks();
          }
          if (!installed) {
            log::Error("{} install failed: {}", id, installed.error().message);
            s.events.Publish(id + ".setup.failed", FailedEvent(json::object(), installed.error()));
            return std::unexpected(installed.error());
          }
          s.events.Publish(id + ".setup.finished", json::object());
          return json{{"id", id}};
        },
        &s.operations);
  });

  http.Get(R"(/v1/runners/([^/]+)/schema)", [&s](const Request& req, Response& res) {
    const runner::RunnerRegistry registry(s.config);
    const runner::IRunner* found = registry.FindByKind(req.matches[1]);
    if (!found) return SendError(res, 404, "unknown_runner_kind", "no runner of that kind");
    SendJson(res, found->SettingsSchema());
  });

  // Only builds inside a search path can be removed, so the system wine can't be.
  http.Delete(R"(/v1/runners/([^:]+):(.+))", [&s](const Request& req, Response& res) {
    const std::string kind = req.matches[1];
    const std::string name = req.matches[2];
    if (name == "auto" || name == "latest") {
      return SendError(res, 400, "invalid_reference",
                       "name a concrete build, not \"auto\"/\"latest\"");
    }

    const runner::RunnerRegistry registry(s.config);
    auto resolved = registry.Resolve(kind + ":" + name);
    if (!resolved) return SendError(res, 404, resolved.error());
    if (!resolved->build) {
      return SendError(res, 400, "not_a_build",
                       std::format("\"{}\" has no separate installed builds", kind));
    }

    // Not from under a running game, or one still preparing its launch. Its runner is resolved
    // again here, as the launch did.
    const std::filesystem::path build_dir = runner::BuildDir(*resolved->build);
    std::string users;
    for (const model::Game& game : s.games.All()) {
      if (!s.supervisor.IsRunning(game.id) && s.supervisor.ReservedFor(game.id) != "launched")
        continue;
      const auto used = registry.Resolve(registry.ResolveRef(game));
      if (!used || !used->build || runner::BuildDir(*used->build) != build_dir) continue;
      users += (users.empty() ? "" : ", ") + game.name;
    }
    if (!users.empty()) {
      return SendError(res, 409, "runner_in_use",
                       std::format("{} is in use by {}, which is running", name, users));
    }

    if (auto deleted = library::safefs::Delete(build_dir, runner::RunnerRoots(s.config, kind));
        !deleted) {
      // A partly deleted build is still listed, so lists re-read what is left.
      s.events.Publish("runners.removed", {{"kind", kind}, {"name", name}});
      return SendError(res, StatusFor(deleted.error()), deleted.error());
    }
    s.events.Publish("runners.removed", {{"kind", kind}, {"name", name}});
    s.RepointRemovedRunners();
    SendJson(res, json::object());
  });
}

}  // namespace mira::api
