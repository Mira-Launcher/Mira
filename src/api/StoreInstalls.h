#pragma once

#include <cstdint>
#include <json.hpp>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "store/GameStore.h"

namespace mira::api {

// The store installs and updates mirad hasn't finished, kept in the state DB until they finish,
// fail or are cancelled.
class StoreInstalls {
 public:
  struct Install {
    std::string source;
    std::string ref;
    bool update = false;
    int tries = 0;  // starts in a row that mirad didn't live to end
  };
  // How a run that ended stands: still the title's own, paused, or replaced by a newer run or
  // forgotten meanwhile.
  enum class Standing { Current, Paused, Replaced };

  explicit StoreInstalls(store::GameStore& games);

  // Notes a run as under way and returns its number. Takes the place of a paused one.
  std::uint64_t Begin(const Install& install);
  Standing StandingOf(const Install& install, std::uint64_t run) const;
  // Forgets it, unless a newer run has taken over.
  void End(const Install& install, std::uint64_t run);
  // Marks it paused: it stays, for the user to resume.
  void Pause(const Install& install);
  bool IsPaused(const std::string& target) const;
  // Forgets a paused one, returning it.
  std::optional<Install> TakePaused(const std::string& target);
  std::vector<Install> Paused() const;
  // Those still noted as under way: at start, what the last mirad left unfinished.
  std::vector<Install> Unfinished() const;
  // mirad is quitting normally, which isn't a try that failed.
  void ForgetTries();

  static std::string Target(const Install& install) { return install.source + "-" + install.ref; }

 private:
  struct Entry {
    Install install;
    bool paused = false;
    std::uint64_t run = 0;  // 0 for one read from the DB
  };
  std::vector<Install> List(bool paused) const;
  void Save();

  store::GameStore& games_;
  mutable std::mutex mutex_;
  std::map<std::string, Entry> entries_;
  std::uint64_t runs_ = 0;
};

}  // namespace mira::api
