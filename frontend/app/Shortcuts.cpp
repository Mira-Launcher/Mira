#include "Shortcuts.h"

#include <QAction>
#include <QApplication>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QMainWindow>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTimer>
#include <QVBoxLayout>

#include "../client/Types.h"
#include "../client/api/Config.h"
#include "../components/Card.h"
#include "../components/ColumnGrid.h"
#include "../components/FlatCombo.h"
#include "../components/Metrics.h"
#include "../components/SearchField.h"
#include "../components/SettingRow.h"
#include "../components/SheetCard.h"
#include "../components/ShortcutEdit.h"
#include "../components/SubWindow.h"
#include "../components/Text.h"
#include "../game/CardParts.h"
#include "../theme/Theme.h"
#include "KeyBindings.h"
#include "Notify.h"
#include "PageShortcuts.h"
#include "Tray.h"

namespace mira_gui::shortcuts {
namespace {

// Spelled out rather than QKeySequence::Quit, which isn't bound on every
// platform Qt supports, and this key shouldn't depend on the platform table.
const QKeySequence kQuit(Qt::CTRL | Qt::Key_Q);

constexpr char kEverywhere[] = "Everywhere";

QList<Entry> CommonEntries() {
  return {
      {"Ctrl+Q", "Quit Mira", "quit", kEverywhere},
      {"Ctrl+W", "Close this window", "close_window", kEverywhere},
      {"F1", "Show this list", "shortcuts_reference", kEverywhere},
  };
}

// "Ctrl+Shift+A, F5" as keycaps; a lone "+" (as in "Ctrl++") is a key of its own.
QWidget* Keycaps(const QString& text, QWidget* parent) {
  auto* caps = new QWidget(parent);
  auto* layout = new QHBoxLayout(caps);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(4);
  const QStringList combos = text.split(", ");
  for (int c = 0; c < combos.size(); ++c) {
    if (c > 0) {
      auto* gap = new QLabel("or", caps);
      SetTextStyle(gap, text::kDetail);
      layout->addWidget(gap);
    }
    const QString& combo = combos[c];
    QStringList keys;
    QString key;
    for (const QChar ch : combo) {
      if (ch == '+' && !key.isEmpty()) {
        keys << key;
        key.clear();
      } else {
        key += ch;
      }
    }
    if (!key.isEmpty()) keys << key;
    for (const QString& name : keys) {
      auto* cap = new QLabel(name, caps);
      cap->setObjectName("keycap");
      layout->addWidget(cap);
    }
  }
  return caps;
}

constexpr char kShortcutsWindow[] = "shortcuts_window";

// Saves every override as it stands, so a key changed here holds without a Save of its own; the
// ids in `cleared` were put back to their defaults, which a merge only drops when told.
void SaveOverrides(QObject* context, const std::vector<std::string>& cleared = {}) {
  FrontendPrefs prefs;
  prefs.shortcut_overrides = keybindings::Current();
  prefs.cleared_shortcuts = cleared;
  api::SaveFrontendPrefsAsync(context, prefs, [](const PatchConfigResult& result) {
    if (!result.ok)
      notify::Warn(nullptr, "Could not save the shortcut: " + QString::fromStdString(result.error));
  });
}

// Every key a window answers to, a card per group in two columns (one in a narrow window): a key
// that can change is a ShortcutEdit (click it and press the new keys), the rest keycaps. A search
// in the header narrows it down. Changes apply and save as they're made.
class ShortcutsWindow : public SubWindow {
 public:
  ShortcutsWindow(QWidget* from, const QList<Entry>& entries, const PageChoicesFn& page_choices)
      : SubWindow(from, "Keyboard shortcuts", {}, CardWidth::Wide) {
    setObjectName(kShortcutsWindow);
    auto* host = new QWidget(Card());
    grid_ = new ColumnGrid(host, 2);
    grid_->SetReorder(true);
    grid_->SetColumnWidth(ColumnPx());
    grid_->SetMinColumnWidth(std::max(300, theme::TextPx(300)));
    Card()->AddRow(host);
    FitWidth();
    search_ = new SearchField("Search shortcuts", this);
    search_->setMinimumWidth(theme::TextPx(200));
    AddHeaderWidget(search_);
    connect(search_, &QLineEdit::textChanged, this, [this] { Filter(); });
    QTimer::singleShot(0, search_, [this] { search_->setFocus(); });  // typing searches at once

    const QList<keybindings::Binding> bindings = keybindings::All();
    const auto binding_of = [&](const QString& id) -> const keybindings::Binding* {
      const auto it = std::ranges::find(bindings, id, &keybindings::Binding::id);
      return it == bindings.end() ? nullptr : &*it;
    };
    QList<Entry> all = entries;
    // A key registered by another window or a page, listed nowhere else.
    for (const keybindings::Binding& binding : bindings) {
      if (std::ranges::none_of(all, [&](const Entry& e) { return e.id == binding.id; }))
        all << Entry{binding.default_keys.toString(QKeySequence::NativeText), binding.label,
                     binding.id, "More"};
    }

    std::vector<std::pair<QString, QList<Entry>>> groups;
    for (const Entry& entry : all) {
      auto it = std::ranges::find(groups, entry.group, &std::pair<QString, QList<Entry>>::first);
      if (it == groups.end()) it = groups.insert(groups.end(), {entry.group, {}});
      it->second << entry;
    }
    for (const auto& [group, list] : groups) {
      auto* group_card = new mira_gui::Card(group, host);
      grid_->addWidget(group_card);
      Heading shown{group_card, {}};
      for (const Entry& entry : list) {
        auto* row = new SettingRow(entry.description, {});
        if (const keybindings::Binding* binding = binding_of(entry.id)) {
          if (!binding->extra_aliases.isEmpty()) {
            QStringList aliases;
            for (const QKeySequence& alias : binding->extra_aliases)
              aliases << alias.toString(QKeySequence::NativeText);
            auto* also = new QLabel("also " + aliases.join(", "), row);
            SetTextStyle(also, text::kSubtle);
            also->setToolTip("Always works too and can't be changed");
            row->AddControl(also);
          }
          auto* edit = new ShortcutEdit(
              keybindings::Override(entry.id).value_or(binding->default_keys), row);
          edit->setAccessibleName(entry.description);
          edit->accept = [this, edit, id = entry.id](const QKeySequence& keys) {
            return Free(id, keys);
          };
          connect(
              edit, &ShortcutEdit::Changed, this,
              [this, id = entry.id, defaults = binding->default_keys](const QKeySequence& keys) {
                if (keys == defaults) {
                  keybindings::ResetOverride(id);
                  SaveOverrides(this, {id.toStdString()});
                } else {
                  keybindings::SetOverride(id, keys);
                  SaveOverrides(this);
                }
              });
          edits_.push_back({entry.id, edit, binding->default_keys});
          row->AddControl(edit);
        } else {
          const QString keys =
              entry.id.isEmpty() ? entry.keys : keybindings::KeysText(entry.id, entry.keys);
          if (keys.isEmpty()) {
            delete row;
            continue;
          }
          row->AddControl(Keycaps(keys, row));
        }
        group_card->AddRow(row);
        shown.rows.push_back({row, (entry.description + ' ' + entry.keys + ' ' + group).toLower()});
      }
      headings_.push_back(shown);
    }
    if (page_choices) AddPageCard(host, page_choices());

    auto* reset = new QPushButton("Reset all", Card());
    connect(reset, &QPushButton::clicked, this, [this] {
      notify::Confirm(this, "Reset every shortcut?", "Every key goes back to Mira's own.", "Reset",
                      [this] { ResetAll(); });
    });
    ButtonRow()->insertWidget(0, reset);
  }

