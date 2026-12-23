#pragma once

#include <QBuffer>
#include <QColor>
#include <QElapsedTimer>
#include <QHash>
#include <QMovie>
#include <QObject>
#include <QPixmap>
#include <QQueue>
#include <QSet>
#include <QSize>
#include <QString>
#include <QTimer>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "../client/Types.h"

namespace mira_gui {

// Cover art for the library: the real thing when mirad has it, the
// generated placeholder when it doesn't, and one place that knows which is
// which.
//
// The per-game artwork fetch answers 404 for anything never fetched, so a
// library of any size is a burst of requests where most come back empty.
// Three rules keep that from being the frontend's problem:
//
//  - **Ask only for what exists, once.** A game record's `art` (NoteArt)
//    says whether there is a cover and which version; one without isn't
//    asked for, and one is asked again only when its version changes.
//  - **At most `kMaxInFlight` at a time.** Every request is a thread and a
//    socket, and decodes its image there; a 500-game library would
//    otherwise open 500 of both at once.
//  - **Keep what's shown often, and never draw art blurry.** A small copy of
//    every library game's image stays, for drawing it small. Covers drawn at a
//    tile size stay while among the kMaxDrawn most recently drawn, and a store
//    title's small copy with them. A sidebar-sized copy stays for the games the
//    sidebar shows (Keep). Any other size is fetched again from mirad's own
//    cache, with the generated placeholder shown meanwhile, as on first load.
//
// Everything here is main-thread only.
class ArtworkStore : public QObject {
  Q_OBJECT

 public:
  explicit ArtworkStore(QObject* parent = nullptr);

  // The cover to draw for this game at this tile size. Never empty: a game
  // with no artwork gets its placeholder, so a caller never has to decide
  // what to show instead. The first call for an id also queues the fetch.
  QPixmap Cover(const GameSummary& game, QSize tile, qreal device_pixel_ratio);
  // The same by id, name and source, for a painter that has only those.
  QPixmap CoverById(const QString& id, const QString& name, QSize tile, qreal device_pixel_ratio,
                    const QString& source = {});

  // The same for a store title that isn't installed yet. Keyed by the id it
  // gets once installed, "<source>-<ref>", so the cover carries over.
  QPixmap TitleCover(const QString& source, const QString& ref, const QString& title, QSize tile,
                     qreal device_pixel_ratio);

  // One vivid color that stands for this game's cover (its placeholder's,
  // until real artwork arrives), for tinting small things like sidebar rows.
  QColor CoverColor(const QString& id);

  // True once it's known the game has no art in this slot, rather than not asked or on its way.
  bool LacksSlotArt(const std::string& id, const std::string& slot) const;

  // A game's other art slot ("hero"), sidebar-sized for a kept game and the small
  // copy for any other. Null until fetched, or when the game has none; the
  // first call queues the fetch, and SlotArtChanged says when it landed.
  QPixmap SlotArt(const std::string& id, const std::string& slot);

  // True only if real artwork is held for this id. False covers both "asked
  // and there was none" and "not asked yet", which is what a bulk re-fetch
  // wants: neither one has a cover to show.
  bool HasArtwork(const std::string& id) const;

  // The unscaled artwork for this id, for a caller that wants to fit it
  // itself rather than Cover()'s tile-shaped crop: the sidebar-sized copy where BannerCover asked
  // for one (null while it's fetched), the small copy for any other. Null until fetched, call
  // EnsureRequested() first.
  QPixmap RawArtwork(const std::string& id) const;
  // RawArtwork, large enough for a kept game's banner when it has no hero. Only a cover asked for
  // here keeps a copy that big.
  QPixmap BannerCover(const std::string& id);
  // A copy at most 128 px on a side, kept for every cover held, for drawing it small.
  QPixmap SmallArtwork(const std::string& id) const {
    return thumbs_.value(QString::fromStdString(id));
  }

  // A store title's cover drawn ahead at this size, for a tile about to scroll into view.
  void PrefetchTitle(const QString& source, const QString& ref, QSize tile,
                     qreal device_pixel_ratio);
  // A cover already held (a game's or a store title's id) drawn ahead at this size, for a zoom on
  // its way there, so it ends on sharp covers.
  void PrefetchCover(const QString& id, QSize tile, qreal device_pixel_ratio);

