#include "api/StoreInstalls.h"

#include <utility>

#include "core/Json.h"
#include "core/Log.h"

namespace mira::api {
namespace {
using nlohmann::json;
constexpr const char* kKey = "installs.paused";  // named when only paused ones were kept
}  // namespace

StoreInstalls::StoreInstalls(store::GameStore& games) : games_(games) {
  const json kept = json::parse(games_.Secret(kKey), nullptr, false);
  if (!kept.is_object()) return;
  for (const auto& [target, saved] : kept.items()) {
    if (!saved.is_object()) continue;
    entries_[target] = {.install = {.source = core::JsonString(saved, "source"),
                                    .ref = core::JsonString(saved, "ref"),
                                    .update = core::JsonBool(saved, "update"),
                                    .tries = static_cast<int>(core::JsonInt(saved, "tries"))},
                        .paused = !core::JsonBool(saved, "running")};
  }
}

std::uint64_t StoreInstalls::Begin(const Install& install) {
  const std::lock_guard lock(mutex_);
  entries_[Target(install)] = {.install = install, .run = ++runs_};
  Save();
  return runs_;
}

StoreInstalls::Standing StoreInstalls::StandingOf(const Install& install, std::uint64_t run) const {
  const std::lock_guard lock(mutex_);
  const auto it = entries_.find(Target(install));
  if (it == entries_.end() || it->second.run != run) return Standing::Replaced;
  return it->second.paused ? Standing::Paused : Standing::Current;
}

void StoreInstalls::End(const Install& install, std::uint64_t run) {
  const std::lock_guard lock(mutex_);
  const auto it = entries_.find(Target(install));
  if (it == entries_.end() || it->second.run != run) return;
  entries_.erase(it);
  Save();
}

void StoreInstalls::Pause(const Install& install) {
  const std::lock_guard lock(mutex_);
  Entry& entry = entries_[Target(install)];
  entry.install = install;
  entry.install.tries = 0;
  entry.paused = true;
  Save();
}

bool StoreInstalls::IsPaused(const std::string& target) const {
  const std::lock_guard lock(mutex_);
  const auto it = entries_.find(target);
  return it != entries_.end() && it->second.paused;
}

std::optional<StoreInstalls::Install> StoreInstalls::TakePaused(const std::string& target) {
  const std::lock_guard lock(mutex_);
  const auto it = entries_.find(target);
  if (it == entries_.end() || !it->second.paused) return std::nullopt;
  Install install = std::move(it->second.install);
  entries_.erase(it);
  Save();
  return install;
}

std::vector<StoreInstalls::Install> StoreInstalls::Paused() const {
  return List(true);
}

std::vector<StoreInstalls::Install> StoreInstalls::Unfinished() const {
  return List(false);
}

std::vector<StoreInstalls::Install> StoreInstalls::List(bool paused) const {
  const std::lock_guard lock(mutex_);
  std::vector<Install> out;
  for (const auto& [target, entry] : entries_)
    if (entry.paused == paused) out.push_back(entry.install);
  return out;
}

void StoreInstalls::ForgetTries() {
  const std::lock_guard lock(mutex_);
  bool changed = false;
  for (auto& [target, entry] : entries_)
    if (std::exchange(entry.install.tries, 0) != 0) changed = true;
  if (changed) Save();
}

void StoreInstalls::Save() {
  json saved = json::object();
  for (const auto& [target, entry] : entries_) {
    saved[target] = {{"source", entry.install.source},
                     {"ref", entry.install.ref},
                     {"update", entry.install.update},
                     {"running", !entry.paused},
                     {"tries", entry.install.tries}};
  }
  if (auto done = games_.SetSecret(kKey, core::Dump(saved)); !done)
    log::Warn("couldn't save the store installs under way: {}", done.error().message);
}

}  // namespace mira::api
