#pragma once

#include <QAudioFormat>
#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QString>

class QAudioSource;
class QIODevice;

namespace mira_gui::bigscreen {

// Records from the default microphone until the speaker stops talking, then has mirad send it to
// the user's speech to text server (POST /v1/voice/transcribe).
class VoiceInput : public QObject {
  Q_OBJECT

 public:
  enum class State { Idle, Listening, Transcribing };

  explicit VoiceInput(QObject* parent);
  ~VoiceInput() override;

  State state() const { return state_; }
  // Starts listening; false, with Failed, when there's no microphone.
  bool Start();
  // Stops listening early and sends what was heard so far.
  void Finish();
  // Stops without sending, and drops a reply still to come.
  void Cancel();

 signals:
  void Heard(const QString& text);
  void Failed(const QString& message);
  void StateChanged();

 private:
  void Read();
  void SetState(State state);

  QAudioSource* source_ = nullptr;
  QIODevice* device_ = nullptr;
  QAudioFormat format_;
  QByteArray pcm_;  // 16 kHz mono 16-bit, what gets sent
  // Each output sample averages the input frames that fall in its slot.
  double slot_ = 0;
  double sum_ = 0;
  int summed_ = 0;
  QElapsedTimer elapsed_;
  qint64 spoke_at_ = -1;  // ms; -1 before any speech
  qint64 quiet_since_ = -1;
  int request_ = 0;  // a reply for an older request is dropped
  State state_ = State::Idle;
};

}  // namespace mira_gui::bigscreen