 private:
  struct Edit {
    QString id;
    ShortcutEdit* edit = nullptr;
    QKeySequence defaults;
  };
  struct Heading {
    QWidget* label = nullptr;                        // the group's card
    std::vector<std::pair<QWidget*, QString>> rows;  // with what a search matches
  };

  // Ctrl+1 to Ctrl+9, a dropdown each of the pages it can open; a pick applies and saves at once.
  void AddPageCard(
      QWidget* host,
      std::pair<std::vector<page_shortcuts::Target>, std::vector<std::string>> choices) {
    namespace pages = page_shortcuts;
    defaults_ = std::move(choices.second);
    auto* card = new mira_gui::Card("Jump to a page", host);
    grid_->addWidget(card);
    Heading shown{card, {}};
    for (int digit = 0; digit < pages::kCount; ++digit) {
      const QString keys = pages::Keys(digit).toString(QKeySequence::NativeText);
      auto* row = new SettingRow(keys, {});
      auto* combo = new FlatCombo(row);
      combo->setAccessibleName(keys);
      for (const pages::Target& target : choices.first)
        combo->addItem(target.label, QString::fromStdString(target.id));
      combo->addItem("Nothing", QString());
      // A pick that's gone since (a source taken out, a tag no game has) still shows what it was.
      const QString current = QString::fromStdString(pages::For(digit, defaults_));
      if (combo->findData(current) < 0) combo->addItem(current, current);
      combo->setCurrentIndex(combo->findData(current));
      connect(combo, &QComboBox::currentIndexChanged, this, [this] { SavePages(); });
      row->AddControl(combo);
      card->AddRow(row);
      shown.rows.push_back({row, (keys + " jump to a page " + combo->currentText()).toLower()});
      page_combos_.push_back(combo);
    }
    headings_.push_back(shown);
  }

