#include "amazon/AmazonImporter.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <json.hpp>
#include <map>

#include "amazon/Nile.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/Strings.h"
#include "library/ImportSummary.h"
#include "library/PrefixNaming.h"
#include "runner/RunnerRegistry.h"

namespace mira::amazon {
namespace {
namespace fs = std::filesystem;
using nlohmann::json;

std::string ForwardSlashes(std::string path) {
  std::ranges::replace(path, '\\', '/');
  return path;
}

}  // namespace

AmazonImporter::AmazonImporter(config::Config& config, store::GameStore& games,
                               api::EventBus& events)
    : config_(config), games_(games), events_(events) {}

Result<library::ImportSummary> AmazonImporter::Import() {
  library::ImportSummary summary;
  if (!games_.SourceEnabled("amazon")) return summary;
  const json installed = ReadNileFile("installed.json");
  if (!installed.is_array()) return summary;  // nothing installed yet
  const json library = ReadNileFile("library.json");
  std::map<std::string, const json*> owned_by_id;
  if (library.is_array()) {
    for (const json& item : library) {
      if (item.is_object() && item.contains("product")) {
        owned_by_id.try_emplace(core::JsonString(item["product"], "id"), &item);
      }
    }
  }

  for (const json& entry : installed) {
    const std::string product_id = core::JsonString(entry, "id");
    const fs::path path = core::JsonString(entry, "path");
    std::error_code ec;
    if (product_id.empty()) continue;
    if (!fs::is_directory(path, ec)) {
      // Moved by hand: nile still lists it, so the row goes Missing (to Locate) not uninstalled.
      if (games_.Find("amazon-" + product_id)) summary.listed.insert("amazon-" + product_id);
      continue;
    }

    static const json kNone = json::object();
    const auto found = owned_by_id.find(product_id);
    const json& owned = found != owned_by_id.end() ? *found->second : kNone;
    const json product = owned.contains("product") ? owned["product"] : json::object();

    // fuel.json is what `nile launch` runs: Main.Command relative to the
    // install, plus Args and an optional working directory.
    std::ifstream fuel_file(path / "fuel.json");
    const json fuel = json::parse(fuel_file, nullptr, false, true);
    const json main = fuel.is_object() && fuel.contains("Main") ? fuel["Main"] : json::object();
    const std::string command = ForwardSlashes(core::JsonString(main, "Command"));

    const std::string id = "amazon-" + product_id;
    if (!library::AdoptGameAt(config_, games_, events_, id, path.string())) continue;
    const auto existing = games_.Find(id);
    model::Game game = existing.value_or(model::Game{});
    game.id = id;
    game.source = "amazon";
    game.source_ref = product_id;
    // A name the user gave it stays; the folder name it fell back to doesn't.
    if ((!existing || existing->name.empty() || existing->name == path.filename().string()) &&
        product.contains("title") && product["title"].is_string()) {
      game.name = product["title"].get<std::string>();
    } else if (game.name.empty()) {
      game.name = path.filename().string();
    }
    game.install_path = path.string();
    // Keep a picked exe while it still exists, as EpicImporter does.
    std::error_code exe_ec;
    const bool own_exe =
        existing && !existing->exe_path.empty() && fs::exists(path / existing->exe_path, exe_ec);
    if (!own_exe) game.exe_path = command;
    if (const json args = main.contains("Args") ? main["Args"] : json::array(); args.is_array()) {
      std::vector<std::string> list;
      for (const json& arg : args) {
        if (arg.is_string()) list.push_back(arg.get<std::string>());
      }
      // Follows Nile's args unless the user changed them.
      const std::string nile_args = strings::JoinArgs(list);
      if (game.args.empty() || game.args == core::JsonString(game.runner_config, "nile_args"))
        game.args = nile_args;
      game.runner_config["nile_args"] = nile_args;
    }
    game.working_dir =
        main.contains("WorkingSubdirOverride") && main["WorkingSubdirOverride"].is_string()
            ? ForwardSlashes(main["WorkingSubdirOverride"].get<std::string>())
            : "";
    // One set native by hand stays native.
    if (!existing || existing->platform == model::Platform::Unknown)
      game.platform = model::Platform::Windows;
    const fs::path sdk = NileConfigDir() / "SDK" / "Amazon Games Services";
    game.env["FUEL_DIR"] = (sdk / "Legacy").string();
    game.env["AMAZON_GAMES_SDK_PATH"] = (sdk / "AmazonGamesSDK").string();
    // Kept while the library doesn't list it (signed out, or no longer owned).
    if (const std::string id = core::JsonString(owned, "id"); !id.empty())
      game.env["AMAZON_GAMES_FUEL_ENTITLEMENT_ID"] = id;
    if (const std::string sku = core::JsonString(product, "sku"); !sku.empty())
      game.env["AMAZON_GAMES_FUEL_PRODUCT_SKU"] = sku;
    game.runner_config["store"] = "amazon";
    game.last_error.clear();
    game.updated_at = model::NowSeconds();
    if (!existing) game.created_at = game.updated_at;

    if (game.exe_path.empty()) {
      game.status = model::GameStatus::NotSetUp;
      game.last_error = "no fuel.json launch command in this install";
    } else {
      const runner::RunnerRegistry provisioner(config_);
      library::ProvisionOnImport(game, existing, config_, games_, provisioner);
    }

    library::SaveImported(summary, events_, games_, existing, game, "amazon");
  }
  summary.lists_installed = true;
  return summary;
}

}  // namespace mira::amazon
