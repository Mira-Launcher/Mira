#pragma once

#include <QHash>
#include <QObject>
#include <QPixmap>
#include <QString>
#include <cstdint>
#include <vector>

class QNetworkAccessManager;

namespace mira_gui {

// Three example games' covers and heroes from Steam's CDN, for previews before the user has games
// of their own (Set up Mira, a sidebar style card for an empty section). Held in memory only, gone
// with its owner.
class DemoArt : public QObject {
  Q_OBJECT

 public:
  struct Game {
    QString appid;
    QString name;
    int days_ago = 0;  // when it was last played, for the sidebar preview
    std::int64_t PlayedAt() const;
  };
  static const std::vector<Game>& Games();

  explicit DemoArt(QObject* parent);
  // Null until fetched, or when offline.
  QPixmap Cover(int index) const { return covers_.value(index); }
  QPixmap Hero(int index) const { return heroes_.value(index); }

 signals:
  void Loaded();

 private:
  QNetworkAccessManager* network_ = nullptr;
  QHash<int, QPixmap> covers_;
  QHash<int, QPixmap> heroes_;
};

}  // namespace mira_gui
