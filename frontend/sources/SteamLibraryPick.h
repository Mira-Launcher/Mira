#pragma once

#include <functional>
#include <string>

class QWidget;

namespace mira_gui {

// Before a Steam install: the library to install `appid` into. Asks only when Steam has several,
// saying the game's size and leaving out libraries without room for it; `chosen`
// gets "" when there's one (or they can't be read, and Steam's own dialog asks), and isn't called
// when the user cancels.
void PickSteamLibrary(QWidget* parent, const std::string& appid,
                      std::function<void(std::string library)> chosen);

}  // namespace mira_gui
