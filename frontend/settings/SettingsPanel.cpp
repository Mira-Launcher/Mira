#include "SettingsPanel.h"

#include <QButtonGroup>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QSlider>
#include <QSpinBox>
#include <QStorageInfo>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <numeric>
#include <optional>
#include <ranges>
#include <utility>

#include "../app/Display.h"
#include "../app/ErrorHelp.h"
#include "../app/Notify.h"
#include "../bigscreen/Session.h"
#include "../client/Async.h"
#include "../client/EventHub.h"
#include "../client/Events.h"
#include "../client/JsonMapping.h"
#include "../client/api/Config.h"
#include "../client/api/Emulators.h"
#include "../client/api/Games.h"
#include "../client/api/Runners.h"
#include "../client/api/Stores.h"
#include "../components/Card.h"
#include "../components/ChangeBar.h"
#include "../components/Format.h"
#include "../components/ListEdit.h"
#include "../components/Metrics.h"
#include "../components/SettingRow.h"
#include "../components/SettingsPage.h"
#include "../components/ShortcutEdit.h"
#include "../components/Text.h"
#include "../library/GameActions.h"
#include "../library/HiddenLock.h"
#include "../sources/Sources.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "AppearancePreviews.h"
#include "SaveRemoteCards.h"
#include "SettingsNav.h"

