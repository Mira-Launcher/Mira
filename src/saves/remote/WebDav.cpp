#include "saves/remote/WebDav.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <map>
#include <mutex>
#include <utility>

#include "core/Files.h"
#include "core/Strings.h"
#include "net/Http.h"

namespace mira::saves::remote {

namespace {

using Block = std::array<std::uint8_t, 16>;

std::uint8_t Doubled(std::uint8_t x) {
  return static_cast<std::uint8_t>((x << 1) ^ ((x & 0x80) != 0 ? 0x1b : 0));
}

std::array<std::uint8_t, 256> MakeSubstitutes() {
  std::array<std::uint8_t, 256> table{};
  std::uint8_t p = 1;
  std::uint8_t q = 1;  // p's inverse
  do {
    p = static_cast<std::uint8_t>(p ^ Doubled(p));
    q ^= static_cast<std::uint8_t>(q << 1);
    q ^= static_cast<std::uint8_t>(q << 2);
    q ^= static_cast<std::uint8_t>(q << 4);
    if ((q & 0x80) != 0) q ^= 0x09;
    std::uint8_t mixed = q;
    for (int turn = 1; turn <= 4; ++turn)
      mixed ^= static_cast<std::uint8_t>((q << turn) | (q >> (8 - turn)));
    table[p] = mixed ^ 0x63;
  } while (p != 1);
  table[0] = 0x63;
  return table;
}

// AES-256 of one block. Only for Reveal: rclone's key is public, so nothing here keeps a secret.
class Aes256 {
 public:
  explicit Aes256(const std::array<std::uint8_t, 32>& key) {
    std::ranges::copy(key, words_.begin());
    std::uint8_t round = 1;
    for (std::size_t at = key.size(); at < words_.size(); at += 4) {
      std::array<std::uint8_t, 4> word{};
      std::copy_n(words_.begin() + static_cast<std::ptrdiff_t>(at) - 4, 4, word.begin());
      if (at % 32 == 0) {
        std::ranges::rotate(word, word.begin() + 1);
        for (std::uint8_t& byte : word) byte = substitutes_[byte];
        word[0] ^= round;
        round = Doubled(round);
      } else if (at % 32 == 16) {
        for (std::uint8_t& byte : word) byte = substitutes_[byte];
      }
      for (std::size_t i = 0; i < 4; ++i) words_[at + i] = words_[at + i - 32] ^ word[i];
    }
  }

  Block Encrypt(Block block) const {
    AddKey(block, 0);
    for (std::size_t round = 1; round <= 14; ++round) {
      Block moved{};
      for (std::size_t i = 0; i < 16; ++i) moved[i] = substitutes_[block[(i * 5) % 16]];
      if (round < 14) {
        for (std::size_t column = 0; column < 16; column += 4) {
          const std::array<std::uint8_t, 4> old = {moved[column], moved[column + 1],
                                                   moved[column + 2], moved[column + 3]};
          const std::uint8_t all = old[0] ^ old[1] ^ old[2] ^ old[3];
          for (std::size_t i = 0; i < 4; ++i)
            moved[column + i] =
                old[i] ^ all ^ Doubled(static_cast<std::uint8_t>(old[i] ^ old[(i + 1) % 4]));
        }
      }
      block = moved;
      AddKey(block, round);
    }
    return block;
  }

 private:
  void AddKey(Block& block, std::size_t round) const {
    for (std::size_t i = 0; i < 16; ++i) block[i] ^= words_[round * 16 + i];
  }

