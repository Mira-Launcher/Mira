#include <doctest.h>
#include <httplib.h>

#include <filesystem>
#include <fstream>
#include <json.hpp>
#include <memory>
#include <string>

#include "core/Command.h"
#include "runner/Exec.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"
#include "support/WebServer.h"

using namespace mira;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// Speech to text servers that "hear" the uploaded file's bytes as text. One answers as a
// whisper.cpp server does, the other as OpenAI's API: a bearer key and a model required.
void AddStandIns(test::WebServer& web) {
  web.routes.Post("/inference", [](const httplib::Request& req, httplib::Response& res) {
    if (!req.has_file("file")) {
      res.status = 400;
      return res.set_content(R"({"error": "no file"})", "application/json");
    }
    const std::string heard = req.get_file_value("file").content;
    res.set_content(json{{"text", " " + heard + "\n"}}.dump(), "application/json");
  });
  web.routes.Post("/v1/audio/transcriptions", [](const httplib::Request& req,
                                                 httplib::Response& res) {
    if (req.get_header_value("Authorization") != "Bearer sk-test") {
      res.status = 401;
      return res.set_content(R"({"error": {"message": "Incorrect API key provided"}})",
                             "application/json");
    }
    if (req.get_file_value("model").content != "whisper-1") {
      res.status = 400;
      return res.set_content(R"({"error": {"message": "model is required"}})", "application/json");
    }
    res.set_content(json{{"text", req.get_file_value("file").content}}.dump(), "application/json");
  });
}

json Transcribe(httplib::Client& client, const std::string& audio, int expected_status) {
  const httplib::Result result = client.Post("/v1/voice/transcribe", audio, "audio/wav");
  REQUIRE(result);
  INFO(result->body);
  CHECK(result->status == expected_status);
  return json::parse(result->body);
}

std::string Run(const std::vector<std::string>& argv, const fs::path& cwd = {}) {
  const Result<runner::ExecResult> ran = runner::RunAndWait(Command{.argv = argv, .cwd = cwd});
  REQUIRE(ran);
  REQUIRE(ran->exit_code == 0);
  return ran->output;
}

// Whether a whisper-server mirad started from `binary` is still running.
bool ServerRunning(const fs::path& binary) {
  for (const fs::directory_entry& entry : fs::directory_iterator("/proc")) {
    std::error_code ec;
    if (fs::read_symlink(entry.path() / "exe", ec) == binary) return true;
  }
  return false;
}

}  // namespace

TEST_CASE("Voice typing sends the recording to the user's own server and returns what it heard") {
  test::LiveServer server(test::TempDir("voice-server"));
  httplib::Client client = server.Client();
  config::Config& config = server.MutableConfig();

  // Off by default.
  json off = Transcribe(client, "Celeste", 409);
  CHECK(off["error"]["code"] == "voice_off");
  CHECK(off["error"]["fix"]["target"] == "voice.mode");

  test::WebServer web;
  AddStandIns(web);
  const std::string base = web.Start();

  // A whisper.cpp server: its padding around the text is trimmed.
  REQUIRE(config.Set("voice.mode", "server").has_value());
  CHECK(Transcribe(client, "Celeste", 409)["error"]["fix"]["target"] == "voice.url");
  REQUIRE(config.Set("voice.url", base + "/inference").has_value());
  CHECK(Transcribe(client, "Hollow Knight", 200)["text"] == "Hollow Knight");
  CHECK(Transcribe(client, "", 400)["error"]["code"] == "invalid_audio");

  // OpenAI's API: without the key it fails with the server's reason and points at the key.
  REQUIRE(config.Set("voice.url", base + "/v1/audio/transcriptions").has_value());
  REQUIRE(config.Set("voice.model", "whisper-1").has_value());
  json refused = Transcribe(client, "Balatro", 502);
  CHECK(refused["error"]["code"] == "transcribe_failed");
  CHECK(refused["error"]["message"].get<std::string>().find("Incorrect API key") !=
        std::string::npos);
  CHECK(refused["error"]["fix"]["target"] == "voice.api_key");
  REQUIRE(config.Set("voice.api_key", "sk-test").has_value());
  CHECK(Transcribe(client, "Balatro", 200)["text"] == "Balatro");

  // A server that isn't running.
  REQUIRE(config.Set("voice.url", "http://127.0.0.1:1/inference").has_value());
  json down = Transcribe(client, "Satisfactory", 502);
  CHECK(down["error"]["code"] == "transcribe_failed");
  CHECK(down["error"]["fix"]["target"] == "voice.url");
}

