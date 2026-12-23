#include "saves/remote/WebDav.h"

#include <arpa/inet.h>
#include <doctest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "saves/remote/Revisions.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;
using Names = std::vector<std::string>;

namespace {

// Answers each request with what `answer` makes of it; httplib's server refuses PROPFIND.
class DavServer {
 public:
  explicit DavServer(std::function<std::string(const std::string& request)> answer)
      : socket_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    REQUIRE(::bind(socket_, reinterpret_cast<const sockaddr*>(&address), size) == 0);
    REQUIRE(::listen(socket_, 8) == 0);
    REQUIRE(::getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    port_ = ntohs(address.sin_port);
    serving_ = std::jthread([this, answer = std::move(answer)] {
      for (int peer = 0; (peer = ::accept(socket_, nullptr, nullptr)) >= 0; ::close(peer)) {
        std::string request;
        char buffer[4096];
        while (!request.contains("</propfind>")) {
          const ssize_t got = ::recv(peer, buffer, sizeof(buffer), 0);
          if (got <= 0) break;
          request.append(buffer, static_cast<std::size_t>(got));
        }
        const std::string reply = answer(request);
        ::send(peer, reply.data(), reply.size(), MSG_NOSIGNAL);
      }
    });
  }
  ~DavServer() {
    ::shutdown(socket_, SHUT_RDWR);  // ends accept
    serving_.join();
    ::close(socket_);
  }
  DavServer(const DavServer&) = delete;
  DavServer& operator=(const DavServer&) = delete;

  std::string Address() const { return std::format("http://127.0.0.1:{}", port_); }

 private:
  int socket_;
  int port_ = 0;
  std::jthread serving_;
};

}  // namespace

TEST_CASE("a WebDAV remote is asked for a game's revisions without rclone") {
  // As rclone obscure wrote them.
  CHECK(saves::remote::Reveal("RV_UbQupc03oTgOiDpjiUnHNM2yyIHWu") == "hunter22");
  CHECK(saves::remote::Reveal(
            "ifZPyUYGQITTKSEPlcDTDt2sNMKXBMWHKTmn1s7YPvXgcbcynwTA_GUTiHiPaPNmz68") ==
        "a longer pässword, over 16 bytes!");
  CHECK_FALSE(saves::remote::Reveal("tooshort"));
  CHECK_FALSE(saves::remote::Reveal("not base64 at all, whatever it is"));

  const auto entry = [](const std::string& href, bool folder) {
    return "<D:response><D:href>" + href + "</D:href><D:propstat><D:prop><D:resourcetype>" +
           (folder ? "<D:collection xmlns:D=\"DAV:\"/>" : "") +
           "</D:resourcetype></D:prop></D:propstat></D:response>";
  };
  const auto list = [](const std::string& entries) {
    return "<?xml version=\"1.0\"?><D:multistatus xmlns:D=\"DAV:\">" + entries + "</D:multistatus>";
  };
  const std::string own = entry("/dav/My%20saves/k/", true);
  const std::string url = "https://nas.example/dav/My%20saves/k/";
  CHECK(saves::remote::FoldersIn(list(own), url) == Names{});
  CHECK(saves::remote::FoldersIn(
            list(own + entry("/dav/My%20saves/k/r1/", true) + entry("/dav/My%20saves/k/x", false) +
                 entry("https://nas.example/dav/My%20saves/k/r2", true)),
            url) == Names{"r1", "r2"});
  // Anything that isn't surely the whole listing of that folder.
  CHECK_FALSE(saves::remote::FoldersIn("<html><body>Sign in</body></html>", url));
  CHECK_FALSE(saves::remote::FoldersIn(list(""), url));
  CHECK_FALSE(saves::remote::FoldersIn(list(own + entry("/dav/other/r1/", true)), url));
  CHECK_FALSE(saves::remote::FoldersIn(list(own).substr(0, 150), url));

  test::TestEnv env("webdav");
  std::string answer;
  std::string asked;
  int status = 207;
  const DavServer web([&](const std::string& request) {
    asked = request;
    return std::format("HTTP/1.1 {} Any\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                       status, answer.size(), answer);
  });
  const std::string address = web.Address();
  // rclone, asked when the answer is no use, says what it's asked.
  test::Touch(env.dir / "rclone",
              "#!/bin/sh\n[ \"$1\" = --version ] && echo 'rclone v1.76.0' || echo from-rclone/\n",
              /*executable=*/true);
  REQUIRE(env.config.Set("saves.rclone_bin", (env.dir / "rclone").string()));
  test::Touch(env.dir / "rclone.conf", "[primary]\ntype = webdav\nurl = " + address +
                                           "/dav\nvendor = other\nuser = me\n"
                                           "pass = RV_UbQupc03oTgOiDpjiUnHNM2yyIHWu\n\n"
                                           "[mirror]\ntype = sftp\nhost = nas\n");
  const auto ids = [&](const std::string& root) {
    const auto listed = saves::remote::ListRevisionIds(
        env.config, {.config_file = env.dir / "rclone.conf", .root = root, .ca_file = {}}, "gog-1");
    return listed ? *listed : Names{listed.error().code};
  };
  answer = list(entry("/dav/My%20saves/mira-saves/v1/gog-1/", true) +
                entry("/dav/My%20saves/mira-saves/v1/gog-1/r1/", true));
  CHECK(ids("primary:My saves") == Names{"r1"});
  CHECK(asked.starts_with("PROPFIND /dav/My%20saves/mira-saves/v1/gog-1/ "));
  CHECK(asked.contains("Depth: 1\r\n"));
  CHECK(asked.contains("Authorization: Basic bWU6aHVudGVyMjI=\r\n"));
  status = 404;
  CHECK(ids("primary:My saves") == Names{"remote_not_found"});
  status = 401;
  CHECK(ids("primary:My saves") == Names{"from-rclone"});
  CHECK(ids("mirror:My saves") == Names{"from-rclone"});
}
