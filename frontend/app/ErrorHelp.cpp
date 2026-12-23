#include "ErrorHelp.h"

#include <QDesktopServices>
#include <QUrl>

namespace mira_gui::error_help {
namespace {

Navigator& Nav() {
  static Navigator navigator;
  return navigator;
}

}  // namespace

void SetNavigator(Navigator navigator) {
  Nav() = std::move(navigator);
}

std::optional<Action> ActionFor(const ApiError& error) {
  const Navigator& nav = Nav();
  const ErrorFix& fix = error.fix;
  if (error.code == ApiError::kUnreachable && nav.start_daemon)
    return Action{"Start mirad", nav.start_daemon};
  if (fix.kind == "setting" && nav.open_setting) {
    return Action{"Open settings",
                  [key = QString::fromStdString(fix.target)] { Nav().open_setting(key); }};
  }
  if (fix.kind == "packages" && nav.install_packages) {
    return Action{"Install packages", [feature = fix.target] { Nav().install_packages(feature); }};
  }
  if (fix.kind == "runners" && nav.open_runners) return Action{"Open Runners", nav.open_runners};
  if (fix.kind == "link" && !fix.target.empty()) {
    // Otherwise it's a game's page, where its download is.
    return Action{
        fix.step == "setup" ? "Open setup guide" : "Open download page",
        [url = QString::fromStdString(fix.target)] { QDesktopServices::openUrl(QUrl(url)); }};
  }
  // TorBox is the one download service.
  if (fix.kind == "download" && fix.step == "service" && nav.download_through_service) {
    return Action{"Route download through TorBox",
                  [id = fix.target] { Nav().download_through_service(id); }};
  }
  if (fix.kind == "source" && nav.open_source) {
    const QString name = nav.source_name ? nav.source_name(fix.target) : QString();
    if (name.isEmpty()) return std::nullopt;
    return Action{"Open " + name, [source = fix.target] { Nav().open_source(source); }};
  }
  if (fix.kind == "game" && fix.step == "log" && nav.view_log) {
    return Action{"View log", [id = fix.target] { Nav().view_log(id); }};
  }
  if (fix.kind == "game" && fix.step == "saves" && nav.open_game_saves) {
    return Action{"Open saves", [id = fix.target] { Nav().open_game_saves(id); }};
  }
  // "winetricks:vcrun2022": a verb that installs what the game's log says is missing.
  if (fix.kind == "game" && fix.step.starts_with("winetricks:") && nav.winetricks) {
    const QString verb = QString::fromStdString(fix.step.substr(11));
    return Action{"Install " + verb, [id = fix.target, verb] { Nav().winetricks(id, verb); }};
  }
  if (fix.kind == "game" && fix.step == "install" && nav.install) {
    return Action{"Install…", [id = fix.target] { Nav().install(id); }};
  }
  if (fix.kind == "game" && nav.open_game_settings) {
    return Action{"Game settings", [id = fix.target] { Nav().open_game_settings(id); }};
  }
  return std::nullopt;
}

QString HintFor(const ApiError& error) {
  if (error.code == ApiError::kUnreachable) {
    return "Mira's background service (mirad) isn't running. If it keeps stopping, run "
           "\"journalctl --user "
           "-u mirad\" or start \"mirad\" in a terminal to see why.";
  }
  if (error.code == ApiError::kNoAnswer) {
    return "It may still be busy, such as with a slow cloud sync. If it keeps happening, "
           "\"journalctl "
           "--user -u mirad\" says what it was doing.";
  }
  return QString::fromStdString(error.hint);
}

QString Describe(const ApiError& error) {
  QString text = QString::fromStdString(error.message);
  const QString hint = HintFor(error);
  if (hint.isEmpty()) return text;
  if (!text.isEmpty() && !text.endsWith('.')) text += '.';
  return text.isEmpty() ? hint : text + ' ' + hint;
}

}  // namespace mira_gui::error_help
