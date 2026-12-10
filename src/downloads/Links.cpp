#include "downloads/Links.h"

#include <cctype>
#include <format>
#include <json.hpp>
#include <optional>
#include <regex>
#include <sstream>

#include "achievements/Achievements.h"
#include "core/Strings.h"
#include "runner/Curl.h"
#include "runner/Exec.h"

namespace mira::downloads {
namespace {

const std::regex kPixeldrainFile(R"(pixeldrain\.[a-z]+/(?:u|api/file)/([A-Za-z0-9_-]+))",
                                 std::regex::icase);
const std::regex kPixeldrainList(R"(pixeldrain\.[a-z]+/l/([A-Za-z0-9_-]+))", std::regex::icase);

struct Probe {
  int status = 0;
  std::string content_type;
  std::string disposition;
  std::int64_t size = 0;
  std::string final_url;  // where the redirects led
};

constexpr const char* kProbeFormat =
    "%{http_code}\n%header{content-type}\n%header{content-disposition}\n%header{content-length}"
    "\n%header{content-range}\n%{url_effective}";

std::optional<Probe> ReadProbe(const std::string& output) {
  std::istringstream lines(output);
  Probe probe;
  std::string status;
  std::string length;
  std::string range;
  std::getline(lines, status);
  probe.status = std::atoi(status.c_str());
  if (probe.status == 0) return std::nullopt;
  std::getline(lines, probe.content_type);
  std::getline(lines, probe.disposition);
  std::getline(lines, length);
  std::getline(lines, range);
  std::getline(lines, probe.final_url);
  // "bytes 0-0/12345" from a ranged request.
  const size_t slash = range.rfind('/');
  probe.size = slash != std::string::npos ? std::strtoll(range.c_str() + slash + 1, nullptr, 10)
                                          : std::strtoll(length.c_str(), nullptr, 10);
  return probe;
}

// What the server says the address is, following redirects, without downloading it. A server that
// drops HEAD requests, or fails them with a server error, gets a one-byte GET instead.
Result<Probe> Head(const std::string& url) {
  Command head;
  head.argv = {"curl",      "-sIL", "--max-time", "20", "-o",
               "/dev/null", "-w",   kProbeFormat, "--", url};
  if (const auto result = runner::RunAndWait(head); result && result->exit_code == 0) {
    if (auto probe = ReadProbe(result->output); probe && probe->status < 500) return *probe;
  }
  Command get;
  get.argv = {"curl", "-sL", "--max-time", "20", "-r",         "0-0", "--max-filesize",
              "1",    "-o",  "/dev/null",  "-w", kProbeFormat, "--",  url};
  // A server ignoring the range answers the whole file, which --max-filesize stops after the
  // headers.
  if (const auto result = runner::RunAndWait(get)) {
    if (auto probe = ReadProbe(result->output)) return *probe;
  }
  return Err("link_unreachable", std::format("couldn't reach {}", url));
}

Result<std::string> Page(const std::string& url) {
  Command command;
  // A page is small: an address that turns out to be a big file gives up rather than fetching it.
  command.argv = {"curl", "-sL", "--max-time", "20", "--max-filesize", "10M", "--", url};
  const auto result = runner::RunAndWait(command);
  if (!result || result->exit_code != 0)
    return Err("link_unreachable", std::format("couldn't reach {}", url));
  return result->output;
}

std::string PixeldrainApi() {
  return achievements::Endpoint("PIXELDRAIN_API", "https://pixeldrain.com/api");
}

Result<std::vector<LinkFile>> Pixeldrain(const std::string& link) {
  std::smatch match;
  if (std::regex_search(link, match, kPixeldrainList)) {
    const auto list = runner::CurlJson(std::format("{}/list/{}", PixeldrainApi(), match[1].str()));
    if (!list) return std::unexpected(list.error());
    std::vector<LinkFile> files;
    if (list->is_object() && list->contains("files") && (*list)["files"].is_array()) {
      for (const auto& file : (*list)["files"]) {
        files.push_back({.url = std::format("{}/file/{}?download", PixeldrainApi(),
                                            file.value("id", std::string())),
                         .name = file.value("name", std::string()),
                         .size = file.value("size", std::int64_t{0}),
                         .source = "Pixeldrain"});
      }
    }
    if (files.empty()) return Err("link_unreadable", "that Pixeldrain list has no files");
    return files;
  }
  std::regex_search(link, match, kPixeldrainFile);
  const std::string id = match[1].str();
  const auto info = runner::CurlJson(std::format("{}/file/{}/info", PixeldrainApi(), id));
  if (!info) return std::unexpected(info.error());
  if (!info->is_object() || !info->contains("name"))
    return Err("link_unreadable", "Pixeldrain doesn't know that file");
  return std::vector<LinkFile>{{.url = std::format("{}/file/{}?download", PixeldrainApi(), id),
                                .name = info->value("name", std::string()),
                                .size = info->value("size", std::int64_t{0}),
                                .source = "Pixeldrain"}};
}

Result<std::vector<LinkFile>> MediaFire(const std::string& link) {
  // Some links answer with the file itself instead of a page.
  if (const auto probe = Head(link);
      probe && probe->status < 400 && probe->content_type.find("text/html") == std::string::npos)
    return std::vector<LinkFile>{{.url = link,
                                  .name = NameFromDisposition(probe->disposition),
                                  .size = probe->size,
                                  .source = "MediaFire"}};
  const auto page = Page(link);
  if (!page) return std::unexpected(page.error());
  const std::string address = MediaFireAddressIn(*page);
  if (address.empty())
    return Err("link_unreadable", "couldn't find the download on that MediaFire page");
  // Without its details it still downloads, named from the address.
  const auto file = Head(address);
  return std::vector<LinkFile>{{.url = address,
                                .name = file ? NameFromDisposition(file->disposition) : "",
                                .size = file ? file->size : 0,
                                .source = "MediaFire"}};
}

bool IsPixeldrain(const std::string& link) {
  return std::regex_search(link, kPixeldrainFile) || std::regex_search(link, kPixeldrainList);
}

bool IsMediaFire(const std::string& link) {
  return strings::ToLower(link).find("mediafire.com/") != std::string::npos;
}

}  // namespace

bool IsWebLink(const std::string& link) {
  const std::string lower = strings::ToLower(link);
  return lower.starts_with("http://") || lower.starts_with("https://") ||
         lower.starts_with("magnet:");
}

namespace {

// Standard or URL-safe base64, padded or not; nullopt for anything else.
std::optional<std::string> Base64Decoded(std::string_view text) {
  while (text.ends_with('=')) text.remove_suffix(1);
  std::string out;
  unsigned bits = 0;
  int count = 0;
  for (const char c : text) {
    int value;
    if (c >= 'A' && c <= 'Z')
      value = c - 'A';
    else if (c >= 'a' && c <= 'z')
      value = c - 'a' + 26;
    else if (c >= '0' && c <= '9')
      value = c - '0' + 52;
    else if (c == '+' || c == '-')
      value = 62;
    else if (c == '/' || c == '_')
      value = 63;
    else
      return std::nullopt;
    bits = (bits << 6) | static_cast<unsigned>(value);
    count += 6;
    if (count >= 8) {
      count -= 8;
      out += static_cast<char>((bits >> count) & 0xFF);
    }
  }
  return out;
}

std::string PercentDecoded(const std::string& text) {
  std::string out;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 2 < text.size() && std::isxdigit(text[i + 1]) != 0 &&
        std::isxdigit(text[i + 2]) != 0) {
      out += static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16));
      i += 2;
    } else {
      out += text[i];
    }
  }
  return out;
}

