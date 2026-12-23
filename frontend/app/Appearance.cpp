#include "Appearance.h"

#include "../theme/Theme.h"
#include "KeyBindings.h"
#include "PageShortcuts.h"

namespace mira_gui {

void ApplyAppearance(const FrontendPrefs& prefs) {
  // Unset leaves it to the theme; a negative value is how older builds wrote that.
  const auto shape = [](const std::optional<int>& pref) -> std::optional<int> {
    if (pref && *pref >= 0) return pref;
    return std::nullopt;
  };
  theme::Overrides overrides;
  overrides.tile_spacing = shape(prefs.tile_spacing);
  overrides.grid_margin = shape(prefs.grid_margin);
  overrides.radius_tile = shape(prefs.tile_radius);
  overrides.radius_panel = shape(prefs.panel_radius);
  overrides.radius_control = shape(prefs.control_radius);
  if (prefs.text_size && *prefs.text_size > 0) overrides.text_points = *prefs.text_size;
  const QString name = QString::fromStdString(prefs.theme.value_or("auto"));
  if (name != theme::CurrentName() || overrides != theme::CurrentOverrides())
    theme::Configure(name, overrides);
  keybindings::LoadOverrides(
      prefs.shortcut_overrides.value_or(std::map<std::string, std::string>{}));
  page_shortcuts::Load(prefs.page_shortcuts.value_or(std::vector<std::string>{}));
}

}  // namespace mira_gui
