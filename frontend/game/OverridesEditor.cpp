#include "OverridesEditor.h"

#include <QLabel>
#include <QPushButton>
#include <QWidget>
#include <algorithm>
#include <utility>

#include "../client/EventHub.h"
#include "../client/api/Config.h"
#include "../client/api/Games.h"
#include "../client/api/Runners.h"
#include "../components/Card.h"
#include "../components/ChipGroup.h"
#include "../components/ListEdit.h"
#include "../components/SettingRow.h"
#include "../components/Text.h"

namespace mira_gui {

OverridesEditor::OverridesEditor(std::string game_id, QWidget* parent)
    : QObject(parent), game_id_(std::move(game_id)), parent_(parent) {}

void OverridesEditor::PlaceRow(const std::string& key, Card* card, int at) {
  placed_[key] = Placement{card, at};
}

void OverridesEditor::PlaceGroup(const std::string& group_label, Card* card) {
  group_cards_[group_label] = card;
}

void OverridesEditor::SetCardMaker(std::function<Card*(const std::string& group_label)> maker) {
  card_maker_ = std::move(maker);
}

void OverridesEditor::Load() {
  // Rows are built once; a reload only refreshes their values.
  if (!fields_.empty()) return Reload();
  api::GetConfigSchemaAsync(this, [this](ConfigSchemaResult schema) {
    if (!schema.ok || !fields_.empty()) return;  // or an earlier Load's reply built them
    BuildRows(schema);
    Reload();
  });
}

void OverridesEditor::Reload() {
  // Settings' values too, which undo puts back and may have changed since.
  const auto request = values_reply_.Next();
  api::GetConfigAsync(this, [this, request](ConfigResult settings) {
    if (!request.Current()) return;
    if (settings.ok) settings_values_ = settings.values;
    api::GetGameConfigAsync(this, game_id_, [this, request](GameConfigResult config) {
      if (config.ok && request.Current()) ApplyValues(config);
    });
  });
}

void OverridesEditor::BuildRows(const ConfigSchemaResult& schema) {
  size_t count = 0;
  for (const ConfigSchemaEntry& entry : schema.entries) count += entry.per_game;
  // Reserved up front: the lambdas below hold indices, and the rows hold no pointers into it.
  fields_.reserve(count);
  for (const ConfigSchemaEntry& entry : schema.entries) {
    if (!entry.per_game) continue;
    fields_.emplace_back();
    Field& field = fields_.back();
    field.entry = entry;
    // A setting shown inside another's row goes where that one does.
    auto placed = placed_.find(entry.key);
    if (placed == placed_.end() && !entry.shown_in.empty()) placed = placed_.find(entry.shown_in);
    Card* card = placed != placed_.end() ? placed->second.card : nullptr;
    if (card == nullptr) {
      Card*& group = group_cards_[entry.group_label];
      if (group == nullptr && card_maker_) {
        group = card_maker_(entry.group_label);
        HideWhenEmpty(group);
      }
      card = group;
    }
    const std::string& doc = entry.game_doc.empty() ? entry.doc : entry.game_doc;
    SettingRow* row = field.Build(card, QString::fromStdString(doc));
    row->hide();  // until this game's values say it can use it
    if (card != nullptr) {
      card->AddRow(row);
      if (placed != placed_.end() && placed->second.at >= 0) card->MoveRow(row, placed->second.at);
      field.card = card;
    }
    const size_t index = fields_.size() - 1;
    if (field.list != nullptr) {
      // A list the game takes from Settings shows it muted; Edit… starts the game's own copy.
      field.from_settings = new QLabel("From Settings", row);
      SetTextStyle(field.from_settings, text::kSubtle);
      row->AddAfterLabel(field.from_settings);
      field.edit_list = new QPushButton("Edit…", row);
      field.edit_list->setToolTip("Give this game a list of its own, starting from Settings' list");
      row->AddControl(field.edit_list);
      connect(field.edit_list, &QPushButton::clicked, this, [this, index] {
        Field& f = fields_[index];
        f.unlocked = true;
        ShowState(f);
        f.list->AddButton()->click();
      });
    }
    if (entry.shown_in.empty())  // else its host's undo covers it
      connect(row, &SettingRow::RevertClicked, this, [this, index] { Undo(index); });
    field.OnEdited(this, [this, index] {
      if (loading_) return;
      Field& f = fields_[index];
      if (f.clearing && f.Text() != f.settings) f.clearing = false;  // edited again: a new value
      ShowState(f);
      ShowDependents(f.entry.key);
      UpdateSummaries();
      emit Changed();
    });
  }
  // A script's ready-made steps sit in its row, and a step turned on or off before the game turns
  // its pair on or off after it, as in Settings.
  for (size_t i = 0; i < fields_.size(); ++i) {
    Field& field = fields_[i];
    Field* host = Find(field.entry.shown_in);
    if (host != nullptr && host->line != nullptr && field.chips != nullptr) {
      host->Embed(field);
      field.embedded = true;
      field.card = host->card;
    }
    // Once, from the later of the two.
    const Field* paired = Find(field.entry.paired_key);
    if (paired != nullptr && paired < &field) PairChoices(*paired, field);
  }
  const auto list_runners = [this] {
    api::ListRunnersAsync(this, runners_reply_.Wrap([this](RunnersResult runners) {
      loading_ = true;
      for (Field& field : fields_) {
        if (field.combo != nullptr && field.entry.is_runner_ref)
          FillRunnerCombo(field.combo, runners, field.entry);
      }
      loading_ = false;
    }));
  };
  list_runners();
  connect(EventHub::Instance(), &EventHub::RunnersChanged, this, list_runners);
}

void OverridesEditor::ApplyValues(const GameConfigResult& config) {
  loading_ = true;
  for (const GameConfigEntry& entry : config.entries) {
    Field* found = Find(entry.key);
    if (found == nullptr) continue;
    Field& field = *found;
    field.applies = entry.overridable && entry.applies;
    if (!entry.overridable) continue;

    // A reload after a save elsewhere keeps unsaved edits.
    const bool pending = !field.layer.empty() && (field.Changed() || field.clearing);
    const std::string kept = field.Text();
    const bool kept_clearing = field.clearing;
    field.layer = entry.layer;
    if (entry.layer == "game") {
      const auto settings = settings_values_.find(entry.key);
      field.SetText(settings != settings_values_.end() ? settings->second
                                                       : field.entry.default_display);
      field.settings = field.Text();  // as the editor holds it (a clamped number, a joined list)
    }
    field.SetText(entry.value_display);
    field.original = field.Text();
    if (entry.layer != "game") field.settings = field.original;
    field.clearing = pending && kept_clearing && entry.layer == "game";
    if (pending) field.SetText(kept);
    ShowState(field);
  }
  loading_ = false;
  values_loaded_ = true;
  ShowDependents({});
  UpdateSummaries();
  RevealKey(std::exchange(reveal_key_, {}));
  emit Changed();
}

bool OverridesEditor::Own(const Field& field) const {
  return !field.clearing && (field.layer == "game" || field.Changed());
}

void OverridesEditor::ShowState(Field& field) {
  // As the game's own value of the setting it depends on stands, saved or not.
  const Field* on = Find(field.entry.depends_on.key);
  const bool met = on == nullptr || !on->applies || DependencyMet(field.entry, on->Text());
  field.folded = field.entry.depends_on.fold && !met;
  const bool shown = field.applies && !field.hidden && !field.folded;
  if (field.embedded)
    field.chips->setVisible(shown);
  else
    field.row->setVisible(shown);
  field.row->setEnabled(met);
  // The dot only for an edit not saved yet; a saved override keeps just the undo to Settings'.
  field.row->SetModified(field.Changed() || field.clearing);
  field.row->SetOverridden(field.layer == "game" && !field.clearing);
  if (field.list == nullptr) return;
  const bool inherited = !Own(field) && !field.unlocked;
  field.list->SetReadOnly(inherited);
  field.list->AddButton()->setVisible(!inherited);
  field.edit_list->setVisible(inherited);
  field.from_settings->setVisible(inherited && !field.list->Items().isEmpty());
}

void OverridesEditor::ShowDependents(const std::string& key) {
  for (Field& field : fields_) {
    if (field.entry.depends_on.key.empty() || field.layer.empty()) continue;
    if (key.empty() || field.entry.depends_on.key == key) ShowState(field);
  }
}

void OverridesEditor::Undo(size_t index) {
  std::vector<Field*> group = {&fields_[index]};
  for (Field& shown : fields_) {
    if (shown.embedded && shown.entry.shown_in == fields_[index].entry.key) group.push_back(&shown);
  }
  const bool edited = std::ranges::any_of(
      group, [](const Field* field) { return field->Changed() || field->clearing; });
  loading_ = true;
  for (Field* field : group) {
    if (edited) {
      field->clearing = false;  // back to the game's own value, or Settings' when it has none
      field->SetText(field->original);
    } else if (field->layer == "game") {
      field->clearing = true;
      field->SetText(field->settings);
    }
  }
  loading_ = false;
  for (Field* field : group) {
    field->unlocked = false;
    ShowState(*field);
  }
  ShowDependents({});
  UpdateSummaries();
  emit Changed();
}

const OverridesEditor::Field* OverridesEditor::Find(const std::string& key) const {
  if (key.empty()) return nullptr;
  const auto it = std::ranges::find(fields_, key, [](const Field& f) { return f.entry.key; });
  return it != fields_.end() ? &*it : nullptr;
}

OverridesEditor::Field* OverridesEditor::Find(const std::string& key) {
  return const_cast<Field*>(std::as_const(*this).Find(key));
}

void OverridesEditor::HideWhenEmpty(Card* card) {
  hide_when_empty_.push_back(card);
  card->hide();  // until one of its rows is one this game can use
}

void OverridesEditor::UpdateSummaries() {
  struct Count {
    int shown = 0;
    int settings = 0;  // shown rows that Settings has a value for
    int own = 0;
  };
  std::map<Card*, Count> counts;
  for (const Field& field : fields_) {
    if (field.card == nullptr) continue;
    Count& count = counts[field.card];
    if (field.embedded || !field.applies || field.hidden || field.folded) continue;
    ++count.shown;
    // A game-only setting (which game it is) has no Settings value to be "as in".
    if (field.entry.game_only) continue;
    ++count.settings;
    count.own += Own(field);
  }
  for (const auto& [card, count] : counts) {
    if (count.settings > 0)
      card->SetSummary(count.own > 0 ? QString("%1 set for this game").arg(count.own)
                                     : QString("As in Settings"));
    card->setProperty("own_count", count.own);
  }
  for (Card* card : hide_when_empty_) card->setVisible(counts[card].shown > 0);
  emit CardsChanged();
}

std::string OverridesEditor::Text(const std::string& key) const {
  const Field* field = Find(key);
  return field == nullptr ? std::string() : field->Text();
}

void OverridesEditor::SetRowHidden(const std::string& key, bool hidden) {
  Field* field = Find(key);
  if (field == nullptr || field->hidden == hidden) return;
  field->hidden = hidden;
  if (values_loaded_) ShowState(*field);
  UpdateSummaries();
}

void OverridesEditor::RevealKey(const std::string& key) {
  if (key.empty()) return;
  const Field* field = Find(key);
  // Before the values arrive the rows are hidden, so it waits for them.
  if (!values_loaded_ || field == nullptr) {
    reveal_key_ = key;
    return;
  }
  const Field* host = field->embedded ? Find(field->entry.shown_in) : nullptr;
  emit RevealRequested((host != nullptr ? host : field)->row);
}

std::vector<GameConfigEdit> OverridesEditor::PendingEdits() const {
  std::vector<GameConfigEdit> edits;
  for (const Field& field : fields_) {
    // An empty layer means ApplyValues never reached this row (not overridable, or the fetch
    // failed), so there is nothing to compare against and nothing to send.
    if (field.layer.empty()) continue;
    if (field.clearing) {
      edits.push_back(GameConfigEdit{field.entry.key, field.entry.type, std::string(), true});
    } else if (field.Changed()) {
      edits.push_back(GameConfigEdit{field.entry.key, field.entry.type, field.Text(), false});
    }
  }
  return edits;
}

void OverridesEditor::MarkSaved() {
  for (Field& field : fields_) {
    if (field.layer.empty()) continue;
    if (field.clearing) {
      field.layer = "config";
      field.clearing = false;
    } else if (field.Changed()) {
      field.layer = "game";
    }
    field.original = field.Text();
    field.unlocked = false;
    ShowState(field);
  }
  UpdateSummaries();
  Reload();  // the layers as mirad now resolves them
}

void OverridesEditor::DiscardChanges() {
  loading_ = true;
  for (Field& field : fields_) {
    if (field.layer.empty()) continue;
    field.clearing = false;
    field.unlocked = false;
    if (field.Changed()) field.SetText(field.original);
    ShowState(field);
  }
  loading_ = false;
  ShowDependents({});
  UpdateSummaries();
  emit Changed();
}

}  // namespace mira_gui