// The query's and fragment's values, as written.
std::vector<std::string> ParamValues(const std::string& link) {
  std::vector<std::string> values;
  const auto start = link.find_first_of("?#");
  if (start == std::string::npos) return values;
  std::istringstream pairs(link.substr(start + 1));
  for (std::string pair; std::getline(pairs, pair, '&');) {
    const auto equals = pair.find('=');
    if (equals != std::string::npos) values.push_back(pair.substr(equals + 1));
  }
  return values;
}

// The path's last part has a file's extension ("Celeste.zip"), so the link is the file itself.
bool NamesAFile(const std::string& link) {
  const auto scheme = link.find("://");
  std::string path = link.substr(scheme == std::string::npos ? 0 : scheme + 3);
  path = path.substr(0, path.find_first_of("?#"));
  const auto slash = path.find('/');
  if (slash == std::string::npos) return false;
  const std::string last = path.substr(path.find_last_of('/') + 1);
  const auto dot = last.rfind('.');
  return dot != std::string::npos && dot > 0 && last.size() - dot <= 6;
}

}  // namespace

std::string Unwrapped(const std::string& link) {
  std::string current = link;
  for (int depth = 0; depth < 4 && !NamesAFile(current); ++depth) {
    std::string inner;
    for (const std::string& value : ParamValues(current)) {
      const std::string decoded = PercentDecoded(value);
      for (const std::optional<std::string>& candidate :
           {std::optional<std::string>(decoded), Base64Decoded(decoded)}) {
        if (candidate && IsWebLink(*candidate) &&
            candidate->find_first_of(" \t\r\n") == std::string::npos) {
          inner = *candidate;
          break;
        }
      }
      if (!inner.empty()) break;
    }
    if (inner.empty()) break;
    current = inner;
  }
  return current;
}

std::string FinalAddress(const std::string& link) {
  const std::string unwrapped = Unwrapped(link);
  if (unwrapped.starts_with("magnet:")) return unwrapped;
  const auto probe = Head(unwrapped);
  if (!probe || probe->final_url.empty()) return unwrapped;
  return Unwrapped(probe->final_url);
}

