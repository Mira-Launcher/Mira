#pragma once

#include <QString>
#include <QWidget>

class QLabel;
class QTimer;

namespace mira_gui {

class ProgressRail;

// What a page or section shows in its content's place while that content loads, failed to load,
// or is empty: a muted line over a moving rail while loading (only after 150 ms, so a quick load
// shows nothing), a red line on failure, a muted line when empty. Hidden once cleared.
class StateLine : public QWidget {
  Q_OBJECT

 public:
  explicit StateLine(QWidget* parent = nullptr);

  void SetLoading(const QString& text);
  // `text` already says what failed and why ("Could not read the saves: …").
  void SetFailed(const QString& text);
  void SetEmpty(const QString& text);
  void Clear();

 private:
  void Show(const QString& text, bool error, bool busy);

  QLabel* label_ = nullptr;
  ProgressRail* rail_ = nullptr;
  QTimer* delay_ = nullptr;
};

}  // namespace mira_gui
