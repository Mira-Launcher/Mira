#pragma once

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "../client/ApiError.h"
#include "../client/Async.h"
#include "../client/Types.h"

class QTimer;

namespace mira_gui {

// Everything mirad is installing or downloading, built from the event
// stream: game installers, store installs and updates,
// launcher installs, store helper downloads and runner downloads. mirad
// replays its recent events to a new stream, so this also knows about work
// started before the GUI was.
//
// It also lists mirad's jobs (scans, imports, moves, deletes), from job.*.
//
// Only game installers report how far along they are (bytes written);
// the rest are only started, finished or failed.
class DownloadTracker : public QObject {
  Q_OBJECT

 public:
  // Archive: one in a library or Mira folder, with another app or waiting for the user (Paused).
  // Notice: a failure or warning the desktop's notification service didn't take (none running, or
  // rate-limiting Mira), kept here instead of interrupting with a popup.
  enum class Kind { Game, Title, Launcher, Tool, Runner, Job, Link, Archive, Notice };
  enum class State { Running, Paused, Finished, Failed };

  struct Entry {
    QString key;  // see KeyFor
    Kind kind = Kind::Game;
    QString source;  // a source id; empty for Game and Runner; a Job's kind
    QString ref;     // game id, title ref, bundle key, launcher id, runner tag or job id
    bool update = false;
    State state = State::Running;
    qint64 bytes = 0;      // Game only
    double progress = -1;  // 0..1 when the source reports it (store installs, jobs with steps)
    qint64 eta_seconds = -1;
    double bytes_per_second = -1;
    qint64 downloaded_bytes = -1;  // Title, of total_bytes, when the store reports them
    qint64 total_bytes = -1;       // Title: the download's; Game: a guess at the installed size
    QString message;               // a Job's current step, or what a Link waits on or does
    QString link_password;         // a Link's, given before it's needed
    QString link_state;            // a Link's state as mirad names it
    QString link_game;             // the removed game a Link brings back, else empty
    ApiError error;
    ApiError note;  // a Link's: what will slow it down (DownloadInfo::note)
    QDateTime changed;
  };

  explicit DownloadTracker(QObject* parent = nullptr);

  static QString KeyFor(Kind kind, const QString& source, const QString& ref);
  // The live log of the work an entry stands for (GET /v1/logs/<channel>); work with no log of its
  // own reads the daemon's.
  static QString LogChannelFor(const Entry& entry);
  // "42% · 1.2 GB of 4.5 GB · 12.5 MB/s · 3 min left", as much as the source reported; empty
  // when it reported nothing. `short_form` leaves out the speed.
  static QString ProgressText(const Entry& entry, bool short_form = false);
  // "1.2 GB of 4.5 GB" of a store download, or just its total, and "1.2 GB of about 4 GB" of an
  // installer; empty when the total isn't known.
  static QString SizeProgressText(const Entry& entry);

  // What a cover shows for a running install: the rail's fraction (negative while unknown), the
  // status line ("42% · 3 min left", or what it's doing) and a quieter line under it (the speed).
  struct TileProgress {
    double fraction = -1;
    QString status;
    QString detail;
  };
  static TileProgress TileProgressFor(const Entry& entry);

  // Epic, GOG and Amazon titles: their installs can be paused.
  static bool CanPause(const Entry& entry);

  // Returns whether the event was one of ours.
  bool HandleEvent(const std::string& type, const std::string& data);
  // After missed events: ends running jobs whose finish event was missed, and drops running
  // installs it can't ask about.
  void RecheckJobs();
  // Rows for the installs mirad has paused, e.g. after reconnecting.
  void LoadPaused();

  // A link download as an entry: its row, and the Downloads window's progress text.
  static Entry FromLink(const DownloadInfo& download);
  void SetLink(const DownloadInfo& download);
  void RemoveLink(const QString& id);

  void SetArchives(const std::vector<FoundArchive>& archives);
  void SetArchive(const FoundArchive& archive);
  void RemoveArchive(const QString& path);

  // A Notice row, read as failed: `text` is its name, `detail` (if any) its status line and
  // `cause`'s fix (ErrorHelp) its button. The same text again moves its row to the top instead of
  // adding another.
  void AddNotice(const QString& text, const QString& detail, bool error, const ApiError& cause);

  // Newest first.
  const std::vector<Entry>& Entries() const { return entries_; }
  const Entry* Find(const QString& key) const;
  // The running or paused install of a store title (`ref`, or the ref in a store game's id
  // "<source>-<ref>") or of a game's installer; null when there's none.
  const Entry* LiveInstall(const QString& source, QString ref, const QString& game_id) const;
  // The link download bringing back the removed game `game_id`, unless it finished; null when
  // there's none.
  const Entry* LinkForGame(const QString& game_id) const;
  int RunningCount() const;
  bool AnyClearable() const;  // what ClearFinished would take
  void ClearFinished();

  // A display name for an entry. Store titles use NoteTitle's names, then
  // the game they became, then their ref.
  QString NameFor(const Entry& entry) const;
  void NoteTitle(const QString& source, const QString& ref, const QString& title);

  // The installed game an entry is, or became; empty if none.
  static QString GameIdFor(const Entry& entry);
  // The mirad job a running entry's work runs as, for cancelling it; empty if none is known.
  QString JobFor(const Entry& entry) const;
  // What cancelling that job loses, as mirad words it; empty when nothing is lost.
  QString CancelLoses(const Entry& entry) const;

  // Set by the owner: a tracked game's name, or empty.
  std::function<QString(const std::string& id)> game_name;
  // Set by the owner: a source's display name.
  std::function<QString(const QString& source)> source_name;

 signals:
  // One entry was added or changed; empty when several were (ClearFinished).
  void Changed(QString key);  // a copy: slots may change the entries it came from
  // A running entry moved along (progress, speed, message) and nothing else changed: views that
  // show progress update in place, and lists and pages that only show which entries there are
  // don't rebuild.
  void Progressed(QString key);

 private:
  // Found or added; `raise` moves it to the top, as news.
  Entry& Upsert(Kind kind, const QString& source, const QString& ref, bool raise = true);
  // A cancelled entry's row goes away rather than reading as a failure. True if it was one.
  bool DropIfCancelled(const Entry& entry);
  bool HandleJobEvent(const std::string& type, const std::string& data);
  void Poll();
  void ResolveNames(const QString& source);

  std::vector<Entry> entries_;
  async::Latest paused_request_;
  QSet<QString> cancelled_since_load_;
  QSet<QString> progress_pending_;            // games with a GetInstallProgress call in flight
  QHash<QString, QString> titles_;            // "<source>:<ref>" -> title
  QSet<QString> asked_sources_;               // title lists already fetched to name entries
  std::map<QString, QString> job_by_target_;  // running jobs with their own rows: target -> job id
  std::map<QString, QString> cancel_loses_;   // job id -> its cancel_loses, while it runs
  QTimer* poll_ = nullptr;
};

}  // namespace mira_gui
