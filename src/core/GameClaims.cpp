#include "core/GameClaims.h"

namespace mira {

GameClaims& GameClaims::Shared() {
  static GameClaims claims;
  return claims;
}

std::optional<GameClaims::Hold> GameClaims::Take(const std::string& id, std::string purpose) {
  const std::lock_guard lock(mutex_);
  if (!held_.emplace(id, std::move(purpose)).second) return std::nullopt;
  return Hold(*this, id);
}

std::string GameClaims::HeldFor(const std::string& id) const {
  const std::lock_guard lock(mutex_);
  const auto found = held_.find(id);
  return found != held_.end() ? found->second : std::string();
}

void GameClaims::Release(const std::string& id) {
  const std::lock_guard lock(mutex_);
  held_.erase(id);
}

}  // namespace mira
