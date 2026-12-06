#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/Result.h"

namespace mira::downloads {

enum class LinkKind { Direct, Host, Torrent };

LinkKind Classify(const std::string& link);

// http, https or magnet: the only links Mira hands to a downloader.
bool IsWebLink(const std::string& link);

// A file a link stands for.
struct LinkFile {
  std::string url;
  std::string name;  // empty when the server decides it
  std::int64_t size = 0;
  std::string source;  // "Direct", "Pixeldrain", ...
};

// Asks a known host for its real download address. `page` is a host page's HTML, for hosts that
// keep the address in it; the pure parsing, so it can be tested.
std::string MediaFireAddressIn(const std::string& page);
// Filename from a Content-Disposition header, or empty.
std::string NameFromDisposition(const std::string& header);

// A file's name as one safe path part. `name` comes from a remote server, so whatever folders it
// claims go; with no name, the address's last part stands in.
std::string CleanFileName(const std::string& name, const std::string& url);
// A game's name from a downloaded file's: "Some_Game.part1.rar" is "Some Game".
std::string GuessGameName(std::string file);

// Pixeldrain's free downloads for this connection today, in bytes; it slows them to about 1 MB/s
// once `used` reaches `limit`. Nullopt when Pixeldrain couldn't be asked.
struct PixeldrainAllowance {
  std::int64_t limit = 0;
  std::int64_t used = 0;
};
std::optional<PixeldrainAllowance> PixeldrainLimits();

// The files a direct or host link stands for. A link that leads to a web page Mira can't read
// fails with link_is_a_page.
Result<std::vector<LinkFile>> Resolve(const std::string& link);

}  // namespace mira::downloads
