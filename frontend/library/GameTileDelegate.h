#pragma once

#include <QSize>
#include <QStyledItemDelegate>
#include <optional>

#include "../activity/DownloadTracker.h"
#include "../components/LayeredTileDelegate.h"

class QAbstractItemView;
class QListView;
class QStandardItem;

namespace mira_gui {

class ArtworkStore;

// Paints one cover tile in the library grid: the artwork, a scrim, the title
// over it, and the status.
//
// Everything it draws comes from the index's roles, plus the cover: an
// index's own DecorationRole if it has one, else the artwork store's cover
// for its TitleCoverRole or IdRole at this delegate's tile size.
class GameTileDelegate : public QStyledItemDelegate, public LayeredTileDelegate {
 public:
  // The roles the grid sets on each item and this delegate reads.
  enum Role {
    IdRole = Qt::UserRole + 1,
    NameRole,
    StatusRole,
    RunningRole,
    // Optional: a round download button in the tile's top-right corner; the text ("Install") is its
    // name. Hit-test clicks with ActionRect.
    ActionRole,
    ActionEnabledRole,
    // Optional: replaces the status line's text ("Installing… 1.2 GB").
    StatusTextRole,
    // Optional: the game's source id, named on the status line.
    SourceRole,
    // Optional: 0..1, or below 0 while busy with no percentage, drawn as a
    // rail between the title and the status line.
    ProgressRole,
    // Optional, with ProgressRole: a quieter line under the status line ("12.5 MB/s").
    ProgressDetailRole,
    // A program rather than a game: "Running", not "Playing".
    AppRole,
    // Optional: "Vortex open", for tools the game opened while it isn't running itself.
    ToolsRole,
    // Optional: a ProtonDB tier ("gold"), drawn as a small pill in the top-left corner.
    ProtonDbRole,
    // Optional: the share of positive Steam reviews (int), on the status line.
    ReviewRole,
    // Optional: a store title's {source, ref}, its cover drawn by the artwork store at paint
    // time, so only tiles on screen are fetched and scaled.
    TitleCoverRole,
    // Optional: true draws the cover faded until the tile is hovered or selected (a title not in
    // the library).
    DimmedRole,
    // Optional: the ActionRole button's icons::Glyph, Download when unset.
    ActionGlyphRole,
    // Optional: the site a title not installed comes from when its store doesn't host it, on the
    // status line after the store's name; or the computer a game that isn't here streams from.
    HostRole,
  };

  // Where the tile's ActionRole button, a round download icon, sits inside its cell (empty without
  // one).
  static QRect ActionRect(const QRect& cell, const QModelIndex& index);
  // The cover inside a `tile` cell, the gap between tiles taken off: what it's drawn and fetched
  // at.
  static QSize CoverSize(QSize tile);
  // Its width alone: the width covers are cached under, so the one a zoom forgets.
  static int CoverWidth(int tile_width);
  // A store title's tile: a running install's rail and lines in place of the pill, or the
  // `idle_action` pill ("Install") while nothing runs.
  static void SetTileProgress(QStandardItem& item,
                              const std::optional<DownloadTracker::TileProgress>& installing,
                              const QString& idle_action);

  // The covers of `view`'s tiles from the first on screen, as many as fit on screen at `tile`,
  // drawn ahead at that size: a zoom on its way there then ends on sharp covers.
  static void PrefetchShown(QListView* view, ArtworkStore* artwork, QSize tile);

  GameTileDelegate(QObject* parent, QSize tile, ArtworkStore* artwork = nullptr);

  void SetTileSize(QSize tile);
  void SetShowStatus(bool show) { show_status_ = show; }
  void SetShowSource(bool show) { show_source_ = show; }
  QSize TileSize() const { return tile_; }
  // Shows `text` over game `id`'s tile in `view` for a few seconds, e.g. why a double-click did
  // nothing.
  static void ShowNote(QAbstractItemView* view, const QString& id, const QString& text);

  QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override;
  void paint(QPainter* painter, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override;
  void PaintUnder(QPainter* painter, const QStyleOptionViewItem& option,
                  const QModelIndex& index) const override;
  void PaintArt(QPainter* painter, const QStyleOptionViewItem& option,
                const QModelIndex& index) const override;
  void PaintOverlay(QPainter* painter, const QStyleOptionViewItem& option,
                    const QModelIndex& index) const override;
  void PaintShading(QPainter* painter, const QStyleOptionViewItem& option,
                    const QModelIndex& index) const override;
  QRect ArtRect(const QStyleOptionViewItem& option) const override;

 private:
  // The art, with its scrim when `shaded`.
  void DrawArt(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index,
               bool shaded) const;

  QSize tile_;
  bool show_status_ = true;
  bool show_source_ = true;
  ArtworkStore* artwork_;
  QString note_id_;  // the tile ShowNote is drawing on, if any
  QString note_;
};

}  // namespace mira_gui
