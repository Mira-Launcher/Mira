#include "WebImage.h"

#include <QImage>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>

#include "../client/Async.h"

namespace mira_gui {

namespace {
constexpr qsizetype kMaxImageBytes = 8 * 1024 * 1024;
}  // namespace

void FetchWebImage(QNetworkAccessManager* network, const QString& url, QObject* context,
                   std::function<void(const QPixmap&, const QByteArray&)> done) {
  const QUrl web(url);
  if (!web.isValid() || (web.scheme() != "https" && web.scheme() != "http")) return;
  QNetworkReply* reply = network->get(QNetworkRequest(web));
  QObject::connect(reply, &QNetworkReply::downloadProgress, reply,
                   [reply](qint64 received, qint64) {
                     if (received > kMaxImageBytes) reply->abort();
                   });
  // Freed even when `context` goes first: the manager may outlive it.
  QObject::connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
  QObject::connect(context, &QObject::destroyed, reply, &QNetworkReply::abort);
  QObject::connect(reply, &QNetworkReply::finished, context, [reply, context, done] {
    const QByteArray data = reply->readAll();
    if (reply->error() != QNetworkReply::NoError || data.size() > kMaxImageBytes) return;
    // Decoded off the GUI thread: a big screenshot takes tens of milliseconds.
    async::Run(
        context, [data] { return QImage::fromData(data); },
        std::function<void(QImage)>([done, data](const QImage& image) {
          if (!image.isNull()) done(QPixmap::fromImage(image), data);
        }));
  });
}

}  // namespace mira_gui
