#include "ItchCollectionsCard.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>

#include "../app/ErrorHelp.h"
#include "../client/api/Stores.h"
#include "../components/Format.h"
#include "../components/Metrics.h"
#include "../components/SettingRow.h"
#include "../components/Text.h"
#include "../theme/Theme.h"
#include "SourceText.h"

namespace mira_gui {

ItchCollectionsCard::ItchCollectionsCard(QWidget* parent)
    : SheetCard("itch.io collections", parent) {
  auto* intro = new QLabel(
      "Games in these collections show on the itch page. Free ones can be installed; paid ones "
      "install once you own them.",
      this);
  SetTextStyle(intro, text::kDetail);
  intro->setWordWrap(true);
  intro->setContentsMargins(kRowPaddingX, 8, kRowPaddingX, 8);
  AddRow(intro);

  status_ = new QLabel(this);
  status_->setWordWrap(true);
  status_->setContentsMargins(kRowPaddingX, 8, kRowPaddingX, 8);
  AddRow(status_);

  auto* add_row = new SettingRow("Add by link", "A collection's itch.io address", this);
  link_ = new QLineEdit(add_row);
  link_->setPlaceholderText("https://itch.io/c/123456/collection-name");
  link_->setMinimumWidth(240);
  connect(link_, &QLineEdit::returnPressed, this, &ItchCollectionsCard::Add);
  add_row->AddControl(link_, /*stretch=*/1);
  add_ = new QPushButton("Add", add_row);
  connect(add_, &QPushButton::clicked, this, &ItchCollectionsCard::Add);
  add_row->AddControl(add_);
  AddRow(add_row);
}

void ItchCollectionsCard::Refresh() {
  SetStatus("Loading…");
  const int request = ++request_;  // Add and Remove refresh too: only the newest reply counts
  api::GetItchCollectionsAsync(this, [this, request](ItchCollectionsResult result) {
    if (request == request_) ShowCollections(result);
  });
}

void ItchCollectionsCard::SetStatus(const QString& text, bool error) {
  ShowLine(status_, text, error ? text::kError : text::kDetail);
}

void ItchCollectionsCard::ShowCollections(const ItchCollectionsResult& result) {
  for (QWidget* row : collection_rows_) RemoveRow(row);
  collection_rows_.clear();
  if (!result.ok) {
    SetStatus("Could not list the collections: " + error_help::Describe(result.error), true);
    return;
  }
  SetStatus(result.collections.empty() ? "No collections yet" : QString());
  for (const ItchCollection& collection : result.collections) {
    auto* row = new SettingRow(QString::fromStdString(collection.title), QString(), this);
    auto* count = new QLabel(Counted(collection.games_count, "game"), row);
    SetTextStyle(count, text::kDetail);
    row->AddControl(count);
    if (collection.own) {
      auto* yours = new QLabel("Yours", row);
      SetTextStyle(yours, text::kDetail);
      row->AddControl(yours);
    } else {
      auto* remove = new QPushButton("Remove", row);
      const std::int64_t id = collection.id;
      connect(remove, &QPushButton::clicked, this, [this, id, remove] {
        remove->setEnabled(false);
        api::RemoveItchCollectionAsync(
            this, id, [this, button = QPointer<QPushButton>(remove)](StoreActionResult r) {
              if (!r.ok) {
                if (button) button->setEnabled(true);
                return SetStatus("Could not remove it: " + error_help::Describe(r.error), true);
              }
              emit Changed();
              Refresh();
            });
      });
      row->AddControl(remove);
    }
    AddRow(row);
    MoveRow(row, static_cast<int>(1 + collection_rows_.size()));
    collection_rows_.push_back(row);
  }
}

void ItchCollectionsCard::Add() {
  const QString link = link_->text().trimmed();
  if (link.isEmpty()) return;
  add_->setEnabled(false);
  SetStatus("Adding…");
  api::AddItchCollectionAsync(this, link.toStdString(), [this](StoreActionResult r) {
    add_->setEnabled(true);
    if (!r.ok) return SetStatus("Could not add it: " + error_help::Describe(r.error), true);
    emit Changed();
    link_->clear();
    Refresh();
  });
}

}  // namespace mira_gui
