#include "itch/ItchKeyless.h"

#include <unistd.h>

#include <filesystem>
#include <format>
#include <json.hpp>

#include "core/Strings.h"
#include "runner/Exec.h"

namespace mira::itch {
namespace {

namespace fs = std::filesystem;

constexpr const char* kHint = "Check the connection, then try again.";

// A cookie jar for one page visit: itch's csrf token belongs to its session cookie.
class CookieJar {
 public:
  CookieJar() {
    std::string name = (fs::temp_directory_path() / "mira-itch-XXXXXX").string();
    const int fd = ::mkstemp(name.data());
    if (fd >= 0) {
      ::close(fd);
      path_ = name;
    }
  }
  ~CookieJar() {
    std::error_code ec;
    if (!path_.empty()) fs::remove(path_, ec);
  }
  CookieJar(const CookieJar&) = delete;
  CookieJar& operator=(const CookieJar&) = delete;
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

Result<std::string> Curl(const CookieJar& jar, const std::string& url,
                         const std::string& csrf = {}) {
  Command command;
  command.argv = {"curl", "-sSL", "--connect-timeout", "10", "--max-time", "30"};
  if (!jar.path().empty())
    command.argv.insert(command.argv.end(), {"-b", jar.path(), "-c", jar.path()});
  if (!csrf.empty())
    command.argv.insert(command.argv.end(), {"--form-string", "csrf_token=" + csrf});
  command.argv.insert(command.argv.end(), {"--url", url});
  const auto ran = runner::RunAndWait(command);
  if (!ran) return std::unexpected(ran.error());
  if (ran->exit_code != 0)
    return Err("fetch_failed", std::format("couldn't reach {}: {}", url, ran->output), kHint);
  return ran->output;
}

std::string Between(std::string_view text, std::string_view before, std::string_view after,
                    std::size_t from = 0) {
  const std::size_t start = text.find(before, from);
  if (start == std::string_view::npos) return {};
  const std::size_t begin = start + before.size();
  const std::size_t end = text.find(after, begin);
  return end == std::string_view::npos ? std::string()
                                       : std::string(text.substr(begin, end - begin));
}

std::string Unescape(std::string text) {
  for (const auto& [from, to] : {std::pair<std::string_view, std::string_view>{"&quot;", "\""},
                                 {"&#039;", "'"},
                                 {"&lt;", "<"},
                                 {"&gt;", ">"},
                                 {"&amp;", "&"}}) {
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at)) {
      text.replace(at, from.size(), to);
      at += to.size();
    }
  }
  return text;
}

// Each upload_id="N" (or data-upload_id) and what follows it up to the next.
std::vector<KeylessUpload> Uploads(std::string_view html) {
  std::vector<KeylessUpload> uploads;
  constexpr std::string_view kKey = "upload_id=\"";
  std::vector<std::size_t> starts;
  for (std::size_t at = html.find(kKey); at != std::string_view::npos;
       at = html.find(kKey, at + kKey.size()))
    starts.push_back(at);
  for (std::size_t i = 0; i < starts.size(); ++i) {
    const std::size_t end = i + 1 < starts.size() ? starts[i + 1] : html.size();
    const std::string_view block = html.substr(starts[i], end - starts[i]);
    KeylessUpload upload;
    try {
      upload.id = std::stoll(Between(block, kKey, "\""));
    } catch (...) {
      continue;
    }
    upload.name = Unescape(Between(block, "class=\"name\" title=\"", "\""));
    upload.on_windows = block.contains("icon-windows8");
    upload.on_linux = block.contains("icon-tux");
    upload.on_mac = block.contains("icon-apple");
    if (std::ranges::find(uploads, upload.id, &KeylessUpload::id) == uploads.end())
      uploads.push_back(std::move(upload));
  }
  return uploads;
}

std::string Csrf(std::string_view html) {
  return Between(html, "<meta name=\"csrf_token\" value=\"", "\"");
}

}  // namespace

