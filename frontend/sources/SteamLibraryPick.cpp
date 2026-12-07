#include "SteamLibraryPick.h"

#include <QPointer>

#include "../client/api/Stores.h"
#include "../components/Format.h"
#include "../components/PopupDialog.h"

namespace mira_gui {

void PickSteamLibrary(QWidget* parent, std::function<void(std::string library)> chosen) {
  api::GetSteamLibrariesAsync(
      parent, [parent = QPointer(parent), chosen = std::move(chosen)](SteamLibrariesResult result) {
        if (!result.ok || result.libraries.size() < 2) return chosen({});
        if (!parent) return;
        constexpr int kFirst = 10;  // past QDialog's Accepted and Rejected
        // On the heap: closing its window meanwhile deletes it with its parent.
        const QPointer<PopupDialog> dialog =
            new PopupDialog(parent, Tone::Info, "Install into which Steam library?");
        dialog->SetMessage("Steam downloads the game into the library you pick.");
        dialog->AddButton("Cancel", false);
        for (size_t i = 0; i < result.libraries.size(); ++i) {
          const SteamLibrary& library = result.libraries[i];
          QString label = HomeRelative(QString::fromStdString(library.path));
          if (library.free_bytes >= 0)
            label += QString(" (%1 free)").arg(SizeText(library.free_bytes));
          dialog->AddButton(label, kFirst + static_cast<int>(i), /*default_button=*/i == 0);
        }
        const int answer = dialog->exec();
        if (!dialog) return;
        delete dialog.data();
        if (answer >= kFirst && answer - kFirst < static_cast<int>(result.libraries.size()))
          chosen(result.libraries[answer - kFirst].path);
      });
}

}  // namespace mira_gui