namespace mira_gui {

SettingsPanel::SettingsPanel(Previews previews, QWidget* parent)
    : QWidget(parent), previews_(std::move(previews)) {
  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(0);

  nav_ = new SettingsNavWidget(this);
  layout->addWidget(nav_, /*stretch=*/1);

  change_bar_ = new ChangeBar(nav_->ContentArea());
  connect(change_bar_, &ChangeBar::DiscardClicked, this, &SettingsPanel::DiscardChanges);
  connect(change_bar_, &ChangeBar::SaveClicked, this, &SettingsPanel::Save);
  connect(change_bar_, &ChangeBar::RoomChanged, nav_, &SettingsNavWidget::SetBottomRoom);

  BuildInterfacePage();
  BuildBigScreenPage();
  BuildSidebarCards();

  setEnabled(false);
  LoadFrontendPrefs();
  Load();
  FollowConfigChanges();
}

void SettingsPanel::SetHeader(QWidget* header) {
  nav_->SetHeaderWidget(header);
}

void SettingsPanel::SetNavWidth(int width) {
  nav_->SetNavWidth(width);
}

void SettingsPanel::LoadFrontendPrefs() {
  theme_saved_ = theme::CurrentName();
  SelectTheme(theme_saved_);

  const int request = ++prefs_request_;
  api::GetFrontendPrefsAsync(this, [this, request](FrontendPrefsResult result) {
    // With nothing loaded, the defaults on screen would read as saved and a Save would apply them
    // to the window: as for a failed schema load, Settings doesn't open. A failed refetch keeps
    // what was loaded.
    if (!result.ok && !shown_prefs_) return FailLoad(error_help::Describe(result.error));
    if (result.ok && request >= prefs_applied_) {
      prefs_applied_ = request;
      ShowFrontendPrefs(result.prefs);
    }
    LoadDone();
  });
}

void SettingsPanel::ShowFrontendPrefs(const FrontendPrefs& prefs) {
  shown_prefs_ = prefs;
  if (prefs.theme) {
    theme_saved_ = QString::fromStdString(*prefs.theme);
    SelectTheme(theme_saved_);
  }
  for (PrefToggle& toggle : toggles_) {
    toggle.saved = (prefs.*toggle.member).value_or(toggle.fallback);
    toggle.toggle->setChecked(toggle.saved);
  }
  for (PrefSeconds& seconds : seconds_) {
    seconds.spin->setValue((prefs.*seconds.member).value_or(seconds.fallback) / 1000.0);
    seconds.saved = qRound(seconds.spin->value() * 1000);  // after the clamp
  }
  for (PrefChoice& choice : choices_) {
    choice.load(prefs);
    choice.saved = choice.combo->currentData();
  }
  continue_count_->setValue(prefs.library_continue_count.value_or(3));
  continue_count_saved_ = continue_count_->value();  // after the clamp
  trailer_volume_->setValue(prefs.big_screen_trailer_volume.value_or(50));
  trailer_volume_saved_ = trailer_volume_->value();
  for (ShapeField* field :
       {&tile_spacing_, &grid_margin_, &tile_radius_, &panel_radius_, &control_radius_}) {
    field->saved = field->current = prefs.*(field->member);
    RefreshShape(*field);
  }

  SidebarStyleChoices::Choices choices;
  choices.pinned = sidebar::ParseStyle(prefs.sidebar_pinned_style.value_or(""));
  choices.recent = sidebar::ParseStyle(prefs.sidebar_recent_style.value_or(""));
  choices.recent_count = std::clamp(prefs.sidebar_recent_count.value_or(0), 0, 10);
  choices.recent_when = prefs.sidebar_recent_when.value_or(true);
  sidebar_style_saved_ = choices;
  sidebar_style_->SetChoices(choices);

  Refresh();
}

void SettingsPanel::FollowConfigChanges() {
  connect(EventHub::Instance(), &EventHub::Received, this,
          [this](const std::string& type, const std::string& data, bool live) {
            if (!live || (type != "config.changed" && type != "stream.gap")) return;
            // A gap may have hidden any change; an older mirad names no keys.
            const std::vector<std::string> keys = events::ParseChangedKeys(data);
            const auto frontend = [](const std::string& key) { return key == "frontend"; };
            if (keys.empty() || !std::ranges::all_of(keys, frontend)) ReloadValues();
            // The table comes with the event; the window's layout saved changes nothing shown.
            if (auto changed = api::ParseChangedPrefs(data);
                changed && std::ranges::any_of(keys, frontend)) {
              if (std::exchange(prefs_fingerprint_, changed->fingerprint) == changed->fingerprint)
                return;
              prefs_applied_ = ++prefs_request_;  // a reply still out is older
              if (PrefsDirty())
                shown_prefs_ = changed->prefs;
              else
                ShowFrontendPrefs(changed->prefs);
            } else if (keys.empty() || std::ranges::any_of(keys, frontend)) {
              const int request = ++prefs_request_;  // an older reply never replaces a newer one
              api::GetFrontendPrefsAsync(this, [this, request](FrontendPrefsResult result) {
                if (!result.ok || request < prefs_applied_) return;
                prefs_applied_ = request;
                // While edited, only the base a save merges into is updated.
                if (PrefsDirty())
                  shown_prefs_ = result.prefs;
                else
                  ShowFrontendPrefs(result.prefs);
              });
            }
          });
}

void SettingsPanel::ReloadValues() {
  if (!values_loaded_) return;  // the first load is still coming
  api::GetConfigAsync(this, reloads_.Wrap([this](ConfigResult config) {
    if (!config.ok) return;
    ShowMiraFolders(config);
    const QScopedValueRollback quiet(setting_values_, true);
    for (SettingEditor& field : fields_) {
      const auto it = config.values.find(field.entry.key);
      const std::string& value =
          it != config.values.end() ? it->second : field.entry.default_display;
      // An edit not yet saved stays; only what it's compared with moves.
      const std::optional<std::string> edited =
          field.Changed() ? std::optional(field.Text()) : std::nullopt;
      field.SetText(value);
      field.original = field.Text();
      if (edited) field.SetText(*edited);
    }
    Refresh();
  }));
}

void SettingsPanel::FailLoad(const QString& error) {
  // Once: the schema, config and prefs loads can each fail.
  if (!std::exchange(load_failed_, true)) emit LoadFailed(error);
}

void SettingsPanel::LoadDone() {
  if (--loads_pending_ == 0) emit Ready();
}

// --- Schema pages ---------------------------------------------------------

void SettingsPanel::Load() {
  api::GetConfigSchemaAsync(this, [this](ConfigSchemaResult schema) {
    if (!schema.ok) {
      FailLoad(error_help::Describe(schema.error));
      return;
    }
    for (ConfigSchemaEntry& entry : schema.entries) {
      // The Tags page shows its own settings (TagsPage), and Library its Mira folders.
      if (entry.game_only || entry.category == "Tags" || entry.key == "mira_folders") continue;
      SettingEditor field;
      field.entry = std::move(entry);
      fields_.push_back(std::move(field));
    }
    BuildSchemaPages();

    const auto list_runners = [this] {
      api::ListRunnersAsync(this, runners_reply_.Wrap([this](RunnersResult result) {
        PopulateRunnerCombos(result);
      }));
    };
    list_runners();
    connect(EventHub::Instance(), &EventHub::RunnersChanged, this, list_runners);

    api::GetConfigAsync(this, [this](ConfigResult config) {
      if (!config.ok) {
        FailLoad(error_help::Describe(config.error));
        return;
      }
      ShowMiraFolders(config);
      const QScopedValueRollback quiet(setting_values_, true);
      for (SettingEditor& field : fields_) {
        const auto it = config.values.find(field.entry.key);
        field.original = it != config.values.end() ? it->second : field.entry.default_display;
        field.SetText(field.original);
        field.original = field.Text();  // as the editor holds it (a clamped number, a joined list)
      }
      nav_->RearrangePages();  // lists and paths now hold their rows, so cards have their real
                               // heights
      values_loaded_ = true;
      setEnabled(true);
      Refresh();
      LoadDone();
      if (!pending_focus_key_.isEmpty()) FocusKey(std::exchange(pending_focus_key_, QString()));
    });
  });
}

namespace {

// The card an Advanced group's rows go in: related small groups share one.
QString AdvancedCard(const QString& group) {
  static const QHash<QString, QString> kCards = {
      {"Updates", "Mira"},
      {"Background service", "Mira"},
      {"Environment", "Running games"},
      {"Stopping and logs", "Running games"},
      {"Scripts", "Running games"},
      {"Prefixes", "Installing games"},
      {"Installer arguments", "Installing games"},
      {"Achievements", "Library and saves"},
      {"Emulator games", "Library and saves"},
      {"Saves", "Library and saves"},
  };
  return kCards.value(group, group);
}

}  // namespace

void SettingsPanel::BuildSchemaPages() {
  std::vector<std::string> categories;
  for (const SettingEditor& field : fields_) categories.push_back(field.entry.category);

  for (const auto& [category, rows] : GroupByCategory(categories)) {
    // A category that names one of the pages built here (Interface) joins it.
    SettingsPage*& page = pages_[category];
    const bool own_page = page != nullptr;
    if (!own_page)
      page = nav_->AddCategory(category, CategoryGlyph(category), CategoryNavGroup(category));
    // Which sources the sidebar shows, and in what order, sits with the sources themselves.
    if (category == "Sources" && sources_card_ != nullptr) {
      page->AddWidget(sources_card_);
      nav_->RehomeRows(sources_card_);
    }
    if (category == "Saves") {
      auto* sync = new SaveRemoteCard(page);
      page->AddWidget(sync);
      nav_->RegisterRow(sync, "save sync remote onedrive dropbox nas webdav ssh s3");
      connect(sync, &SaveRemoteCard::Rearranged, this, [this] { nav_->RearrangePages(); });
    }
    if (category == "Library") {
      AddMiraFoldersCard(page);
      // A row that opens the list in a window, so the page stays the same size however many.
      removed_row_ = new ExpanderRow("Removed games", page);
      removed_row_->SetOpensWindow(true);
      ShowRemovedGames();
      // Once for a burst (a scan adding many games): the list measures every kept prefix.
      auto* reload = new QTimer(removed_row_);
      reload->setSingleShot(true);
      reload->setInterval(500);
      connect(reload, &QTimer::timeout, this, &SettingsPanel::ShowRemovedGames);
      connect(EventHub::Instance(), &EventHub::Received, reload,
              [reload](const std::string& type, const std::string&, bool live) {
                // A removed game that comes back (a scan, Add back) leaves the list too.
                if (live && (type == "game.removed" || type == "games.removed" ||
                             type == "game.added" || type == "removed_games.forgotten"))
                  reload->start();
              });
    }
    Card* card = nullptr;
    Card* emulator_list = nullptr;  // every installed emulator, whatever its maker
    ExpanderRow* expander = nullptr;
    ExpanderRow* window_group = nullptr;  // a group_window group's row, which its rows go in
    int group = -1;
    std::vector<size_t> card_rows;
    const auto finish_card = [&] {
      if (window_group != nullptr) {
        window_group->SetReset([this, rows = card_rows] { ResetFields(rows); });
      } else if (card != nullptr &&
                 (category == "Advanced" || fields_[card_rows.front()].entry.group_resettable)) {
        AddCardReset(card, {}, card_rows);
      }
      card_rows.clear();
    };
    for (const size_t i : rows) {
      const ConfigSchemaEntry& entry = fields_[i].entry;
      if (card == nullptr || entry.group != group) {
        finish_card();
        group = entry.group;
        QString title = QString::fromStdString(entry.group_label);
        // Every emulator in one list, rather than a card per maker.
        if (category == "Emulators" && !entry.item.empty()) title = "Installed";
        // Advanced's small groups share a few larger cards.
        if (category == "Advanced") title = AdvancedCard(title);
        // On a page of its own, or Advanced, a group whose title is one of its cards joins that
        // card.
        const QList<Card*> cards =
            own_page || category == "Advanced" ? page->findChildren<Card*>() : QList<Card*>();
        const auto titled = std::ranges::find(cards, title, &Card::Title);
        window_group = nullptr;
        if (category == "Emulators" && !entry.item.empty()) {
          if (emulator_list == nullptr) emulator_list = page->AddCard(title);
          card = emulator_list;
        } else if (entry.group_window && entry.item.empty()) {
          // One row in the card before it, whose button opens the group's rows in a window.
          if (card == nullptr) card = page->AddCard(title);
          window_group = new ExpanderRow(title, card);
          window_group->SetOpensWindow(true);
          card->AddRow(window_group);
        } else {
          card = titled != cards.end() ? *titled : page->AddCard(title);
        }
        // Nothing folds: a card keeps its height, so the columns stay balanced.
        expander = nullptr;
      }
      if (entry.item.empty()) {
        expander = window_group;
      } else if (expander == nullptr ||
                 expander->property("item").toString() != QString::fromStdString(entry.item)) {
        expander = new ExpanderRow(QString::fromStdString(entry.item_label), card);
        expander->setProperty("item", QString::fromStdString(entry.item));
        // An item's settings open in a window of their own from its row.
        expander->SetOpensWindow(true);
        card->AddRow(expander);
        items_[{category, QString::fromStdString(entry.item)}] = expander;
      }
      AddSchemaRow(card, i, expander);
      card_rows.push_back(i);
      // The password sits with the settings for when hidden games lock again, before them.
      if (fields_[i].entry.key.starts_with("hidden.") &&
          card->findChild<HiddenPasswordRow*>() == nullptr) {
        auto* password = new HiddenPasswordRow(card);
        card->AddRow(password);
        card->MoveRow(password, 0);
        nav_->RegisterRow(password, "hidden games password lock");
      }
    }
    finish_card();

    if (category == "Library" && removed_row_ != nullptr) {
      Card* missing = nullptr;
      for (Card* each : page->findChildren<Card*>())
        if (each->Title() == "Missing games") missing = each;
      (missing != nullptr ? missing : page->AddCard("Removed games"))->AddRow(removed_row_);
      nav_->RegisterRow(removed_row_, "removed games deleted prefixes save backups add back");
      nav_->SetRowGateVisible(removed_row_, false);  // until it's known to have any
    }

    if (category == "Advanced") {
      const QList<Card*> cards = page->findChildren<Card*>();
      const auto mira = std::ranges::find(cards, QString("Mira"), &Card::Title);
      Card* mira_card = mira != cards.end() ? *mira : page->AddCard("Mira");
      const size_t first = pref_fields_.size();
      AddToggle(mira_card, "Show install commands instead of a password prompt",
                "When Mira needs to install or remove a system package, it shows the command to "
                "run in a terminal instead of the system's password prompt.",
                "sudo pkexec terminal package install root polkit", &FrontendPrefs::copy_commands,
                false);
      AddToggle(mira_card, "Open in big screen when Mira starts",
                "Mira opens straight into big screen, also when it starts at login (Interface › "
                "General). The same as starting it with mira-gui --big-screen.",
                "big screen start launch login boot tv couch", &FrontendPrefs::big_screen_at_start,
                false);
      AddToggle(mira_card, "Reduce animations",
                "Tiles jump to their new row when zooming instead of tucking into it, and "
                "scrolling, switches and big screen's fades land at once. Loading spinners and "
                "animated covers still move.",
                "motion animation reduce accessibility fade tuck zoom scroll",
                &FrontendPrefs::reduce_animations, false);
      std::vector<size_t> toggles(pref_fields_.size() - first);
      std::ranges::iota(toggles, first);
      AddCardReset(mira_card, toggles, {});
    }
  }
  rows_built_ = true;
  for (const SectionAction& action : section_actions_) AppendSectionAction(action);
  DescribeSourceItems();
  DescribeEmulatorItems();
}

void SettingsPanel::DescribeSourceItems() {
  for (const auto& [key, expander] : items_) {
    if (key.first != "Sources") continue;
    const SourceInfo* source = FindSourceInfo(key.second);
    if (source == nullptr) continue;
    expander->SetLeading(MakeSourceBadge(*source, 22, expander));
    expander->SetMeta(source->kind == SourceInfo::Kind::Launcher ? "Launcher" : "Store");
  }
  // Sources not set up yet are added from the sidebar, so their settings stay out of the way.
  api::ListSourcesAsync(this, [this](SourcesResult result) {
    if (!result.ok) return;
    QSet<QString> added{"local"};
    for (const SourceState& source : result.sources) {
      if (source.added) added.insert(QString::fromStdString(source.id));
    }
    QList<std::pair<QWidget*, bool>> gates;
    for (const auto& [key, expander] : items_) {
      if (key.first != "Sources") continue;
      for (QWidget* row : expander->Rows()) gates.append({row, added.contains(key.second)});
    }
    nav_->SetRowsGateVisible(gates);
  });
}

void SettingsPanel::DescribeEmulatorItems() {
  api::GetEmulatorsAsync(this, [this](EmulatorsResult result) {
    if (!result.ok) return;
    std::map<Card*, int> installed;
    for (const EmulatorInfo& emulator : result.emulators) {
      const auto it = items_.find({"Emulators", QString::fromStdString(emulator.id)});
      if (it == items_.end()) continue;
      ExpanderRow* expander = it->second;
      // Only the emulators you have: installing one is the library's Emulators page's job.
      for (QWidget* row : expander->Rows()) nav_->SetRowGateVisible(row, emulator.installed);
      if (!emulator.installed) continue;
      if (const SourceInfo* source = FindSourceInfo(QString::fromStdString(emulator.id)))
        expander->SetMeta(PlaysText(*source, 3));
      const bool mine = QString::fromStdString(emulator.path)
                            .startsWith(QDir::homePath() + "/.local/share/mira/");
      // Its version number alone, without a build's number or hash ("0.0.36-17543-…").
      static const QRegularExpression kNumber(R"(^v?\d+(\.\d+)*)");
      const QString number = kNumber.match(QString::fromStdString(emulator.version)).captured(0);
      expander->SetSummary(mine || !emulator.version.empty()
                               ? (number.isEmpty() ? QString("Installed") : number)
                               : QString("Your copy"),
                           mine || !emulator.version.empty() ? Tone::Success : Tone::Muted);
      if (auto* card = qobject_cast<Card*>(expander->parentWidget()->parentWidget()))
        ++installed[card];
    }
    for (const auto& [card, count] : installed)
      card->SetSummary(count == 1 ? QString("1 emulator") : QString("%1 emulators").arg(count));
  });
}

SettingRow* SettingsPanel::AddSchemaRow(Card* card, size_t index, ExpanderRow* expander) {
  SettingEditor& field = fields_[index];
  const auto find = [this](const std::string& key) -> SettingEditor* {
    const auto it =
        std::ranges::find(fields_, key, [](const SettingEditor& f) { return f.entry.key; });
    return key.empty() || it == fields_.end() || it->row == nullptr ? nullptr : &*it;
  };
  SettingRow* row = field.Build(card);
  if (SettingEditor* paired = find(field.entry.paired_key)) PairChoices(*paired, field);
  if (SettingEditor* host = find(field.entry.shown_in)) {
    host->Embed(field);
  } else {
    if (expander != nullptr) {
      expander->AddRow(row);
    } else {
      card->AddRow(row);
    }
    QString search = field.SearchText();
    for (const SettingEditor& shown : fields_) {
      if (shown.entry.shown_in == field.entry.key) search += ' ' + shown.SearchText();
    }
    nav_->RegisterRow(row, search);
  }
  field.OnEdited(this, [this, index] {
    if (setting_values_) return;
    WarnOnChange(index);
    Refresh();
  });
  connect(row, &SettingRow::RevertClicked, this, [this, index] {
    fields_[index].SetText(fields_[index].original);
    Refresh();
  });
  return row;
}

void SettingsPanel::WarnOnChange(size_t index) {
  SettingEditor& field = fields_[index];
  // Asked once as a saved default is changed, not again for each later edit.
  if (field.entry.warning.empty() || field.IsDefault() ||
      field.original != field.entry.default_display) {
    warned_.erase(index);
    return;
  }
  if (!warned_.insert(index).second) return;
  // After the control has finished its own change, so a refusal can put it back.
  QTimer::singleShot(0, this, [this, index] {
    SettingEditor& asked = fields_[index];
    if (asked.IsDefault()) return;
    notify::Confirm(
        this, QString::fromStdString(asked.entry.label) + "?",
        QString::fromStdString(asked.entry.warning), "Change it", [] {}, /*destructive=*/false,
        [this, index] {
          warned_.erase(index);
          SettingEditor& refused = fields_[index];
          {
            const QScopedValueRollback quiet(setting_values_, true);
            refused.SetText(refused.original);
          }
          Refresh();
        });
  });
}

void SettingsPanel::FocusSearch() {
  nav_->FocusSearch();
}

void SettingsPanel::FocusKey(const QString& key) {
  if (key == kSidebarKey) {
    nav_->RevealRow(sidebar_style_->Rows().front());
    return;
  }
  if (key == kShortcutsKey) {
    OpenShortcuts();
    return;
  }
  if (key == kSidebarSourcesKey) {
    if (!rows_built_) {
      pending_focus_key_ = key;  // the card moves to the Sources page once the schema loads
    } else if (SettingsPage* page = pages_.value("Sources")) {
      nav_->RevealPage(page);  // the card is the page's first
    }
    return;
  }
  const std::string wanted = key.toStdString();
  const auto it =
      std::ranges::find(fields_, wanted, [](const SettingEditor& f) { return f.entry.key; });
  if (it == fields_.end() || it->row == nullptr) {
    pending_focus_key_ = key;  // the schema hasn't loaded yet, most likely
    return;
  }
  const auto host = it->entry.shown_in.empty()
                        ? fields_.end()
                        : std::ranges::find(fields_, it->entry.shown_in,
                                            [](const SettingEditor& f) { return f.entry.key; });
  QWidget* input = it->Input();
  nav_->RevealRow((host != fields_.end() ? host : it)->row, input);
  if (input == nullptr) return;
  input->setFocus(Qt::OtherFocusReason);
  if (auto* line = qobject_cast<QLineEdit*>(input)) line->selectAll();
}

void SettingsPanel::AddSectionAction(const QString& category, const QString& card,
                                     const QString& label, const QString& doc,
                                     const QString& button_text, std::function<void()> activated) {
  section_actions_.push_back({category, card, label, doc, button_text, std::move(activated)});
  if (rows_built_) AppendSectionAction(section_actions_.back());
}

void SettingsPanel::AppendSectionAction(const SectionAction& action) {
  SettingsPage* page = pages_.value(action.category);
  if (page == nullptr) return;
  const QList<Card*> cards = page->findChildren<Card*>();
  if (cards.isEmpty()) return;
  const auto titled = std::ranges::find(cards, action.card, &Card::Title);
  Card* card = titled != cards.end() ? *titled : cards.back();
  auto* row = new SettingRow(action.label, action.doc);
  auto* button = new QPushButton(action.button_text, row);
  connect(button, &QPushButton::clicked, this, action.activated);
  row->AddControl(button);
  card->AddRow(row);
  nav_->RegisterRow(row, QString("%1 %2 %3").arg(action.label, action.category, action.doc));
}

void SettingsPanel::PopulateRunnerCombos(const RunnersResult& result) {
  for (SettingEditor& field : fields_) {
    if (field.combo != nullptr && field.entry.is_runner_ref)
      FillRunnerCombo(field.combo, result, field.entry);
  }
}

// --- Changes --------------------------------------------------------------

int SettingsPanel::ChangeCount() const {
  int count = 0;
  for (const PrefField& field : pref_fields_) count += field.changed() ? 1 : 0;
  for (const SettingEditor& field : fields_)
    count += field.row != nullptr && field.Changed() ? 1 : 0;
  return count;
}

bool SettingsPanel::PrefsDirty() const {
  return std::ranges::any_of(pref_fields_, [](const PrefField& field) { return field.changed(); });
}

void SettingsPanel::ResetFields(const std::vector<size_t>& fields) {
  {
    const QScopedValueRollback quiet(setting_values_, true);
    for (const size_t i : fields) fields_[i].SetText(fields_[i].entry.default_display);
  }
  Refresh();
}

void SettingsPanel::Refresh() {
  // One put back quietly (Discard, a reset) asks again the next time it changes.
  std::erase_if(warned_, [this](size_t i) { return fields_[i].IsDefault(); });
  for (const PrefField& field : pref_fields_) {
    if (field.row == nullptr) continue;
    field.row->SetModified(field.changed());
  }
  for (const SettingEditor& field : fields_) {
    if (field.row != nullptr) field.row->SetModified(field.Changed());
  }
  ApplyDependencies(fields_,
                    [this](SettingRow* row, bool shown) { nav_->SetRowGateVisible(row, shown); });
  for (const CardReset& reset : card_resets_) {
    const bool all_default =
        std::ranges::all_of(reset.prefs,
                            [this](size_t i) { return pref_fields_[i].is_default(); }) &&
        std::ranges::all_of(reset.schema, [this](size_t i) { return fields_[i].IsDefault(); });
    reset.card->SetResettable(!all_default);
  }
  change_bar_->SetCount(ChangeCount());
  UpdatePreviews();
}

void SettingsPanel::DiscardChanges() {
  for (const PrefField& field : pref_fields_) {
    if (field.changed()) field.revert();
  }
  {
    const QScopedValueRollback quiet(setting_values_, true);
    for (SettingEditor& field : fields_) {
      if (field.Changed()) field.SetText(field.original);
    }
  }
  Refresh();
}

void SettingsPanel::Save() {
  if (saves_pending_ > 0) return;  // the save under way reports for this one too
  change_bar_->SetBusy(true);
  save_error_.clear();

  std::optional<FrontendPrefs> prefs_to_save;
  FrontendPrefs merged_prefs;
  if (PrefsDirty()) {
    // Only what changed is sent and applied; the rest stays as the window last had it.
    FrontendPrefs prefs;
    FrontendPrefs merged = shown_prefs_.value_or(FrontendPrefs{});
    const auto set = [&](auto FrontendPrefs::* member, const auto& value, bool changed) {
      if (!changed) return;
      merged.*member = value;
      prefs.*member = value;
    };
    for (const PrefToggle& toggle : toggles_) {
      const bool value = toggle.toggle->isChecked();
      set(toggle.member, value, value != toggle.saved);
    }
    for (const PrefSeconds& seconds : seconds_) {
      const int value = qRound(seconds.spin->value() * 1000);
      set(seconds.member, value, value != seconds.saved);
    }
    for (const PrefChoice& choice : choices_) {
      if (choice.combo->currentData() == choice.saved) continue;
      choice.store(merged);
      choice.store(prefs);
    }
    set(&FrontendPrefs::library_continue_count, continue_count_->value(),
        continue_count_->value() != continue_count_saved_);
    set(&FrontendPrefs::big_screen_trailer_volume, trailer_volume_->value(),
        trailer_volume_->value() != trailer_volume_saved_);
    const QString theme_name = SelectedTheme();
    set(&FrontendPrefs::theme, theme_name.toStdString(), theme_name != theme_saved_);

    bool shapes_changed = false;
    theme::Overrides overrides;
    const std::pair<ShapeField*, const char*> shapes[] = {{&tile_spacing_, "tile_spacing"},
                                                          {&grid_margin_, "grid_margin"},
                                                          {&tile_radius_, "tile_radius"},
                                                          {&panel_radius_, "panel_radius"},
                                                          {&control_radius_, "control_radius"}};
    for (const auto& [field, key] : shapes) {
      const bool changed = field->current != field->saved;
      shapes_changed = shapes_changed || changed;
      if (!changed) continue;
      merged.*(field->member) = field->current;
      // Unset is "theme default": deleted from the file, not stored.
      if (field->current) {
        prefs.*(field->member) = *field->current;
      } else {
        prefs.clear.push_back(key);
      }
    }
    overrides.tile_spacing = tile_spacing_.current;
    overrides.grid_margin = grid_margin_.current;
    overrides.radius_tile = tile_radius_.current;
    overrides.radius_panel = panel_radius_.current;
    overrides.radius_control = control_radius_.current;
    if (shapes_changed || theme_name != theme_saved_)
      theme::Configure(theme_name, overrides);  // one restyle

    using Choices = SidebarStyleChoices::Choices;
    const Choices& style = sidebar_style_->Current();
    const Choices& was = sidebar_style_saved_;
    set(&FrontendPrefs::sidebar_pinned_style, sidebar::StyleKey(style.pinned),
        style.pinned != was.pinned);
    set(&FrontendPrefs::sidebar_recent_style, sidebar::StyleKey(style.recent),
        style.recent != was.recent);
    set(&FrontendPrefs::sidebar_recent_count, style.recent_count,
        style.recent_count != was.recent_count);
    set(&FrontendPrefs::sidebar_recent_when, style.recent_when,
        style.recent_when != was.recent_when);

    merged_prefs = merged;
    prefs_to_save = prefs;
  }

  const auto done = [this](const PatchConfigResult& result, const QString& what = {}) {
    if (!result.ok && save_error_.isEmpty()) {
      const std::string& error = result.error;
      save_error_ =
          error.empty() ? QString("Could not save") : what + QString::fromStdString(error);
    }
    if (--saves_pending_ == 0) FinishSave(save_error_.isEmpty(), save_error_);
  };
  // The display settings count too, so Save doesn't report done (and close) before they fail.
  saves_pending_ = prefs_to_save ? 1 : 0;
  if (prefs_to_save) {
    const std::optional<bool> start_on_login = prefs_to_save->start_on_login;
    api::SaveFrontendPrefsAsync(
        this, *prefs_to_save,
        [this, done, start_on_login, prefs = merged_prefs](PatchConfigResult result) {
          // Only once saved, so a failed save is still unsaved and sent again.
          if (result.ok) {
            for (const PrefField& field : pref_fields_) field.mark_saved();
            continue_count_saved_ = continue_count_->value();
            trailer_volume_saved_ = trailer_volume_->value();
            sidebar_style_saved_ = sidebar_style_->Current();
            shown_prefs_ = prefs;
            emit PrefsSaved(prefs);
            if (start_on_login && !bigscreen::ApplyStartOnLogin(*start_on_login))
              notify::Warn(this, "Could not change Mira's login entry in ~/.config/autostart.");
          }
          done(result, "Display settings: ");
        });
  }
  saves_pending_ += SaveChanged(this, fields_, done);
  if (saves_pending_ == 0) FinishSave(true, {});
}

void SettingsPanel::FinishSave(bool ok, const QString& error) {
  change_bar_->SetBusy(false);
  Refresh();
  emit SaveFinished(ok, error);
  // Once everything is saved: display settings take a restart.
  if (std::exchange(restart_prompt_, false) && ok) {
    notify::Confirm(this, "Restart Mira?", "Mira applies this the next time it opens",
                    "Restart now", [] { display::Restart({"--desktop"}); });
  }
}

// --- Mira folders ----------------------------------------------------------

namespace {

QStringList ListValue(const ConfigResult& config, const std::string& key) {
  QStringList list;
  const auto it = config.values.find(key);
  if (it == config.values.end()) return list;
  for (const std::string& item : mapping::ParseListText(it->second))
    list << QString::fromStdString(item);
  return list;
}

}  // namespace

// What removed games left on disk: their prefixes and save backups, kept for when a game comes
// back, and files still there to add back.
void SettingsPanel::ShowRemovedGames() {
  const auto request = removed_request_.Next();  // only the newest reply is shown
  api::GetRemovedGamesAsync(
      this, /*all=*/false, /*sizes=*/true, [this, request](RemovedGamesResult result) {
        if (removed_row_ == nullptr || !request.Current()) return;
        removed_row_->ClearRows();
        nav_->SetRowGateVisible(removed_row_, result.ok && !result.games.empty());
        if (result.games.empty()) removed_row_->CloseWindow();
        removed_row_->SetSummary(result.games.size() == 1
                                     ? QString("1 game")
                                     : QString("%1 games").arg(result.games.size()));
        for (const RemovedGame& game : result.games) {
          QStringList kept;
          if (game.prefix_bytes > 0)
            kept << "Prefix " + SizeText(static_cast<qint64>(game.prefix_bytes));
          if (game.saves_bytes > 0)
            kept << "Save backups " + SizeText(static_cast<qint64>(game.saves_bytes));
          const bool download = CanDownloadAgain(game);
          if (!game.install_path.empty())
            kept << "Files still in " + HomeRelative(QString::fromStdString(game.install_path));
          if (const QString host = QUrl(QString::fromStdString(game.download_links.empty()
                                                                   ? std::string()
                                                                   : game.download_links.front()))
                                       .host();
              download && !host.isEmpty())
            kept << "Downloaded from " + host;
          auto* row =
              new SettingRow(QString::fromStdString(game.name), kept.join(" · "), removed_row_);
          if (!game.install_path.empty()) {
            auto* add = new QPushButton("Add back", row);
            connect(add, &QPushButton::clicked, this, [this, game] {
              actions::AddBackRemovedGame(this, game, [this] { ShowRemovedGames(); });
            });
            row->AddControl(add);
          } else if (download) {
            auto* again = new QPushButton("Download again", row);
            connect(again, &QPushButton::clicked, this, [this, game, again] {
              again->setEnabled(false);
              again->setText("Downloading…");
              actions::DownloadRemovedGame(this, game, [this](bool queued) {
                if (!queued) ShowRemovedGames();
              });
            });
            row->AddControl(again);
          }
          // Every row can leave the list: Delete when something was kept, Forget when only the
          // game's own files are left, which stay where they are.
          const bool kept_data = KeptData(game);
          auto* remove = new QPushButton(kept_data ? "Delete" : "Forget", row);
          connect(remove, &QPushButton::clicked, this, [this, game] {
            actions::ForgetRemovedGames(this, {game}, [this] { ShowRemovedGames(); });
          });
          row->AddControl(remove);
          removed_row_->AddRow(row);
        }
      });
}

void SettingsPanel::AddMiraFoldersCard(SettingsPage* page) {
  mira_folders_card_ = page->AddCard("Mira folders");
}

void SettingsPanel::ShowMiraFolders(const ConfigResult& config) {
  if (mira_folders_card_ == nullptr) return;
  mira_folders_card_->ClearRows();
  const QStringList folders = ListValue(config, "mira_folders");
  // As a folder list's rows (components/ListEdit): under the row that adds one, each with its
  // space.
  auto* add_row = new SettingRow(
      "Folders",
      "Pick a folder on another disk: Mira makes Games and Applications in it and watches it. "
      "Drop a game, app, ROM or archive into it and Mira sorts it into place.",
      mira_folders_card_);
  auto* items = new QWidget(add_row);
  auto* items_layout = new QVBoxLayout(items);
  items_layout->setContentsMargins(0, 0, 0, 0);
  items_layout->setSpacing(0);
  // Each disk's space is asked off the GUI thread: a sleeping or network disk can take seconds.
  QList<QPointer<QLabel>> spaces;
  for (const QString& folder : folders) {
    auto* row = new QWidget(items);
    QHBoxLayout* line = ListItemRow(row, /*button_last=*/folders.size() > 1);
    auto* icon = new QLabel(row);
    icons::Follow(icon, icons::Glyph::Folder, 16);
    line->addWidget(icon);
    auto* path = new QLabel(HomeRelative(ExpandHome(folder)), row);
    path->setMinimumHeight(kControlHeight);
    line->addWidget(path, /*stretch=*/1);
    auto* free = new QLabel(row);
    SetTextStyle(free, text::kSubtle);
    line->addWidget(free);
    spaces << free;
    items_layout->addWidget(row);
    if (folders.size() > 1) {
      QToolButton* remove = NewRemoveButton(row);
      line->addWidget(remove);
      connect(remove, &QToolButton::clicked, this, [this, folder] {
        notify::Confirm(
            this, "Remove this Mira folder?",
            "Its games and apps leave the library. Nothing is deleted from the "
            "disk, and adding the folder again brings them back.",
            "Remove", [this, folder] {
              EditMiraFolders([folder](QStringList& folders) { folders.removeAll(folder); });
            });
      });
    }
  }
  async::Run(
      this,
      [folders] {
        QStringList texts;
        for (const QString& folder : folders) {
          const QStorageInfo drive(ExpandHome(folder));
          texts << (drive.isValid()
                        ? QString("%1 GB free").arg(drive.bytesAvailable() / 1'000'000'000)
                        : QString("Not there: its disk isn't mounted"));
        }
        return texts;
      },
      std::function<void(QStringList)>([spaces](const QStringList& texts) {
        for (qsizetype i = 0; i < spaces.size() && i < texts.size(); ++i)
          if (spaces[i]) spaces[i]->setText(texts[i]);
      }),
      async::Lane::Slow);
  add_row->SetBelowFlush(items);
  auto* add = new QPushButton("Add folder…", add_row);
  connect(add, &QPushButton::clicked, this, [this] {
    const QString folder = QFileDialog::getExistingDirectory(this, "Choose a Mira folder");
    if (folder.isEmpty()) return;
    EditMiraFolders([folder](QStringList& folders) {
      if (std::ranges::none_of(folders, [&](const QString& f) { return ExpandHome(f) == folder; }))
        folders << folder;
    });
  });
  add_row->AddControl(add);
  mira_folders_card_->AddRow(add_row);
  nav_->RegisterRow(add_row, "mira folder disk drive storage library add second");
}

void SettingsPanel::EditMiraFolders(const std::function<void(QStringList& folders)>& edit) {
  // From the settings as saved now: they may have been saved since this page loaded.
  api::GetConfigAsync(this, [this, edit](ConfigResult config) {
    if (!config.ok) {
      notify::FailedRequest(this, "Could not change the Mira folders", config.error);
      return;
    }
    QStringList folders = ListValue(config, "mira_folders");
    edit(folders);
    SaveMiraFolders(folders);
  });
}

void SettingsPanel::SaveMiraFolders(const QStringList& folders) {
  const std::string json = QJsonDocument(QJsonArray::fromStringList(folders))
                               .toJson(QJsonDocument::Compact)
                               .toStdString();
  api::PatchConfigAsync(
      this, {{"mira_folders", "an array of strings", json}}, [this](PatchConfigResult result) {
        if (!result.ok) {
          notify::FailedRequest(this, "Could not change the Mira folders", result.error);
          return;
        }
        ReloadValues();
      });
}

}  // namespace mira_gui
