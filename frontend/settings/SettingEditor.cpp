#include "SettingEditor.h"

#include <QAction>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

#include "../client/EventHub.h"
#include "../client/JsonMapping.h"
#include "../client/api/Config.h"
#include "../client/api/SaveRemote.h"
#include "../components/ChipGroup.h"
#include "../components/ElidedLineEdit.h"
#include "../components/FlatCombo.h"
#include "../components/Format.h"
#include "../components/IconButton.h"
#include "../components/Labels.h"
#include "../components/ListEdit.h"
#include "../components/Metrics.h"
#include "../components/PathField.h"
#include "../components/Segmented.h"
#include "../components/SettingRow.h"
#include "../components/Switch.h"
#include "../components/Text.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "SaveRemoteCards.h"

namespace mira_gui {
namespace {

// What a runner picker calls its empty value: the default runner, unless the schema names it.
QString EmptyRunnerLabel(const ConfigSchemaEntry& entry) {
  return entry.zero_text.empty() ? QString("Default runner")
                                 : QString::fromStdString(entry.zero_text);
}

// Names 0 when it means something ("Automatic"), and reads that name back as 0.
class NumberBox : public QDoubleSpinBox {
 public:
  NumberBox(QString zero_text, QWidget* parent)
      : QDoubleSpinBox(parent), zero_text_(std::move(zero_text)) {}

  QString textFromValue(double value) const override {
    return value == 0 && !zero_text_.isEmpty() ? zero_text_ : QDoubleSpinBox::textFromValue(value);
  }
  double valueFromText(const QString& text) const override {
    return !zero_text_.isEmpty() && text.compare(zero_text_, Qt::CaseInsensitive) == 0
               ? 0
               : QDoubleSpinBox::valueFromText(text);
  }
  QValidator::State validate(QString& text, int& pos) const override {
    if (!zero_text_.isEmpty() && zero_text_.startsWith(text, Qt::CaseInsensitive))
      return text.size() == zero_text_.size() ? QValidator::Acceptable : QValidator::Intermediate;
    return QDoubleSpinBox::validate(text, pos);
  }

