#include "ContinueRow.h"

#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>
#include <algorithm>

#include "../components/Text.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "ArtworkStore.h"
#include "GameLibraryModel.h"
#include "GamePresentation.h"

namespace mira_gui {
namespace {

const QSize kCover(80, 120);
constexpr int kCardWidth = 340;
constexpr int kCardSpacing = 12;

}  // namespace

ContinueRow::ContinueRow(ArtworkStore* artwork, GameLibraryModel* library, QWidget* parent)
    : QWidget(parent), artwork_(artwork), library_(library) {
  // Its cards don't hold the window wide: fewer show when the row is narrower (FitCards).
  setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(8);
  auto* heading = new QLabel("Continue playing", this);
  SetTextStyle(heading, text::kSection);
  layout->addWidget(heading);
  cards_ = new QHBoxLayout();
  cards_->setSpacing(kCardSpacing);
  layout->addLayout(cards_);
  connect(library_, &QAbstractItemModel::dataChanged, this, &ContinueRow::UpdatePlays);
}

void ContinueRow::resizeEvent(QResizeEvent* event) {
  QWidget::resizeEvent(event);
  FitCards();
}

void ContinueRow::FitCards() {
  const int fit = std::max(1, (width() + kCardSpacing) / (kCardWidth + kCardSpacing));
  int index = 0;
  for (int i = 0; i < cards_->count(); ++i) {
    if (QWidget* card = cards_->itemAt(i)->widget()) card->setVisible(index++ < fit);
  }
}

void ContinueRow::SetGames(const std::vector<const GameSummary*>& games) {
  if (std::ranges::equal(games, shown_,
                         [](const GameSummary* a, const GameSummary& b) { return *a == b; }))
    return;
  // deleteLater: a card's own button may be what got us here.
  while (QLayoutItem* item = cards_->takeAt(0)) {
    if (item->widget() != nullptr) item->widget()->deleteLater();
    delete item;
  }
  shown_.clear();
  covers_.clear();
  plays_.clear();
  for (const GameSummary* game : games) {
    shown_.push_back(*game);
    cards_->addWidget(MakeCard(*game, game->running));
  }
  cards_->addStretch(1);  // cards pack to the left
  FitCards();
  UpdatePlays();
  setVisible(!games.empty());
}

void ContinueRow::UpdatePlays() {
  for (const GameSummary& game : shown_) {
    const auto play = plays_.find(game.id);
    if (play == plays_.end()) continue;
    const QString doing = game.running ? QString() : SavesDoingLabel(library_->SavesDoing(game.id));
    play->second->setText(game.running ? "Stop" : !doing.isEmpty() ? doing : PlayVerb(game));
    play->second->setEnabled(doing.isEmpty() && CanPlayOrStop(game) &&
                             (game.running || !library_->IsLaunching(game.id)));
  }
}

void ContinueRow::RefreshCover(const std::string& id) {
  const auto cover = covers_.find(id);
  if (cover == covers_.end()) return;
  const auto game = std::ranges::find(shown_, id, &GameSummary::id);
  cover->second->setPixmap(artwork_->Cover(*game, kCover, devicePixelRatioF()));
}

QWidget* ContinueRow::MakeCard(const GameSummary& game, bool running) {
  auto* card = new QFrame(this);
  card->setObjectName("continue_card");
  card->setFixedHeight(kCover.height() + 16);
  card->setFixedWidth(kCardWidth);
  const QString id = QString::fromStdString(game.id);
  card->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(card, &QWidget::customContextMenuRequested, this,
          [this, card, id](const QPoint& pos) { emit MenuRequested(id, card->mapToGlobal(pos)); });

  auto* layout = new QHBoxLayout(card);
  layout->setContentsMargins(8, 8, 12, 8);
  layout->setSpacing(12);
  auto* cover = new QLabel(card);
  cover->setFixedSize(kCover);
  cover->setPixmap(artwork_->Cover(game, kCover, devicePixelRatioF()));
  covers_[game.id] = cover;
  layout->addWidget(cover);

  auto* text = new QVBoxLayout();
  text->setSpacing(2);
  auto* name = new QLabel(QString::fromStdString(game.name), card);
  SetTextStyle(name, text::kSection);
  name->setWordWrap(true);
  text->addWidget(name);
  const QString tools = QString::fromStdString(OpenToolsLabel(game));
  const QString when = running            ? QString(RunningLabel(game)) + " now"
                       : !tools.isEmpty() ? tools
                                          : FormatPlayedAgo(game.last_played_at);
  auto* meta = new QLabel(
      IsApp(game) ? when : QString("%1 · %2").arg(when, FormatPlaytime(game.play_seconds)), card);
  SetTextStyle(meta, text::kDetail);
  text->addWidget(meta);
  text->addStretch(1);

  auto* play = new QPushButton(running ? "Stop" : PlayVerb(game), card);
  icons::Follow(play, running ? icons::Glyph::Stop : icons::Glyph::Play,
                running ? &theme::Tokens::error : &theme::Tokens::text);
  plays_[game.id] = play;
  connect(play, &QPushButton::clicked, this, [this, id] { emit PlayToggled(id); });
  auto* actions = new QHBoxLayout();
  actions->addWidget(play);
  actions->addStretch(1);
  text->addLayout(actions);
  layout->addLayout(text, /*stretch=*/1);
  return card;
}

}  // namespace mira_gui
