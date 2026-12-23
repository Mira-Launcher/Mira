#include "SetupPages.h"

#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPushButton>
#include <QStorageInfo>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <json.hpp>

#include "../app/Notify.h"
#include "../bigscreen/Session.h"
#include "../client/Async.h"
#include "../client/EventHub.h"
#include "../client/api/Config.h"
#include "../client/api/Library.h"
#include "../client/api/Runners.h"
#include "../client/api/Stores.h"
#include "../components/Badge.h"
#include "../components/Button.h"
#include "../components/Format.h"
#include "../components/Labels.h"
#include "../components/LaidOutButton.h"
#include "../components/ProgressRail.h"
#include "../components/Segmented.h"
#include "../components/Switch.h"
#include "../components/Text.h"
#include "../library/ArtworkStore.h"
#include "../library/GameLibraryModel.h"
#include "../sources/SourceText.h"
#include "../sources/Sources.h"
#include "../system/PackageInstall.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "OfficePanel.h"
#include "SetupLook.h"
#include "SetupWork.h"
#include "SignInGuide.h"
#include "SignInPanel.h"

namespace mira_gui {
namespace {

QString Json(const QStringList& items) {
  nlohmann::json list = nlohmann::json::array();
  for (const QString& item : items) list.push_back(item.toStdString());
  return QString::fromStdString(list.dump());
}

void Repolish(QWidget* widget) {
  widget->style()->unpolish(widget);
  widget->style()->polish(widget);
}

QLabel* Bold(QWidget* parent, const QString& text) {
  auto* label = new QLabel(text, parent);
  label->setObjectName("setup_strong");
  label->setWordWrap(true);
  return label;
}

// A bold title over a line about it, taking the width the rest of `line` leaves.
void AddTitleAndDetail(QHBoxLayout* line, QWidget* parent, const QString& title,
                       const QString& detail) {
  auto* text = new QVBoxLayout();
  text->setSpacing(1);
  text->addWidget(Bold(parent, title));
  text->addWidget(MakeLabel(parent, detail, text::kDetail));
  line->addLayout(text, /*stretch=*/1);
}

QLabel* GlyphLabel(QWidget* parent, icons::Glyph glyph, int size, icons::Role role) {
  auto* label = new QLabel(parent);
  icons::Follow(label, glyph, size, role);
  label->setFixedSize(size, size);
  return label;
}

// The tick in a picked tile's corner, following the tile.
QLabel* Tick(QAbstractButton* tile) {
  auto* tick = new QLabel(tile);
  tick->setObjectName("setup_tick");
  tick->setFixedSize(17, 17);
  tick->setAlignment(Qt::AlignCenter);
  tick->setAttribute(Qt::WA_TransparentForMouseEvents);
  const auto show = [tick](bool on) {
    tick->setText(on ? QString::fromUtf8("\xe2\x9c\x93") : QString());
    tick->setProperty("on", on);
    Repolish(tick);
  };
  QObject::connect(tile, &QAbstractButton::toggled, tick, show);
  show(tile->isChecked());
  return tick;
}

// A picked-or-not card: a choice_card button whose content is laid out inside it.
QPushButton* Tile(QWidget* parent) {
  auto* tile = new LaidOutButton(parent);
  tile->setObjectName("choice_card");
  tile->setCheckable(true);
  tile->setCursor(Qt::PointingHandCursor);
  return tile;
}

// Every child passes clicks to the tile.
void FinishTile(QPushButton* tile) {
  for (QWidget* child : tile->findChildren<QWidget*>()) {
    child->setAttribute(Qt::WA_TransparentForMouseEvents);
  }
  // Tiles side by side grow to the tallest one's height.
  QSizePolicy policy(QSizePolicy::Preferred, QSizePolicy::Preferred);
  policy.setHeightForWidth(tile->hasHeightForWidth());
  tile->setSizePolicy(policy);
}

QFrame* Note(QWidget* parent, icons::Glyph glyph, QLabel* text) {
  auto* note = new QFrame(parent);
  note->setObjectName("setup_note");
  auto* line = new QHBoxLayout(note);
  line->setContentsMargins(12, 10, 12, 10);
  line->setSpacing(10);
  line->addWidget(GlyphLabel(note, glyph, 18, &theme::Tokens::info), 0, Qt::AlignTop);
  text->setParent(note);
  text->setWordWrap(true);
  text->setTextFormat(Qt::RichText);
  line->addWidget(text, /*stretch=*/1);
  return note;
}

void Clear(QLayout* layout) {
  while (QLayoutItem* item = layout->takeAt(0)) {
    if (QWidget* widget = item->widget()) {
      widget->hide();
      widget->deleteLater();
    } else if (QLayout* inner = item->layout()) {
      Clear(inner);
    }
    delete item;
  }
}

QString StoreLine(const QString& id) {
  static const QHash<QString, QString> kLines = {
      {"steam", "Also lists the games you own but haven't installed"},
      {"epic", "Your library, including the weekly free games you claimed"},
      {"gog", "DRM-free games, installed and updated by Mira"},
      {"amazon", "Includes the games you got with Prime Gaming"},
      {"itch", "Indie games and bundles you've bought or claimed"},
      {"humble", "Downloads the DRM-free games from your bundles"},
  };
  return kLines.value(id);
}

}  // namespace

// --- Welcome ---------------------------------------------------------------------------------

namespace {

// The three example games' heroes side by side, fading into the window, with Mira's name.
class HeroStrip : public QWidget {
 public:
  HeroStrip(DemoArt* art, QWidget* parent) : QWidget(parent), art_(art) {
    setFixedHeight(150);
    connect(art, &DemoArt::Loaded, this, qOverload<>(&QWidget::update));
  }

