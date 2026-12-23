#include "SourcesPage.h"

#include <QColor>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>
#include <memory>
#include <utility>

#include "../app/Notify.h"
#include "../client/api/Emulators.h"
#include "../client/api/Library.h"
#include "../client/api/ModManagers.h"
#include "../client/api/Stores.h"
#include "../components/Format.h"
#include "../components/IconButton.h"
#include "../components/Labels.h"
#include "../components/ModalOverlay.h"
#include "../components/PopupDialog.h"
#include "../components/Scrolling.h"
#include "../components/SearchField.h"
#include "../components/Segmented.h"
#include "../components/SettingRow.h"
#include "../components/Switch.h"
#include "../system/PackageInstall.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "ErrorCodes.h"
#include "SourceCatalog.h"
#include "SourceSetupCard.h"
#include "Sources.h"

namespace mira_gui {

SourcesPage::SourcesPage(QWidget* parent) : QFrame(parent) {
  setObjectName("sources_card");
  auto* outer = new QVBoxLayout(this);
  outer->setContentsMargins(0, 0, 0, 0);
  outer->setSpacing(0);

  auto* header = new QHBoxLayout();
  header->setContentsMargins(24, 18, 14, 14);
  header->setSpacing(10);
  // Headed as a card, which it is: over the library, closed with its X.
  auto* title = new QLabel("Sources", this);
  SetTextStyle(title, text::kHeading);
  header->addWidget(title, /*stretch=*/1, Qt::AlignVCenter);

  search_ = new SearchField("Search sources", this);
  search_->setFixedWidth(220);
  header->addWidget(search_, 0, Qt::AlignVCenter);

  views_ = new Segmented({{"added", "Added"}, {"catalog", "Add source"}}, this);
  header->addWidget(views_, 0, Qt::AlignVCenter);

  auto* close = new IconButton(icons::Glyph::Close, "Close (Esc)", this);
  close->setAccessibleName("Close Sources");
  connect(close, &QToolButton::clicked, this, &SourcesPage::CloseRequested);
  header->addWidget(close, 0, Qt::AlignVCenter);
  outer->addLayout(header);
  outer->addWidget(MakeDivider(this, Qt::Horizontal));

  auto* scroll = new QScrollArea(this);
  SeeThrough(scroll);
  scroll->setWidgetResizable(true);
  scroll->setFrameShape(QFrame::NoFrame);
  scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  SetUpScrolling(scroll, this);
  // Not a QStackedWidget: that's as tall as its tallest page, so Added would scroll as far as Add
  // source.
  auto* views = new QWidget();
  auto* views_layout = new QVBoxLayout(views);
  views_layout->setContentsMargins(24, 16, 24, 24);
  // Only in hidden mode, whose sidebar list it's about.
  auto* mirror_row = new SettingRow(
      "Same sidebar sources as outside hidden mode",
      "Off gives hidden mode a list of its own: hiding or showing a source in one leaves the other "
      "alone.",
      views);
  mirror_ = new Switch(mirror_row);
  mirror_->setAccessibleName("Same sidebar sources as outside hidden mode");
  mirror_row->AddControl(mirror_);
  mirror_row->hide();
  mirror_row_ = mirror_row;
  connect(mirror_, &Switch::toggled, this, &SourcesPage::HiddenSidebarMirrorsToggled);
  views_layout->addWidget(mirror_row);
  added_ = new AddedSources(views);
  catalog_ = new SourceCatalog(views);
  catalog_->hide();
  views_layout->addWidget(added_);
  views_layout->addWidget(catalog_);
  scroll->setWidget(views);
  outer->addWidget(scroll, /*stretch=*/1);

  views_->SetValue("added");
  connect(views_, &Segmented::Changed, this,
          [this](const QString& view) { ShowView(view == "catalog" ? 1 : 0); });
  connect(search_, &QLineEdit::textChanged, this, [this](const QString& text) {
    added_->SetFilter(text);
    catalog_->SetFilter(text);
  });

  connect(added_, &AddedSources::OpenRequested, this, &SourcesPage::OpenRequested);
  connect(added_, &AddedSources::SettingsRequested, this, &SourcesPage::SettingsRequested);
  connect(added_, &AddedSources::SidebarToggled, this, &SourcesPage::SidebarToggled);
  connect(added_, &AddedSources::InLibraryToggled, this, &SourcesPage::InLibraryToggled);
  connect(added_, &AddedSources::Imported, this, &SourcesPage::Imported);
  connect(added_, &AddedSources::Removed, this, &SourcesPage::Removed);
  connect(catalog_, &SourceCatalog::SetUpRequested, this, &SourcesPage::OpenSetup);
}

void SourcesPage::SetEntries(const std::vector<SourceEntry>& entries) {
  entries_ = entries;
  std::vector<SourceEntry> added;
  std::vector<SourceInfo> offered;
  for (const auto& entry : entries) {
    if (entry.ready) {
      added.push_back(entry);
    } else {
      offered.push_back(entry.source);
    }
  }
  added_->SetEntries(added);
  catalog_->SetSources(offered);
  views_->Option("added")->setText(QString("Added  %1").arg(added.size()));
  views_->Option("catalog")->setText(QString("Add source  %1").arg(offered.size()));
}

void SourcesPage::SetHiddenSidebar(bool hidden_mode, bool mirrors) {
  const QSignalBlocker quiet(mirror_);
  mirror_->setChecked(mirrors);
  hidden_mode_ = hidden_mode;
  mirror_row_->setVisible(hidden_mode_ && views_->Value() == "added");
}

void SourcesPage::ShowCatalog() {
  ShowView(1);
  search_->setFocus(Qt::OtherFocusReason);
  search_->selectAll();
}

void SourcesPage::ShowAdded() {
  ShowView(0);
}

void SourcesPage::ShowView(int view) {
  views_->SetValue(view == 1 ? "catalog" : "added");
  mirror_row_->setVisible(hidden_mode_ && view == 0);
  added_->setVisible(view == 0);
  catalog_->setVisible(view == 1);
}

bool SourcesPage::SetupOpen() const {
  return setup_overlay_ != nullptr && setup_overlay_->isVisible();
}

void SourcesPage::CloseSetup() {
  if (setup_overlay_ == nullptr) return;
  setup_overlay_->hide();
  if (QWidget* card = setup_scroll_->takeWidget()) card->deleteLater();
  setup_card_ = nullptr;
}

// Installs a newly added emulator that isn't yet, over `window`: the install outlives this page.
void SourcesPage::InstallEmulator(QWidget* window, const QString& id) {
  api::GetEmulatorsAsync(window, [window, id](EmulatorsResult result) {
    if (!result.ok)
      return notify::FailedRequest(window, "Could not install the emulator", result.error,
                                   notify::Lasts::UntilDismissed);
    const auto it = std::ranges::find(result.emulators, id.toStdString(), &EmulatorInfo::id);
    if (it == result.emulators.end() || it->installed) return;
    // A package emulator comes from the system; asks for it the same way its page does.
    if (!it->package.empty()) {
      return system::EnsurePackages(window, it->package, QString::fromStdString(it->name),
                                    [](bool) {});
    }
    api::InstallEmulatorAsync(
        window, it->id, [window, name = QString::fromStdString(it->name)](StoreActionResult r) {
          if (!r.ok)
            notify::FailedRequest(window, "Could not install " + name + ".", r.error,
                                  notify::Lasts::UntilDismissed);
        });
  });
}

// Games an already-installed emulator had: folders its settings list, and desktop entries that run
// one. Asked over `window`, since this page closes once the emulator's opens; the library follows
// mirad's events.
void SourcesPage::OfferExistingGames(QWidget* window, const QString& id, const QString& name) {
  api::GetExistingEmulatorGamesAsync(
      window, id.toStdString(), [window, id, name](ExistingEmulatorGamesResult r) {
        if (!r.ok || (r.dirs.empty() && r.shortcuts.empty())) return;
        QStringList lines;
        for (const auto& [path, games] : r.dirs)
          lines << QString("%1 (%2)").arg(QString::fromStdString(path), Counted(games, "game"));
        for (const std::string& shortcut : r.shortcuts)
          lines << QString::fromStdString(shortcut) + " (menu entry)";
        auto* dialog = new PopupDialog(window, Tone::Info, "Games " + name + " already has");
        dialog->SetMessage("Mira found these. Move them into " + name +
                           "'s folder, or play them from where they are?");
        dialog->SetDetail(lines.join('\n'));
        enum { kSkip, kMove, kKeep };
        dialog->AddButton("Skip", int(kSkip));
        dialog->AddButton("Keep in place", int(kKeep));
        dialog->AddButton("Move into Mira", int(kMove), /*default_button=*/true);
        dialog->Ask([=](int choice) {
          if (choice != kMove && choice != kKeep) return;
          api::AdoptEmulatorGamesAsync(
              window, id.toStdString(), choice == kMove, [window, name](StoreImportResult r) {
                if (!r.ok)
                  notify::FailedRequest(window, "Could not add " + name + "'s games.", r.error,
                                        notify::Lasts::UntilDismissed);
              });
        });
      });
}

void SourcesPage::OpenSetup(const QString& id) {
  const auto imported = [this, id](bool ok, const ApiError& error) {
    if (!ok) {
      notify::FailedRequest(this, "Could not import " + FindSourceInfo(id)->name + " games.",
                            error);
      return;
    }
    emit Imported(id);
    emit OpenRequested(id);
  };
  if (id == "lutris") {
    api::ImportLutrisAsync(this, [imported](LutrisImportResult r) { imported(r.ok, r.error); });
    return;
  }
  if (id == "heroic") {
    api::ImportHeroicAsync(this, [imported](HeroicImportResult r) { imported(r.ok, r.error); });
    return;
  }
  const auto entry =
      std::ranges::find(entries_, id, [](const SourceEntry& e) { return e.source.id; });
  if (entry == entries_.end()) return;
  const SourceInfo source = entry->source;

  // Added at once and its page opened, where it installs; one Mira downloads starts downloading
  // now.
  if (source.kind == SourceInfo::Kind::ModManager) {
    api::AddSourceAsync(
        this, id.toStdString(), [this, id, name = source.name](PatchConfigResult r) {
          if (!r.ok) return notify::FailedRequest(this, "Could not add that source", r.error);
          emit Imported(id);
          // Installed unless it already is; the install outlives this page.
          api::GetModManagersAsync(
              window(), [window = window(), id, name](ModManagersResult result) {
                const auto it =
                    std::ranges::find(result.managers, id.toStdString(), &ModManagerInfo::id);
                if (!result.ok || it == result.managers.end() || it->installed) return;
                api::InstallModManagerAsync(window, it->id, [window, name](StoreActionResult r) {
                  if (!r.ok)
                    notify::FailedRequest(window, "Could not install " + name + ".", r.error,
                                          notify::Lasts::UntilDismissed);
                });
              });
          emit OpenRequested(id);
        });
    return;
  }
  // Nothing to set up: added at once, and its page lists the games.
  if (id == "free") {
    api::AddSourceAsync(this, id.toStdString(), [this, id](PatchConfigResult r) {
      if (!r.ok) return notify::FailedRequest(this, "Could not add that source", r.error);
      emit Imported(id);
      emit OpenRequested(id);
    });
    return;
  }
  // Owned games come from Steam's own files; the Web API key is optional, in Settings.
  if (id == "steam") {
    api::AddSourceAsync(this, id.toStdString(), [this, id](PatchConfigResult r) {
      if (!r.ok) return notify::FailedRequest(this, "Could not add that source", r.error);
      api::ScanSteamAsync(this, [this, id](SteamScanResult scan) {
        // Without Steam, its page's setup card says how to get it.
        if (!scan.ok && scan.error.code != mira::codes::kSteamNotFound)
          notify::FailedRequest(this, "Could not scan the Steam library", scan.error);
        emit Imported(id);
        emit OpenRequested(id);
      });
    });
    return;
  }
  if (source.kind == SourceInfo::Kind::Emulator) {
    api::AddSourceAsync(
        this, id.toStdString(), [this, id, name = source.name](PatchConfigResult r) {
          if (!r.ok) return notify::FailedRequest(this, "Could not add that source", r.error);
          emit Imported(id);
          InstallEmulator(window(), id);  // before the page opens, which closes this one
          OfferExistingGames(window(), id, name);
          emit OpenRequested(id);
        });
    return;
  }

  if (setup_overlay_ == nullptr) {
    setup_overlay_ = new ModalOverlay(this);
    setup_overlay_->setFocusPolicy(Qt::StrongFocus);
    setup_overlay_->on_backdrop_clicked = [this] { CloseSetup(); };
    setup_scroll_ = new QScrollArea(setup_overlay_);
    setup_scroll_->setWidgetResizable(true);
    setup_scroll_->setFrameShape(QFrame::NoFrame);
    setup_scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    SetUpScrolling(setup_scroll_, setup_overlay_);  // set up after the page's, so it's asked first
    // Only the viewport: the card keeps its own background.
    SeeThrough(setup_scroll_, SeeThroughPart::Viewport);
    auto* column = new QVBoxLayout(setup_overlay_);
    column->setContentsMargins(32, 32, 32, 32);
    column->addStretch(1);
    column->addWidget(setup_scroll_, 0, Qt::AlignHCenter);
    column->addStretch(1);
  }

  setup_card_ = new SourceSetupCard(source, this);
  setup_card_->SetWidth(CardWidth::Medium);
  setup_card_->SetLeading(MakeSourceBadge(source, 24, setup_card_));
  setup_card_->SetClose("Close", [this] { CloseSetup(); });
  if (source.kind == SourceInfo::Kind::Launcher) {
    LauncherInfo launcher;
    launcher.id = id.toStdString();
    launcher.installed = false;
    setup_card_->ShowLauncher(launcher, /*installing=*/false);
  } else {
    setup_card_->ShowStore(/*tool_installed=*/true, /*authenticated=*/false);
  }
  // Done here, or already signed in from before: either way it's set up now.
  const auto added = [this, id, once = std::make_shared<bool>(false)] {
    if (std::exchange(*once, true)) return;  // both signals can fire before the card is gone
    CloseSetup();
    api::AddSourceAsync(this, id.toStdString(), [this, id](PatchConfigResult r) {
      if (!r.ok) return notify::FailedRequest(this, "Could not add that source", r.error);
      emit Imported(id);
      emit OpenRequested(id);
    });
  };
  connect(setup_card_, &SourceSetupCard::StatusChanged, this, added);
  connect(setup_card_, &SourceSetupCard::LauncherInstallStarted, this, added);

  setup_scroll_->setWidget(setup_card_);
  setup_card_->installEventFilter(this);  // the panel grows as mirad answers
  setup_card_->show();
  setup_overlay_->setGeometry(rect());
  FitSetup();
  setup_overlay_->show();
  setup_overlay_->raise();
  setup_overlay_->setFocus();
}

// The card at its natural size, 560 wide at most, shrunk to fit a small window.
void SourcesPage::FitSetup() {
  if (setup_card_ == nullptr) return;
  constexpr int kMargin = 32;
  const int width = std::min(560, std::max(280, this->width() - 2 * kMargin));
  setup_card_->setFixedWidth(width);
  const int wanted = setup_card_->heightForWidth(width) > 0 ? setup_card_->heightForWidth(width)
                                                            : setup_card_->sizeHint().height();
  setup_scroll_->setFixedWidth(width);
  setup_scroll_->setFixedHeight(std::min(wanted, std::max(120, height() - 2 * kMargin)));
}

bool SourcesPage::eventFilter(QObject* watched, QEvent* event) {
  if (watched == setup_card_ && event->type() == QEvent::LayoutRequest && SetupOpen()) {
    QMetaObject::invokeMethod(this, &SourcesPage::FitSetup, Qt::QueuedConnection);
  }
  return QFrame::eventFilter(watched, event);
}

void SourcesPage::resizeEvent(QResizeEvent* event) {
  QFrame::resizeEvent(event);
  if (setup_overlay_ != nullptr) {
    setup_overlay_->setGeometry(rect());
    FitSetup();
  }
}

}  // namespace mira_gui
