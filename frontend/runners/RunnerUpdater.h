#pragma once

#include <QObject>
#include <QString>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "../client/ApiError.h"

class QWidget;

namespace mira_gui {

class DownloadTracker;

// Updates a runner build. Games set to it by hand stay on it unless the user picks them when asked
// first; once the new build is in and nothing uses the old one, this offers to remove it, wherever
// the update was started and whichever page is showing.
class RunnerUpdater : public QObject {
  Q_OBJECT

 public:
  struct Build {
    std::string reference;
    std::string kind;
    std::string name;
    std::string label;
  };

  RunnerUpdater(DownloadTracker* downloads, QWidget* window);

  struct Started {
    bool ok = false;
    bool cancelled = false;  // the user said no when asked which games move
    ApiError error;
  };
  // Starts updating `old` to the release `release`. `started` says whether mirad took it.
  void Update(const Build& old, const std::string& release,
              std::function<void(const Started&)> started);

 signals:
  // Right before a question opens: which games move, or whether to remove the old build.
  void Asking();

 private:
  struct Replacing {
    Build old;
    bool stays_used = false;  // hand-picked games stay on it
  };
  void Start(const Build& old, const std::string& release, std::vector<std::string> also_move,
             bool stays_used, std::function<void(const Started&)> started);
  void DownloadChanged(const QString& key);

  DownloadTracker* downloads_;
  QWidget* window_;
  std::map<std::string, Replacing> replacing_;  // new release name -> build it updates
};

}  // namespace mira_gui
