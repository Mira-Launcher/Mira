#include "SourceSetupCard.h"

#include <QLabel>
#include <QVBoxLayout>
#include <algorithm>

#include "../client/api/Library.h"
#include "../components/Button.h"
#include "../components/Labels.h"
#include "../components/Metrics.h"
#include "../setup/EmulatorPanel.h"
#include "../setup/OfficePanel.h"
#include "../setup/SignInPanel.h"
#include "../system/PackageInstall.h"
#include "SourceText.h"

namespace mira_gui {

SourceSetupCard::SourceSetupCard(const SourceInfo& source, QWidget* parent)
    : SheetCard("Set up " + source.name, parent), source_(source) {
  setVisible(false);
  error_ = MakeLabel(this, QString(), text::kError);
  error_->setContentsMargins(kRowPaddingX, 4, kRowPaddingX, 14);
  error_->setVisible(false);
  AddRow(error_);
}

void SourceSetupCard::ShowNeeded(bool needed) {
  if (!needed) {
    // Gone with the setup, so signing out later starts it fresh.
    if (panel_ != nullptr) RemoveRow(panel_);
    panel_ = nullptr;
    setVisible(false);
    return;
  }
  error_->setVisible(false);
  setVisible(true);
  if (panel_ != nullptr) return;
  if (source_.id == "office") {
    auto* panel = new OfficePanel(this, /*header=*/false);
    connect(panel, &OfficePanel::Changed, this, &SourceSetupCard::StatusChanged);
    connect(panel, &OfficePanel::InstallStarted, this, &SourceSetupCard::LauncherInstallStarted);
    connect(panel, &OfficePanel::InstallFailed, this, &SourceSetupCard::LauncherInstallFailed);
    AddPanel(panel);
  } else {
    AddSignInPanel(source_.id);
  }
}

void SourceSetupCard::AddSignInPanel(const QString& id) {
  auto* panel = new SignInPanel(id, this, /*header=*/false);
  connect(panel, &SignInPanel::Connected, this, &SourceSetupCard::StatusChanged);
  connect(panel, &SignInPanel::InstallStarted, this, &SourceSetupCard::LauncherInstallStarted);
  connect(panel, &SignInPanel::InstallFailed, this, &SourceSetupCard::LauncherInstallFailed);
  AddPanel(panel);
}

void SourceSetupCard::AddPanel(QWidget* panel) {
  panel_ = panel;
  panel_->setContentsMargins(kRowPaddingX, 4, kRowPaddingX, 14);
  AddRow(panel_);
}

void SourceSetupCard::ShowStore(bool /*tool_installed*/, bool authenticated) {
  ShowNeeded(!authenticated);
}

void SourceSetupCard::ShowLauncher(const LauncherInfo& launcher, bool /*installing*/) {
  ShowNeeded(!launcher.installed);
}

void SourceSetupCard::ShowSteam(const SteamAccountsResult& steam) {
  // Installed, then signed in: Steam's files list the games owned, so the Web API key is optional.
  const int step = !steam.installed ? 1 : steam.accounts.empty() ? 2 : 0;
  if (step == steam_step_) return;  // asked again and again while it waits; its button stays
  steam_step_ = step;
  if (panel_ != nullptr) RemoveRow(panel_);
  panel_ = nullptr;
  setVisible(step != 0);
  if (step == 0) return;
  error_->setVisible(false);
  SetTitle("Set up " + source_.name);
  auto* panel = new QWidget(this);
  auto* column = new QVBoxLayout(panel);
  column->setContentsMargins(0, 0, 0, 0);
  column->setSpacing(10);
  column->addWidget(MakeLabel(
      panel,
      step == 1 ? "Steam isn't installed. Install it and sign in, and your games show up here."
                : "Open Steam and sign in. Your games show up here once you have.",
      text::kDetail));
  auto* button = new Button(step == 1 ? "Install Steam" : "Open Steam", ButtonKind::Primary, panel);
  connect(button, &QPushButton::clicked, this, [this, button, step] {
    button->setEnabled(false);
    if (step == 1) {
      system::EnsurePackages(window(), "steam", "Steam",
                             [self = QPointer(this), button = QPointer(button)](bool) {
                               if (button != nullptr) button->setEnabled(true);
                               if (self != nullptr) emit self->StatusChanged();
                             });
      return;
    }
    api::OpenSteamAsync(this, [this, button = QPointer(button)](StoreActionResult result) {
      if (button != nullptr) button->setEnabled(true);
      if (!result.ok) ShowError("Could not open Steam.", result.error);
    });
  });
  column->addWidget(button, 0, Qt::AlignLeft);
  panel_ = panel;
  panel_->setContentsMargins(kRowPaddingX, 4, kRowPaddingX, 14);
  AddRow(panel_);
}

void SourceSetupCard::ShowEmulator(const EmulatorInfo& emulator) {
  if (auto* shown = qobject_cast<EmulatorPanel*>(panel_.data());
      shown != nullptr && shown->Installing())
    return;
  // Made again each time: its rows follow what mirad says is there.
  if (panel_ != nullptr) RemoveRow(panel_);
  panel_ = nullptr;
  const bool needed =
      !emulator.installed || std::ranges::any_of(emulator.firmware, [](const EmulatorFirmware& f) {
        return f.required && !f.present;
      });
  setVisible(needed);
  if (!needed) return;
  error_->setVisible(false);
  auto* panel = new EmulatorPanel(emulator, this);
  connect(panel, &EmulatorPanel::Changed, this, &SourceSetupCard::StatusChanged);
  panel_ = panel;
  panel_->setContentsMargins(kRowPaddingX, 4, kRowPaddingX, 14);
  AddRow(panel_);
}

void SourceSetupCard::ClearError() {
  error_->setVisible(false);
  if (steam_step_ == 0) setVisible(false);
}

void SourceSetupCard::ShowError(const QString& what, const ApiError& error) {
  setVisible(true);
  if (auto* panel = qobject_cast<SignInPanel*>(panel_.data()))
    return panel->ShowFailure(what, error);
  if (auto* panel = qobject_cast<OfficePanel*>(panel_.data()))
    return panel->ShowFailure(what, error);
  if (auto* panel = qobject_cast<EmulatorPanel*>(panel_.data()))
    return panel->ShowFailure(what, error);
  mira_gui::ShowError(error_, what, error);
}

void SourceSetupCard::ShowSetupFailed(const ApiError& error, bool tool_installed) {
  // A first install's failure is the panel's to show; an update happens once it's gone.
  if (tool_installed)
    ShowError("Updating " + CopyFor(source_.id.toStdString()).tool + " failed.", error);
}

}  // namespace mira_gui
