#include "Notify.h"

#include <QPointer>
#include <QPushButton>
#include <QWidget>

#include "../components/Button.h"
#include "../components/PopupDialog.h"
#include "../components/Variants.h"
#include "../theme/Theme.h"
#include "SystemNotifier.h"

namespace mira_gui::notify {
namespace {

using system_notifier::Urgency;

// A blank line apart in a notification or popup; a compact Activity row asks for one line break.
QString JoinDetail(const QString& detail, const QString& hint, const char* gap = "\n\n") {
  if (detail.isEmpty()) return hint;
  if (hint.isEmpty()) return detail;
  return detail + gap + hint;
}

Tone ToneOf(Level level) {
  switch (level) {
    case Level::Success:
      return Tone::Success;
    case Level::Warning:
      return Tone::Warning;
    case Level::Error:
      return Tone::Danger;
    case Level::Info:
      break;
  }
  return Tone::Info;
}

Fallback& CurrentFallback() {
  static Fallback fallback;
  return fallback;
}

// For when no notification service took it: the owner's fallback (Activity), else a popup.
void Undelivered(QWidget* parent, Level level, const QString& what, const QString& detail,
                 const QString& hint, const QString& action, std::function<void()> activate,
                 const ApiError& cause = {}) {
  if (const Fallback& fallback = CurrentFallback()) {
    fallback(level, what, JoinDetail(detail, hint, "\n"), cause);
    return;
  }
  auto* dialog = new PopupDialog(parent, ToneOf(level), "Mira");
  dialog->SetMessage(what);
  if (const QString body = JoinDetail(detail, hint); !body.isEmpty()) dialog->SetDetail(body);
  if (!action.isEmpty() && activate) dialog->SetAction(action, std::move(activate));
  dialog->AddButton("OK", /*accept_role=*/true, /*default_button=*/true);
  dialog->Ask();
}

}  // namespace

void SetFallback(Fallback fallback) {
  CurrentFallback() = std::move(fallback);
}

void Failed(QWidget* parent, const QString& what, const QString& detail, Lasts lasts) {
  FailedWithAction(parent, what, detail, QString(), QString(), {}, lasts);
}

void FailedWithHint(QWidget* parent, const QString& what, const QString& detail,
                    const QString& hint, Lasts lasts) {
  FailedWithAction(parent, what, detail, hint, QString(), {}, lasts);
}

namespace {

// The click lands with Mira possibly hidden in the tray or behind other
// windows, so bring it forward before routing anywhere inside it.
std::function<void()> RaiseThen(QWidget* parent, std::function<void()> activate) {
  QPointer<QWidget> window = parent != nullptr ? parent->window() : nullptr;
  return [window, activate] {
    if (window) {
      window->show();
      window->raise();
      window->activateWindow();
    }
    activate();
  };
}

void FailedBecause(QWidget* parent, const QString& what, const QString& detail, const QString& hint,
                   const QString& action, std::function<void()> activate, const ApiError& cause,
                   Lasts lasts) {
  const std::function<void()> on_action =
      activate ? RaiseThen(parent, activate) : std::function<void()>();
  system_notifier::Send(
      lasts == Lasts::UntilDismissed ? Urgency::Persistent : Urgency::Transient, what,
      JoinDetail(detail, hint), action, on_action, {},
      [parent = QPointer<QWidget>(parent), what, detail, hint, action, activate, cause] {
        Undelivered(parent, Level::Error, what, detail, hint, action, activate, cause);
      });
}

}  // namespace

void FailedWithAction(QWidget* parent, const QString& what, const QString& detail,
                      const QString& hint, const QString& action, std::function<void()> activate,
                      Lasts lasts) {
  FailedBecause(parent, what, detail, hint, action, std::move(activate), {}, lasts);
}

void AskOutOfSight(QWidget* parent, const QString& title, const QString& body,
                   const QString& action, std::function<void()> activate,
                   std::function<void()> dismissed, std::function<void()> undelivered) {
  system_notifier::Send(Urgency::Persistent, title, body, action,
                        RaiseThen(parent, std::move(activate)), std::move(dismissed),
                        std::move(undelivered));
}

void FailedRequest(QWidget* parent, const QString& what, const ApiError& error, Lasts lasts) {
  const std::optional<error_help::Action> action = error_help::ActionFor(error);
  FailedBecause(parent, what, QString::fromStdString(error.message), error_help::HintFor(error),
                action ? action->label : QString(), action ? action->run : std::function<void()>(),
                error, lasts);
}

void Warn(QWidget* parent, const QString& text) {
  system_notifier::Send(Urgency::Persistent, "Mira", text, QString(), {}, {},
                        [parent = QPointer<QWidget>(parent), text] {
                          Undelivered(parent, Level::Warning, text, QString(), QString(), QString(),
                                      {});
                        });
}

void Warn(QWidget* parent, const QString& text, const ApiError& error) {
  const std::optional<error_help::Action> action = error_help::ActionFor(error);
  const QString hint = error_help::HintFor(error);
  const QString label = action ? action->label : QString();
  const std::function<void()> run = action ? action->run : std::function<void()>();
  system_notifier::Send(Urgency::Persistent, text, hint, label,
                        run ? RaiseThen(parent, run) : std::function<void()>(), {},
                        [parent = QPointer<QWidget>(parent), text, hint, label, run, error] {
                          Undelivered(parent, Level::Warning, text, QString(), hint, label, run,
                                      error);
                        });
}

void Notice(QWidget* parent, const QString& text, Level level) {
  system_notifier::Send(Urgency::Transient, "Mira", text, QString(), {}, {},
                        [parent = QPointer<QWidget>(parent), text, level] {
                          if (level == Level::Warning || level == Level::Error)
                            Undelivered(parent, level, text, QString(), QString(), QString(), {});
                        });
}

void Info(QWidget* parent, const QString& title, const QString& message) {
  auto* dialog = new PopupDialog(parent, Tone::Info, title);
  dialog->SetMessage(message);
  dialog->AddButton("OK", /*accept_role=*/true, /*default_button=*/true);
  dialog->Ask();
}

void Confirm(QWidget* parent, const QString& title, const QString& question, const QString& accept,
             std::function<void()> accepted, bool destructive, std::function<void()> declined) {
  auto* dialog = new PopupDialog(parent, destructive ? Tone::Warning : Tone::Info, title);
  dialog->SetMessage(question);
  // Cancel keeps focus on anything destructive: a stray Return should
  // never pick the dangerous answer.
  Button* go = dialog->AddButton(accept, /*accept_role=*/true, !destructive);
  dialog->AddButton("Cancel", /*accept_role=*/false, destructive);
  if (destructive) go->SetKind(ButtonKind::Danger);
  dialog->Ask([accepted = std::move(accepted), declined = std::move(declined)](int result) {
    if (result == QDialog::Accepted) {
      accepted();
    } else if (declined) {
      declined();
    }
  });
}

void LeaveUnsaved(QWidget* parent, const QString& what, std::function<void()> save,
                  std::function<void()> leave) {
  auto* dialog = new PopupDialog(parent, Tone::Warning, "Unsaved changes");
  dialog->SetMessage(what);
  constexpr int kSave = 1;
  constexpr int kDiscard = 2;
  dialog->AddButton("Save and exit", kSave, /*default_button=*/true);
  dialog->AddButton("Exit without saving", kDiscard, /*default_button=*/false);
  dialog->Ask([save = std::move(save), leave = std::move(leave)](int result) {
    if (result == kSave) save();
    if (result == kDiscard) leave();
  });
}

Level LevelFromString(const QString& text) {
  if (text == "success") return Level::Success;
  if (text == "warning") return Level::Warning;
  if (text == "error") return Level::Error;
  return Level::Info;
}

}  // namespace mira_gui::notify