  // The picks as FrontendPrefs::page_shortcuts keeps them: "" for the default, so it follows the
  // sidebar's sources as they change.
  void SavePages() {
    std::vector<std::string> picks;
    for (int digit = 0; digit < static_cast<int>(page_combos_.size()); ++digit) {
      const std::string pick = page_combos_[digit]->currentData().toString().toStdString();
      picks.push_back(pick == page_shortcuts::Default(digit, defaults_) ? std::string()
                      : pick.empty() ? std::string(page_shortcuts::kNothing)
                                     : pick);
    }
    page_shortcuts::Load(picks);
    FrontendPrefs prefs;
    prefs.page_shortcuts = std::move(picks);
    api::SaveFrontendPrefsAsync(this, prefs, [](const PatchConfigResult& result) {
      if (!result.ok)
        notify::Warn(nullptr,
                     "Could not save the shortcut: " + QString::fromStdString(result.error));
    });
  }

  void ResetAll() {
    std::vector<std::string> cleared;
    for (const Edit& edit : edits_) {
      keybindings::ResetOverride(edit.id);
      edit.edit->SetKeys(edit.defaults);
      cleared.push_back(edit.id.toStdString());
    }
    SaveOverrides(this, cleared);
    ResetPages();
  }

  void ResetPages() {
    if (page_combos_.empty()) return;
    for (int digit = 0; digit < static_cast<int>(page_combos_.size()); ++digit) {
      QComboBox* combo = page_combos_[digit];
      const QSignalBlocker quiet(combo);
      combo->setCurrentIndex(
          combo->findData(QString::fromStdString(page_shortcuts::Default(digit, defaults_))));
    }
    SavePages();
  }

  // Two actions on one key would leave both dead: refused, naming the one that has it.
  bool Free(const QString& id, const QKeySequence& keys) {
    if (keys.isEmpty()) return true;
    for (int digit = 0; digit < page_shortcuts::kCount; ++digit) {
      if (page_shortcuts::Keys(digit) != keys) continue;
      notify::Notice(this, keys.toString(QKeySequence::NativeText) + " jumps to a page.",
                     notify::Level::Warning);
      return false;
    }
    for (const keybindings::Binding& other : keybindings::All()) {
      if (other.id == id) continue;
      const QKeySequence current = keybindings::Override(other.id).value_or(other.default_keys);
      if (current == keys || other.extra_aliases.contains(keys)) {
        notify::Notice(this,
                       keys.toString(QKeySequence::NativeText) + " is already the shortcut for " +
                           other.label + ".",
                       notify::Level::Warning);
        return false;
      }
    }
    return true;
  }