  // Queues the fetch if this id hasn't been asked about yet, without also
  // scaling/caching a Cover() for some tile size nobody asked for.
  void EnsureRequested(const std::string& id);

  // What a game record or art event says about this game's cover (its
  // `art`). No cover means nothing to ask for; a new version is fetched
  // again, with the old image shown until it lands. Unset does nothing.
  void NoteArt(const std::string& id, const std::optional<ArtVersions>& art);

  // Forget everything known about one game's artwork and fetch it again.
  void Invalidate(const std::string& id);

  // mirad fetched a store title's cover. Refetches it if TitleCover has
  // asked for it and got nothing yet; otherwise the first ask gets it.
  void TitleArtworkReady(const std::string& id);

  // Drop the scaled copies only; the originals are still good. For a
  // rename, which changes the placeholder's initials but not the artwork.
  void InvalidateRendering(const std::string& id);

  // The same, for every game at once, when the theme changed a value covers are drawn with (the
  // tile radius, the placeholder colors in ui/CoverArt). Any other change, such as hidden mode's
  // accent, keeps them.
  void ThemeChanged();

  // While on (a zoom moving; see ZoomSettle), a cover not already scaled is scaled quickly and not
  // kept, so each step costs little. Counted, so it stays on while any view zooms. Off again, every
  // cover drawn that way is announced as changed, so a view that didn't zoom draws it again too.
  void SetQuickScaling(bool quick);
  bool QuickScaling() const { return quick_; }

  // The games whose sidebar-sized images stay (the sidebar's pinned and recently
  // played); any other's is dropped once its sizes are drawn.
  void Keep(const QSet<QString>& ids);
  // A view draws covers at this width (a ZoomSettle's), until it lets go; ForgetWidth keeps those.
  void HoldWidth(int width) { ++held_widths_[width]; }
  void LetGoWidth(int width);
  // Drops the covers drawn at this tile width, unless a view still holds it, for a view now drawing
  // at `now`.
  void ForgetWidth(int width, int now);

  // With the window in the tray: every image goes, small copies too. Restore fetches the
  // sidebar's covers again, and a cover drawn again is fetched, its placeholder shown meanwhile.
  void Release();
  void Restore();
  // Drops the covers not drawn since `mark` (a Clock() reading), once another page has taken the
  // grid's place.
  void ForgetDrawnBefore(qint64 mark);
  // mirad is back: covers whose fetch failed are announced, and asked again when drawn.
  void RetryFailed();
  qint64 Clock() const { return clock_.elapsed(); }
  // After dropping images: hands their memory back to the system, which glibc keeps otherwise.
  // Waits for pages being closed and fetches under way, and for a zoom or scroll still going.
  void ReturnMemory();
  bool DrawnSince(qint64 mark) const { return last_draw_ >= mark; }

 signals:
  // An animated cover moved to its next frame: drawn again at the sizes it's shown at.
  void CoverFrame(const QString& id);
  // Real artwork arrived (or was dropped) for this id; whatever is drawing
  // it should ask for the cover again.
  void CoverChanged(const QString& id);
  // The same for a SlotArt slot.
  void SlotArtChanged(const QString& id);
  // Requests for tiles no longer drawn were dropped: a view repaints, asking again for any still
  // shown.
  void RequestsDropped();

