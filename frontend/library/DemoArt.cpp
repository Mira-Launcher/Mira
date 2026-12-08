#include "DemoArt.h"

#include <QDateTime>
#include <QNetworkAccessManager>
#include <QNetworkReply>

namespace mira_gui {

const std::vector<DemoArt::Game>& DemoArt::Games() {
  static const std::vector<Game> kGames = {
      {"367520", "Hollow Knight", 0},
      {"2379780", "Balatro", 1},
      {"1569580", "Blue Prince", 3},
  };
  return kGames;
}

std::int64_t DemoArt::Game::PlayedAt() const {
  return QDateTime::currentSecsSinceEpoch() - days_ago * std::int64_t{24 * 60 * 60};
}

DemoArt::DemoArt(QObject* parent) : QObject(parent), network_(new QNetworkAccessManager(this)) {
  for (int i = 0; i < static_cast<int>(Games().size()); ++i) {
    for (const bool hero : {false, true}) {
      const QUrl url(QString("https://cdn.cloudflare.steamstatic.com/steam/apps/%1/%2")
                         .arg(Games()[i].appid, hero ? "library_hero.jpg" : "library_600x900.jpg"));
      QNetworkReply* reply = network_->get(QNetworkRequest(url));
      connect(reply, &QNetworkReply::finished, this, [this, reply, i, hero] {
        reply->deleteLater();
        QPixmap art;
        if (reply->error() != QNetworkReply::NoError || !art.loadFromData(reply->readAll())) return;
        // Kept no bigger than the previews draw it.
        art = art.scaled(hero ? QSize(960, 310) : QSize(240, 360), Qt::KeepAspectRatioByExpanding,
                         Qt::SmoothTransformation);
        (hero ? heroes_ : covers_).insert(i, art);
        emit Loaded();
      });
    }
  }
}

}  // namespace mira_gui
