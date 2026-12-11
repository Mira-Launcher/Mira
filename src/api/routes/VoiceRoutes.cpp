#include <httplib.h>

#include <json.hpp>

#include "api/Http.h"
#include "api/Routes.h"
#include "api/Services.h"
#include "voice/Voice.h"

namespace mira::api {

using nlohmann::json;

namespace {

constexpr size_t kMaxAudioBytes = 10 * 1024 * 1024;  // about five minutes of 16 kHz mono WAV

}  // namespace

void RegisterVoiceRoutes(Router& http, Services& s) {
  http.Get("/v1/voice", [&s](const httplib::Request&, httplib::Response& res) {
    const Result<void> ready = voice::CheckReady(s.config);
    json body = {{"mode", s.config.GetString("voice.mode")},
                 {"ready", ready.has_value()},
                 {"running", s.voice.Running()}};
    if (!ready) body["error"] = ErrorBody(ready.error())["error"];
    SendJson(res, body);
  });

  // The body is the recording as a WAV file. A server's key stays here, never sent to a client.
  http.Post("/v1/voice/transcribe", [&s](const httplib::Request& req, httplib::Response& res) {
    if (req.body.empty() || req.body.size() > kMaxAudioBytes) {
      SendError(res, 400, "invalid_audio", "The recording is empty or longer than five minutes");
      return;
    }
    Result<std::string> text = voice::Transcribe(s.config, s.voice, req.body);
    if (!text) {
      const std::string& code = text.error().code;
      return SendError(res, code == "voice_off" || code == "voice_not_set_up" ? 409 : 502,
                       text.error());
    }
    SendJson(res, {{"text", *text}});
  });
}

}  // namespace mira::api
