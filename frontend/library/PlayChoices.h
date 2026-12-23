#pragma once

#include <QString>
#include <string>
#include <vector>

#include "../client/Types.h"

namespace mira_gui {

// The option that streams the game from the computer in stream.server.
inline constexpr char kStreamOption[] = "@stream";

// One thing to start: a launch option's id ("game" for the game's own program, or kStreamOption)
// and its label.
struct PlayChoice {
  std::string option;
  QString label;
};

// What Play offers: the default first, then the game's own program and its other play options. Only
// the default when its launch says so, unless `all`. Streaming comes first when Play streams the
// game, last otherwise, and alone when the game isn't installed here.
std::vector<PlayChoice> PlayChoices(const GameSummary& game, bool all);
// Its tool options, which open by themselves.
std::vector<PlayChoice> ToolChoices(const GameSummary& game);
// Where a game that's only on the server is: "On desk", or that desk can't be reached.
QString ServerLine(const GameSummary& game);

}  // namespace mira_gui