 private:
  QString zero_text_;
};

void ShowSecret(QLineEdit* line, QAction* clear, bool saved) {
  line->setProperty("secret_saved", saved);
  line->setPlaceholderText(saved ? "Saved" : "Not set");
  clear->setVisible(saved);
}

// "2560x1440@165" as "2560 × 1440 · 165 Hz".
QString ModeLabel(const QString& mode) {
  static const QRegularExpression kMode(R"(^(\d+)x(\d+)@(\d+)$)");
  const QRegularExpressionMatch match = kMode.match(mode);
  return match.hasMatch() ? QString("%1 × %2 · %3 Hz")
                                .arg(match.captured(1), match.captured(2), match.captured(3))
                          : mode;
}

// The display settings ask the primary monitor what it can do: its modes, and a note on HDR.
void AskDisplay(const ConfigSchemaEntry& entry, SettingRow* row, Switch* toggle, QComboBox* combo) {
  api::GetDisplayAsync(row, [row, toggle, combo, key = entry.key](DisplayResult display) {
    QString note;
    QString why;  // the note at length, as its tooltip
    if (key == "display.hdr" && display.ok && display.supported && !display.hdr) {
      note = "No HDR monitor";
      why = QString("%1, your main monitor, can't do HDR")
                .arg(QString::fromStdString(display.output));
    }
    // Short and beside the switch, so the row stays one line.
    if (!note.isEmpty() && toggle != nullptr) {
      auto* label = new QLabel(note, row);
      SetTextStyle(label, text::kSubtle);
      label->setToolTip(why);
      row->AddControlBefore(label, toggle);
    } else if (!note.isEmpty()) {
      row->SetCaption(note);
    }
    if (toggle != nullptr && display.ok && display.supported && !display.hdr &&
        !toggle->isChecked())
      toggle->setEnabled(false);
    if (combo == nullptr) return;
    const QString current = combo->currentData().toString();
    const QSignalBlocker quiet(combo);
    combo->clear();
    combo->addItem("Unchanged", QString());
    for (const std::string& mode : display.modes) {
      const QString value = QString::fromStdString(mode);
      combo->addItem(ModeLabel(value), value);
    }
    SelectOrKeep(combo, current);
  });
}

// Says beside the saves toggle which remote it syncs with. With none, the toggle is dimmed and
// Connect… beside it opens the same sheet as Settings' Save sync card.
void NameSaveRemote(SettingRow* row, Switch* toggle) {
  // Which remote, beside the switch rather than under the label, so the row stays one line.
  auto* note = new QLabel(row);
  SetTextStyle(note, text::kSubtle);
  row->AddControlBefore(note, toggle);
  auto* connect = new QPushButton("Connect…", row);
  connect->hide();
  row->AddControlBefore(connect, toggle);
  const auto load = [row, toggle, connect, note] {
    api::GetSaveRemoteAsync(row, [toggle, connect, note](api::SaveRemoteState state) {
      if (!state.ok) return;
      const std::optional<api::SaveRemote>& remote = state.primary ? state.primary : state.mirror;
      // With none, Connect… says it already.
      note->setText(remote ? QString("Syncs with %1").arg(QString::fromStdString(remote->name))
                           : QString());
      note->setVisible(remote.has_value());
      toggle->setEnabled(remote.has_value());
      connect->setVisible(!remote);
    });
  };
  QObject::connect(connect, &QPushButton::clicked, row,
                   [row] { OpenConnectRemote(row, "primary", {}); });
  QObject::connect(EventHub::Instance(), &EventHub::Received, row,
                   [load](const std::string& type, const std::string&, bool live) {
                     if (live && type == "saves.remote_changed") load();
                   });
  load();
}

QToolButton* LinkButton(const std::string& address, QWidget* parent) {
  const QUrl url(QString::fromStdString(address));
  auto* link = new IconButton(icons::Glyph::External, QString("Open %1").arg(url.host()), parent,
                              &theme::Tokens::accent);
  link->setCursor(Qt::PointingHandCursor);
  QObject::connect(link, &QToolButton::clicked, link, [url] { QDesktopServices::openUrl(url); });
  return link;
}

}  // namespace

SettingRow* SettingEditor::Build(QWidget* parent, const QString& doc) {
  const std::string& label = entry.label.empty() ? entry.key : entry.label;
  row = new SettingRow(QString::fromStdString(label), doc.isEmpty() ? Doc() : doc, parent);

  if (entry.type == "a boolean") {
    toggle = new Switch(row);
    toggle->setAccessibleName(QString::fromStdString(label));
    row->AddControl(toggle);
    if (entry.key == "display.hdr") AskDisplay(entry, row, toggle, nullptr);
    if (entry.key == "saves.remote") NameSaveRemote(row, toggle);
  } else if (entry.key == "display.resolution") {
    combo = new FlatCombo(row);
    combo->addItem("Unchanged", QString());
    row->AddControl(combo);
    AskDisplay(entry, row, nullptr, combo);
  } else if (!entry.one_of.empty()) {
    const auto option_label = [this](size_t i) {
      return QString::fromStdString(i < entry.option_labels.size() ? entry.option_labels[i]
                                                                   : entry.one_of[i]);
    };
    if (entry.one_of.size() <= 3) {
      segments = new Segmented(row);
      segments->setAccessibleName(QString::fromStdString(label));
      for (size_t i = 0; i < entry.one_of.size(); ++i)
        segments->AddOption(QString::fromStdString(entry.one_of[i]), option_label(i));
      // Long options get the row's width under the label rather than squeezing it.
      segments->ensurePolished();
      if (segments->sizeHint().width() > kFieldColumnWidth) {
        auto* line = new QHBoxLayout();
        line->setContentsMargins(0, 0, 0, 0);
        auto* holder = new QWidget(row);
        holder->setLayout(line);
        line->addWidget(segments);
        line->addStretch(1);
        row->AddControlBelow(holder);
      } else {
        row->AddControl(segments);
      }
    } else {
      combo = new FlatCombo(row);
      for (size_t i = 0; i < entry.one_of.size(); ++i)
        combo->addItem(option_label(i), QString::fromStdString(entry.one_of[i]));
      row->AddControl(combo);
    }
    if (segments != nullptr && entry.one_of.size() == 1) segments->setEnabled(false);
    if (!entry.link.empty()) row->AddControl(LinkButton(entry.link, row));
  } else if (entry.minimum && entry.maximum &&
             (entry.type == "an integer" || entry.type == "a number")) {
    spin = new NumberBox(QString::fromStdString(entry.zero_text), row);
    spin->setDecimals(entry.type == "an integer" ? 0 : 2);
    spin->setRange(*entry.minimum, *entry.maximum);
    spin->setKeyboardTracking(false);
    // Plain digits: QString::arg(double) turns 102400 into 1.024e+05.
    const auto number = [](double value) {
      return QLocale().toString(value, 'f', QLocale::FloatingPointShortest);
    };
    spin->setToolTip(
        QString("Between %1 and %2").arg(number(*entry.minimum), number(*entry.maximum)));
    if (!entry.unit.empty()) spin->setSuffix(" " + QString::fromStdString(entry.unit));
    spin->setFixedWidth(kNumberWidth);
    row->AddControl(spin);
  } else if (entry.is_runner_ref) {
    combo = new FlatCombo(row);
    // The runners come later (FillRunnerCombo).
    if (entry.default_display == "auto")
      combo->addItem("Auto (best available)", "auto");
    else
      combo->addItem(EmptyRunnerLabel(entry), QString());
    row->AddControl(combo);
  } else if (entry.type == "an array of strings" && !entry.choices.empty()) {
    chips = new ChipGroup(row);
    std::vector<ChipGroup::Choice> choices;
    for (const ConfigSchemaEntry::Choice& choice : entry.choices) {
      choices.push_back({QString::fromStdString(choice.value), QString::fromStdString(choice.label),
                         QString::fromStdString(choice.doc), QString::fromStdString(choice.pair),
                         choice.needs_pair});
    }
    chips->SetChoices(std::move(choices));
    row->SetBelow(chips);
  } else if (entry.type == "an array of strings") {
    const bool folders = entry.path == "folder";
    list = new ListEdit(folders ? ListEdit::Kind::Folder : ListEdit::Kind::Text,
                        folders ? "Add folder…" : "Add…", row);
    row->AddControl(list->EmptyLabel());
    row->AddControl(list->AddButton());
    row->SetBelowFlush(list);
  } else {
    line = entry.is_secret ? new QLineEdit(row) : new ElidedLineEdit(row);
    // An empty path means Mira finds it (the doc says where), not "nothing"; any other empty
    // text (a script, an id) is nothing at all.
    if (entry.default_display.empty())
      line->setPlaceholderText(entry.path.empty() ? "None" : "Automatic");
    if (entry.is_secret) {
      // mirad never sends a saved key back, so there's nothing to show: typing replaces it.
      line->setEchoMode(QLineEdit::Password);
      clear_secret = line->addAction(QIcon(), QLineEdit::TrailingPosition);
      icons::Follow(clear_secret, icons::Glyph::Close, &theme::Tokens::text_muted);
      clear_secret->setToolTip("Remove the saved key");
      QObject::connect(clear_secret, &QAction::triggered, line,
                       [line = line, clear = clear_secret] {
                         line->clear();
                         ShowSecret(line, clear, false);
                       });
      ShowSecret(line, clear_secret, false);
    }
    // The field and what goes with it (Browse…, a link) take one width, so fields line up.
    std::vector<QWidget*> buttons;
    if (!entry.path.empty()) {
      const bool folder = entry.path == "folder";
      auto* browse = new QPushButton("Browse…", row);
      QObject::connect(browse, &QPushButton::clicked, line, [line = line, folder] {
        const QString start = line->text().isEmpty() ? QDir::homePath() : ExpandHome(line->text());
        const QString chosen =
            folder ? QFileDialog::getExistingDirectory(line, "Choose a folder", start)
                   : QFileDialog::getOpenFileName(line, "Choose a file", start);
        if (chosen.isEmpty()) return;
        line->setText(HomeRelative(chosen));
        ShowPathStart(line);
      });
      buttons.push_back(browse);
    }
    if (!entry.link.empty()) {
      buttons.push_back(LinkButton(entry.link, row));
    }
    if (buttons.empty()) {
      line->setFixedWidth(kFieldColumnWidth);
      row->AddControl(line);
    } else {
      row->AddControlBelow(FieldWithButtons(line, buttons));
    }
  }
  return row;
}

QString SettingEditor::Doc() const {
  QString doc = QString::fromStdString(entry.doc);
  if (entry.per_game && !doc.isEmpty()) doc += " Each game can override this in its own settings.";
  return doc;
}

QString SettingEditor::SearchText() const {
  return QString::fromStdString(entry.key + ' ' + entry.label + ' ' + entry.item_label + ' ' +
                                entry.category + ' ' + entry.group_label + ' ' + entry.doc + ' ' +
                                entry.keywords);
}

QWidget* SettingEditor::Input() const {
  if (toggle != nullptr) return toggle;
  if (combo != nullptr) return combo;
  if (segments != nullptr) return segments;
  if (spin != nullptr) return spin;
  if (list != nullptr) return list;
  if (chips != nullptr) return chips;
  return line;
}

std::string SettingEditor::Text() const {
  if (toggle) return toggle->isChecked() ? "true" : "false";
  if (spin) return spin->cleanText().toStdString();
  if (segments) return segments->Value().toStdString();
  if (combo) {
    if (entry.is_runner_ref) return RunnerRef(combo).toStdString();
    const QVariant value = combo->currentData();
    return (value.isValid() ? value.toString() : combo->currentText()).toStdString();
  }
  if (list || chips) {
    std::vector<std::string> items;
    for (const QString& item : list ? list->Items() : chips->Values())
      items.push_back(item.toStdString());
    return mapping::ListText(items);
  }
  if (clear_secret && line->text().isEmpty() && line->property("secret_saved").toBool())
    return kSecretSaved;
  return line->text().toStdString();
}

bool SettingEditor::IsDefault() const {
  // A number box shows "0.50" for a default of 0.5, so compare values.
  if (spin) {
    const double fallback = QString::fromStdString(entry.default_display).toDouble();
    return std::abs(spin->value() - fallback) < 0.5 * std::pow(10.0, -spin->decimals());
  }
  return Text() == entry.default_display;
}

void SettingEditor::SetText(const std::string& text) {
  if (toggle) {
    toggle->setChecked(text == "true");
    return;
  }
  if (list || chips) {
    QStringList items;
    for (const std::string& item : mapping::ParseListText(text))
      items << QString::fromStdString(item);
    if (list)
      list->SetItems(items);
    else
      chips->SetValues(items);
    return;
  }
  if (spin) {
    spin->setValue(QString::fromStdString(text).toDouble());
    return;
  }
  if (segments) {
    segments->SetValue(QString::fromStdString(text));
    return;
  }
  if (combo != nullptr) {
    // An empty value that isn't an option leaves the choice as it was.
    if (!text.empty() || entry.is_runner_ref || combo->findData(QString()) >= 0)
      SelectOrKeep(combo, QString::fromStdString(text));
    return;
  }
  if (clear_secret) {
    const bool saved = text == kSecretSaved;
    ShowSecret(line, clear_secret, saved);
    line->setText(saved ? QString() : QString::fromStdString(text));
    return;
  }
  line->setText(QString::fromStdString(text));
  line->setCursorPosition(0);
}

void SettingEditor::OnEdited(QObject* context, std::function<void()> edited) const {
  if (toggle) QObject::connect(toggle, &Switch::toggled, context, edited);
  if (spin) QObject::connect(spin, &QDoubleSpinBox::valueChanged, context, edited);
  if (segments) QObject::connect(segments, &Segmented::Changed, context, edited);
  if (combo) QObject::connect(combo, &QComboBox::currentIndexChanged, context, edited);
  if (line) QObject::connect(line, &QLineEdit::textChanged, context, edited);
  if (clear_secret) QObject::connect(clear_secret, &QAction::triggered, context, edited);
  if (list) QObject::connect(list, &ListEdit::Changed, context, edited);
  if (chips) QObject::connect(chips, &ChipGroup::Changed, context, edited);
}

void SettingEditor::Embed(SettingEditor& shown) {
  if (line == nullptr || shown.chips == nullptr) return;
  auto* box = new QFrame(row);
  box->setObjectName("script_box");
  auto* layout = new QVBoxLayout(box);
  layout->setContentsMargins(8, 8, 8, 4);
  layout->setSpacing(6);
  layout->addWidget(MakeLabel(box, "Add a ready-made step:", text::kDetail));
  layout->addWidget(shown.chips);
  // Out of the row's controls, into the box under the chips, as wide as the box.
  line->setMinimumWidth(0);
  line->setMaximumWidth(QWIDGETSIZE_MAX);
  line->setFrame(false);
  line->setObjectName("script_line");
  line->setPlaceholderText("Commands, or a script's path");
  layout->addWidget(line);
  row->SetBelow(box);
  shown.row->hide();
  row->Include(shown.row);
  QObject::connect(row, &SettingRow::RevertClicked, shown.row, &SettingRow::RevertClicked);
}

bool DependencyMet(const ConfigSchemaEntry& entry, const std::string& text) {
  const ConfigSchemaEntry::DependsOn& depends = entry.depends_on;
  if (depends.key.empty()) return true;
  if (depends.value) return text == *depends.value;
  if (text.empty() || text == "false" || text == "[]") return false;
  bool number = false;
  const double value = QString::fromStdString(text).toDouble(&number);
  return !number || value != 0;
}

namespace {

// What a greyed-out setting waits for: "Turn on HDR first."
QString NeedsText(const ConfigSchemaEntry::DependsOn& depends, const ConfigSchemaEntry& on) {
  const QString name = QString::fromStdString(on.label);
  if (!depends.value) {
    return on.type == "a boolean" ? QString("Turn on %1 first.").arg(name)
                                  : QString("Set %1 first.").arg(name);
  }
  QString value = QString::fromStdString(*depends.value);
  for (size_t i = 0; i < on.one_of.size() && i < on.option_labels.size(); ++i)
    if (on.one_of[i] == *depends.value) value = QString::fromStdString(on.option_labels[i]);
  return QString("Only with %1 set to %2.").arg(name, value);
}

}  // namespace

void ApplyDependencies(const std::vector<SettingEditor>& editors,
                       const std::function<void(SettingRow*, bool)>& fold) {
  for (const SettingEditor& editor : editors) {
    if (editor.row == nullptr || editor.entry.depends_on.key.empty()) continue;
    const auto on = std::ranges::find(editors, editor.entry.depends_on.key,
                                      [](const SettingEditor& e) { return e.entry.key; });
    if (on == editors.end() || on->row == nullptr) continue;
    const bool met = DependencyMet(editor.entry, on->Text());
    const QVariant before = editor.row->property("dependency_met");
    if (before.isValid() && before.toBool() == met) continue;
    editor.row->setProperty("dependency_met", met);
    if (editor.entry.depends_on.fold) {
      fold(editor.row, met);
    } else {
      editor.row->setEnabled(met);
      // Greyed out, its description first says what it waits for.
      QLabel* label = editor.row->Label();
      if (!label->property("doc_tip").isValid()) label->setProperty("doc_tip", label->toolTip());
      const QString doc = label->property("doc_tip").toString();
      const QString needs = NeedsText(editor.entry.depends_on, on->entry);
      label->setToolTip(met ? doc : doc.isEmpty() ? needs : needs + "\n\n" + doc);
    }
  }
}

void PairChoices(const SettingEditor& first, const SettingEditor& second) {
  ChipGroup* from = first.chips;
  ChipGroup* to = second.chips;
  if (from == nullptr || to == nullptr) return;
  QObject::connect(from, &ChipGroup::Clicked, to, [from, to](const QString& value, bool on) {
    const auto& choices = from->Choices();
    const auto it = std::ranges::find(choices, value, &ChipGroup::Choice::value);
    if (it != choices.end() && !it->pair.isEmpty()) to->SetOn(it->pair, on);
  });
  QObject::connect(from, &ChipGroup::Changed, to,
                   [from, to] { to->SetPairValues(from->Values()); });
  to->SetPairValues(from->Values());
}

int SaveChanged(QObject* context, std::vector<SettingEditor>& editors,
                const std::function<void(const PatchConfigResult&)>& answered) {
  // Saved as sent: an edit typed while the save runs is still unsaved after it.
  using Sent = std::pair<size_t, std::string>;
  const auto done = [&editors, answered](const std::vector<Sent>& sent) {
    return [&editors, answered, sent](const PatchConfigResult& result) {
      if (result.ok) {
        for (const auto& [i, text] : sent) editors[i].original = text;
      }
      answered(result);
    };
  };
  int requests = 0;
  std::vector<ConfigEdit> edits;
  std::vector<Sent> edited;
  for (size_t i = 0; i < editors.size(); ++i) {
    const SettingEditor& editor = editors[i];
    if (editor.row == nullptr || !editor.Changed()) continue;
    // One put back to its default is removed from settings.toml rather than written out, so it
    // follows the default if that changes later.
    if (editor.IsDefault()) {
      api::ResetConfigKeyAsync(context, editor.entry.key, done({{i, editor.Text()}}));
      ++requests;
    } else {
      edits.push_back({editor.entry.key, editor.entry.type, editor.Text()});
      edited.emplace_back(i, editor.Text());
    }
  }
  if (!edits.empty()) {
    api::PatchConfigAsync(context, edits, done(edited));
    ++requests;
  }
  return requests;
}

void SelectOrKeep(QComboBox* combo, const QString& value) {
  int index = combo->findData(value);
  if (index < 0) {
    combo->addItem(value, value);
    index = combo->count() - 1;
  }
  combo->setCurrentIndex(index);
}

QString RunnerRef(const QComboBox* combo) {
  return combo->currentData().toString();
}

void FillRunnerCombo(QComboBox* combo, const RunnersResult& runners,
                     const ConfigSchemaEntry& entry) {
  const QString current = RunnerRef(combo);
  combo->blockSignals(true);
  combo->clear();
  // A default runner setting is the default itself, so it offers Auto in its place.
  if (entry.default_display != "auto") combo->addItem(EmptyRunnerLabel(entry), QString());
  if (entry.runner_kinds.empty() || entry.default_display == "auto")
    combo->addItem("Auto (best available)", "auto");
  if (runners.ok) {
    for (const RunnerInfo& runner : runners.runners) {
      if (!entry.runner_kinds.empty() && !std::ranges::contains(entry.runner_kinds, runner.kind))
        continue;
      const QString label = QString::fromStdString(RunnerChoiceLabel(runner));
      combo->addItem(label, QString::fromStdString(runner.reference));
    }
  }
  SelectOrKeep(combo, current);
  combo->blockSignals(false);
}

}  // namespace mira_gui