  void Filter() {
    const QString query = search_->text().trimmed().toLower();
    for (const Heading& heading : headings_) {
      bool any = false;
      for (const auto& [row, text] : heading.rows) {
        const bool match = query.isEmpty() || text.contains(query);
        row->setVisible(match);
        any = any || match;
      }
      heading.label->setVisible(any);
    }
    FitHeight();
  }

  // Two columns of cards, as wide as the window allows.
  static int ColumnPx() { return std::max(380, theme::TextPx(380)); }
  void FitWidth() {
    const int want = ColumnsWidth(2, ColumnPx()) + 2 * kRowPaddingX;
    const QWidget* over = parentWidget();
    const int room = over != nullptr ? over->width() - 48 : want;
    Card()->setFixedWidth(std::max(CardWidthPx(CardWidth::Narrow), std::min(want, room)));
  }
  bool eventFilter(QObject* watched, QEvent* event) override {
    const bool done = SubWindow::eventFilter(watched, event);
    if (watched == parentWidget() && event->type() == QEvent::Resize) FitWidth();
    return done;
  }

  ColumnGrid* grid_ = nullptr;
  SearchField* search_ = nullptr;
  std::vector<Edit> edits_;
  std::vector<Heading> headings_;
  std::vector<QComboBox*> page_combos_;
  std::vector<std::string> defaults_;  // what each Ctrl+digit opens until picked
};

}  // namespace

Common Install(QMainWindow* window, const QList<Entry>& window_specific,
               PageChoicesFn page_choices) {
  Common common;

  common.quit = new QAction("&Quit", window);
  common.quit->setShortcut(keybindings::Register(common.quit, "quit", "Quit Mira", kQuit));
  common.quit->setMenuRole(QAction::QuitRole);
  // tray::RequestQuit(), not closeAllWindows() directly: with a tray icon
  // attached, a window's closeEvent hides it instead of closing it unless
  // it already knows this is a real quit. Every window still gets its
  // closeEvent either way, so LibraryWindow's saved layout isn't skipped.
  QObject::connect(common.quit, &QAction::triggered, window, [] { tray::RequestQuit(); });

  common.close_window = new QAction("&Close window", window);
  common.close_window->setShortcut(keybindings::Register(common.close_window, "close_window",
                                                         "Close this window", QKeySequence::Close));
  QObject::connect(common.close_window, &QAction::triggered, window, [window] { window->close(); });

  common.reference = new QAction("&Keyboard shortcuts", window);
  common.reference->setObjectName(kReferenceAction);
  common.reference->setShortcut(keybindings::Register(
      common.reference, "shortcuts_reference", "Show this list", QKeySequence::HelpContents));
  QObject::connect(common.reference, &QAction::triggered, window,
                   [window, window_specific, page_choices] {
                     ShowReference(window, window_specific, page_choices);
                   });

  window->addAction(common.quit);
  window->addAction(common.close_window);
  window->addAction(common.reference);
  return common;
}

void ShowReference(QWidget* parent, const QList<Entry>& window_specific,
                   const PageChoicesFn& page_choices) {
  // Its key works while it's open too: one is enough.
  for (const QWidget* open : parent->window()->findChildren<QWidget*>(kShortcutsWindow))
    if (open->isVisible()) return;
  // This window's own keys first, since that is what the reader came for.
  (new ShortcutsWindow(parent, window_specific + CommonEntries(), page_choices))->Open();
}

QString HiddenGamesHint() {
  const QString keys = keybindings::KeysText("toggle_hidden", "Ctrl+H");
  return "(" + (keys.isEmpty() ? QString("the Hidden filter") : keys) + " shows hidden games)";
}

}  // namespace mira_gui::shortcuts