bool IsForwardingHost(std::string_view host) {
  static constexpr std::string_view kHosts[] = {
      "bit.ly",  "bitly.com",  "tinyurl.com", "t.co",   "is.gd",   "v.gd",
      "cutt.ly", "rebrand.ly", "shorturl.at", "ow.ly",  "buff.ly", "rb.gy",
      "t.ly",    "tiny.cc",    "s.id",        "goo.gl", "lnkd.in", "namitjain.com"};
  if (host.starts_with("www.")) host.remove_prefix(4);
  return std::ranges::contains(kHosts, host);
}

std::string HostOf(const std::string& link) {
  const auto start = link.find("://");
  std::string host = strings::ToLower(link.substr(start == std::string::npos ? 0 : start + 3));
  host = host.substr(0, host.find_first_of("/?#"));
  if (host.starts_with("www.")) host.erase(0, 4);
  return host;
}

LinkKind Classify(const std::string& given) {
  const std::string link = Unwrapped(given);
  const std::string lower = strings::ToLower(link);
  if (lower.starts_with("magnet:") || lower.ends_with(".torrent")) return LinkKind::Torrent;
  if (IsPixeldrain(link) || IsMediaFire(link)) return LinkKind::Host;
  return LinkKind::Direct;
}

std::string MediaFireAddressIn(const std::string& page) {
  static const std::regex kAddress(R"(href="(https?://download[^"]*mediafire\.com/[^"]+)\")");
  std::smatch match;
  return std::regex_search(page, match, kAddress) ? match[1].str() : std::string();
}

std::string NameFromDisposition(const std::string& header) {
  static const std::regex kName(R"re(filename(\*?)=(?:UTF-8'')?"?([^";\r\n]+)"?)re",
                                std::regex::icase);
  std::smatch match;
  if (!std::regex_search(header, match, kName)) return {};
  return match[1].length() > 0 ? PercentDecoded(match[2].str()) : match[2].str();
}

std::string CleanFileName(const std::string& name, const std::string& url) {
  std::string out = name;
  if (out.empty()) {
    out = PercentDecoded(url.substr(0, url.find_first_of("?#")));
  }
  const auto slash = out.find_last_of("/\\");
  if (slash != std::string::npos) out.erase(0, slash + 1);
  std::erase(out, '\0');
  const auto first = out.find_first_not_of(". ");
  return first == std::string::npos ? std::string("download") : out.substr(first);
}

namespace {

Result<std::vector<LinkFile>> ResolveRaw(const std::string& given, int hops = 0) {
  const std::string link = Unwrapped(given);
  if (IsPixeldrain(link)) return Pixeldrain(link);
  if (IsMediaFire(link)) return MediaFire(link);
  const auto probe = Head(link);
  if (!probe) return std::unexpected(probe.error());
  // A shortener's link ends at a file host's page or another wrapper, which is read as that.
  const std::string& landed = probe->final_url;
  if (hops < 3 && !landed.empty() && landed != link &&
      (IsPixeldrain(landed) || IsMediaFire(landed) || Unwrapped(landed) != landed))
    return ResolveRaw(landed, hops + 1);
  if (probe->status == 404 || probe->status == 410)
    return Err("link_not_found", std::format("{} isn't there any more", link));
  if (probe->status >= 500)
    return Err("link_unreachable",
               std::format("{} answered with a server error ({})", link, probe->status),
               "Try again later.");
  // A server that refuses a HEAD request may still serve the file, so only a page is turned away.
  if (probe->status < 400 && probe->content_type.find("text/html") != std::string::npos)
    return Err("link_is_a_page", std::format("{} is a web page, not a file", link),
               "Use the file's own download address, or set up a download service.");
  return std::vector<LinkFile>{{.url = link,
                                .name = NameFromDisposition(probe->disposition),
                                .size = probe->size,
                                .source = "Direct"}};
}

}  // namespace

std::optional<PixeldrainAllowance> PixeldrainLimits() {
  const auto limits = runner::CurlJson(PixeldrainApi() + "/misc/rate_limits");
  if (!limits || !limits->is_object()) return std::nullopt;
  const std::int64_t limit = limits->value("transfer_limit", std::int64_t{0});
  if (limit <= 0) return std::nullopt;
  return PixeldrainAllowance{.limit = limit,
                             .used = limits->value("transfer_limit_used", std::int64_t{0})};
}

Result<std::vector<LinkFile>> Resolve(const std::string& link) {
  auto files = ResolveRaw(link);
  if (files) {
    for (LinkFile& file : *files) file.name = CleanFileName(file.name, file.url);
  }
  return files;
}

// "Some_Game.part1.rar" → "Some Game".
std::string GuessGameName(std::string file) {
  static const std::regex kVolume(R"((\.part\d+)?(\.[A-Za-z0-9]{1,5})(\.\d{3})?$)");
  return strings::CleanGameName(std::regex_replace(file, kVolume, ""));
}

}  // namespace mira::downloads