 private:
  // `ahead` waits behind everything asked for by a draw.
  void Request(const QString& id, bool ahead = false);
  // The next request off `queue`, dropping store titles that scrolled away before their turn.
  bool NextRequest(QQueue<QString>& queue, QString* id);
  void Pump();
  // Forgets the image held for a key; true if there was one.
  bool Drop(const QString& key);
  // Whether a sidebar-sized copy of this key is kept: a kept game's hero, or its cover when
  // that's its banner.
  bool WantsSidebarCopy(const QString& key) const;
  // The sidebar-sized copy where one is kept, else the small copy, else null.
  QPixmap Held(const QString& key) const;
  // Fetches a held image again to draw it at this size.
  void Refetch(const QString& id, QSize tile, qreal device_pixel_ratio);
  // Stores a drawn cover, dropping store titles' copies nothing else holds any more.
  void KeepScaled(const QString& key, const QPixmap& cover);
  // Marks a cover as just drawn; past kMaxDrawn, Trim drops the least recently drawn's copies.
  void Touch(const QString& id);
  void Trim();
  void TrimTo(int keep, qint64 recent);
  QPixmap Placeholder(const QString& id, const QString& name, QSize tile, qreal device_pixel_ratio,
                      const QString& source) const;
  // CoverById and TitleCover's shared body.
  QPixmap Draw(const QString& id, const QString& name, QSize tile, qreal device_pixel_ratio,
               const QString& source = {});

  static constexpr int kMaxInFlight = 8;

  // Keys are a cover's id or a slot's "id#slot" (which also key answered_/queued_/pending_).
  QHash<QString, QPixmap> sidebar_;             // at up to kSidebarArt, see WantsSidebarCopy
  QSet<QString> kept_;                          // game ids
  QSet<QString> banner_covers_;                 // those of kept_ whose cover is their banner
  std::optional<QSet<QString>> released_kept_;  // kept_ while Released
  QSet<QString> library_;           // ids drawn as library games, whose small copies always stay
  QHash<QString, QPixmap> thumbs_;  // a small copy of every image held
  // Covers as drawn, by "id@tile width"; a store title's only while among the most recently drawn.
  QHash<QString, QPixmap> scaled_;
  // Each library game's newest smooth copy, scaled quickly while the zoom moves.
  QHash<QString, QPixmap> last_drawn_;
  // The placeholder shown at a size while its cover is fetched again for it, by "id@tile width".
  QHash<QString, QPixmap> loading_;
  // Sizes asked for while only the small copy was held, drawn when the full image is back.
  QHash<QString, QList<std::pair<QSize, qreal>>> wanted_;
  QSet<QString> refetching_;               // asked again for a size, not because the art changed
  QHash<QString, QColor> colors_;          // CoverColor's, by id
  std::tuple<int, int, int> drawn_with_;   // the theme values ThemeChanged compares
  QHash<QString, QString> slot_versions_;  // from NoteArt; empty for none
  bool quick_ = false;
  int zooming_ = 0;                   // views whose zoom turned quick scaling on
  QSet<QString> drawn_quickly_;       // stand-ins drawn while quick_, announced once it's off
  QSet<QString> answered_;            // asked and heard back, either way
  QSet<QString> failed_;              // of answered_, those mirad didn't answer
  QSet<QString> queued_;              // in `pending_` or in flight
  QSet<QString> ask_again_;           // in flight when mirad said it has art now
  QHash<QString, QString> versions_;  // cover version by id, from NoteArt; empty for none
  QQueue<QString> pending_;
  QQueue<QString> ahead_;                                       // PrefetchTitle's
  QHash<QString, std::pair<std::string, std::string>> titles_;  // id -> {source, ref}
  QHash<QString, qint64> drawn_;  // covers drawn at tile size, by when last drawn (clock_ ms)
  qint64 last_draw_ = -1;         // the newest of those
  QHash<int, int> held_widths_;   // cover width -> views drawing at it
  QElapsedTimer clock_;
  QTimer return_memory_;
  // An animated cover (a GIF) plays while it's drawn, at the sizes it's drawn at.
  struct Animation {
    QByteArray bytes;
    std::unique_ptr<QBuffer> buffer;
    std::unique_ptr<QMovie> movie;
    struct Size {
      QSize tile;
      qreal device_pixel_ratio = 1;
      qint64 drawn_at = 0;
    };
    std::vector<Size> sizes;  // each size drawn, with when it last was
    qint64 drawn_at = 0;
  };
  std::map<QString, std::unique_ptr<Animation>> animations_;
  void Animate(const QString& id, QByteArray bytes);
  void NextFrame(const QString& id);
  bool trim_queued_ = false;
  bool drop_signal_queued_ = false;
  int in_flight_ = 0;
  int generation_ = 0;  // raised by Release, which drops the fetches begun before it
};

}  // namespace mira_gui
