#pragma once

#include <QString>
#include <functional>
#include <string>
#include <vector>

#include "../client/Types.h"

class QAction;
class QComboBox;
class QDoubleSpinBox;
class QLineEdit;
class QObject;
class QWidget;

namespace mira_gui {

class ChipGroup;
class ListEdit;
class Segmented;
class SettingRow;
class Switch;

// One schema setting's row: a switch, enum or runner dropdown, bounded spin
// box, or text field, picked from the entry's shape, under the entry's label.
// Shared by the settings screen, a game's settings and a source page's card.
struct SettingEditor {
  ConfigSchemaEntry entry;
  std::string original;  // last value loaded from the daemon, for change detection
  Switch* toggle = nullptr;
  QLineEdit* line = nullptr;
  QComboBox* combo = nullptr;      // set instead of `line` for a runner key or a schema enum
  QDoubleSpinBox* spin = nullptr;  // set instead of `line` for a bounded number
  ListEdit* list = nullptr;        // set instead of `line` for an array
  ChipGroup* chips = nullptr;      // set instead of `list` for an array picked from choices
  Segmented* segments = nullptr;   // set instead of `combo` for an enum of two or three
  SettingRow* row = nullptr;
  // A secret's button that drops the one mirad holds and doesn't send (kSecretSaved). Whether one
  // is held is the line's "secret_saved" property, since editors move around in vectors.
  QAction* clear_secret = nullptr;

  // Builds the row into `parent`. `doc` is the help it shows; empty uses the entry's own.
  SettingRow* Build(QWidget* parent, const QString& doc = {});
  QString Doc() const;         // the entry's doc, noting a per-game override
  QString SearchText() const;  // what the settings search matches on
  QWidget* Input() const;      // the widget to focus
  std::string Text() const;
  void SetText(const std::string& text);
  bool Changed() const { return Text() != original; }
  bool IsDefault() const;
  // Calls `edited` whenever the user changes the value.
  void OnEdited(QObject* context, std::function<void()> edited) const;
  // Takes the chips of `shown` (an entry whose shown_in is this one) into this text field's box,
  // with its own row hidden: its changes mark this row and this row's undo reverts both.
  void Embed(SettingEditor& shown);
};

// Whether `entry`'s depends_on holds while its setting's editor shows `text`.
bool DependencyMet(const ConfigSchemaEntry& entry, const std::string& text);

// Greys out each editor whose depends_on isn't met by the editor of the setting it names, when that
// one is among `editors`, or for a folding one calls `fold(row, shown)`. Rows already in the state
// asked for are left alone, so this is cheap to call on every change.
void ApplyDependencies(const std::vector<SettingEditor>& editors,
                       const std::function<void(SettingRow*, bool)>& fold);

// Wires two lists of paired choices (paired_key): turning one of `first`'s on or off does the same
// to its pair in `second`, and `second`'s choices that need their pair are greyed out without it.
void PairChoices(const SettingEditor& first, const SettingEditor& second);

// Saves the editors that changed, calling `answered` once for each request sent; returns how many
// that is. Each takes what it sent as its `original` once saved.
int SaveChanged(QObject* context, std::vector<SettingEditor>& editors,
                const std::function<void(const PatchConfigResult&)>& answered);

// Refills a runner combo for `entry`: Auto, then every installed build, or only the builds of its
// runner_kinds; keeps the combo's value.
void FillRunnerCombo(QComboBox* combo, const RunnersResult& runners,
                     const ConfigSchemaEntry& entry);
// Selects the item whose data is `value`; a value the combo doesn't list (a runner since removed,
// or one set by hand) is added as it was set, so saving keeps it.
void SelectOrKeep(QComboBox* combo, const QString& value);
QString RunnerRef(const QComboBox* combo);

}  // namespace mira_gui
