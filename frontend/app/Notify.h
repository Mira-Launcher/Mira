#pragma once

#include <QColor>
#include <QString>
#include <functional>

#include "ErrorHelp.h"

class QWidget;

namespace mira_gui::notify {

// Failed/Warn: desktop notification that stays until dismissed. Notice: one
// that times out; skip it when the result is already on screen. Popups are
// only for questions (Confirm) and content (Info). When the notification
// service doesn't take one (none running, or rate-limiting Mira), Failed, Warn
// and a warning or error Notice go to SetFallback's handler (a popup while
// none is set); other Notices are dropped.

enum class Level { Info, Success, Warning, Error };

// The wire spelling used by mirad's `notification` event (level field).
// An unknown string reads as Info rather than as an error.
Level LevelFromString(const QString& text);

// --- Notifications -----------------------------------------------------------

// Where an undelivered one goes: `what`, then its detail and hint joined, and the mirad error
// behind it if any (empty otherwise). The library window points this at Activity.
using Fallback = std::function<void(Level level, const QString& what, const QString& detail,
                                    const ApiError& cause)>;
void SetFallback(Fallback fallback);

// The standard failure. `what` names what failed, as a sentence the user
// could have said themselves; `detail` is mirad's own message, verbatim.
void Failed(QWidget* parent, const QString& what, const QString& detail);

// Same, plus one line of what to do about it.
void FailedWithHint(QWidget* parent, const QString& what, const QString& detail,
                    const QString& hint);

// Same, plus an `action` button that raises the window and runs `activate`.
void FailedWithAction(QWidget* parent, const QString& what, const QString& detail,
                      const QString& hint, const QString& action, std::function<void()> activate);

// A question for while the window is hidden or minimized: a persistent
// notification whose `action` raises the window and runs `activate`. `undelivered` runs when no
// notification service took it, so the caller asks in the window instead; `dismissed` runs if it
// closes unanswered.
void AskOutOfSight(QWidget* parent, const QString& title, const QString& body,
                   const QString& action, std::function<void()> activate,
                   std::function<void()> dismissed = {}, std::function<void()> undelivered = {});

// A failed mirad request: its message and hint, plus a button for its fix
// (ui/ErrorHelp). Prefer this over Failed for any result.error.
void FailedRequest(QWidget* parent, const QString& what, const ApiError& error);

// A persistent one-liner with no separate detail, used for mirad's own warnings.
void Warn(QWidget* parent, const QString& text);
// Same, for a warning an error is behind: its hint under `text`, and a button for its fix.
void Warn(QWidget* parent, const QString& text, const ApiError& error);

// A transient one-liner. A Warning or Error `level` still shows as a popup without a notification.
void Notice(QWidget* parent, const QString& text, Level level = Level::Info);

// --- Popups ------------------------------------------------------------------

// Content the user asked to see (e.g. a runner kind's config keys), not a
// notification, the answer to a button.
//
// These popups never wait: each returns at once and answers through its
// callback, which runs only while `parent` still exists. Pass ids and values
// into callbacks, never references into lists that may change meanwhile.
void Info(QWidget* parent, const QString& title, const QString& message);

// A question the caller must not proceed without an answer to. `accept`
// labels the affirmative button with the verb about to happen, never "OK".
// `accepted` runs on that answer, `declined` on Cancel or a close. `destructive`
// keeps the focus on Cancel.
void Confirm(QWidget* parent, const QString& title, const QString& question, const QString& accept,
             std::function<void()> accepted, bool destructive = false,
             std::function<void()> declined = {});

// The unsaved-edits prompt every Back/Close/Quit path shares. `what` names
// what's unsaved, as a sentence ("This game's edits aren't saved."). `save`
// runs on Save and exit, whose finishing is then the caller's cue to leave;
// `leave` on Exit without saving. Neither when closed: the popup's own
// top-right X is the Cancel.
void LeaveUnsaved(QWidget* parent, const QString& what, std::function<void()> save,
                  std::function<void()> leave);

}  // namespace mira_gui::notify
