#include "SteamLibraryPick.h"

#include <QPointer>
#include <algorithm>

#include "../client/api/Stores.h"
#include "../components/Format.h"
#include "../components/PopupDialog.h"

namespace mira_gui {
namespace {

void Ask(QWidget* parent, const std::vector<SteamLibrary>& libraries, std::int64_t needed,
         const std::function<void(std::string)>& chosen) {
  constexpr int kFirst = 10;  // past QDialog's Accepted and Rejected
  // On the heap: closing its window meanwhile deletes it with its parent.
  const QPointer<PopupDialog> dialog =
      new PopupDialog(parent, Tone::Info, "Install into which Steam library?");
  dialog->SetMessage(needed > 0
                         ? QString("Steam downloads the game, %1, into the library you pick.")
                               .arg(SizeText(needed))
                         : QString("Steam downloads the game into the library you pick."));
  const auto fits = [needed](const SteamLibrary& library) {
    return needed <= 0 || library.free_bytes < 0 || library.free_bytes >= needed;
  };
  // Enter's when nothing fits.
  dialog->AddButton("Cancel", false, std::ranges::none_of(libraries, fits));
  bool default_set = false;
  for (size_t i = 0; i < libraries.size(); ++i) {
    const SteamLibrary& library = libraries[i];
    const bool room = fits(library);
    QString label = HomeRelative(QString::fromStdString(library.path));
    if (library.free_bytes >= 0) label += QString(" (%1 free)").arg(SizeText(library.free_bytes));
    // The first that fits is Enter's.
    Button* button = dialog->AddButton(label, kFirst + static_cast<int>(i), room && !default_set);
    default_set = default_set || room;
    if (!room) {
      button->setEnabled(false);
      button->setToolTip("Not enough space for the game here.");
    }
  }
  const int answer = dialog->exec();
  if (!dialog) return;
  delete dialog.data();
  if (answer >= kFirst && answer - kFirst < static_cast<int>(libraries.size()))
    chosen(libraries[answer - kFirst].path);
}

}  // namespace

void PickSteamLibrary(QWidget* parent, const std::string& appid,
                      std::function<void(std::string library)> chosen) {
  api::GetSteamLibrariesAsync(parent, [parent = QPointer(parent), appid,
                                       chosen = std::move(chosen)](SteamLibrariesResult result) {
    if (!result.ok || result.libraries.size() < 2) return chosen({});
    if (!parent) return;
    // Its size, when Steam's cache says, to leave out libraries without room.
    api::GetInstallSizeAsync(
        parent, "steam", appid,
        [parent, libraries = std::move(result.libraries), chosen](InstallSizeResult size) {
          if (!parent) return;
          Ask(parent, libraries, size.ok ? size.install_bytes : -1, chosen);
        });
  });
}

}  // namespace mira_gui
