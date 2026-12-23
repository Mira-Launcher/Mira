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

using Pixels = std::unique_ptr<stbi_uc, decltype(&stbi_image_free)>;

// RGBA pixels scaled down to fit a box: the picture's own while it fits, else `scaled`.
struct Scaled {
  int width = 0;
  int height = 0;
  std::vector<stbi_uc> scaled = {};
  const stbi_uc* pixels = nullptr;
};

std::optional<Scaled> ScaleToFit(const stbi_uc* pixels, int width, int height, Box box) {
  const double scale = std::min(
      {1.0, static_cast<double>(box.width) / width, static_cast<double>(box.height) / height});
  Scaled out;
  out.width = std::max(1, static_cast<int>(std::lround(width * scale)));
  out.height = std::max(1, static_cast<int>(std::lround(height * scale)));
  out.pixels = pixels;
  if (out.width != width || out.height != height) {
    out.scaled.resize(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) *
                      4);
    if (!stbir_resize_uint8_srgb(pixels, width, height, 0, out.scaled.data(), out.width, out.height,
                                 0, STBIR_RGBA)) {
      return std::nullopt;
    }
    out.pixels = out.scaled.data();  // a moved vector keeps its buffer
  }
  return out;
}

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

  const Pixels pixels(stbi_load(file.c_str(), &width, &height, &channels, 4), &stbi_image_free);
  if (!pixels) return std::nullopt;
  const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  bool transparent = false;
  for (std::size_t i = 3; i < count * 4 && !transparent; i += 4)
    transparent = pixels.get()[i] != 255;
  if (fits && transparent) return std::nullopt;  // a PNG already, and lossless

  const auto out = ScaleToFit(pixels.get(), width, height, box);
  if (!out) return std::nullopt;

  Fitted fitted;
  fitted.ext = transparent ? ".png" : ".jpg";
  const int written = transparent
                          ? stbi_write_png_to_func(Append, &fitted.bytes, out->width, out->height,
                                                   4, out->pixels, 0)
                          : stbi_write_jpg_to_func(Append, &fitted.bytes, out->width, out->height,
                                                   4, out->pixels, box.quality);
  if (written == 0 || fitted.bytes.empty()) return std::nullopt;
  return fitted;
}

std::optional<std::string> AsPng(const std::filesystem::path& file, Box box) {
  if (IsTooLarge(file)) return std::nullopt;
  int width = 0, height = 0, channels = 0;
  const Pixels pixels(stbi_load(file.c_str(), &width, &height, &channels, 4), &stbi_image_free);
  if (!pixels) return std::nullopt;
  const auto out = ScaleToFit(pixels.get(), width, height, box);
  std::string bytes;
  if (!out ||
      stbi_write_png_to_func(Append, &bytes, out->width, out->height, 4, out->pixels, 0) == 0)
    return std::nullopt;
  return bytes;
}

}  // namespace mira::metadata
