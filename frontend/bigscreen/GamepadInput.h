#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTimer>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "NavRepeater.h"

namespace mira_gui {
struct FrontendPrefs;
}

namespace mira_gui::bigscreen {

// Controller input through SDL3, loaded at runtime so builds and packages
// don't depend on it. Without libSDL3, available() is false and nothing is
// ever pressed; big screen then says so and runs on the keyboard. Every
// connected controller works; the last one used is the one shown.
// SDL_InitSubSystem and SDL_QuitSubSystem aren't thread safe, and controllers and sounds each
// start on a worker thread.
inline std::mutex sdl_init;

class GamepadInput : public QObject {
  Q_OBJECT

 public:
  struct Pad {
    QString name;
    QString kind;      // "xbox", "ps" or "nin", for button labels
    int battery = -1;  // percent, or -1 when the controller doesn't say
    bool charging = false;
    bool wireless = false;
  };
  // What the settings change.
  struct Options {
    bool swap_confirm = false;    // B selects and A goes back, Nintendo style
    int stick_threshold = 18000;  // of 32767, how far a stick moves before it counts
    int first_repeat_ms = 380;
    int repeat_ms = 90;
    bool start_as_action = false;  // Start (Menu) does what X does: a right click on the desktop
  };
  // The controller settings (Settings › Big screen › Controller) as options.
  static Options OptionsFrom(const FrontendPrefs& prefs);

  explicit GamepadInput(QObject* parent = nullptr);
  ~GamepadInput() override;
  // Opening the controllers takes SDL about 50 ms, so this does it on a worker thread, then calls
  // `ready` on `parent`'s thread with the new input (not if `parent` is gone by then).
  static void CreateInBackground(QObject* parent, std::function<void(GamepadInput*)> ready);

  bool available() const { return sdl_ != nullptr; }
  void SetOptions(const Options& options);
  // Stops reading the controllers. Buttons still held when it resumes count only once released,
  // so the press that switched windows doesn't land here too.
  void SetPaused(bool paused);

  // The controllers connected now, the last used first.
  const std::vector<Pad>& pads() const { return pads_; }
  // The last used controller's labels and name; empty with none.
  QString pad_kind() const { return pads_.empty() ? QString() : pads_.front().kind; }
  QString pad_name() const { return pads_.empty() ? QString() : pads_.front().name; }

  // Vibrates the last used controller; `low` and `high` are the two motors' strengths, 0 to 1.
  void Rumble(double low, double high, int ms);

  // Which buttons are down right now on any controller, for the button test.
  const std::array<bool, size_t(Nav::kCount)>& down() const { return down_; }

 signals:
  void Pressed(Nav nav);
  // A button let go, after the press it was down for; not sent for directions' repeats.
  void Released(Nav nav);
  void PadChanged();
  // A controller's battery dropped under 15%.
  void BatteryLow(QString name, int percent);
  // Any button or stick moved, to count as activity.
  void Activity();

 private:
  struct Sdl;
  GamepadInput(QObject* parent, std::unique_ptr<Sdl> sdl);
  void Begin(std::unique_ptr<Sdl> sdl);
  void Poll();
  void Scan();

  std::unique_ptr<Sdl> sdl_;
  QTimer timer_;
  QElapsedTimer clock_;
  NavRepeater repeater_;
  Options options_;
  std::vector<Pad> pads_;
  std::array<bool, size_t(Nav::kCount)> down_{};
  // Held when reading resumed, ignored until released.
  std::array<bool, size_t(Nav::kCount)> masked_{};
  bool mask_held_ = false;
  std::int64_t back_since_ = -1;
};

}  // namespace mira_gui::bigscreen