 protected:
  void paintEvent(QPaintEvent*) override {
    const theme::Tokens& tokens = theme::Current();
    QPainter painter(this);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    const auto samples = theme::SampleArt(tokens);
    const int count = static_cast<int>(DemoArt::Games().size());
    for (int i = 0; i < count; ++i) {
      const QRect cell(i * width() / count, 0, (i + 1) * width() / count - i * width() / count,
                       height());
      const QPixmap hero = art_->Hero(i);
      if (hero.isNull()) {
        painter.fillRect(cell, samples[i].darker(170));
        continue;
      }
      const QPixmap scaled =
          hero.scaled(cell.size(), Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
      painter.drawPixmap(cell, scaled,
                         QRect((scaled.width() - cell.width()) / 2,
                               (scaled.height() - cell.height()) / 2, cell.width(), cell.height()));
    }
    QLinearGradient fade(0, 0, 0, height());
    QColor clear = tokens.window;
    clear.setAlpha(0);
    fade.setColorAt(0.2, clear);
    fade.setColorAt(0.96, tokens.window);
    fade.setColorAt(1, tokens.window);
    painter.fillRect(rect(), fade);

    // The wordmark is the one text larger than the rest (a settled exception), grown with it.
    QFont word = font();
    word.setPixelSize(theme::TextPx(32));
    word.setWeight(QFont::Bold);
    const QFont line = font();
    const int line_base = height() - 14;
    painter.setFont(word);
    painter.setPen(tokens.text);
    painter.drawText(QPoint(36, line_base - QFontMetrics(line).height() - 4), "Mira");
    painter.setFont(line);
    painter.setPen(tokens.text_muted);
    painter.drawText(QPoint(37, line_base), "Your games and Windows apps, one launcher");
  }

 private:
  DemoArt* art_;
};

}  // namespace

WelcomePage::WelcomePage(const SetupContext& context) : context_(context) {
  auto* outer = new QVBoxLayout(this);
  outer->setContentsMargins(0, 0, 0, 0);
  outer->setSpacing(0);
  outer->addWidget(new HeroStrip(context.art, this));
  auto* layout = new QVBoxLayout();
  layout->setContentsMargins(kSetupPageMargins);
  layout->setSpacing(kSetupPageSpacing);
  outer->addLayout(layout);

  auto* features = new QGridLayout();
  features->setSpacing(8);
  const struct {
    icons::Glyph glyph;
    const char* title;
    const char* text;
  } kFeatures[] = {
      {icons::Glyph::Layers, "Every store, one library",
       "Steam, Epic, GOG, Amazon, itch.io, Humble, Lutris and the games you install yourself."},
      {icons::Glyph::Runner, "Windows games just run",
       "Mira picks and downloads Proton or Wine, and keeps each game in its own prefix."},
      {icons::Glyph::Grid, "Windows applications too",
       "Microsoft 365 installs like a game: Word, Excel and PowerPoint in your library."},
      {icons::Glyph::Monitor, "Big screen for the couch",
       "A full-screen mode built for a controller, with trailers and quick settings."},
  };
  for (int i = 0; i < 4; ++i) {
    auto* card = new QFrame(this);
    card->setObjectName("setup_feature");
    auto* line = new QHBoxLayout(card);
    line->setContentsMargins(12, 10, 12, 10);
    line->setSpacing(10);
    line->addWidget(GlyphLabel(card, kFeatures[i].glyph, 20, &theme::Tokens::accent), 0,
                    Qt::AlignTop);
    AddTitleAndDetail(line, card, kFeatures[i].title, kFeatures[i].text);
    features->addWidget(card, i / 2, i % 2);
  }
  layout->addLayout(features);

  QFrame* folder = SetupCard(this);
  QVBoxLayout* card = SetupColumn(folder, kSetupCardMargins, 8);
  auto* head = new QHBoxLayout();
  head->setSpacing(8);
  head->addWidget(GlyphLabel(folder, icons::Glyph::Folder, 18, &theme::Tokens::accent));
  head->addWidget(Bold(folder, "Where Mira keeps your games and apps"), /*stretch=*/1);
  card->addLayout(head);
  auto* path_row = new QHBoxLayout();
  path_row->setSpacing(8);
  path_ = new QLabel(folder);
  path_->setObjectName("setup_path");
  path_row->addWidget(path_, /*stretch=*/1);
  auto* change = new QPushButton("Change…", folder);
  connect(change, &QPushButton::clicked, this, [this] {
    const QString picked = QFileDialog::getExistingDirectory(
        window(), "Where Mira keeps your games and apps", folder_);
    if (!picked.isEmpty()) ChooseFolder(picked);
  });
  path_row->addWidget(change);
  card->addLayout(path_row);
  auto* space = new QHBoxLayout();
  space->setSpacing(12);
  used_ = new ProgressRail(folder);
  space->addWidget(used_, /*stretch=*/1);
  free_ = MakeLabel(folder, QString(), text::kDetail, false);
  space->addWidget(free_);
  card->addLayout(space);
  drive_warning_ =
      MakeLabel(folder, "Windows games can fail to start or lose saves on NTFS and exFAT drives.",
                text::kError);
  KeepSpaceWhenHidden(drive_warning_);
  drive_warning_->hide();
  card->addWidget(drive_warning_);
  layout->addWidget(folder);

  // The packages Next installs, shown only when some are missing.
  auto* note_body = new QWidget(this);
  auto* note_column = new QVBoxLayout(note_body);
  note_column->setContentsMargins(0, 0, 0, 0);
  note_column->setSpacing(4);
  note_text_ = MakeLabel(note_body, QString());
  note_text_->setTextFormat(Qt::RichText);
  note_column->addWidget(note_text_);
  choose_ = new Button("Choose packages", ButtonKind::Link, note_body);
  connect(choose_, &QPushButton::clicked, this,
          [this] { package_list_->setVisible(!package_list_->isVisible()); });
  auto* choose_row = new QHBoxLayout();
  choose_row->addWidget(choose_);
  choose_row->addStretch(1);
  note_column->addLayout(choose_row);
  package_list_ = new QWidget(note_body);
  package_list_->setLayout(new QVBoxLayout());
  package_list_->layout()->setContentsMargins(0, 0, 0, 0);
  package_list_->hide();
  note_column->addWidget(package_list_);
  auto* holder = new QLabel();
  note_ = Note(this, icons::Glyph::Info, holder);
  // The note's own text label is replaced by the column above.
  note_->layout()->replaceWidget(holder, note_body);
  holder->deleteLater();
  note_->hide();
  layout->addWidget(note_);

  layout->addWidget(SetupLaterLine(
      this,
      "Every page can be skipped, and so can all of setup: <b>Skip setup</b> opens Mira as it "
      "is, and you can set it all up later if you wish."));
  layout->addStretch(1);

  folder_ = QDir::homePath() + "/Mira";
  ShowFolder();
  api::GetConfigAsync(this, [this](ConfigResult result) {
    if (!result.ok) return;
    const nlohmann::json folders =
        nlohmann::json::parse(result.values["mira_folders"], nullptr, false);
    if (folders.is_array() && !folders.empty() && folders.front().is_string())
      folder_ = ExpandHome(QString::fromStdString(folders.front().get<std::string>()));
    ShowFolder();
  });
  api::GetSystemPackagesAsync(this, {}, [this](SystemPackagesResult result) {
    packages_ = std::move(result);
    ShowPackages();
  });
  api::ListRunnersAsync(this, [this](RunnersResult result) {
    if (!result.ok) return;
    runners_known_ = true;
    windows_ready_ = std::ranges::any_of(
        result.runners, [](const RunnerInfo& r) { return r.kind == "proton" || r.kind == "wine"; });
  });
}

void WelcomePage::ShowFolder() {
  path_->setText(HomeRelative(folder_));
  struct Drive {
    qint64 total = 0;
    qint64 free = 0;
    QByteArray type;
  };
  // The drive it's on, through the nearest folder that exists yet, asked off the GUI thread: a
  // sleeping or network disk can take seconds.
  async::Run(
      this,
      [folder = folder_] {
        QString existing = folder;
        while (!QFileInfo::exists(existing) && existing != QFileInfo(existing).path())
          existing = QFileInfo(existing).path();
        const QStorageInfo drive(existing);
        return Drive{drive.bytesTotal(), drive.bytesAvailable(), drive.fileSystemType()};
      },
      std::function<void(Drive)>([this, folder = folder_](const Drive& drive) {
        if (folder != folder_) return;  // another folder was picked meanwhile
        used_->SetProgress(drive.total > 0 ? 1.0 - static_cast<double>(drive.free) / drive.total
                                           : 0);
        free_->setText(QString("%1 free of %2").arg(SizeText(drive.free), SizeText(drive.total)));
        static const QSet<QByteArray> kRisky = {"ntfs",  "ntfs3", "fuseblk",
                                                "exfat", "vfat",  "msdos"};
        drive_warning_->setVisible(kRisky.contains(drive.type));
      }),
      async::Lane::Slow);
}

void WelcomePage::ChooseFolder(const QString& folder) {
  // A library folder that already holds games stays watched; only empty ones move.
  QStringList others;
  for (const QString& old : {folder_ + "/Games", folder_ + "/Applications"}) {
    const QDir dir(old);
    if (folder_ != folder && dir.exists() && !dir.isEmpty()) others << old;
  }
  const std::vector<ConfigEdit> edits = {
      {"mira_folders", "an array of strings", Json(QStringList{folder}).toStdString()},
      {"other_folders", "an array of strings", Json(others).toStdString()},
      // Empty puts prefixes and store installs in the default Mira folder, which is this one.
      {"prefix_root", "a string", ""},
      {"epic.install_root", "a string", ""},
      {"gog.install_root", "a string", ""},
      {"itch.install_root", "a string", ""},
      {"amazon.install_root", "a string", ""},
      {"humble.download_root", "a string", ""},
  };
  const QString before = folder_;
  folder_ = folder;
  ShowFolder();
  api::PatchConfigAsync(this, edits, [this, before](PatchConfigResult result) {
    if (result.ok) return;
    folder_ = before;
    ShowFolder();
    ShowError(drive_warning_, "Could not change the folder", result.error);
  });
}

void WelcomePage::ShowPackages() {
  note_->setVisible(packages_.ok && !packages_.missing.empty());
  if (!note_->isVisibleTo(this)) return;
  const bool can_install =
      packages_.install.size() >= packages_.missing.size() && !packages_.install.empty();
  QStringList chosen;
  for (const std::string& package : packages_.missing) {
    if (!unticked_.contains(package)) chosen << QString::fromStdString(package);
  }
  const QString count = Counted(chosen.size(), "system package");
  if (!can_install) {
    QStringList all;
    for (const std::string& package : packages_.missing) all << QString::fromStdString(package);
    note_text_->setText(QString("Mira uses %1 that aren't installed: %2. Install them with your "
                                "system's package manager.")
                            .arg(all.size() == 1 ? QString("a package") : QString("packages"),
                                 JoinAnd(all).toHtmlEscaped()));
  } else if (chosen.isEmpty()) {
    note_text_->setText("No system packages are installed. Mira works without them, with less.");
  } else {
    note_text_->setText(
        QString("<b>Next asks for your password once.</b> Mira installs %1 it uses: %2.")
            .arg(count, JoinAnd(chosen).toHtmlEscaped()));
  }
  choose_->setVisible(can_install);
  if (package_list_->layout()->count() > 0 || !can_install) return;
  for (std::size_t i = 0; i < packages_.missing.size(); ++i) {
    const std::string package = packages_.missing[i];
    const QString purpose =
        i < packages_.purposes.size() ? QString::fromStdString(packages_.purposes[i]) : QString();
    auto* tick = new QCheckBox(package_list_);
    tick->setText(QString::fromStdString(package) + (purpose.isEmpty() ? "" : "  ·  " + purpose));
    tick->setChecked(true);
    connect(tick, &QCheckBox::toggled, this, [this, package](bool on) {
      if (on) {
        unticked_.erase(package);
      } else {
        unticked_.insert(package);
      }
      ShowPackages();
    });
    package_list_->layout()->addWidget(tick);
  }
}

void WelcomePage::Leave() {
  if (packages_.ok && !packages_.install.empty() &&
      packages_.install.size() >= packages_.missing.size()) {
    std::vector<std::string> chosen;
    for (const std::string& package : packages_.missing) {
      if (!unticked_.contains(package)) chosen.push_back(package);
    }
    // mirad's command ends with every missing package; only the ticked ones go.
    std::vector<std::string> argv(
        packages_.install.begin(),
        packages_.install.end() - static_cast<std::ptrdiff_t>(packages_.missing.size()));
    argv.insert(argv.end(), chosen.begin(), chosen.end());
    if (!chosen.empty()) context_.work->InstallPackages(window(), argv, chosen, packages_.restart);
  }
  if (runners_known_ && !windows_ready_) context_.work->DownloadProton();
}

// --- What for --------------------------------------------------------------------------------

UsePage::UsePage(const SetupContext& context) : context_(context) {
  QVBoxLayout* layout = SetupPageLayout(
      this, icons::Glyph::Search, "Getting started", "What do you want to configure right now?",
      "Pick one or both. The next pages will let you configure your sources for "
      "each pick.");
  auto* row = new QHBoxLayout();
  row->setSpacing(12);
  const auto tile = [this, &context](bool games) {
    QPushButton* button = Tile(this);
    auto* inside = new QVBoxLayout(button);
    inside->setContentsMargins(0, 0, 0, 14);
    inside->setSpacing(0);
    auto* art = new QFrame(button);
    art->setObjectName("setup_art");
    art->setFixedHeight(118);
    auto* art_layout = new QGridLayout(art);
    art_layout->setContentsMargins(0, 0, 10, 0);
    CoverFan* fan =
        games ? new CoverFan(
                    context, [&context] { return PreviewGames(context, 3); }, QSize(60, 90), 40, 8,
                    art)
              : new CoverFan(
                    context,
                    [] {
                      std::vector<Picture> docs;
                      for (const auto& [ref, letter] :
                           {std::pair{"word", "W"}, {"excel", "X"}, {"powerpoint", "P"}}) {
                        docs.push_back({.color = OfficeAppColor(ref), .letter = letter});
                      }
                      return docs;
                    },
                    QSize(52, 66), 46, 8, art);
    art_layout->addWidget(fan, 0, 0, Qt::AlignCenter);
    art_layout->addWidget(Tick(button), 0, 0, Qt::AlignRight | Qt::AlignTop);
    art_layout->setContentsMargins(0, 10, 10, 0);
    inside->addWidget(art);
    auto* text = new QVBoxLayout();
    text->setContentsMargins(14, 12, 14, 0);
    text->setSpacing(3);
    auto* name = Bold(button, games ? "Games" : "Windows applications");
    name->setObjectName("setup_tile_title");
    text->addWidget(name);
    text->addWidget(MakeLabel(button,
                              games ? "From Steam, other stores, or ones you install yourself"
                                    : "Programs that only exist for Windows, set up to run here.",
                              text::kDetail));
    inside->addLayout(text);
    inside->addStretch(1);
    FinishTile(button);
    return button;
  };
  games_ = tile(true);
  apps_ = tile(false);
  connect(games_, &QAbstractButton::toggled, this, [this](bool on) {
    context_.choices->games = on;
    emit PicksChanged();
  });
  connect(apps_, &QAbstractButton::toggled, this, [this](bool on) {
    context_.choices->apps = on;
    emit PicksChanged();
  });
  row->addWidget(games_, /*stretch=*/1);
  row->addWidget(apps_, /*stretch=*/1);
  layout->addLayout(row);
  layout->addWidget(
      SetupLaterLine(this, "These can be configured at any time later in the sidebar."));
  layout->addStretch(1);
}

void UsePage::Enter() {
  games_->setChecked(context_.choices->games);
  apps_->setChecked(context_.choices->apps);
}

// --- Found on this computer -------------------------------------------------------------------

FoundPage::FoundPage(const SetupContext& context) : context_(context) {
  QVBoxLayout* layout =
      SetupPageLayout(this, icons::Glyph::Search, "Games", "Found on this computer",
                      "These come into Mira as they are. Nothing is moved or changed.");
  body_ = new QVBoxLayout();
  body_->setSpacing(10);
  layout->addLayout(body_);
  layout->addStretch(1);
  connect(context.services.library, &GameLibraryModel::Changed, this, [this] {
    if (asked_) Show();
  });
  connect(EventHub::Instance(), &EventHub::RunnersChanged, this, [this] {
    api::ListRunnersAsync(this, runners_reply_.Wrap([this](RunnersResult result) {
      if (!result.ok) return;
      runners_ = result.runners;
      runners_known_ = true;
      Show();
    }));
  });
  connect(context.work, &SetupWork::Changed, this, [this] {
    if (asked_ && !std::ranges::any_of(runners_, [](const RunnerInfo& r) {
          return r.kind == "proton" || r.kind == "wine";
        }))
      Show();
  });
}

int FoundPage::Count(const char* source) const {
  return static_cast<int>(
      std::ranges::count_if(context_.services.library->Games(),
                            [source](const GameSummary& g) { return g.source == source; }));
}

void FoundPage::Enter() {
  if (asked_) return;
  asked_ = true;
  api::GetSystemDetectAsync(this, [this](SystemDetectResult result) {
    if (!result.ok) return;
    steam_ = std::move(result.steam_installed);
    accounts_ = std::move(result.steam);
    account_ = QString::fromStdString(accounts_.selected);
    importers_[0].found = result.lutris;
    importers_[1].found = result.heroic;
    gamemode_ = result.gamemode;
    vulkan_ = std::move(result.vulkan);
    Show();
  });
  api::ListRunnersAsync(this, runners_reply_.Wrap([this](RunnersResult result) {
    if (!result.ok) return;
    runners_ = result.runners;
    runners_known_ = true;
    Show();
  }));
  Show();
}

void FoundPage::Show() {
  Clear(body_);
  const theme::Tokens& tokens = theme::Current();
  const int steam_games = Count("steam");

  if (steam_.found) {
    QFrame* card = SetupCard(this);
    QVBoxLayout* column = SetupColumn(card, kSetupCardMargins, 6);
    auto* head = new QHBoxLayout();
    head->setSpacing(14);
    const std::vector<SteamInstalledGame> games = steam_.games;
    ArtworkStore* artwork = context_.services.artwork;
    auto* fan = new CoverFan(
        context_,
        [games, artwork, card] {
          std::vector<Picture> pictures;
          for (std::size_t i = 0; i < games.size() && i < 4; ++i) {
            const QString name = QString::fromStdString(games[i].name);
            pictures.push_back(
                {.cover = artwork->TitleCover("steam", QString::fromStdString(games[i].appid), name,
                                              QSize(88, 132), card->devicePixelRatioF()),
                 .name = name});
          }
          return pictures;
        },
        QSize(44, 66), 22, 6, card);
    connect(artwork, &ArtworkStore::CoverChanged, fan, qOverload<>(&QWidget::update));
    fan->setFixedSize(118, 70);
    if (!games.empty()) {
      head->addWidget(fan);
    } else {
      fan->hide();
      head->addWidget(MakeSourceBadge(*FindSourceInfo("steam"), 30, card));
    }
    auto* text = new QVBoxLayout();
    text->setSpacing(1);
    text->addWidget(Bold(card, "Steam"));
    QString detail;
    if (steam_games > 0) {
      detail = Counted(steam_games, "game") + " in your library";
    } else if (games.empty()) {
      detail = "No games installed yet. Games you install in Steam show up by themselves.";
    } else {
      QStringList names;
      for (std::size_t i = 0; i < games.size() && i < 3; ++i) {
        names << QString::fromStdString(games[i].name);
      }
      detail =
          games.size() == 1 ? QString("1 installed game, %1").arg(names.front())
          : games.size() <= 3
              ? QString("%1 installed games: %2").arg(games.size()).arg(JoinAnd(names))
              : QString("%1 installed games, including %2").arg(games.size()).arg(JoinAnd(names));
    }
    text->addWidget(MakeLabel(card, detail, text::kDetail));
    head->addLayout(text, /*stretch=*/1);
    if (steam_games == 0 && !games.empty()) {
      auto* add = new Switch(card);
      add->setChecked(steam_on_);
      add->setAccessibleName("Add Steam's installed games");
      connect(add, &QAbstractButton::toggled, this, [this](bool on) { steam_on_ = on; });
      head->addWidget(add);
    }
    column->addLayout(head);

    // Whose games: owned games and playtime are read for one account.
    if (accounts_.accounts.size() > 1) {
      column->addSpacing(6);
      column->addWidget(MakeLabel(card,
                                  QString("Steam has %1 accounts signed in. Which one is yours?")
                                      .arg(accounts_.accounts.size()),
                                  text::kDetail));
      auto* group = new QButtonGroup(card);
      const auto palette = theme::SampleArt(tokens);
      for (std::size_t i = 0; i < accounts_.accounts.size(); ++i) {
        const SteamAccount& account = accounts_.accounts[i];
        const QString id = QString::fromStdString(account.steamid64);
        const QString name = QString::fromStdString(
            account.persona_name.empty() ? account.account_name : account.persona_name);
        auto* choice = new LaidOutButton(card);
        choice->setObjectName("setup_account");
        choice->setCheckable(true);
        choice->setChecked(id == account_);
        group->addButton(choice);
        auto* line = new QHBoxLayout(choice);
        line->setContentsMargins(10, 7, 10, 7);
        line->setSpacing(10);
        auto* radio = new QLabel(choice);
        radio->setObjectName("setup_radio");
        radio->setFixedSize(16, 16);
        radio->setProperty("on", id == account_);
        line->addWidget(radio);
        auto* avatar = new QLabel(name.left(1).toUpper(), choice);
        avatar->setObjectName("setup_avatar");
        avatar->setFixedSize(28, 28);
        avatar->setAlignment(Qt::AlignCenter);
        avatar->setStyleSheet(QString("background: %1;").arg(palette[i % palette.size()].name()));
        line->addWidget(avatar);
        auto* who = new QVBoxLayout();
        who->setSpacing(0);
        who->addWidget(new QLabel(name, choice));
        if (QString::fromStdString(account.account_name) != name) {
          who->addWidget(
              MakeLabel(choice, QString::fromStdString(account.account_name), text::kDetail));
        } else if (i == 0) {
          who->addWidget(MakeLabel(choice, "Signed in last", text::kDetail));
        }
        line->addLayout(who, /*stretch=*/1);
        FinishTile(choice);
        connect(choice, &QPushButton::clicked, this, [this, id] {
          account_ = id;
          QMetaObject::invokeMethod(this, &FoundPage::Show, Qt::QueuedConnection);
        });
        column->addWidget(choice);
      }
    }
    body_->addWidget(card);
  }

  bool any_importer = false;
  for (Importer& importer : importers_) {
    if (!importer.found) continue;
    any_importer = true;
    const SourceInfo& source = *FindSourceInfo(importer.id);
    const int games = Count(importer.id);
    QFrame* card = SetupCard(this);
    auto* line = new QHBoxLayout(card);
    line->setContentsMargins(16, 12, 16, 12);
    line->setSpacing(12);
    line->addWidget(MakeSourceBadge(source, 30, card));
    AddTitleAndDetail(line, card, source.name,
                      games > 0 ? Counted(games, "game") + " added" : QString(importer.adds));
    if (games == 0) {
      auto* add = new Switch(card);
      add->setChecked(importer.on);
      add->setAccessibleName("Add " + source.name + "'s games");
      connect(add, &QAbstractButton::toggled, this, [&importer](bool on) { importer.on = on; });
      line->addWidget(add);
    }
    body_->addWidget(card);
  }

  if (!steam_.found && !any_importer) {
    QFrame* card = SetupCard(this);
    auto* line = new QHBoxLayout(card);
    line->setContentsMargins(16, 12, 16, 12);
    line->setSpacing(12);
    auto* mark = new QLabel("?", card);
    mark->setObjectName("setup_mark");
    mark->setFixedSize(36, 36);
    mark->setAlignment(Qt::AlignCenter);
    line->addWidget(mark);
    AddTitleAndDetail(line, card, "No games yet",
                      "Steam, Lutris and Heroic aren't installed. That's fine: your stores come "
                      "next, and games you install yourself can be added any time.");
    body_->addWidget(card);
  }

  if (runners_known_) {
    QFrame* card = SetupCard(this);
    QVBoxLayout* column = SetupColumn(card, QMargins(16, 12, 16, 14), 8);
    QStringList builds;
    for (const RunnerInfo& runner : runners_) {
      if (runner.kind == "proton" || runner.kind == "wine")
        builds << QString::fromStdString(runner.label);
    }
    column->addWidget(Bold(
        card, builds.isEmpty() ? "Getting ready for Windows games" : "Ready for Windows games"));
    auto* chips = new QHBoxLayout();
    chips->setSpacing(6);
    const QString tick = QString::fromUtf8("\xe2\x9c\x93 ");
    if (builds.isEmpty()) {
      QString downloading;
      for (const QString& line : context_.work->Running()) {
        if (line.contains("Proton")) downloading = line;
      }
      chips->addWidget(new Badge(
          downloading.isEmpty() ? QString("No Proton yet. Runners has it, any time.") : downloading,
          downloading.isEmpty() ? Tone::Warning : Tone::Muted, card));
    }
    for (const QString& build : builds.mid(0, 3))
      chips->addWidget(new Badge(tick + build, Tone::Success, card));
    if (gamemode_.ok) {
      chips->addWidget(gamemode_.installed ? new Badge(tick + "GameMode", Tone::Success, card)
                                           : new Badge("No GameMode", Tone::Muted, card));
    }
    const bool vulkan = vulkan_.missing.empty() && vulkan_.unavailable.empty();
    if (vulkan_.ok) {
      chips->addWidget(vulkan ? new Badge(tick + "Vulkan", Tone::Success, card)
                              : new Badge("No Vulkan driver", Tone::Danger, card));
    }
    chips->addStretch(1);
    column->addLayout(chips);
    if (vulkan_.ok && !vulkan) {
      // What's missing, from mirad: Mesa's package for AMD and Intel, NVIDIA's own driver.
      QStringList needs;
      for (const auto* list : {&vulkan_.unavailable, &vulkan_.purposes}) {
        for (const std::string& purpose : *list) needs << QString::fromStdString(purpose);
      }
      column->addWidget(
          MakeLabel(card, "Games won't start without it. " + needs.join(". ") + ".", text::kError));
      if (!vulkan_.install.empty()) {
        auto* install = new Button("Install Vulkan", ButtonKind::Primary, card);
        connect(install, &QPushButton::clicked, this, [this, install] {
          install->setEnabled(false);
          system::EnsurePackages(window(), "vulkan", "Vulkan", [self = QPointer(this)](bool) {
            if (self == nullptr) return;
            self->asked_ = false;  // ask again what's there
            self->Enter();
          });
        });
        column->addWidget(install, 0, Qt::AlignLeft);
      }
    }
    body_->addWidget(card);
  }
}

void FoundPage::Leave() {
  context_.choices->found.clear();
  if (steam_.found && steam_on_) context_.choices->found << "steam";
  for (const Importer& importer : importers_) {
    if (importer.found && importer.on) context_.choices->found << importer.id;
  }
  const bool add_steam = steam_.found && steam_on_ && Count("steam") == 0 && !steam_.games.empty();
  if (!account_.isEmpty() && account_.toStdString() != accounts_.selected) {
    // Steam's playtime is read for the account picked, so it's saved before the games come in.
    api::PatchConfigAsync(this, {{"steam.steamid64", "a string", account_.toStdString()}},
                          [this, work = context_.work, add_steam](PatchConfigResult result) {
                            if (!result.ok) {
                              notify::FailedRequest(this, "Could not save the Steam account",
                                                    result.error);
                              return;  // the playtime would come from the wrong account
                            }
                            if (add_steam) work->ImportSteam();
                          });
  } else if (add_steam) {
    context_.work->ImportSteam();
  }
  for (const Importer& importer : importers_) {
    if (importer.found && importer.on && Count(importer.id) == 0)
      context_.work->ImportFrom(importer.id);
  }
}

// --- Stores ----------------------------------------------------------------------------------

StoresPage::StoresPage(const SetupContext& context) : context_(context) {
  QVBoxLayout* layout = SetupPageLayout(
      this, icons::Glyph::Store, "Games", "Where do you buy games?",
      "Mira lists everything you own there and installs it for you. Each one you pick gets a short "
      "sign-in page next.");
  auto* grid = new QGridLayout();
  grid->setSpacing(10);
  for (int i = 0; i < setup::kStores.size(); ++i) {
    const QString id = setup::kStores[i];
    QPushButton* tile = Tile(this);
    auto* inside = new QHBoxLayout(tile);
    inside->setContentsMargins(12, 12, 10, 12);
    inside->setSpacing(12);
    inside->addWidget(MakeSourceBadge(*FindSourceInfo(id), 36, tile), 0, Qt::AlignTop);
    auto* text = new QVBoxLayout();
    text->setSpacing(1);
    text->addWidget(Bold(tile, SourceName(id)));
    text->addWidget(MakeLabel(tile, StoreLine(id), text::kDetail));
    text->addStretch(1);
    inside->addLayout(text, /*stretch=*/1);
    inside->addWidget(Tick(tile), 0, Qt::AlignTop);
    FinishTile(tile);
    connect(tile, &QAbstractButton::toggled, this, [this] {
      QStringList picked;
      for (const QString& store : setup::kStores) {
        if (tiles_[store]->isChecked()) picked << store;
      }
      context_.choices->stores = picked;
      Show();
      emit PicksChanged();
    });
    tiles_[id] = tile;
    grid->addWidget(tile, i / 2, i % 2);
  }
  grid->setColumnStretch(0, 1);
  grid->setColumnStretch(1, 1);
  layout->addLayout(grid);
  count_ = MakeLabel(this, QString(), text::kDetail);
  layout->addWidget(count_);
  layout->addWidget(SetupLaterLine(
      this, "Skip this, or leave a store out: every store can be added later from the sidebar."));
  layout->addStretch(1);
}

void StoresPage::Enter() {
  // Back on a skipped page, its picks count again until it's skipped again.
  context_.choices->stores_skipped = false;
  for (const auto& [id, tile] : tiles_) {
    const QSignalBlocker quiet(tile);
    tile->setChecked(context_.choices->stores.contains(id));
    // The tick follows toggled, which the blocker held back.
    if (auto* tick = tile->findChild<QLabel*>("setup_tick")) {
      tick->setText(tile->isChecked() ? QString::fromUtf8("\xe2\x9c\x93") : QString());
      tick->setProperty("on", tile->isChecked());
      Repolish(tick);
    }
  }
  Show();
}

void StoresPage::Show() {
  const QStringList& stores = context_.choices->stores;
  const bool tools = std::ranges::any_of(stores, [](const QString& id) { return id != "steam"; });
  count_->setText(
      stores.isEmpty() ? QString("None picked, so no sign-ins follow")
      : tools ? QString("%1 picked · their helper tools start downloading when you continue.")
                    .arg(stores.size())
              : QString("%1 picked").arg(stores.size()));
}

void StoresPage::Leave() {
  context_.work->SetUpTools(context_.choices->stores);
}

// --- Windows applications --------------------------------------------------------------------

AppsPage::AppsPage(const SetupContext& context) : context_(context) {
  QVBoxLayout* layout = SetupPageLayout(
      this, icons::Glyph::Grid, "Windows applications", "Which Windows applications do you use?",
      "Mira installs each one into its own Windows setup, separate from your games. Each one you "
      "pick gets its own page next.");
  QPushButton* tile = Tile(this);
  auto* inside = new QHBoxLayout(tile);
  inside->setContentsMargins(12, 12, 10, 12);
  inside->setSpacing(12);
  inside->addWidget(MakeSourceBadge(*FindSourceInfo("office"), 36, tile), 0, Qt::AlignTop);
  auto* text = new QVBoxLayout();
  text->setSpacing(1);
  text->addWidget(Bold(tile, "Microsoft 365"));
  text->addWidget(MakeLabel(tile,
                            "Word, Excel, PowerPoint, Outlook, OneNote, Access and Publisher. "
                            "Needs a Microsoft 365 subscription.",
                            text::kDetail));
  inside->addLayout(text, /*stretch=*/1);
  inside->addWidget(Tick(tile), 0, Qt::AlignTop);
  FinishTile(tile);
  office_ = tile;
  connect(tile, &QAbstractButton::toggled, this, [this](bool on) {
    context_.choices->office = on;
    line_->setText(on ? "Its Windows setup starts getting ready when you continue."
                      : "More applications are coming");
    emit PicksChanged();
  });
  layout->addWidget(tile);
  line_ = MakeLabel(this, QString(), text::kDetail);
  layout->addWidget(line_);

  QFrame* card = SetupCard(this);
  QVBoxLayout* rows = SetupColumn(card, kSetupListMargins);
  in_all_ = new Switch(card);
  rows->addWidget(SetupRow(card, "Apps under All",
                           "List apps under the All tab too, not only under Apps", in_all_));
  rows->addWidget(MakeDivider(card, Qt::Horizontal));
  big_screen_ = new Switch(card);
  rows->addWidget(SetupRow(card, "Apps in big screen",
                           "Show Word, Excel and the rest in big screen too", big_screen_));
  layout->addWidget(card);
  layout->addWidget(SetupLaterLine(
      this,
      "Skip this and nothing gets installed. Applications can be added later from the sidebar."));
  layout->addStretch(1);
}

void AppsPage::Enter() {
  context_.choices->apps_skipped = false;
  office_->setChecked(context_.choices->office);
  line_->setText(context_.choices->office
                     ? "Its Windows setup starts getting ready when you continue."
                     : "More applications are coming");
  in_all_->setChecked(context_.prefs->library_apps_shown.value_or("all") == "all");
  big_screen_->setChecked(context_.prefs->big_screen_show_apps.value_or(false));
}

void AppsPage::Leave() {
  FrontendPrefs change;
  // Only between All and the Apps tab: an earlier "search" stays unless this is turned on.
  if (in_all_->isChecked() || context_.prefs->library_apps_shown.value_or("all") == "all")
    change.library_apps_shown = in_all_->isChecked() ? "all" : "tab";
  change.big_screen_show_apps = big_screen_->isChecked();
  SaveSetupPrefs(context_, change);
  if (context_.choices->office) context_.work->PrepareOffice(window());
}

// --- A store's sign-in -----------------------------------------------------------------------

StorePage::StorePage(const SetupContext& context, const QString& store)
    : context_(context), store_(store) {
  const SignInGuide guide = GuideFor(store.toStdString());
  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(kSetupPageMargins);
  layout->setSpacing(kSetupPageSpacing);
  auto* head = new QHBoxLayout();
  head->setSpacing(12);
  head->addWidget(MakeSourceBadge(*FindSourceInfo(store), 44, this));
  auto* text = new QVBoxLayout();
  text->setSpacing(2);
  eyebrow_ = new QLabel(this);
  SetTextStyle(eyebrow_, text::kGroup);
  text->addWidget(eyebrow_);
  auto* title = new QLabel(guide.title, this);
  title->setObjectName("setup_title");
  text->addWidget(title);
  head->addLayout(text, /*stretch=*/1);
  layout->addLayout(head);
  // The guide's own intro, when it has one, says what the store brings.
  if (guide.intro.isEmpty())
    layout->addWidget(MakeLabel(this, StoreLine(store) + ".", text::kDetail));

  panel_ = new SignInPanel(store, this, /*header=*/false, /*stacked=*/true);
  layout->addWidget(panel_);
  done_ = MakeLabel(this, QString(), text::kBody);
  done_->setObjectName("setup_signed_in");
  done_->hide();
  layout->addWidget(done_);
  connect(panel_, &SignInPanel::Connected, this, [this, guide](bool just_now) {
    if (store_ != "steam") {
      api::PatchSourceAsync(
          this, store_.toStdString(), true, std::nullopt,
          [work = context_.work](PatchConfigResult) { emit work->SourcesChanged(); });
    }
    if (!just_now) return;
    done_->setText(QString::fromUtf8("\xe2\x9c\x93  ") + guide.done + ". Moving on…");
    done_->show();
    QTimer::singleShot(1500, this, [this] { emit Finished(); });
  });
  layout->addWidget(SetupLaterLine(
      this, QString("Not now? %1's page in the sidebar has this same sign-in, any time.")
                .arg(SourceName(store).toHtmlEscaped())));
  layout->addStretch(1);
}

void StorePage::Enter() {
  QStringList signs;
  for (const QString& key : setup::Flow(*context_.choices)) {
    if (key.startsWith("sign:")) signs << key;
  }
  eyebrow_->setText(
      QString("STORE %1 OF %2").arg(signs.indexOf("sign:" + store_) + 1).arg(signs.size()));
}

// --- Microsoft 365 ---------------------------------------------------------------------------

OfficeSetupPage::OfficeSetupPage(const SetupContext& context) : context_(context) {
  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(kSetupPageMargins);
  layout->setSpacing(kSetupPageSpacing);
  auto* head = new QHBoxLayout();
  head->setSpacing(12);
  head->addWidget(MakeSourceBadge(*FindSourceInfo("office"), 44, this));
  auto* text = new QVBoxLayout();
  text->setSpacing(2);
  auto* eyebrow = new QLabel("APPLICATION 1 OF 1", this);
  SetTextStyle(eyebrow, text::kGroup);
  text->addWidget(eyebrow);
  auto* title = new QLabel("Set up Microsoft 365", this);
  title->setObjectName("setup_title");
  text->addWidget(title);
  head->addLayout(text, /*stretch=*/1);
  layout->addLayout(head);
  layout->addWidget(MakeLabel(
      this,
      "Office runs in its own Windows setup. Pick your plan and the apps you want. About 4 GB.",
      text::kDetail));

  QFrame* plan_card = SetupCard(this);
  QVBoxLayout* plan_rows = SetupColumn(plan_card, kSetupListMargins);
  plans_ = new Segmented(plan_card);
  for (const OfficePlan& plan : OfficePlans()) plans_->AddOption(plan.value, plan.short_name);
  connect(plans_, &Segmented::Changed, this, [this](const QString& plan) { plan_ = plan; });
  plan_rows->addWidget(
      SetupRow(plan_card, "Your plan", "Office installs the edition that matches it", plans_));
  layout->addWidget(plan_card);

  QFrame* apps_card = SetupCard(this);
  QVBoxLayout* apps = SetupColumn(apps_card, QMargins(16, 12, 16, 14), 10);
  apps->addWidget(MakeLabel(apps_card, "Apps to add to your library", text::kDetail));
  app_tiles_ = new QWidget(apps_card);
  auto* grid = new QGridLayout(app_tiles_);
  grid->setContentsMargins(0, 0, 0, 0);
  grid->setSpacing(8);
  apps->addWidget(app_tiles_);
  layout->addWidget(apps_card);

  layout->addWidget(MakeLabel(
      this, "Next starts the install. It keeps going while you finish setting up.", text::kDetail));
  layout->addWidget(Note(this, icons::Glyph::EyeSlash,
                         new QLabel("You sign in inside Word or Excel the first time you open one, "
                                    "like on Windows. Mira never sees your account.")));
  layout->addWidget(SetupLaterLine(
      this, "Not now? Microsoft 365's page in the sidebar has this same setup, any time."));
  layout->addStretch(1);

  api::GetLaunchersAsync(this, [this](LaunchersResult result) {
    if (!result.ok) return;
    for (const LauncherInfo& launcher : result.launchers) {
      if (launcher.id == "office") apps_ = launcher.apps;
    }
    ShowApps();
  });
  api::GetConfigAsync(this, [this](ConfigResult result) {
    if (!result.ok) return;
    plan_ = QString::fromStdString(result.values["launchers.office.plan"]);
    Enter();
  });
}

void OfficeSetupPage::ShowApps() {
  auto* grid = static_cast<QGridLayout*>(app_tiles_->layout());
  Clear(grid);
  for (std::size_t i = 0; i < apps_.size(); ++i) {
    const QString ref = QString::fromStdString(apps_[i].ref);
    const QString name = QString::fromStdString(apps_[i].name);
    QPushButton* tile = Tile(app_tiles_);
    tile->setChecked(context_.choices->office_apps.contains(ref));
    auto* inside = new QGridLayout(tile);
    inside->setContentsMargins(4, 8, 6, 8);
    auto* column = new QVBoxLayout();
    column->setSpacing(6);
    auto* doc = new QLabel(name.left(1), tile);
    doc->setObjectName("setup_doc");
    doc->setFixedSize(32, 40);
    doc->setAlignment(Qt::AlignCenter);
    doc->setStyleSheet(QString("background: %1;").arg(OfficeAppColor(ref).name()));
    column->addWidget(doc, 0, Qt::AlignHCenter);
    auto* label = new QLabel(name, tile);
    label->setAlignment(Qt::AlignCenter);
    column->addWidget(label);
    inside->addLayout(column, 0, 0);
    inside->addWidget(Tick(tile), 0, 0, Qt::AlignRight | Qt::AlignTop);
    FinishTile(tile);
    connect(tile, &QAbstractButton::toggled, this, [this, ref](bool on) {
      QStringList& picked = context_.choices->office_apps;
      picked.removeAll(ref);
      if (on) picked << ref;
    });
    grid->addWidget(tile, static_cast<int>(i) / 4, static_cast<int>(i) % 4);
  }
  for (int c = 0; c < 4; ++c) grid->setColumnStretch(c, 1);
}

void OfficeSetupPage::Enter() {
  if (plan_.isEmpty() && !OfficePlans().empty()) plan_ = OfficePlans().front().value;
  plans_->SetValue(plan_);
}

void OfficeSetupPage::Leave() {
  std::vector<std::string> refs;
  for (const LauncherApp& app : apps_) {
    if (context_.choices->office_apps.contains(QString::fromStdString(app.ref)))
      refs.push_back(app.ref);
  }
  // The plan picks the edition the apps install from, so it's saved before they're asked for.
  api::PatchConfigAsync(this, {{"launchers.office.plan", "a string", plan_.toStdString()}},
                        [this, work = context_.work, refs](PatchConfigResult result) {
                          if (!result.ok) {
                            notify::FailedRequest(this, "Could not save the Office edition",
                                                  result.error);
                            return;  // the apps would install from the wrong edition
                          }
                          work->AddOfficeApps(refs);
                        });
}

// --- Done ------------------------------------------------------------------------------------

DonePage::DonePage(const SetupContext& context) : context_(context) {
  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(kSetupPageMargins);
  layout->setSpacing(10);
  auto* check = new QLabel(this);
  check->setObjectName("setup_check");
  check->setFixedSize(64, 64);
  check->setAlignment(Qt::AlignCenter);
  icons::Follow(check, icons::Glyph::CheckCircle, 34, &theme::Tokens::success);
  layout->addWidget(check, 0, Qt::AlignHCenter);
  title_ = new QLabel(this);
  title_->setObjectName("setup_done_title");
  title_->setAlignment(Qt::AlignCenter);
  layout->addWidget(title_);
  auto* thanks =
      MakeLabel(this, "Thanks for downloading Mira! Your library opens next.", text::kDetail);
  thanks->setAlignment(Qt::AlignCenter);
  layout->addWidget(thanks);
  layout->addSpacing(6);

  summary_ = SetupCard(this);
  QVBoxLayout* rows = SetupColumn(summary_, QMargins(16, 8, 16, 8));
  layout->addWidget(summary_);

  QFrame* switches = SetupCard(this);
  QVBoxLayout* switch_rows = SetupColumn(switches, kSetupListMargins);
  login_ = new Switch(switches);
  login_->setChecked(context.prefs->start_on_login.value_or(kStartOnLogin));
  QWidget* login_row = SetupRow(switches, "Start Mira when you log in (in the tray)",
                                "Opens to the tray, so games are ready when you are", login_);
  switch_rows->addWidget(login_row);
  if (context.screen != setup::Screen::Desktop) {
    big_screen_ = new Switch(switches);
    QWidget* row = SetupRow(switches, "Open Mira in big screen",
                            "Mira full screen, made for a controller. Switch any time from the "
                            "menu or the Mira button.",
                            big_screen_, /*below=*/false,
                            MakeLabel(switches,
                                      context.screen == setup::Screen::SteamDeck
                                          ? QString::fromUtf8("\xc2\xb7 looks like a Steam Deck")
                                          : QString::fromUtf8("\xc2\xb7 looks like a TV"),
                                      text::kDetail, false));
    switch_rows->addWidget(MakeDivider(switches, Qt::Horizontal));
    switch_rows->addWidget(row);
    // A login start opens big screen instead of the tray when that's on.
    auto* login_name = login_row->findChild<QLabel*>();
    const auto say_where = [login_name](bool big_screen) {
      login_name->setText(big_screen ? "Start Mira when you log in"
                                     : "Start Mira when you log in (in the tray)");
      login_name->setToolTip(big_screen ? "Opens in big screen, so games are ready when you are"
                                        : "Opens to the tray, so games are ready when you are");
    };
    say_where(big_screen_->isChecked());
    connect(big_screen_, &QAbstractButton::toggled, this, say_where);
  }
  layout->addWidget(switches);

  auto* star = new QFrame(this);
  star->setObjectName("setup_star");
  auto* star_line = new QHBoxLayout(star);
  star_line->setContentsMargins(kSetupCardMargins);
  star_line->setSpacing(14);
  auto* glyph = new QLabel(QString::fromUtf8("\xe2\x98\x85"), star);
  glyph->setObjectName("setup_star_glyph");
  star_line->addWidget(glyph);
  auto* star_text = new QVBoxLayout();
  star_text->setSpacing(1);
  star_text->addWidget(
      MakeLabel(star, "Enjoying Mira? A star on GitHub helps other people find it."));
  auto* link = new QLabel(
      Anchor("https://github.com/Mira-Launcher/Mira", "github.com/Mira-Launcher/Mira"), star);
  link->setObjectName("setup_link");
  link->setOpenExternalLinks(true);
  link->setTextInteractionFlags(Qt::TextBrowserInteraction);
  star_text->addWidget(link);
  star_line->addLayout(star_text, /*stretch=*/1);
  layout->addWidget(star);
  layout->addStretch(1);

  connect(context.work, &SetupWork::Changed, this, [this] {
    if (isVisible()) ShowSummary();
  });
  connect(context.services.library, &GameLibraryModel::Changed, this, [this] {
    if (isVisible()) ShowSummary();
  });
}

void DonePage::Enter() {
  const setup::Choices& choices = *context_.choices;
  title_->setText(choices.skipped_all ? "Mira is ready" : "You're all set");
  ShowSummary();
  if (!choices.games || choices.stores_skipped) return;
  for (const QString& store : choices.stores) {
    // Steam's own files list its games; a key is extra.
    if (store == "steam") {
      signed_in_["steam"] = true;
      ShowSummary();
      continue;
    }
    api::GetStoreStatusAsync(this, store.toStdString(), [this, store](StoreStatusResult status) {
      if (!status.ok) return;  // says nothing about the account
      signed_in_[store] = status.authenticated;
      ShowSummary();
    });
  }
}

void DonePage::ShowSummary() {
  auto* rows = static_cast<QVBoxLayout*>(summary_->layout());
  Clear(rows);
  const theme::Tokens& tokens = theme::Current();
  int added = 0;
  enum class Mark { Done, Left, Running };
  const auto add = [this, rows, &tokens, &added](Mark state, const QString& text,
                                                 const QString& detail) {
    ++added;
    auto* row = new QWidget(summary_);
    auto* line = new QHBoxLayout(row);
    line->setContentsMargins(0, 6, 0, 6);
    line->setSpacing(10);
    auto* mark = new QLabel(state == Mark::Done      ? QString::fromUtf8("\xe2\x9c\x93")
                            : state == Mark::Running ? QString::fromUtf8("\xe2\x97\x8f")
                                                     : QString::fromUtf8("\xe2\x97\x8b"),
                            row);
    mark->setFixedSize(18, 18);
    mark->setAlignment(Qt::AlignCenter);
    SetTextStyle(mark, {TextRole::Body, state == Mark::Done      ? Tone::Success
                                        : state == Mark::Running ? Tone::Accent
                                                                 : Tone::Muted});
    line->addWidget(mark, 0, Qt::AlignTop);
    auto* text_column = new QVBoxLayout();
    text_column->setSpacing(0);
    text_column->addWidget(MakeLabel(row, text));
    if (!detail.isEmpty()) text_column->addWidget(MakeLabel(row, detail, text::kDetail));
    line->addLayout(text_column, /*stretch=*/1);
    rows->addWidget(row);
  };

  const setup::Choices& choices = *context_.choices;
  const auto count = [this](const char* source) {
    return static_cast<int>(
        std::ranges::count_if(context_.services.library->Games(),
                              [source](const GameSummary& g) { return g.source == source; }));
  };
  if (choices.games) {
    for (const auto& [source, name] : {std::pair{"steam", "Steam"}, std::pair{"lutris", "Lutris"},
                                       std::pair{"heroic", "Heroic"}}) {
      const int games = count(source);
      if (games > 0) {
        add(Mark::Done, QString("%1: %2 games in your library").arg(name).arg(games), {});
      }
    }
  }
  if (choices.games && !choices.stores_skipped) {
    for (const QString& store : choices.stores) {
      if (!signed_in_.contains(store)) continue;
      if (store == "steam") {
        add(Mark::Done, "Steam: the games you own are listed", {});
      } else if (signed_in_[store]) {
        add(Mark::Done, SourceName(store) + ": signed in", {});
      } else {
        add(Mark::Left, SourceName(store),
            "Not signed in. Its page in the sidebar has the sign-in.");
      }
    }
  }
  if (choices.apps && choices.office && !choices.apps_skipped) {
    const SetupWork* work = context_.work;
    QString running;
    for (const QString& line : work->Running()) {
      if (line.startsWith("Microsoft 365")) running = line;
    }
    if (!running.isEmpty()) {
      // "Microsoft 365 · 34%": the share done, when the installer says.
      const QString done = running.section(QString::fromUtf8(" \xc2\xb7 "), 1);
      add(Mark::Running, "Microsoft 365 is installing",
          (done.isEmpty() ? QString() : done + " done. ") +
              "It keeps going after this window closes");
    } else if (work->OfficeFailed()) {
      add(Mark::Left, "Microsoft 365", "Setting it up failed. Its page in the sidebar shows why.");
    } else if (work->OfficeStarted()) {
      add(Mark::Done, "Microsoft 365: installed", {});
    } else {
      add(Mark::Left, "Microsoft 365", "Not installed. Its page in the sidebar has the setup.");
    }
  }
  // Rows made just now aren't shown yet, which QLayout::isEmpty counts as empty.
  if (added == 0) {
    auto* none = MakeLabel(
        summary_,
        "No sources or games were set up, and that's fine. Add games and sign in to stores "
        "from the sidebar any time.",
        text::kDetail);
    none->setTextFormat(Qt::RichText);
    none->setContentsMargins(0, 6, 0, 6);
    rows->addWidget(none);
  }
}

bool DonePage::BigScreen() const {
  return big_screen_ != nullptr && big_screen_->isChecked();
}

void DonePage::Leave() {
  FrontendPrefs change;
  change.start_on_login = login_->isChecked();
  if (big_screen_ != nullptr) change.big_screen_at_start = big_screen_->isChecked();
  SaveSetupPrefs(context_, change);
  bigscreen::ApplyStartOnLogin(login_->isChecked());
}

}  // namespace mira_gui
