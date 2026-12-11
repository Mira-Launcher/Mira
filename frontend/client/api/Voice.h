#pragma once

#include <QObject>
#include <functional>
#include <string>

#include "../ApiError.h"

namespace mira_gui::api {

struct TranscribeResult {
  bool ok = false;
  ApiError error;
  std::string text;
};

struct VoiceStatus {
  bool ok = false;
  ApiError error;    // the request's own
  std::string mode;  // voice.mode: "off", "managed" or "server"
  bool ready = false;
};

// GET /v1/voice.
void GetVoiceAsync(QObject* context, std::function<void(VoiceStatus)> callback);

// POST /v1/voice/transcribe: what the user's speech to text server heard in `wav`.
void TranscribeAsync(QObject* context, std::string wav,
                     std::function<void(TranscribeResult)> callback);

}  // namespace mira_gui::api
