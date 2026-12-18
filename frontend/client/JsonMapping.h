#pragma once

#include <cstdint>
#include <json.hpp>
#include <map>
#include <string>
#include <vector>

#include "Types.h"

// Conversions between mirad's JSON and the structs in Types.h.
// Not in the endpoints because these are meanings, not I/O.
namespace mira_gui::mapping {

// Typed reads that never throw: a missing, null or wrong-typed key gives the fallback.
inline std::string Str(const nlohmann::json& object, const char* key, std::string fallback = "") {
  if (!object.is_object()) return fallback;
  const auto it = object.find(key);
  return (it != object.end() && it->is_string()) ? it->get<std::string>() : fallback;
}

// The string items of the key's array; anything else gives none.
inline std::vector<std::string> Strings(const nlohmann::json& object, const char* key) {
  std::vector<std::string> out;
  if (!object.is_object()) return out;
  const auto it = object.find(key);
  if (it == object.end() || !it->is_array()) return out;
  for (const nlohmann::json& item : *it)
    if (item.is_string()) out.push_back(item.get<std::string>());
  return out;
}

inline int Int(const nlohmann::json& object, const char* key, int fallback = 0) {
  if (!object.is_object()) return fallback;
  const auto it = object.find(key);
  return (it != object.end() && it->is_number_integer()) ? it->get<int>() : fallback;
}

inline std::int64_t Int64(const nlohmann::json& object, const char* key,
                          std::int64_t fallback = 0) {
  if (!object.is_object()) return fallback;
  const auto it = object.find(key);
  return (it != object.end() && it->is_number_integer()) ? it->get<std::int64_t>() : fallback;
}

inline double Double(const nlohmann::json& object, const char* key, double fallback = 0) {
  if (!object.is_object()) return fallback;
  const auto it = object.find(key);
  return (it != object.end() && it->is_number()) ? it->get<double>() : fallback;
}

inline bool Bool(const nlohmann::json& object, const char* key, bool fallback = false) {
  if (!object.is_object()) return fallback;
  const auto it = object.find(key);
  return (it != object.end() && it->is_boolean()) ? it->get<bool>() : fallback;
}

// An error object: {"code", "message", "hint"?, "fix"?} as in mirad's error
// envelope, or the same fields on a failure event (with "error" for the message).
ApiError ToApiError(const nlohmann::json& error);

GameSummary ToGameSummary(const nlohmann::json& entry);
GameLaunch ToGameLaunch(const nlohmann::json& entry);  // from a game record's `launch`
nlohmann::json ToJson(const GameLaunch& launch);
// One of GET /v1/library/unclear's moves, or a library.move_unclear event's payload.
UnclearMove ToUnclearMove(const nlohmann::json& entry);
// One of GET /v1/library/drops' drops, or a library.drop_unclear event's payload.
UnclearDrop ToUnclearDrop(const nlohmann::json& entry);
FoundArchive ToFoundArchive(const nlohmann::json& entry);
nlohmann::json FromSetupChoices(const SetupChoices& choices);
// A record's or art event's `art`; unset when it has none.
std::optional<ArtVersions> ToArtVersions(const nlohmann::json& entry);
GameDetail ToGameDetail(const nlohmann::json& entry);
// GET /v1/games/{id}/installer's reply; ok is left to the caller.
InstallerInfoResult ToInstallerInfo(const nlohmann::json& entry);
// GET /v1/games/{id}/saves' reply; ok is left to the caller.
SavesResult ToSaves(const nlohmann::json& entry);
ArtCandidate ToArtCandidate(const nlohmann::json& item);
// `reply[key]`'s [{"id", "error"}] entries, as batch endpoints and jobs report failures.
std::vector<GameFailure> ToGameFailures(const nlohmann::json& reply, const char* key);

// A settings value as text: a string as is, anything else (an array included) as JSON.
std::string ToDisplayString(const nlohmann::json& value);

// Flattens GET /v1/config's nested document to the dotted keys Schema
// entries use, skipping the opaque `frontend` table; a secret in `secrets_set` reads as
// kSecretSaved
void FlattenConfig(const nlohmann::json& node, const std::string& prefix,
                   std::map<std::string, std::string>& out);

// The flat JSON merge patch that turns object `before` into `after`: changed keys, and null for
// removed ones.
nlohmann::json MergePatchBetween(const nlohmann::json& before, const nlohmann::json& after);

// A list setting's text (ToDisplayString of an array) as its items, and back.
std::vector<std::string> ParseListText(const std::string& text);
std::string ListText(const std::vector<std::string>& items);

// Converts edited display text back to the JSON kind its schema `type`
// calls for. Falls back to sending raw text for a malformed number.
nlohmann::json TypedValueFromText(const std::string& type, const std::string& value);

// Expands a dotted key into nested objects inside `document`, assigning
// `value` at the leaf, which is the shape PATCH /v1/config takes.
void AssignDottedKey(nlohmann::json& document, const std::string& dotted_key,
                     const nlohmann::json& value);

}  // namespace mira_gui::mapping
