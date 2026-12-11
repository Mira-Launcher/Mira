#include "net/HttpCache.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <format>
#include <fstream>

#include "core/Paths.h"
#include "core/Strings.h"

namespace mira::net::cache {

namespace fs = std::filesystem;

namespace {

constexpr std::uintmax_t kMaxBody = 2 << 20;
constexpr std::uintmax_t kMaxTotal = 8 << 20;
constexpr auto kMaxAge = std::chrono::hours(24 * 30);

fs::path Dir() {
  const char* cache = std::getenv("XDG_CACHE_HOME");
  const fs::path base = (cache && *cache) ? fs::path(cache) : paths::Home() / ".cache";
  return base / "mira" / "http";
}

bool IsAuthorization(const std::string& header) {
  constexpr std::string_view kName = "authorization:";
  return header.size() >= kName.size() &&
         std::ranges::equal(std::string_view(header).substr(0, kName.size()), kName,
                            [](char a, char b) { return std::tolower(a) == b; });
}

fs::path FileFor(const Request& request) {
  std::string key = request.method + ' ' + request.url;
  for (const std::string& header : request.headers) key += '\n' + header;
  return Dir() / strings::StableHash(key);
}

// Deletes what has gone stale, then the oldest until the folder fits.
void Trim() {
  struct Item {
    fs::path path;
    fs::file_time_type time;
    std::uintmax_t size;
  };
  std::vector<Item> items;
  std::uintmax_t total = 0;
  std::error_code ec;
  const auto now = fs::file_time_type::clock::now();
  for (const auto& entry : fs::directory_iterator(Dir(), ec)) {
    const auto time = entry.last_write_time(ec);
    const auto size = entry.file_size(ec);
    if (ec) continue;
    if (now - time > kMaxAge) {
      fs::remove(entry.path(), ec);
      continue;
    }
    items.push_back({entry.path(), time, size});
    total += size;
  }
  std::ranges::sort(items, {}, &Item::time);
  for (const Item& item : items) {
    if (total <= kMaxTotal) break;
    fs::remove(item.path, ec);
    total -= item.size;
  }
}

}  // namespace

bool Eligible(const Request& request) {
  return request.cache_for.count() > 0 && request.method == "GET" && request.out.empty() &&
         request.form.empty() && request.body.empty() && !request.headers_only &&
         request.url.starts_with("http") && !std::ranges::any_of(request.headers, IsAuthorization);
}

// File: status, ETag, Last-Modified and body size on a line each, then the body.
std::optional<Stored> Lookup(const Request& request) {
  const fs::path path = FileFor(request);
  std::error_code ec;
  const auto time = fs::last_write_time(path, ec);
  if (ec) return std::nullopt;
  std::ifstream in(path, std::ios::binary);
  std::string status, etag, modified, size;
  if (!std::getline(in, status) || !std::getline(in, etag) || !std::getline(in, modified) ||
      !std::getline(in, size))
    return std::nullopt;
  const auto bytes = std::strtoull(size.c_str(), nullptr, 10);
  if (bytes > kMaxBody) return std::nullopt;
  Stored stored;
  stored.response.status = std::atol(status.c_str());
  stored.response.url = request.url;
  stored.response.body.resize(bytes);
  if (!in.read(stored.response.body.data(), static_cast<std::streamsize>(bytes)))
    return std::nullopt;
  if (!etag.empty()) stored.response.headers.emplace_back("etag", etag);
  if (!modified.empty()) stored.response.headers.emplace_back("last-modified", modified);
  stored.fresh = fs::file_time_type::clock::now() - time < request.cache_for;
  return stored;
}

void Save(const Request& request, const Response& response) {
  if (response.status != 200 || response.body.size() > kMaxBody) return;
  std::error_code ec;
  fs::create_directories(Dir(), ec);
  static std::atomic<unsigned> counter = 0;
  const fs::path path = FileFor(request);
  const fs::path temp = path.string() + std::format(".tmp{}", counter++);
  {
    std::ofstream out(temp, std::ios::binary);
    out << response.status << '\n'
        << response.Header("etag") << '\n'
        << response.Header("last-modified") << '\n'
        << response.body.size() << '\n'
        << response.body;
    if (!out) {
      out.close();
      fs::remove(temp, ec);
      return;
    }
  }
  fs::rename(temp, path, ec);
  if (ec) fs::remove(temp, ec);
  Trim();
}

void Touch(const Request& request) {
  std::error_code ec;
  fs::last_write_time(FileFor(request), fs::file_time_type::clock::now(), ec);
}

}  // namespace mira::net::cache