  std::array<std::uint8_t, 256> substitutes_ = MakeSubstitutes();
  std::array<std::uint8_t, 240> words_{};
};

// Unpadded base64 as URLs have it.
std::optional<std::string> FromBase64Url(std::string_view text) {
  constexpr std::string_view kDigits =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string bytes;
  std::uint32_t held = 0;
  int bits = 0;
  for (const char c : text) {
    const std::size_t digit = kDigits.find(c);
    if (digit == std::string_view::npos) return std::nullopt;
    held = (held << 6) | static_cast<std::uint32_t>(digit);
    bits += 6;
    if (bits < 8) continue;
    bits -= 8;
    bytes.push_back(static_cast<char>((held >> bits) & 0xff));
  }
  return bytes;
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string Unescaped(std::string_view path) {
  std::string plain;
  for (std::size_t i = 0; i < path.size(); ++i) {
    const int high = path[i] == '%' && i + 2 < path.size() ? HexDigit(path[i + 1]) : -1;
    const int low = high >= 0 ? HexDigit(path[i + 2]) : -1;
    if (low < 0) {
      plain.push_back(path[i]);
      continue;
    }
    plain.push_back(static_cast<char>(high * 16 + low));
    i += 2;
  }
  return plain;
}

// Each segment of `path` escaped whole, so a "?", "#" or "%" in a name stays part of it.
std::string Escaped(std::string_view path) {
  std::string escaped;
  for (const char c : path) {
    const auto byte = static_cast<unsigned char>(c);
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                       std::string_view("-._~/").contains(c);
    if (plain) {
      escaped.push_back(c);
    } else {
      escaped += std::format("%{:02X}", byte);
    }
  }
  return escaped;
}

// An address or path as "/a/b": without its host, escapes or the slashes around it.
std::string PlainPath(std::string_view address) {
  if (const std::size_t scheme = address.find("://"); scheme != std::string_view::npos) {
    const std::size_t path = address.find('/', scheme + 3);
    address = path == std::string_view::npos ? std::string_view() : address.substr(path);
  }
  while (address.ends_with('/')) address.remove_suffix(1);
  while (address.starts_with('/')) address.remove_prefix(1);
  return "/" + Unescaped(address);
}

// The settings of `[section]` in rclone's config file.
std::map<std::string, std::string> Section(const std::string& text, std::string_view section) {
  std::map<std::string, std::string> settings;
  bool inside = false;
  for (const std::string_view line : strings::Split(text, '\n')) {
    if (line.starts_with('[')) {
      inside = line == std::format("[{}]", section);
      continue;
    }
    const std::size_t equals = line.find('=');
    if (!inside || equals == std::string_view::npos) continue;
    settings[strings::Trim(std::string(line.substr(0, equals)))] =
        strings::Trim(std::string(line.substr(equals + 1)));
  }
  return settings;
}

// Fetches with a connection small enough to keep for the next check: see net::Request::trust. What
// to trust is learned from a connection checked against the system's certificates, and again after
// a day or once the server has changed it.
Result<net::Response> FetchLight(net::Request request) {
  struct Signer {
    std::string pem;
    std::chrono::steady_clock::time_point learned;
  };
  static std::mutex mutex;
  static std::map<std::string, Signer> signers;  // by address
  if (!request.url.starts_with("https://") || !request.ca_file.empty()) return net::Fetch(request);
  const std::string host = request.url.substr(0, request.url.find('/', 8));
  const auto now = std::chrono::steady_clock::now();
  std::string refused;
  {
    const std::lock_guard lock(mutex);
    if (const auto found = signers.find(host);
        found != signers.end() && now - found->second.learned < std::chrono::hours(24))
      request.trust = found->second.pem;
  }
  if (!request.trust.empty()) {
    auto answer = net::Fetch(request);
    if (answer || answer.error().code != "certificate_untrusted") return answer;
    refused = std::exchange(request.trust, {});
  }
  request.want_signer = true;
  auto answer = net::Fetch(request);
  if (answer) {
    const std::lock_guard lock(mutex);
    // The one just refused can't be used alone here: the system's are, until tomorrow.
    signers[host] = {answer->signer == refused ? std::string() : answer->signer, now};
  }
  return answer;
}

}  // namespace

std::optional<std::string> Reveal(std::string_view obscured) {
  // From rclone's fs/config/obscure: AES-256 in counter mode, the first block being its start.
  static const Aes256 cipher({0x9c, 0x93, 0x5b, 0x48, 0x73, 0x0a, 0x55, 0x4d, 0x6b, 0xfd, 0x7c,
                              0x63, 0xc8, 0x86, 0xa9, 0x2b, 0xd3, 0x90, 0x19, 0x8e, 0xb8, 0x12,
                              0x8a, 0xfb, 0xf4, 0xde, 0x16, 0x2b, 0x8b, 0x95, 0xf6, 0x38});
  const auto bytes = FromBase64Url(obscured);
  Block counter{};
  if (!bytes || bytes->size() < counter.size()) return std::nullopt;
  std::copy_n(bytes->begin(), counter.size(), counter.begin());
  std::string plain;
  for (std::size_t at = counter.size(); at < bytes->size(); at += counter.size()) {
    const Block pad = cipher.Encrypt(counter);
    for (std::size_t i = 0; i < pad.size() && at + i < bytes->size(); ++i)
      plain.push_back(static_cast<char>(static_cast<std::uint8_t>((*bytes)[at + i]) ^ pad[i]));
    for (std::size_t i = counter.size(); i-- > 0;)
      if (++counter[i] != 0) break;
  }
  return plain;
}

std::optional<std::vector<std::string>> FoldersIn(std::string_view answer,
                                                  std::string_view folder) {
  const std::string own = PlainPath(folder);
  std::vector<std::string> names;
  bool complete = false;
  bool saw_own = false;
  std::string address;
  bool is_folder = false;
  for (std::size_t at = answer.find('<'); at != std::string_view::npos;
       at = answer.find('<', at + 1)) {
    const std::size_t end = answer.find('>', at);
    if (end == std::string_view::npos) return std::nullopt;
    // Without its attributes, "/" and namespace prefix, which every server picks for itself.
    std::string_view tag = answer.substr(at + 1, end - at - 1);
    const bool closes = tag.starts_with('/');
    if (closes) tag.remove_prefix(1);
    tag = tag.substr(0, tag.find_first_of(" \t\r\n/"));
    if (const std::size_t colon = tag.find(':'); colon != std::string_view::npos)
      tag.remove_prefix(colon + 1);
    if (tag == "multistatus" && closes) complete = true;
    if (tag == "href" && !closes && address.empty())
      address = strings::Trim(std::string(answer.substr(end + 1, answer.find('<', end) - end - 1)));
    if (tag == "collection" && !closes) is_folder = true;
    if (tag != "response" || !closes) continue;
    const std::string path = PlainPath(address);
    if (path == own) {
      saw_own = true;
    } else if (is_folder) {
      const std::size_t slash = path.rfind('/');
      if (path.substr(0, slash) != (own == "/" ? "" : own)) return std::nullopt;
      names.push_back(path.substr(slash + 1));
    }
    address.clear();
    is_folder = false;
  }
  if (!complete || !saw_own) return std::nullopt;
  return names;
}

Result<std::vector<std::string>> ListWebDav(const Remote& remote, std::string_view path) {
  const auto unsure = [] { return Err("remote_failed", "the remote gave no listing"); };
  const std::size_t colon = path.find(':');
  if (colon == std::string_view::npos) return unsure();
  const auto settings =
      Section(files::ReadFile(remote.config_file).value_or(""), path.substr(0, colon));
  const auto get = [&](const char* key) {
    const auto found = settings.find(key);
    return found == settings.end() ? std::string() : found->second;
  };
  if (get("type") != "webdav" || get("url").empty()) return unsure();
  std::string password;
  if (const std::string obscured = get("pass"); !obscured.empty()) {
    const auto revealed = Reveal(obscured);
    if (!revealed) return unsure();
    password = *revealed;
  }
  std::string_view inside = path.substr(colon + 1);
  while (inside.starts_with('/')) inside.remove_prefix(1);
  std::string url = get("url");
  while (url.ends_with('/')) url.pop_back();
  url += "/" + Escaped(inside) + "/";

  net::Request request{
      .url = url,
      .method = "PROPFIND",
      .headers = {"Depth: 1", "Content-Type: application/xml"},
      .body =
          R"(<?xml version="1.0"?><propfind xmlns="DAV:"><prop><resourcetype/></prop></propfind>)",
  };
  request.timeout = std::chrono::seconds(10);
  request.connect_timeout = std::chrono::seconds(3);
  request.max_bytes = 4U << 20;
  request.follow = false;
  request.allow_file = false;
  request.user = get("user");
  request.password = password;
  request.ca_file = remote.ca_file;
  const auto answer = FetchLight(std::move(request));
  if (answer && answer->status == 404)
    return Err("remote_not_found", "The remote doesn't have that.");
  if (!answer || answer->status != 207) return unsure();
  auto names = FoldersIn(answer->body, url);
  if (!names) return unsure();
  return std::move(*names);
}

}  // namespace mira::saves::remote