std::optional<PageRef> ParsePageRef(std::string_view input) {
  const std::string trimmed = strings::Trim(input);
  std::string_view text = trimmed;
  for (std::string_view scheme : {"https://", "http://"})
    if (text.starts_with(scheme)) text.remove_prefix(scheme.size());
  PageRef ref;
  if (const std::size_t host_end = text.find(".itch.io/"); host_end != std::string_view::npos) {
    ref.author = std::string(text.substr(0, host_end));
    text.remove_prefix(host_end + std::string_view(".itch.io/").size());
  } else if (const std::size_t slash = text.find('/'); slash != std::string_view::npos) {
    ref.author = std::string(text.substr(0, slash));
    text.remove_prefix(slash + 1);
  } else {
    return std::nullopt;
  }
  ref.game = std::string(text.substr(0, text.find_first_of("/?#")));
  const auto valid = [](const std::string& part) {
    return !part.empty() && std::ranges::all_of(part, [](char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
             c == '-' || c == '_';
    });
  };
  if (!valid(ref.author) || !valid(ref.game)) return std::nullopt;
  ref.author = strings::ToLower(ref.author);
  return ref;
}

// `key`'s value, or `fallback` when it's missing or another type.
template <class T>
T Field(const nlohmann::json& object, const char* key, T fallback) {
  if (!object.is_object()) return fallback;
  const auto it = object.find(key);
  if (it == object.end()) return fallback;
  try {
    return it->get<T>();
  } catch (const nlohmann::json::exception&) {
    return fallback;
  }
}

Result<FreePage> ReadFreePage(const PageRef& page) {
  CookieJar jar;
  const auto data = Curl(jar, page.Url() + "/data.json");
  if (!data) return std::unexpected(data.error());
  const nlohmann::json info = nlohmann::json::parse(*data, nullptr, false);
  if (!info.is_object() || !info.contains("id"))
    return Err("itch_not_found", std::format("{} isn't an itch.io game page", page.Url()));
  FreePage result;
  result.game_id = Field(info, "id", std::int64_t{0});
  result.title = Field(info, "title", std::string());
  const std::string price = Field(info, "price", std::string());
  std::string digits;
  for (char c : price)
    if (c >= '1' && c <= '9') digits += c;
  if (!price.empty() && !digits.empty())
    return Err("not_free", std::format("{} isn't free ({})", result.title, price));
  const auto html = Curl(jar, page.Url());
  if (!html) return std::unexpected(html.error());
  // A paid game at 100% off is free only until the sale ends.
  const std::string_view buy = [&] {
    const size_t at = html->find("class=\"buy_row");
    return at == std::string::npos ? std::string_view(*html)
                                   : std::string_view(*html).substr(at, 2000);
  }();
  if (buy.contains("original_price") || buy.contains("sale_rate"))
    return Err("on_sale", std::format("{} is only free during a sale", result.title));
  if (const std::string frame = Between(*html, "data-iframe=\"", "\""); !frame.empty())
    result.web_player = Between(Unescape(frame), "src=\"", "\"");
  // A player that loads with the page is a plain iframe.
  constexpr std::string_view kPlayer = "https://html-classic.itch.zone/";
  if (const std::string rest = Between(*html, "src=\"" + std::string(kPlayer), "\"");
      result.web_player.empty() && !rest.empty())
    result.web_player = std::string(kPlayer) + Unescape(rest);
  result.uploads = Uploads(*html);
  if (!result.web_player.starts_with("https://")) result.web_player.clear();
  // Name your own price: the uploads are on the page its Download button opens. A game played
  // on the page may have none.
  if (result.uploads.empty()) {
    const auto answer = Curl(jar, page.Url() + "/download_url", Csrf(*html));
    const std::string url =
        answer ? Field(nlohmann::json::parse(*answer, nullptr, false), "url", std::string()) : "";
    if (url.starts_with("https://")) {
      if (const auto downloads = Curl(jar, url)) result.uploads = Uploads(*downloads);
    }
  }
  if (result.uploads.empty() && result.web_player.empty())
    return Err("itch_no_downloads", std::format("{} has no downloads", result.title));
  return result;
}

Result<std::string> KeylessDownloadUrl(const PageRef& page, std::int64_t upload) {
  CookieJar jar;
  const auto html = Curl(jar, page.Url());
  if (!html) return std::unexpected(html.error());
  const std::string csrf = Csrf(*html);
  if (csrf.empty()) return Err("itch_blocked", "itch.io didn't show its download page", kHint);
  const auto answer =
      Curl(jar,
           std::format("{}/file/{}?source=view_game&as_props=1&after_download_lightbox=true",
                       page.Url(), upload),
           csrf);
  if (!answer) return std::unexpected(answer.error());
  const nlohmann::json parsed = nlohmann::json::parse(*answer, nullptr, false);
  const std::string url = Field(parsed, "url", std::string());
  if (!url.starts_with("https://"))
    return Err("itch_download_failed",
               std::format("itch.io wouldn't give a download for {}", page.Url()), kHint);
  return url;
}

}  // namespace mira::itch
