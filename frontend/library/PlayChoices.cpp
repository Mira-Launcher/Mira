#include "PlayChoices.h"

#include <algorithm>

namespace mira_gui {

namespace {

std::vector<PlayChoice> ChoicesHere(const GameSummary& game, bool all) {
  std::vector<PlayChoice> choices = {{"game", RunVerb(game)}};
  for (const LaunchOption& option : game.launch.options) {
    if (option.mode == "play") choices.push_back({option.id, QString::fromStdString(option.name)});
  }
  const auto chosen = std::ranges::find(choices, game.launch.default_id, &PlayChoice::option);
  if (game.launch.default_id.empty() || chosen == choices.end()) return choices;
  std::rotate(choices.begin(), chosen, chosen + 1);
  choices[1].label = "Play directly";  // the game's own program, now behind the default
  if (game.launch.only && !all) choices.resize(1);
  return choices;
}

}  // namespace

std::vector<PlayChoice> PlayChoices(const GameSummary& game, bool all) {
  if (game.stream.server.empty()) return ChoicesHere(game, all);
  const PlayChoice stream{kStreamOption,
                          "Stream from " + QString::fromStdString(game.stream.server)};
  // A copy here that isn't set up, or whose files are gone, can't be played.
  if (game.stream.only || (game.status != "ready" && game.status != "updating")) return {stream};
  std::vector<PlayChoice> choices = ChoicesHere(game, all);
  for (PlayChoice& choice : choices)
    if (choice.option == "game") choice.label = QString(RunVerb(game)) + " here";
  choices.insert(game.stream.play ? choices.begin() : choices.end(), stream);
  return choices;
}

std::vector<PlayChoice> ToolChoices(const GameSummary& game) {
  std::vector<PlayChoice> tools;
  for (const LaunchOption& option : game.launch.options) {
    if (option.mode == "tool") tools.push_back({option.id, QString::fromStdString(option.name)});
  }
  return tools;
}

QString ServerLine(const GameSummary& game) {
  const QString server = QString::fromStdString(game.stream.server);
  return game.stream.reachable ? "On " + server : server + " can't be reached";
}

}  // namespace mira_gui
