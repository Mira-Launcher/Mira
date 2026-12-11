#include "SourceSettingsCard.h"

#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>
#include <algorithm>

#include "../app/ErrorHelp.h"
#include "../client/EventHub.h"
#include "../client/api/Config.h"
#include "../client/api/Emulators.h"
#include "../client/api/Runners.h"
#include "../client/api/Stores.h"
#include "../components/Button.h"
#include "../components/FlatCombo.h"
#include "../components/Format.h"
#include "../components/Labels.h"
#include "../components/Metrics.h"
#include "../components/SettingRow.h"
#include "../components/Switch.h"
#include "../components/Text.h"
#include "../theme/Theme.h"
#include "ErrorCodes.h"
#include "SourceText.h"

namespace mira_gui {
namespace {

bool IsSourceKey(const SourceInfo& source, const std::string& key) {
  const std::string id = source.id.toStdString();
  if (source.kind == SourceInfo::Kind::Launcher && key.starts_with("launchers." + id + "."))
    return true;
  if (source.kind == SourceInfo::Kind::Emulator &&
      (key.starts_with("emulators." + id + ".") || key == "emulators.move_added" ||
       key == "emulators.roms_root" || key == "emulators.fullscreen"))
    return true;
  // runner has its own row, collections their own dialog.
  return key.starts_with(id + ".") && key != id + ".runner" && key != "itch.collections";
}

}  // namespace

SourceSettingsCard::SourceSettingsCard(const SourceInfo& source, QWidget* parent)
    : SheetCard(source.name + " settings", parent), source_(source), id_(source.id.toStdString()) {
  status_ = new QLabel(this);
  status_->setVisible(false);
  AddHeaderWidget(status_);

  if (HasRunner()) BuildRunnerRow();
  if (source_.kind == SourceInfo::Kind::Emulator) BuildEmulatorRow();
  connect(EventHub::Instance(), &EventHub::RunnersChanged, this,
          &SourceSettingsCard::RunnersChanged);

  // The link on its own line, the buttons apart under a divider.
  footer_ = new QWidget(this);
  auto* stack = new QVBoxLayout(footer_);
  stack->setContentsMargins(0, 0, 0, 0);
  stack->setSpacing(0);
  auto* all = new Button("All settings", ButtonKind::Link, footer_);
  all->setCursor(Qt::PointingHandCursor);
  connect(all, &QPushButton::clicked, this, [this] {
    emit OpenSettingsRequested(
        settings_.empty() ? QString() : QString::fromStdString(settings_.front().entry.key));
  });
  auto* link_line = new QHBoxLayout();
  link_line->setContentsMargins(12, 8, kRowPaddingX, 6);
  link_line->addWidget(all);
  link_line->addStretch(1);
  stack->addLayout(link_line);
  stack->addWidget(MakeDivider(footer_, Qt::Horizontal));
  auto* footer = new QHBoxLayout();
  footer->setContentsMargins(12, 8, kRowPaddingX, 6);
  footer->addStretch(1);
  // Same pair, and names, as the settings screen's change bar.
  discard_ = new QPushButton("Discard", footer_);
  connect(discard_, &QPushButton::clicked, this, &SourceSettingsCard::Discard);
  footer->addWidget(discard_);
  save_ = new Button("Save", ButtonKind::Primary, footer_);
  save_->setDefault(true);
  connect(save_, &QPushButton::clicked, this, &SourceSettingsCard::Save);
  footer->addWidget(save_);
  stack->addLayout(footer);
  AddRow(footer_);

  UpdateButtons();
  LoadSettings();
}

bool SourceSettingsCard::RunnerDirty() const {
  return runner_ != nullptr && runner_->isEnabled() &&
         runner_->currentData().toString() != runner_ref_;
}

bool SourceSettingsCard::IsDirty() const {
  if (RunnerDirty()) return true;
  return std::ranges::any_of(settings_,
                             [](const SettingEditor& editor) { return editor.Changed(); });
}

void SourceSettingsCard::UpdateButtons() {
  const bool dirty = IsDirty();
  discard_->setEnabled(dirty && !saving_);
  save_->setEnabled(dirty && !saving_);
  if (runner_row_ != nullptr) runner_row_->SetModified(RunnerDirty());
  for (const SettingEditor& editor : settings_) editor.row->SetModified(editor.Changed());
  ApplyDependencies(settings_, [](SettingRow* row, bool shown) { row->setVisible(shown); });
  // Switching every game to a runner that isn't saved yet would be a surprise.
  if (runner_apply_ != nullptr) runner_apply_->setVisible(runner_can_apply_ && !RunnerDirty());
}

void SourceSettingsCard::Discard() {
  if (runner_ != nullptr) SelectRunner(runner_ref_);
  for (SettingEditor& editor : settings_) editor.SetText(editor.original);
  status_->setVisible(false);
  UpdateButtons();
}

void SourceSettingsCard::Save() {
  if (saving_) return;  // the running save reports its own result
  if (!IsDirty()) {
    emit SaveFinished(true);
    return;
  }
  saving_ = true;
  save_error_.clear();
  UpdateButtons();
  // Settings first, then the runner; a failed setting stops there.
  saves_pending_ = SaveChanged(this, settings_, [this](const PatchConfigResult& result) {
    if (!result.ok && save_error_.isEmpty()) save_error_ = error_help::Describe(result.error);
    if (--saves_pending_ > 0) return;
    if (!save_error_.isEmpty()) {
      ShowStatus(save_error_, true);
      FinishSave(false);
      return;
    }
    SaveRunner();
  });
  if (saves_pending_ == 0) SaveRunner();
}

void SourceSettingsCard::SaveRunner() {
  if (!RunnerDirty()) {
    ShowStatus("Saved", false);
    FinishSave(true);
    return;
  }
  runner_serial_.Skip();  // an older load would show the runner from before this save
  api::SetSourceRunnerAsync(
      this, id_, runner_->currentData().toString().toStdString(),
      /*apply_to_games=*/false, [this](SourceRunnerResult result) {
        if (!result.ok) {
          ShowStatus("Could not change the runner: " + error_help::Describe(result.error), true);
          FinishSave(false);
          return;
        }
        ShowRunner(result);
        ShowStatus("Saved", false);
        FinishSave(true);
      });
}

void SourceSettingsCard::FinishSave(bool ok) {
  saving_ = false;
  UpdateButtons();
  emit SaveFinished(ok);
}

// Its own settings live in the emulator.
void SourceSettingsCard::BuildEmulatorRow() {
  auto* row = new SettingRow(
      "Controls, graphics and sound",
      "Set up in " + source_.name + " itself: open it, then use its own settings.", this);
  auto* open = new QPushButton("Open " + source_.name, row);
  connect(open, &QPushButton::clicked, this, [this, open] {
    open->setEnabled(false);
    api::OpenEmulatorAsync(this, id_, [this, open](StoreActionResult result) {
      open->setEnabled(true);
      if (!result.ok)
        ShowStatus("Could not open " + source_.name + ": " + error_help::Describe(result.error),
                   true);
    });
  });
  row->AddControl(open);
  AddRow(row);
}

bool SourceSettingsCard::HasRunner() const {
  return source_.kind == SourceInfo::Kind::Launcher ||
         (source_.kind == SourceInfo::Kind::Store && id_ != "humble");
}

void SourceSettingsCard::Refresh() {
  LoadRunner();
  LoadSettings();
}

void SourceSettingsCard::BuildRunnerRow() {
  const QString runner_doc = source_.kind == SourceInfo::Kind::Launcher
                                 ? "The Wine or Proton build that " + source_.name + " and its " +
                                       CopyFor(id_).item + "s run with."
                                 : "The Wine or Proton build for " + source_.name +
                                       " games that have no runner of their own.";
  runner_row_ = new SettingRow("Runner", runner_doc, this);
  runner_ = new FlatCombo(runner_row_);
  runner_->setEnabled(false);
  connect(runner_, QOverload<int>::of(&QComboBox::activated), this,
          &SourceSettingsCard::UpdateButtons);
  connect(runner_row_, &SettingRow::RevertClicked, this, [this] {
    SelectRunner(runner_ref_);
    UpdateButtons();
  });
  runner_row_->AddControl(runner_);

  auto* note = new QWidget(runner_row_);
  auto* note_row = new QHBoxLayout(note);
  note_row->setContentsMargins(0, 0, 0, 0);
  runner_note_ = new QLabel(note);
  runner_note_->setWordWrap(true);
  SetTextStyle(runner_note_, text::kDetail);
  note_row->addWidget(runner_note_, /*stretch=*/1);
  runner_apply_ = new QPushButton(note);
  runner_apply_->setVisible(false);
  connect(runner_apply_, &QPushButton::clicked, this, [this] {
    runner_serial_.Skip();
    runner_apply_->setEnabled(false);
    api::SetSourceRunnerAsync(this, id_, runner_ref_.toStdString(), /*apply_to_games=*/true,
                              [this](SourceRunnerResult result) {
                                runner_apply_->setEnabled(true);
                                if (!result.ok) {
                                  ShowStatus("Could not switch the " + CopyFor(id_).item +
                                                 "s: " + error_help::Describe(result.error),
                                             true);
                                  return;
                                }
                                ShowStatus("Switched", false);
                                ShowRunner(result);
                              });
  });
  note_row->addWidget(runner_apply_, 0, Qt::AlignTop);
  runner_row_->SetBelow(note);
  AddRow(runner_row_);
  LoadRunner();
}

void SourceSettingsCard::LoadRunner() {
  if (runner_ == nullptr) return;
  api::GetSourceRunnerAsync(this, id_,
                            [this, serial = runner_serial_.Now()](SourceRunnerResult runner) {
                              if (serial.Current()) ShowRunner(runner);
                            });
}

void SourceSettingsCard::SelectRunner(const QString& runner_ref) {
  int index = runner_->findData(runner_ref);
  if (index < 0) {
    runner_->addItem(runner_ref + " (not installed)", runner_ref);
    index = runner_->count() - 1;
  }
  runner_->setCurrentIndex(index);
}

void SourceSettingsCard::FillRunners(const RunnersResult& runners, const QString& pick) {
  runner_->clear();
  runner_->addItem("Default runner", QString());
  runner_->addItem("Auto (best available)", QString("auto"));
  if (runners.ok) {
    for (const RunnerInfo& info : runners.runners) {
      if (info.kind != "wine" && info.kind != "proton") continue;
      const QString label = QString::fromStdString(info.label.empty() ? info.name : info.label);
      runner_->addItem(QString("%1 (%2)").arg(label, QString::fromStdString(info.kind)),
                       QString::fromStdString(info.reference));
    }
  } else if (!pick.isEmpty() && pick != "auto") {
    // The list didn't load: the pick is shown as it is, not as missing.
    runner_->addItem(pick.section(':', 1), pick);
  }
  SelectRunner(pick);
}

void SourceSettingsCard::RunnersChanged() {
  api::ListRunnersAsync(this, [this](RunnersResult runners) {
    // Keeps an unsaved pick; a removed one shows as not installed.
    if (runner_ != nullptr && runner_->isEnabled()) {
      FillRunners(runners, runner_->currentData().toString());
      UpdateButtons();
    }
    for (SettingEditor& editor : settings_) {
      if (editor.combo != nullptr && editor.entry.is_runner_ref)
        FillRunnerCombo(editor.combo, runners, editor.entry);
    }
  });
}

void SourceSettingsCard::ShowRunner(const SourceRunnerResult& runner) {
  runner_can_apply_ = false;
  UpdateButtons();
  if (!runner.ok) {
    runner_->setEnabled(false);
    runner_note_->setText(source_.kind == SourceInfo::Kind::Launcher
                              ? "Install " + source_.name + " to choose its runner."
                          : runner.error.code == mira::codes::kNoRunner
                              ? "Its games don't need one."
                              : "Could not ask mirad: " + error_help::Describe(runner.error));
    return;
  }
  // An unsaved pick stays (the settings editors keep typed edits too).
  const QString pick = RunnerDirty() ? runner_->currentData().toString() : QString();
  runner_ref_ = QString::fromStdString(runner.runner_ref);
  api::ListRunnersAsync(this, [this, pick](RunnersResult runners) {
    FillRunners(runners, pick.isEmpty() ? runner_ref_ : pick);
    runner_->setEnabled(true);
    UpdateButtons();
  });

  const QString item = CopyFor(id_).item;
  if (source_.kind == SourceInfo::Kind::Launcher) {
    runner_note_->setText(runner.games == 0
                              ? source_.name + " and the " + item +
                                    "s it installs share one prefix and runner."
                              : source_.name + " and its " + Counted(runner.games, item) +
                                    " share one prefix, so they switch together.");
  } else if (runner.games == 0) {
    runner_note_->setText("For " + source_.name + " games you install.");
  } else if (runner.differing == 0) {
    runner_note_->setText("All " + Counted(runner.games, item) + " from " + source_.name +
                          " use it.");
  } else {
    runner_note_->setText(
        QString("For new games and ones without their own runner. %1 of %2 games %3 another one.")
            .arg(runner.differing)
            .arg(runner.games)
            .arg(runner.differing == 1 ? "uses" : "use"));
    runner_apply_->setText(runner.differing == 1 ? "Switch it too" : "Switch them too");
    runner_can_apply_ = true;
    UpdateButtons();
  }
}

void SourceSettingsCard::LoadSettings() {
  api::GetConfigSchemaAsync(this, [this](ConfigSchemaResult schema) {
    if (!schema.ok) {
      ShowStatus("Could not load settings: " + error_help::Describe(schema.error), true);
      return;
    }
    if (settings_.empty()) {
      for (ConfigSchemaEntry& entry : schema.entries) {
        if (!IsSourceKey(source_, entry.key)) continue;
        SettingEditor editor;
        editor.entry = std::move(entry);
        settings_.push_back(std::move(editor));
      }
      // An emulator's own settings, then those every emulator shares.
      const std::string own = "emulators." + id_ + ".";
      const auto shared = std::ranges::stable_partition(
          settings_,
          [&](const SettingEditor& editor) { return editor.entry.key.starts_with(own); });
      const size_t first_shared = source_.kind == SourceInfo::Kind::Emulator
                                      ? static_cast<size_t>(shared.begin() - settings_.begin())
                                      : settings_.size();
      for (size_t i = 0; i < settings_.size(); ++i) {
        SettingEditor& editor = settings_[i];
        if (i == first_shared) {
          auto* heading = new QLabel("All emulators", this);
          SetTextStyle(heading, text::kSection);
          heading->setContentsMargins(kRowPaddingX, 12, kRowPaddingX, 2);
          AddRow(heading);
        }
        AddRow(editor.Build(this));
        editor.OnEdited(this, [this] { UpdateButtons(); });
        connect(editor.row, &SettingRow::RevertClicked, this, [this, i] {
          settings_[i].SetText(settings_[i].original);
          UpdateButtons();
        });
      }
      MoveRow(footer_, static_cast<int>(Rows().size()) - 1);  // the buttons stay last
      api::ListRunnersAsync(this, [this](RunnersResult runners) {
        for (SettingEditor& editor : settings_) {
          if (editor.combo != nullptr && editor.entry.is_runner_ref)
            FillRunnerCombo(editor.combo, runners, editor.entry);
        }
      });
    }
    api::GetConfigAsync(this, [this](ConfigResult config) {
      if (!config.ok) {
        ShowStatus("Could not load settings: " + error_help::Describe(config.error), true);
        return;
      }
      for (SettingEditor& editor : settings_) {
        const auto it = config.values.find(editor.entry.key);
        // Kept, not overwritten by a refresh.
        const bool typed = values_loaded_ && editor.Changed();
        editor.original = it != config.values.end() ? it->second : editor.entry.default_display;
        if (typed) continue;
        editor.SetText(editor.original);
        editor.original = editor.Text();
      }
      values_loaded_ = true;
      UpdateButtons();
    });
  });
}

void SourceSettingsCard::ShowStatus(const QString& text, bool error) {
  ShowLine(status_, text, error ? text::kError : text::kDetail);
}

}  // namespace mira_gui
