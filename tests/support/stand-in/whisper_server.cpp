// Stands in for whisper.cpp's whisper-server: `-m <model> --host <socket>` serves POST /inference
// on that unix socket, "hearing" the uploaded file's bytes as its text, as the real one answers.
// Exits as the real one does when the model can't be loaded.
#include <httplib.h>
#include <sys/socket.h>

#include <cstdio>
#include <filesystem>
#include <string>

int main(int argc, char** argv) {
  std::string model, host;
  for (int i = 1; i + 1 < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "-m") model = argv[++i];
    if (arg == "--host") host = argv[++i];
  }
  if (!std::filesystem::exists(model)) {
    std::fprintf(stderr, "error: failed to load model '%s'\n", model.c_str());
    return 1;
  }
  httplib::Server server;
  server.Post("/inference", [](const httplib::Request& req, httplib::Response& res) {
    if (!req.has_file("file")) {
      res.status = 400;
      return res.set_content(R"({"error": "no file"})", "application/json");
    }
    std::string heard = req.get_file_value("file").content;
    std::string text = " ";
    for (const char c : heard) text += (c == '"' || c == '\\') ? ' ' : c;
    res.set_content("{\"text\": \"" + text + "\\n\"}", "application/json");
  });
  server.set_address_family(AF_UNIX);
  return server.listen(host, 80) ? 0 : 1;
}
