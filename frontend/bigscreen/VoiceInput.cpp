#include "VoiceInput.h"

#include <QAudioDevice>
#include <QAudioSource>
#include <QMediaDevices>
#include <QtEndian>
#include <cmath>

#include "../client/api/Voice.h"

namespace mira_gui::bigscreen {
namespace {

constexpr int kRate = 16000;  // what whisper models take; other servers accept it too
constexpr double kSpeechLevel = 0.03, kQuietLevel = 0.015;  // RMS of samples in -1..1
constexpr qint64 kEndPauseMs = 1200, kNoSpeechMs = 7000, kLongestMs = 15000;

QByteArray Wav(const QByteArray& pcm) {
  QByteArray wav(44, '\0');
  char* h = wav.data();
  const auto put32 = [h](int at, quint32 v) { qToLittleEndian(v, h + at); };
  const auto put16 = [h](int at, quint16 v) { qToLittleEndian(v, h + at); };
  memcpy(h, "RIFF", 4);
  put32(4, quint32(36 + pcm.size()));
  memcpy(h + 8, "WAVEfmt ", 8);
  put32(16, 16);  // PCM header size
  put16(20, 1);   // PCM
  put16(22, 1);   // mono
  put32(24, kRate);
  put32(28, kRate * 2);
  put16(32, 2);
  put16(34, 16);
  memcpy(h + 36, "data", 4);
  put32(40, quint32(pcm.size()));
  return wav + pcm;
}

}  // namespace

VoiceInput::VoiceInput(QObject* parent) : QObject(parent) {}

VoiceInput::~VoiceInput() {
  if (source_ != nullptr) source_->stop();
}

bool VoiceInput::Start() {
  Cancel();
  const QAudioDevice mic = QMediaDevices::defaultAudioInput();
  if (mic.isNull()) {
    emit Failed("No microphone found");
    return false;
  }
  QAudioFormat wanted;
  wanted.setSampleRate(kRate);
  wanted.setChannelCount(1);
  wanted.setSampleFormat(QAudioFormat::Int16);
  format_ = mic.isFormatSupported(wanted) ? wanted : mic.preferredFormat();

  delete source_;
  source_ = new QAudioSource(mic, format_, this);
  pcm_.clear();
  slot_ = sum_ = 0;
  summed_ = 0;
  spoke_at_ = quiet_since_ = -1;
  device_ = source_->start();
  if (device_ == nullptr) {
    emit Failed("Could not open the microphone");
    return false;
  }
  connect(device_, &QIODevice::readyRead, this, &VoiceInput::Read);
  elapsed_.start();
  SetState(State::Listening);
  return true;
}

void VoiceInput::Read() {
  if (state_ != State::Listening || device_ == nullptr) return;
  const QByteArray bytes = device_->readAll();
  const int frame = format_.bytesPerFrame(), sample = format_.bytesPerSample();
  const int channels = format_.channelCount();
  const double step = double(kRate) / format_.sampleRate();
  double energy = 0;
  int frames = 0;
  for (qsizetype at = 0; at + frame <= bytes.size(); at += frame, ++frames) {
    double mono = 0;
    for (int c = 0; c < channels; ++c)
      mono += format_.normalizedSampleValue(bytes.constData() + at + c * sample);
    mono /= channels;
    energy += mono * mono;
    sum_ += mono;
    ++summed_;
    slot_ += step;
    if (slot_ >= 1) {
      const double value = std::clamp(sum_ / summed_, -1.0, 1.0);
      char out[2];
      qToLittleEndian(qint16(std::lround(value * 32767)), out);
      pcm_.append(out, 2);
      slot_ -= 1;
      sum_ = 0;
      summed_ = 0;
    }
  }
  if (frames == 0) return;

  // Listens until a pause after speech, or gives up when nothing is said.
  const double level = std::sqrt(energy / frames);
  const qint64 now = elapsed_.elapsed();
  if (level > kSpeechLevel) {
    spoke_at_ = now;
    quiet_since_ = -1;
  } else if (spoke_at_ >= 0 && level < kQuietLevel) {
    if (quiet_since_ < 0) quiet_since_ = now;
    if (now - quiet_since_ >= kEndPauseMs) return Finish();
  }
  if ((spoke_at_ < 0 && now >= kNoSpeechMs) || now >= kLongestMs) Finish();
}

void VoiceInput::Finish() {
  if (state_ != State::Listening) return;
  source_->stop();
  device_ = nullptr;
  if (spoke_at_ < 0) {
    SetState(State::Idle);
    emit Failed("Didn't hear anything");
    return;
  }
  SetState(State::Transcribing);
  const int request = ++request_;
  api::TranscribeAsync(this, Wav(pcm_).toStdString(),
                       [this, request](api::TranscribeResult result) {
                         if (request != request_) return;
                         SetState(State::Idle);
                         if (result.ok) return emit Heard(QString::fromStdString(result.text));
                         QString message = QString::fromStdString(result.error.message);
                         if (!result.error.hint.empty())
                           message += ". " + QString::fromStdString(result.error.hint);
                         emit Failed(message);
                       });
}

void VoiceInput::Cancel() {
  if (source_ != nullptr) source_->stop();
  device_ = nullptr;
  ++request_;
  SetState(State::Idle);
}

void VoiceInput::SetState(State state) {
  if (state_ == state) return;
  state_ = state;
  emit StateChanged();
}

}  // namespace mira_gui::bigscreen
