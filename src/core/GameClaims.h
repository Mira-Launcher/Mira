#pragma once

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace mira {

// What each game is held for while its files or prefix change: a launch starting, a move, a
// delete, an installer, a prefix being set up. One registry, so every "is it busy" agrees.
class GameClaims {
 public:
  // Holds a game until destroyed.
  class Hold {
   public:
    Hold(Hold&& other) noexcept
        : claims_(std::exchange(other.claims_, nullptr)), id_(std::move(other.id_)) {}
    Hold& operator=(Hold&&) = delete;
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;
    ~Hold() {
      if (claims_ != nullptr) claims_->Release(id_);
    }

   private:
    friend class GameClaims;
    Hold(GameClaims& claims, std::string id) : claims_(&claims), id_(std::move(id)) {}
    GameClaims* claims_;
    std::string id_;
  };

  static GameClaims& Shared();

  // Empty when something else holds it. `purpose` says what for ("moved", "installed").
  std::optional<Hold> Take(const std::string& id, std::string purpose);
  // What holds it, or "".
  std::string HeldFor(const std::string& id) const;

 private:
  void Release(const std::string& id);

  mutable std::mutex mutex_;
  std::map<std::string, std::string> held_;
};

}  // namespace mira
