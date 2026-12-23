#pragma once

#include <QByteArray>
#include <QHash>
#include <QPixmap>
#include <QPointer>
#include <QWidget>
#include <string>
#include <vector>

#include "../client/Types.h"

class QLabel;
class QNetworkAccessManager;
class QScrollArea;

namespace mira_gui {

class StateLine;

class Card;
class ColumnGrid;

// What a game is, from its store's cached info (GET /v1/games/{id}/metadata), as a page in the game
// card's place: an About card (facts, the description, review, ProtonDB and content chips, the
// website), then the screenshots (fetched only once the page opens) and the system requirements.
class StoreInfoPage : public QWidget {
  Q_OBJECT

 public:
  StoreInfoPage(std::string id, QWidget* parent = nullptr);

  // Reads the store info again, as when the game's identity changed.
  void Load();
  void SetColumnWidth(int width);
  // One manager for the screenshots of every store page, thumbnails and full images alike.
  static QNetworkAccessManager* ImageNetwork();

 protected:
  void resizeEvent(QResizeEvent* event) override;

 private:
  void Show(const GameMetadataResult& result);
  void AddScreenshots(const GameMetadata& metadata);
  // A screenshot large over the page, until clicked: `shown` now, the full image at `url` once
  // it arrives.
  void ShowLarge(const QPixmap& shown, const QString& url);

  std::string id_;
  int request_ = 0;
  QScrollArea* scroll_ = nullptr;
  ColumnGrid* grid_ = nullptr;
  StateLine* state_ = nullptr;  // loading, none yet, or the error
  Card* about_ = nullptr;
  Card* screenshots_ = nullptr;
  Card* requirements_ = nullptr;
  QPointer<QLabel> large_;
  // The files of the full images opened on this page, dropped when it reloads. Not unpacked: that's
  // 8 MB each.
  QHash<QString, QByteArray> full_;
};

}  // namespace mira_gui