TEST_CASE(
    "Voice typing managed by Mira downloads whisper.cpp and its model when asked, and runs it") {
  const fs::path state = test::TempDir("voice-managed");
  const test::EnvVar runtime("XDG_RUNTIME_DIR", state.c_str());  // where its socket goes
  fs::path installed;
  {
    test::LiveServer server(state);
    httplib::Client client = server.Client();
    config::Config& config = server.MutableConfig();
    const fs::path dir = config.File().parent_path();
    REQUIRE(config.Set("voice.mode", "managed").has_value());
    CHECK(Transcribe(client, "Celeste", 409)["error"]["code"] == "voice_not_set_up");

    // whisper.cpp's release, its archive holding the server in a folder of its own.
    const fs::path package = dir / "package" / "whisper-bin-ubuntu-x64";
    fs::create_directories(package);
    fs::copy_file(MIRA_TEST_WHISPER_SERVER, package / "whisper-server");
    const fs::path archive = dir / "whisper-bin-ubuntu-x64.tar.gz";
    Run({"tar", "czf", archive.string(), "whisper-bin-ubuntu-x64"}, package.parent_path());
    const std::string digest = Run({"sha256sum", archive.string()}).substr(0, 64);
    std::string model_body = "not the model";
    auto net =
        std::make_unique<test::FakeNet>([&](const std::string& url) -> std::optional<std::string> {
          if (url.starts_with("https://api.github.com/repos/ggml-org/whisper.cpp/releases"))
            return json::array(
                       {{{"tag_name", "v1.9.6"}, {"assets", json::array()}},
                        {{"tag_name", "b5907"},
                         {"assets",
                          {{{"name", "whisper-bin-ubuntu-x64.tar.gz"},
                            {"browser_download_url", "https://github.example/whisper.tar.gz"},
                            {"size", fs::file_size(archive)},
                            {"digest", "sha256:" + digest}}}}}})
                .dump();
          if (url == "https://github.example/whisper.tar.gz") {
            std::ifstream in(archive, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
          }
          if (url.ends_with("/ggml-base-q5_1.bin")) return model_body;
          return std::nullopt;
        });

    // A model that isn't the one whisper.cpp published is refused and not kept.
    const auto setup = [&] {
      return test::AwaitJob(client, client.Post("/v1/runners/tools/whisper/setup"));
    };
    CHECK(setup()["state"] == "failed");
    const fs::path models = dir / "cache" / "mira" / "whisper";
    CHECK_FALSE(fs::exists(models / "ggml-base-q5_1.bin"));
    CHECK_FALSE(test::GetJson(client, "/v1/voice")["ready"].get<bool>());

    // With the model already here (as a download of it would leave it), setup finishes, and models
    // no longer chosen go.
    std::ofstream(models / "ggml-base-q5_1.bin") << "the base model";
    std::ofstream(models / "ggml-tiny-q5_1.bin") << "an older choice";
    CHECK(setup()["state"] == "finished");
    CHECK_FALSE(fs::exists(models / "ggml-tiny-q5_1.bin"));
    CHECK(test::GetJson(client, "/v1/voice")["ready"].get<bool>());
    net.reset();  // the server is on a local socket
    CHECK(Transcribe(client, "Celeste", 200)["text"] == "Celeste");
    CHECK(Transcribe(client, "Hollow Knight", 200)["text"] == "Hollow Knight");
    CHECK(test::GetJson(client, "/v1/voice")["running"].get<bool>());
    installed = dir / "tools" / "whisper" / "whisper-bin-ubuntu-x64" / "whisper-server";
    CHECK(ServerRunning(installed));
  }
  // Stopping mirad stops it, and leaves nothing in the runtime folder.
  CHECK_FALSE(ServerRunning(installed));
  CHECK(fs::is_empty(state / "mira"));
}
