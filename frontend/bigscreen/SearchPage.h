#pragma once

#include <vector>

#include "../client/Async.h"
#include "Page.h"

class QTimer;

namespace mira_gui::bigscreen {

class VoiceInput;

// An on-screen keyboard, voice typing, store filters and the
// games that match, installed ones first.
class SearchPage : public Page {
  Q_OBJECT

 public:
  explicit SearchPage(BigScreenWindow* window);

  bool Navigate(Nav nav) override;
  QList<Hint> Hints() const override;
  void Shown() override;
  void PrefsChanged() override { Search(); }
  bool Typed(const QString& text) override;

 protected:
  // A library change while out of sight (another page, big screen hidden for a game) waits for it.
  void showEvent(QShowEvent* event) override;
  void paintEvent(QPaintEvent* event) override;
  void hideEvent(QHideEvent* event) override;

 private:
  bool library_stale_ = false;
  enum class Zone { Field, Keys, Filters, Results };
  void Search();
  // The saved searches shown while the query is empty.
  QStringList Recents() const;
  bool ShowRecents() const;
  // How many entries the results zone focuses: recent searches or results.
  int Entries() const;
  void SaveRecent();
  // Reads whether voice typing is on and can run.
  void LoadVoice();
  // X on the search box: listens, or says what voice typing needs first.
  void Speak();
  // Asks before downloading voice typing managed by Mira, then sets it up.
  void ConfirmSetUp();

  QString query_;
  QStringList filters_;  // "All", "Installed", "Not installed", then source names
  std::vector<Item> results_;
  Zone zone_ = Zone::Field;
  int key_ = 0;
  int filter_ = 0;
  int result_ = 0;
  std::string voice_mode_ = "off";
  bool voice_ready_ = false;
  bool voice_setting_up_ = false;
  VoiceInput* voice_input_ = nullptr;
  QTimer* listening_pulse_ = nullptr;
  async::Latest voice_reply_;
};

}  // namespace mira_gui::bigscreen
