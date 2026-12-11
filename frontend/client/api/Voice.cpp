#include "Voice.h"

#include <chrono>
#include <json.hpp>

#include "../Async.h"
#include "../Transport.h"
#include "Request.h"

namespace mira_gui::api {

void GetVoiceAsync(QObject* context, std::function<void(VoiceStatus)> callback) {
  async::Run(
      context,
      [] {
        return ReadReply<VoiceStatus>(transport::Get("/v1/voice"), "GET /v1/voice", Shape::Object,
                                      [](VoiceStatus& status, const nlohmann::json& body) {
                                        status.mode = body.at("mode").get<std::string>();
                                        status.ready = body.at("ready").get<bool>();
                                      });
      },
      std::move(callback));
}

void TranscribeAsync(QObject* context, std::string wav,
                     std::function<void(TranscribeResult)> callback) {
  async::Run(
      context,
      [wav = std::move(wav)] {
        // mirad waits up to a minute for the server.
        const transport::Reply reply = transport::PostBody(
            "/v1/voice/transcribe", wav, "audio/wav", {.read_timeout = std::chrono::seconds(70)});
        return ReadReply<TranscribeResult>(
            reply, "POST /v1/voice/transcribe", Shape::Object,
            [](TranscribeResult& result, const nlohmann::json& body) {
              result.text = body.at("text").get<std::string>();
            });
      },
      std::move(callback));
}

}  // namespace mira_gui::api
