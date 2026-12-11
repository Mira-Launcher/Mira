#pragma once

#include <QWidget>
#include <optional>
#include <vector>

class QLabel;
class QPushButton;

namespace mira_gui {

class ArtworkStore;
class DownloadList;
class DownloadTracker;
class LinkDownloads;
class PageHeader;
class Card;

// Every download and install, as a page of the window like Runners: what needs the user, what's
// running, what waits, and what finished, each in a card of its own. The speed limit and the rest
// live in Settings › Downloads and installers, one click away.
class DownloadsPage : public QWidget {
  Q_OBJECT

 public:
  DownloadsPage(LinkDownloads* links, DownloadTracker* tracker, ArtworkStore* artwork,
                QWidget* parent = nullptr);

 signals:
  void CloseRequested();  // a row opened something else, which the page makes way for
  void SettingsRequested();
  void ShowGameRequested(const QString& id);
  void LogRequested(const QString& channel, const QString& title);

 private:
  struct Section {
    Card* card = nullptr;
    DownloadList* list = nullptr;
  };

  void Refresh();
  void UpdateHeader();
  void EditPasswords();
  // One download's ⋮ menu, and what its items ask.
  void ShowLinkMenu(const QString& id, const QPoint& at);
  // A one-line answer from a small dialog; nullopt when cancelled.
  std::optional<QString> AskText(const QString& title, const QString& message, const QString& value,
                                 const QString& placeholder, const QString& button,
                                 bool path = false);

  LinkDownloads* links_;
  DownloadTracker* tracker_;
  std::vector<Section> sections_;
  PageHeader* header_ = nullptr;  // its subtitle sums up what runs
  QLabel* empty_ = nullptr;
  QPushButton* pause_all_ = nullptr;
};

}  // namespace mira_gui
