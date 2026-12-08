#include "core/Files.h"

#include <fstream>

namespace mira::files {

std::optional<std::string> ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::string out;
  // Sized up front when the size is known; /proc files say 0 and grow as read.
  std::error_code ec;
  if (const auto size = std::filesystem::file_size(path, ec); !ec) out.reserve(size);
  char block[1 << 16];
  while (in.read(block, sizeof block) || in.gcount() > 0)
    out.append(block, static_cast<size_t>(in.gcount()));
  return out;
}

}  // namespace mira::files
