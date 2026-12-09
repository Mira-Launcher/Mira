#include "RunnersPage.h"

#include <QDateTime>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QScopeGuard>
#include <QScrollArea>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>

#include "../activity/DownloadTracker.h"
#include "../app/Notify.h"
#include "../client/EventHub.h"
#include "../client/api/Config.h"
#include "../client/api/Runners.h"
#include "../components/Button.h"
#include "../components/Card.h"
#include "../components/Chip.h"
#include "../components/FlowLayout.h"
#include "../components/Format.h"
#include "../components/IconButton.h"
#include "../components/Labels.h"
#include "../components/MenuPlacement.h"
#include "../components/Metrics.h"
#include "../components/PageHeader.h"
#include "../components/ProgressRail.h"
#include "../components/Scrolling.h"
#include "../components/SearchField.h"
#include "../components/SettingRow.h"
#include "../components/Text.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "RunnerUpdater.h"

namespace mira_gui {
namespace {

constexpr const char* kKinds[] = {"proton", "wine"};
constexpr const char* kDefaultKey = "default_runner.windows";

QString FormatSize(std::int64_t bytes) {
  if (bytes <= 0) return QString();
  const double mib = static_cast<double>(bytes) / (1024.0 * 1024.0);
  return mib >= 1024.0 ? QString("%1 GiB").arg(mib / 1024.0, 0, 'f', 1)
                       : QString("%1 MiB").arg(mib, 0, 'f', 0);
}

QString FormatDate(const std::string& iso) {
  const QDateTime when = QDateTime::fromString(QString::fromStdString(iso), Qt::ISODate);
  return when.isValid() ? QLocale().toString(when.date(), "MMM d, yyyy") : QString();
}

void SetProgress(QWidget* holder, double fraction);

// Cells in as many equal columns as fit (at least `min_cell` wide each, up to `max_columns`),
// laid out again when the width changes.
class ReflowGrid : public QWidget {
 public:
  ReflowGrid(int min_cell, int max_columns, QWidget* parent)
      : QWidget(parent), min_cell_(min_cell), max_columns_(max_columns) {
    layout_ = new QGridLayout(this);
    layout_->setContentsMargins(0, 0, 0, 0);
  }

  void SetSpacing(int horizontal, int vertical) {
    layout_->setHorizontalSpacing(horizontal);
    layout_->setVerticalSpacing(vertical);
  }

  void Add(QWidget* cell) {
    cells_.push_back(cell);
    Place();
  }

 protected:
  void resizeEvent(QResizeEvent* event) override {
    QWidget::resizeEvent(event);
    Place();
  }

 private:
  void Place() {
    const int columns = std::clamp(width() / std::max(1, min_cell_), 1, max_columns_);
    if (columns == columns_ && static_cast<int>(cells_.size()) == layout_->count()) return;
    columns_ = columns;
    while (QLayoutItem* item = layout_->takeAt(0)) delete item;
    for (int i = 0; i < static_cast<int>(cells_.size()); ++i) {
      layout_->addWidget(cells_[i], i / columns, i % columns);
    }
    for (int c = 0; c < max_columns_; ++c) layout_->setColumnStretch(c, c < columns ? 1 : 0);
  }

  QGridLayout* layout_ = nullptr;
  std::vector<QWidget*> cells_;
  int min_cell_;
  int max_columns_;
  int columns_ = 0;
};

// Keeps `child` in the bottom right corner of `parent`, which lays nothing out around it, as
// either is resized (a restyle can change the child's size alone).
class CornerPlacer : public QObject {
 public:
  CornerPlacer(QWidget* parent, QWidget* child) : QObject(parent), parent_(parent), child_(child) {
    parent->installEventFilter(this);
    child->installEventFilter(this);
  }

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override {
    if (event->type() == QEvent::Resize || event->type() == QEvent::Show) {
      constexpr int kMargin = 8;
      child_->move(parent_->width() - child_->width() - kMargin,
                   parent_->height() - child_->height() - kMargin);
    }
    return QObject::eventFilter(watched, event);
  }

