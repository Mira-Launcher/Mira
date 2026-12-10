#pragma once

#include <QPointer>
#include <QString>

#include "../client/Types.h"
#include "../components/SheetCard.h"
#include "Sources.h"

class QLabel;

namespace mira_gui {

// What a store or launcher still needs before its page is useful: the same panel Set up Mira
// shows (signing in step by step, or installing the launcher), made when first needed. Hidden
// once the source is set up.
class SourceSetupCard : public SheetCard {
  Q_OBJECT

 public:
  SourceSetupCard(const SourceInfo& source, QWidget* parent);

  // A store's state as mirad last said.
  void ShowStore(bool tool_installed, bool authenticated);
  void ShowLauncher(const LauncherInfo& launcher, bool installing);
  // Shown while Steam isn't installed or no account has signed in to it.
  void ShowSteam(const SteamAccountsResult& steam);
  // Shown while the emulator isn't there or lacks a BIOS or firmware it needs.
  void ShowEmulator(const EmulatorInfo& emulator);
  // Shows the card with "<what> <mirad's error>".
  void ShowError(const QString& what, const ApiError& error);
  // Takes away an error that's over (mirad answers again); a ready Steam's card goes with it.
  void ClearError();
  // The tool or launcher's setup job failed; `tool_installed` means it was an update.
  void ShowSetupFailed(const ApiError& error, bool tool_installed);

 signals:
  // Signed in or installed: the page asks mirad for the state again.
  void StatusChanged();
  void LauncherInstallStarted();
  void LauncherInstallFailed();

 private:
  // Shows the card while the source isn't set up, making its panel the first time.
  void ShowNeeded(bool needed);
  // A store's sign-in, or its launcher's install, as the card's one row.
  void AddSignInPanel(const QString& id);
  void AddPanel(QWidget* panel);

  SourceInfo source_;
  QPointer<QWidget> panel_;  // a SignInPanel, Microsoft 365's OfficePanel, or an EmulatorPanel
  QLabel* error_ = nullptr;  // for errors once the panel is gone
  int steam_step_ = -1;      // what Steam's panel shows: 0 nothing, 1 install, 2 sign in, 3 key
};

}  // namespace mira_gui
