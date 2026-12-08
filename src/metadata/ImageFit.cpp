#include "metadata/ImageFit.h"

#include <stb_image.h>
#include <stb_image_resize2.h>
#include <stb_image_write.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <vector>

namespace mira::metadata {
namespace {

// A deleter type: decltype(&std::fclose) drops fclose's attributes, and gcc warns.
struct CloseFile {
  void operator()(FILE* file) const { std::fclose(file); }
};
using File = std::unique_ptr<FILE, CloseFile>;

void Append(void* context, void* data, int size) {
  static_cast<std::string*>(context)->append(static_cast<const char*>(data),
                                             static_cast<std::size_t>(size));
}

bool IsJpeg(const std::filesystem::path& file) {
  const File in(std::fopen(file.c_str(), "rb"));
  unsigned char magic[3] = {};
  return in && std::fread(magic, 1, 3, in.get()) == 3 && magic[0] == 0xFF && magic[1] == 0xD8 &&
         magic[2] == 0xFF;
}

bool IsGif(const std::filesystem::path& file) {
  const File in(std::fopen(file.c_str(), "rb"));
  char magic[4] = {};
  return in && std::fread(magic, 1, 4, in.get()) == 4 && std::string_view(magic, 4) == "GIF8";
}

// Art is far smaller; a header claiming more is a decompression bomb (50M pixels decode to 200 MB).
constexpr long long kMaxPixels = 50'000'000;

}  // namespace

Box SlotBox(std::string_view slot, bool title, ArtSize size) {
  if (size == ArtSize::kOriginal && slot != "icon")
    return {std::numeric_limits<int>::max(), std::numeric_limits<int>::max()};
  Box box = slot == "cover"  ? (title ? Box{450, 675} : Box{900, 1350})
            : slot == "logo" ? Box{800, 800}
            : slot == "icon" ? Box{256, 256}
                             : Box{1920, 1920};
  if (size == ArtSize::kCompact && slot != "icon")
    box = {box.width * 2 / 3, box.height * 2 / 3, 82};
  return box;
}

bool IsImage(const std::filesystem::path& file) {
  int width = 0, height = 0, channels = 0;
  return stbi_info(file.c_str(), &width, &height, &channels) != 0;
}

std::string ImageContentType(std::string_view bytes) {
  if (bytes.starts_with("\xFF\xD8\xFF")) return "image/jpeg";
  if (bytes.starts_with("\x89PNG")) return "image/png";
  if (bytes.size() >= 12 && bytes.starts_with("RIFF") && bytes.substr(8, 4) == "WEBP")
    return "image/webp";
  if (bytes.starts_with("GIF8")) return "image/gif";
  // Steam's game icons are .ico.
  if (bytes.starts_with(std::string_view("\0\0\1\0", 4))) return "image/vnd.microsoft.icon";
  if (bytes.starts_with("BM")) return "image/bmp";
  return "application/octet-stream";
}

std::string FileContentType(const std::filesystem::path& file) {
  const File in(std::fopen(file.c_str(), "rb"));
  char head[12] = {};
  const std::size_t read = in ? std::fread(head, 1, sizeof(head), in.get()) : 0;
  return ImageContentType(std::string_view(head, read));
}

bool IsTooLarge(const std::filesystem::path& file) {
  int width = 0, height = 0, channels = 0;
  return stbi_info(file.c_str(), &width, &height, &channels) &&
         static_cast<long long>(width) * height > kMaxPixels;
}

std::optional<Fitted> FitImage(const std::filesystem::path& file, Box box) {
  int width = 0, height = 0, channels = 0;
  if (!stbi_info(file.c_str(), &width, &height, &channels)) return std::nullopt;
  if (static_cast<long long>(width) * height > kMaxPixels) return std::nullopt;
  const bool fits = width <= box.width && height <= box.height;
  // A JPEG that fits is kept: encoding it again only loses detail.
  if (fits && IsJpeg(file)) return std::nullopt;
  // A GIF is kept whole, so an animated cover stays animated.
  if (IsGif(file)) return std::nullopt;

  std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
      stbi_load(file.c_str(), &width, &height, &channels, 4), &stbi_image_free);
  if (!pixels) return std::nullopt;
  const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  bool transparent = false;
  for (std::size_t i = 3; i < count * 4 && !transparent; i += 4)
    transparent = pixels.get()[i] != 255;
  if (fits && transparent) return std::nullopt;  // a PNG already, and lossless

  const double scale = std::min(
      {1.0, static_cast<double>(box.width) / width, static_cast<double>(box.height) / height});
  const int out_width = std::max(1, static_cast<int>(std::lround(width * scale)));
  const int out_height = std::max(1, static_cast<int>(std::lround(height * scale)));
  std::vector<stbi_uc> scaled;
  const stbi_uc* out = pixels.get();
  if (out_width != width || out_height != height) {
    scaled.resize(static_cast<std::size_t>(out_width) * static_cast<std::size_t>(out_height) * 4);
    if (!stbir_resize_uint8_srgb(pixels.get(), width, height, 0, scaled.data(), out_width,
                                 out_height, 0, STBIR_RGBA)) {
      return std::nullopt;
    }
    out = scaled.data();
  }

  Fitted fitted;
  fitted.ext = transparent ? ".png" : ".jpg";
  const int written =
      transparent ? stbi_write_png_to_func(Append, &fitted.bytes, out_width, out_height, 4, out, 0)
                  : stbi_write_jpg_to_func(Append, &fitted.bytes, out_width, out_height, 4, out,
                                           box.quality);
  if (written == 0 || fitted.bytes.empty()) return std::nullopt;
  return fitted;
}

}  // namespace mira::metadata