 private:
  QWidget* parent_;
  QWidget* child_;
};

// Keeps `card` as tall as it is and repaints once when the guard ends, so rebuilding its rows
// doesn't collapse the page under it and bring it back as a flash.
auto HoldHeight(Card* card) {
  const bool shown = card->isVisible();
  if (shown) {
    card->setUpdatesEnabled(false);
    card->setMinimumHeight(card->height());
  }
  return qScopeGuard([card, shown] {
    if (!shown) return;
    // Laid out before it paints again: new widgets sit at the corner at their own size until then.
    // Twice: a ReflowGrid re-places its cells when it is first sized.
    card->layout()->activate();
    card->layout()->activate();
    card->setUpdatesEnabled(true);
    QTimer::singleShot(0, card, [card] { card->setMinimumHeight(0); });
  });
}

// A card's grid, inset so its cells sit inside the card's border, under its title's left edge.
void AddInset(Card* card, QWidget* grid, const QMargins& margins) {
  auto* inset = new QWidget(card);
  auto* layout = new QVBoxLayout(inset);
  layout->setContentsMargins(margins);
  layout->addWidget(grid);
  card->AddRow(inset);
}

// An installed build's source, version and how many games use it.
QString TileFacts(const QString& source, const RunnerInfo& runner, qsizetype used) {
  QStringList facts;
  // Some builds only report a bare build timestamp, which means nothing here.
  const QString version = QString::fromStdString(runner.version);
  bool numeric = false;
  version.toLongLong(&numeric);
  if (!source.isEmpty()) facts << source;
  if (!version.isEmpty() && !numeric && runner.version != runner.name) facts << version;
  facts << "Used by " + Counted(used, "game");
  return facts.join(" · ");
}

// A row's download progress: the percentage, when known, beside the rail.
QWidget* Progress(QWidget* parent, double fraction) {
  auto* holder = new QWidget(parent);
  auto* layout = new QHBoxLayout(holder);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(8);
  auto* percent = new QLabel(holder);
  SetTextStyle(percent, text::kSubtle);
  layout->addWidget(percent);
  auto* rail = new ProgressRail(holder);
  rail->setFixedWidth(90);
  layout->addWidget(rail, 0, Qt::AlignVCenter);
  SetProgress(holder, fraction);
  return holder;
}

void SetProgress(QWidget* holder, double fraction) {
  auto* percent = holder->findChild<QLabel*>();
  percent->setText(fraction >= 0 ? QString("%1%").arg(qRound(fraction * 100)) : QString());
  percent->setVisible(fraction >= 0);
  holder->findChild<ProgressRail*>()->SetProgress(fraction);
}

}  // namespace

RunnersPage::RunnersPage(DownloadTracker* downloads, RunnerUpdater* updater, QWidget* parent)
    : QWidget(parent), downloads_(downloads), updater_(updater) {
  setObjectName("runners_page");
  auto* outer = new QVBoxLayout(this);
  outer->setContentsMargins(0, 0, 0, 0);
  outer->setSpacing(0);

  auto* header = new PageHeader("Runners", this);
  outer->addWidget(header);

  auto* scroll = new QScrollArea(this);
  scroll->setObjectName("settings_page");
  scroll->setWidgetResizable(true);
  scroll->setFrameShape(QFrame::NoFrame);
  SetUpScrolling(scroll, this);
  auto* canvas = new QWidget();
  canvas->setObjectName("settings_canvas");
  auto* column = new QVBoxLayout(canvas);
  column->setContentsMargins(kPageStart, 12, kTopBarEnd, 22);
  column->setSpacing(14);
  scroll->setWidget(canvas);
  outer->addWidget(scroll, /*stretch=*/1);

  // What runners need besides a build, first since nothing works without it.
  tools_card_ = new Card("Missing tools", canvas);
  tools_card_->hide();
  column->addWidget(tools_card_);

  installed_ = new Card("Installed", canvas);
  auto_ = new Chip("Automatic", installed_);
  auto_->setCheckable(true);
  auto_->setToolTip(
      "Windows games set to Auto use the Proton build that suits each one best, or Wine if there's "
      "none. Make a build the default to use it instead.");
  connect(auto_, &QAbstractButton::clicked, this, [this] { ChooseAutomatic(); });
  installed_->AddHeaderWidget(auto_);
  column->addWidget(installed_);

  catalog_ = new Card("Get more", canvas);
  // Where builds come from, as chips in view rather than a dropdown to open.
  auto* sources_holder = new QWidget(catalog_);
  auto* sources_margins = new QVBoxLayout(sources_holder);
  sources_margins->setContentsMargins(14, 2, 14, 12);
  sources_row_ = new QWidget(sources_holder);
  new FlowLayout(sources_row_, 6);
  sources_margins->addWidget(sources_row_);
  catalog_->SetPinnedRow(sources_holder);
  search_ = new SearchField("Search versions", catalog_);
  search_->setFixedWidth(theme::TextPx(190));
  connect(search_, &QLineEdit::textChanged, this, &RunnersPage::RebuildCatalog);
  catalog_->AddHeaderWidget(search_);
  auto* refresh =
      new IconButton(icons::Glyph::Refresh, "Check again", catalog_, &theme::Tokens::text_muted);
  connect(refresh, &QToolButton::clicked, this, &RunnersPage::Refresh);
  catalog_->AddHeaderWidget(refresh);
  column->addWidget(catalog_);
  status_ = MakeLabel(canvas, QString(), text::kDetail);
  status_->setContentsMargins(4, 0, 4, 0);
  column->addWidget(status_);
  column->addStretch(1);

  connect(downloads_, &DownloadTracker::Changed, this, &RunnersPage::DownloadChanged);
  // Removed here, from the CLI or by another window.
  connect(EventHub::Instance(), &EventHub::Received, this,
          [this](const std::string& type, const std::string&, bool live) {
            if (!live || type != "runners.removed") return;
            RefreshInstalled();
            RefreshUpdates();
            RefreshCatalog();
          });
  Refresh();
}

void RunnersPage::SetGames(const std::vector<GameSummary>& games) {
  games_ = games;
  UpdateTileFacts();  // only the counts can change, so the tiles stay
}

void RunnersPage::UpdateTileFacts() {
  for (const InstalledTile& tile : tiles_) tile.detail->setText(FactsOf(tile.runner));
}

QString RunnersPage::FactsOf(const RunnerInfo& runner) const {
  return TileFacts(SourceLabel(runner.source), runner,
                   std::ranges::count(games_, runner.reference, &GameSummary::runner_ref));
}

// The chosen source's kind ("proton" or "wine", which mirad needs) and id; kept as "kind|id".
RunnersPage::SourceChoice RunnersPage::CurrentSource() const {
  const QStringList parts = source_key_.split('|');
  if (parts.size() != 2) return {};
  return {parts[0].toStdString(), parts[1].toStdString()};
}

void RunnersPage::SetStatus(const QString& text, bool error) {
  status_->setText(text);
  SetTextStyle(status_, error ? text::kError : text::kDetail);
}

void RunnersPage::Refresh() {
  RefreshInstalled();
  RefreshSources();
  RefreshUpdates();
  RefreshTools();
}

void RunnersPage::RefreshSources() {
  // Only the two kinds with builds to download. `native` has none, and `steam` resolves its build
  // per game from Steam's own prefix.
  const auto fill = [this] {
    // The chips, each source once: Proton's then Wine's, the first on until another is picked.
    while (QLayoutItem* item = sources_row_->layout()->takeAt(0)) {
      delete item->widget();
      delete item;
    }
    QStringList keys;
    std::vector<const RunnerSourceInfo*> infos;
    for (const char* kind : kKinds) {
      for (const RunnerSourceInfo& info : sources_[kind]) {
        keys << QString("%1|%2").arg(kind, QString::fromStdString(info.id));
        infos.push_back(&info);
      }
    }
    if (!keys.contains(source_key_)) source_key_ = keys.value(0);
    for (qsizetype i = 0; i < keys.size(); ++i) {
      const QString& key = keys[i];
      auto* chip = new Chip(QString::fromStdString(infos[i]->label), sources_row_);
      chip->setCheckable(true);
      chip->setChecked(key == source_key_);
      connect(chip, &QAbstractButton::clicked, this, [this, key] {
        source_key_ = key;
        for (Chip* other : sources_row_->findChildren<Chip*>()) {
          other->setChecked(other->property("source_key").toString() == key);
        }
        RefreshCatalog();
      });
      chip->setProperty("source_key", key);
      sources_row_->layout()->addWidget(chip);
    }
    UpdateTileFacts();  // the tiles name their source
    RefreshCatalog();
  };
  const auto loaded = [this] {
    return std::ranges::all_of(kKinds,
                               [this](const char* kind) { return sources_.contains(kind); });
  };
  if (loaded()) return fill();
  for (const char* kind : kKinds) {
    if (sources_.contains(kind)) continue;
    api::ListRunnerSourcesAsync(this, kind, [this, kind, fill, loaded](RunnerSourcesResult result) {
      if (!result.ok) {
        SetStatus("Could not list sources: " + error_help::Describe(result.error), true);
        return;
      }
      sources_[kind] = result.sources;
      if (loaded()) fill();
    });
  }
}

void RunnersPage::RefreshUpdates() {
  api::GetRunnerUpdatesAsync(this, updates_reply_.Wrap([this](RunnerUpdatesResult result) {
    if (!result.ok) return;  // offline; the catalog says so
    updates_ = result.updates;
    RebuildInstalled();
  }));
}

void RunnersPage::RefreshTools() {
  api::ListRunnerToolsAsync(this, tools_reply_.Wrap([this](RunnerToolsResult result) {
    if (!result.ok) return;
    tools_ = result.tools;
    RebuildTools();
  }));
}

QString RunnersPage::SourceLabel(const std::string& id) const {
  for (const auto& [kind, list] : sources_) {
    for (const RunnerSourceInfo& info : list) {
      if (info.id == id) return QString::fromStdString(info.label);
    }
  }
  return QString();
}

void RunnersPage::RefreshInstalled() {
  api::GetConfigAsync(this, default_reply_.Wrap([this](ConfigResult result) {
    if (!result.ok) return;
    const auto found = result.values.find(kDefaultKey);
    default_windows_ = found != result.values.end() ? found->second : std::string();
    ShowDefault();
  }));
  api::ListRunnersAsync(this, runners_reply_.Wrap([this](RunnersResult result) {
    if (!result.ok) {
      SetStatus("Could not list runners: " + error_help::Describe(result.error), true);
      installed_error_ = true;
      return;
    }
    if (installed_error_) SetStatus(QString());
    installed_error_ = false;
    runners_ = result.runners;
    runners_loaded_ = true;
    RebuildInstalled();
  }));
}

void RunnersPage::RefreshCatalog() {
  catalog_loaded_ = false;
  RebuildCatalog();
  // The one call that leaves the machine; say so rather than look hung.
  SetStatus("Checking for builds…");
  const SourceChoice chosen = CurrentSource();
  if (chosen.kind.empty()) return;
  api::GetRunnerCatalogAsync(
      this, chosen.kind, chosen.source, [this, chosen](RunnerCatalogResult result) {
        const SourceChoice now = CurrentSource();
        if (chosen.kind != now.kind || chosen.source != now.source) return;
        if (!result.ok) {
          SetStatus("Could not list builds: " + error_help::Describe(result.error), true);
          return;
        }
        releases_ = result.releases;
        catalog_loaded_ = true;
        SetStatus(QString());
        RebuildCatalog();
      });
}

void RunnersPage::RebuildInstalled() {
  const auto hold = HoldHeight(installed_);
  installed_->ClearRows();
  tiles_.clear();
  auto* grid = new ReflowGrid(theme::TextPx(260), 3, installed_);
  int shown = 0;
  // mirad lists them best first (Proton, then Wine), the order auto prefers.
  for (const RunnerInfo& runner : runners_) {
    if (std::ranges::find(kKinds, runner.kind) == std::end(kKinds)) continue;
    ++shown;
    InstalledTile entry{.runner = runner};

    auto* tile = new QFrame(grid);
    tile->setObjectName("runner_tile");
    tile->setMinimumHeight(theme::TextPx(98));
    auto* layout = new QVBoxLayout(tile);
    layout->setContentsMargins(10, 10, 8, 10);
    layout->setSpacing(2);
    auto* top = new QHBoxLayout();
    top->setSpacing(6);
    auto* name = new ElidedLabel(QString::fromStdString(runner.label), tile);
    SetTextStyle(name, text::kSection);
    top->addWidget(name, /*stretch=*/1);
    if (runner.removable) {
      auto* more = new IconButton(icons::Glyph::More, "More", tile);
      connect(more, &QToolButton::clicked, this, [this, more, runner] {
        QMenu menu(this);
        menu.addAction("Remove…", this, [this, runner] { Remove(runner); });
        ExecInWindow(menu, more->mapToGlobal(QPoint(0, more->height())));
      });
      top->addWidget(more);
    }
    layout->addLayout(top);

    entry.detail = new ElidedLabel(FactsOf(runner), tile);
    SetTextStyle(entry.detail, text::kSubtle);
    layout->addWidget(entry.detail);
    layout->addStretch(1);

    // Over the tile's bottom right corner, so it adds no height of its own; the line beside it
    // stops short of it.
    entry.make_default = new Button("Make default", ButtonKind::Secondary, tile);
    entry.make_default->setFixedHeight(theme::TextPx(22));
    entry.make_default->adjustSize();
    connect(entry.make_default, &QPushButton::clicked, this,
            [this, button = entry.make_default, reference = runner.reference] {
              button->setEnabled(false);
              SetDefault(reference);
            });
    new CornerPlacer(tile, entry.make_default);
    entry.make_default->raise();
    // On the default build, said in the button's place and at its size, so nothing else moves.
    // ShowDefault picks between them, so a new default changes them in place.
    entry.is_default = new QLabel("Default", tile);
    SetTextStyle(entry.is_default, text::kSubtle);
    entry.is_default->setAlignment(Qt::AlignRight | Qt::AlignVCenter);  // to the tile's right edge
    entry.is_default->setFixedSize(entry.make_default->size());
    new CornerPlacer(tile, entry.is_default);
    auto* bottom = new QHBoxLayout();
    bottom->setContentsMargins(0, 0, entry.make_default->width(), 0);
    bottom->setSpacing(8);
    const auto update = std::ranges::find(updates_, runner.reference, &RunnerUpdate::reference);
    if (update != updates_.end()) {
      const DownloadTracker::Entry* entry = downloads_->Find(DownloadTracker::KeyFor(
          DownloadTracker::Kind::Runner, QString::fromStdString(runner.kind),
          QString::fromStdString(update->name)));
      if (entry != nullptr && entry->state == DownloadTracker::State::Running) {
        auto* updating =
            new ElidedLabel("Updating to " + QString::fromStdString(update->label) + "…", tile);
        SetTextStyle(updating, text::kSubtle);
        bottom->addWidget(updating);
      } else {
        auto* update_button = new Button("Update", ButtonKind::Primary, tile);
        update_button->setToolTip("Update to " + QString::fromStdString(update->label));
        connect(update_button, &QPushButton::clicked, this,
                [this, update_button, runner, u = *update] {
                  update_button->setEnabled(false);
                  Update(runner, u);
                });
        bottom->addWidget(update_button);
      }
    } else if (!runner.removable) {
      // Not Mira's to remove or update: the distro's, Steam's or the system's.
      auto* managed = new ElidedLabel("Managed outside Mira", tile);
      SetTextStyle(managed, text::kDetail);
      bottom->addWidget(managed);
    }
    layout->addLayout(bottom);
    tiles_.push_back(entry);
    grid->Add(tile);
  }
  if (shown > 0) {
    AddInset(installed_, grid, {14, 8, 14, 14});
  } else {
    grid->deleteLater();
    if (runners_loaded_) {
      installed_->AddRow(NoteRow("No runners yet. Install one from Get more."));
    }
  }
  ShowDefault();
}

void RunnersPage::ShowDefault() {
  for (const InstalledTile& tile : tiles_) {
    const bool is_default = tile.runner.reference == default_windows_;
    tile.is_default->setVisible(is_default);
    tile.make_default->setVisible(!is_default);
    tile.make_default->setEnabled(true);
  }
  auto_->setChecked(default_windows_.empty() || default_windows_ == "auto");
}

void RunnersPage::ChooseAutomatic() {
  if (default_windows_.empty() || default_windows_ == "auto") {
    auto_->setChecked(true);  // already on; a build is picked to turn it off
    return;
  }
  api::ResetConfigKeyAsync(this, kDefaultKey, [this](PatchConfigResult result) {
    if (result.ok) {
      default_windows_.clear();
    } else {
      SetStatus("Could not reset the default: " + error_help::Describe(result.error), true);
    }
    ShowDefault();
  });
}

void RunnersPage::RebuildCatalog() {
  const auto hold = HoldHeight(catalog_);
  catalog_->ClearRows();
  progress_rows_.clear();
  if (!catalog_loaded_) return;
  const std::string kind = CurrentSource().kind;
  // The newest few, or every match of the search.
  const QString query = search_->text().trimmed();
  constexpr int kNewest = 10;
  int shown = 0;
  auto* grid = new ReflowGrid(theme::TextPx(380), 2, catalog_);
  grid->SetSpacing(0, 0);  // the cells' lines run on unbroken
  for (const RunnerRelease& release : releases_) {
    if (query.isEmpty()
            ? shown == kNewest
            : !QString::fromStdString(release.label).contains(query, Qt::CaseInsensitive) &&
                  !QString::fromStdString(release.tag).contains(query, Qt::CaseInsensitive))
      continue;
    ++shown;
    auto* cell = new QFrame(grid);
    cell->setObjectName("release_cell");
    auto* layout = new QHBoxLayout(cell);
    layout->setContentsMargins(10, 8, 10, 8);
    layout->setSpacing(12);
    auto* text = new QVBoxLayout();
    text->setSpacing(1);
    auto* name = new ElidedLabel(QString::fromStdString(release.label), cell);
    SetTextStyle(name, text::kSection);
    text->addWidget(name);
    QStringList facts;
    if (const QString date = FormatDate(release.published_at); !date.isEmpty()) facts << date;
    if (const QString size = FormatSize(release.size_bytes); !size.isEmpty()) facts << size;
    // Installs either way; it just can't be verified first, which is worth
    // knowing before a 500 MB download.
    facts << (release.has_checksum ? "verified" : "no checksum");
    auto* details = new ElidedLabel(facts.join(" · "), cell);
    SetTextStyle(details,
                 release.has_checksum ? text::kSubtle : TextStyle{TextRole::Body, Tone::Warning});
    text->addWidget(details);
    layout->addLayout(text, /*stretch=*/1);

    const QString key =
        DownloadTracker::KeyFor(DownloadTracker::Kind::Runner, QString::fromStdString(kind),
                                QString::fromStdString(release.name));
    const DownloadTracker::Entry* entry = downloads_->Find(key);
    const bool downloading = entry != nullptr && entry->state == DownloadTracker::State::Running;
    if (downloading) {
      QWidget* progress = Progress(cell, entry->progress);
      progress_rows_[key] = progress;
      layout->addWidget(progress);
    } else if (release.installed) {
      auto* label = new QLabel("Installed", cell);
      SetTextStyle(label, text::kSubtle);
      layout->addWidget(label);
    } else {
      auto* install = new Button("Install", ButtonKind::Primary, cell);
      install->setFixedWidth(theme::TextPx(90));
      connect(install, &QPushButton::clicked, this, [this, install, tag = release.tag] {
        install->setEnabled(false);  // until the tracker hears it started
        Download(tag, install);
      });
      layout->addWidget(install);
    }
    grid->Add(cell);
  }
  if (shown > 0) {
    AddInset(catalog_, grid, {14, 0, 14, 10});  // its lines start under the chips' edge
  } else {
    grid->deleteLater();
  }
  if (releases_.empty()) {
    catalog_->AddRow(NoteRow("No builds found"));
  } else if (shown == 0) {
    catalog_->AddRow(NoteRow("No version matches"));
  } else if (query.isEmpty() && std::ssize(releases_) > kNewest) {
    catalog_->AddRow(NoteRow(Counted(std::ssize(releases_) - kNewest, "older version") +
                             ". Search to find one"));
  }
}

void RunnersPage::RebuildTools() {
  tools_card_->ClearRows();
  for (const RunnerTool& tool : tools_) {
    if (tool.installed) continue;
    auto* row =
        new SettingRow(QString::fromStdString(tool.label), QString::fromStdString(tool.doc));
    const DownloadTracker::Entry* entry = downloads_->Find(DownloadTracker::KeyFor(
        DownloadTracker::Kind::Tool, QString::fromStdString(tool.id), QString()));
    if (entry != nullptr && entry->state == DownloadTracker::State::Running) {
      row->AddControl(Progress(row, entry->progress));
    } else {
      auto* install = new Button("Install", ButtonKind::Primary, row);
      install->setDefault(true);
      connect(install, &QPushButton::clicked, this, [this, install, tool] {
        install->setEnabled(false);
        SetupTool(tool);
      });
      row->AddControl(install);
    }
    tools_card_->AddRow(row);
  }
  tools_card_->setVisible(!tools_card_->Rows().isEmpty());
}

void RunnersPage::Update(const RunnerInfo& runner, const RunnerUpdate& update) {
  updater_->Update(
      {.reference = runner.reference,
       .kind = runner.kind,
       .name = runner.name,
       .label = runner.label},
      update.name, [this](const RunnerUpdater::Started& started) {
        if (started.ok) return;
        if (!started.cancelled) {
          SetStatus("Could not start the update: " + error_help::Describe(started.error), true);
        }
        RebuildInstalled();
      });
}

void RunnersPage::SetupTool(const RunnerTool& tool) {
  api::SetupRunnerToolAsync(this, tool.id, [this, label = tool.label](RunnerDownloadResult result) {
    if (!result.ok) {
      SetStatus(QString("Could not install %1: %2")
                    .arg(QString::fromStdString(label), error_help::Describe(result.error)),
                true);
      RefreshTools();
    }
  });
}

void RunnersPage::SetDefault(const std::string& reference) {
  api::PatchConfigAsync(
      this, {ConfigEdit{kDefaultKey, "a string", reference}},
      [this, reference](PatchConfigResult result) {
        if (result.ok) {
          default_windows_ = reference;
        } else {
          SetStatus("Could not set the default: " + error_help::Describe(result.error), true);
        }
        ShowDefault();
      });
}

void RunnersPage::Remove(const RunnerInfo& runner) {
  const QString name = QString::fromStdString(runner.label);
  if (!notify::Confirm(this, "Remove runner",
                       QString("Remove %1? This deletes its files.").arg(name), "Remove",
                       /*destructive=*/true)) {
    return;
  }
  api::DeleteRunnerAsync(this, runner.kind, runner.name, [this](RunnerRemoveResult result) {
    if (!result.ok) {
      SetStatus("Could not remove that runner: " + error_help::Describe(result.error), true);
    }
    // Otherwise runners.removed refreshes the lists.
  });
}

void RunnersPage::Download(const std::string& tag, QPushButton* button) {
  const SourceChoice chosen = CurrentSource();
  api::DownloadRunnerAsync(
      this, chosen.kind, tag, chosen.source,
      [this, button = QPointer(button)](RunnerDownloadResult result) {
        // The tracker hears the rest on the event stream.
        if (result.ok) return;
        if (button) button->setEnabled(true);
        SetStatus("Could not start the download: " + error_help::Describe(result.error), true);
      });
}

void RunnersPage::DownloadChanged(const QString& key) {
  if (key.startsWith("tool:")) {
    const DownloadTracker::Entry* entry = downloads_->Find(key);
    if (entry != nullptr && entry->state == DownloadTracker::State::Failed) {
      SetStatus(QString("Installing %1 failed: %2")
                    .arg(entry->source, error_help::Describe(entry->error)),
                true);
    }
    if (entry != nullptr && entry->state != DownloadTracker::State::Running) {
      RefreshTools();
      RefreshInstalled();  // Proton builds need umu to be listed
    } else {
      RebuildTools();
    }
    return;
  }
  if (!key.startsWith("runner:")) return;
  const DownloadTracker::Entry* entry = downloads_->Find(key);
  if (entry == nullptr) {  // cancelled: its row offers Install again
    if (progress_rows_.contains(key)) RebuildCatalog();
    return;
  }
  if (const auto row = progress_rows_.find(key);
      row != progress_rows_.end() && entry->state == DownloadTracker::State::Running) {
    SetProgress(row->second, entry->progress);
    return;
  }
  if (entry->state == DownloadTracker::State::Failed) {
    const QString name = downloads_->NameFor(*entry);
    SetStatus(QString("Downloading %1 failed: %2").arg(name, error_help::Describe(entry->error)),
              true);
  }
  if (entry->state == DownloadTracker::State::Finished) {
    // Discoverable once on disk; the list re-discovers each time.
    RefreshInstalled();
    RefreshUpdates();
    if (!catalog_loaded_ || std::ranges::any_of(releases_, [&](const RunnerRelease& release) {
          return QString::fromStdString(release.name) == entry->ref;
        })) {
      RefreshCatalog();
    }
  }
  RebuildInstalled();
  RebuildCatalog();
}

}  // namespace mira_gui
