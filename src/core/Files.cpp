#include "core/Files.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <fstream>
#include <vector>

#ifdef __linux__
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif

namespace mira::files {
namespace fs = std::filesystem;

namespace {

std::error_code Errno() {
  return {errno, std::generic_category()};
}

// Copies a file's bytes with whatever the platform offers, then its permissions.
std::error_code CopyFileData(const fs::path& from, const fs::path& to, fs::perms perms) {
  const int in = ::open(from.c_str(), O_RDONLY | O_CLOEXEC);
  if (in < 0) return Errno();
  const int out = ::open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (out < 0) {
    const std::error_code ec = Errno();
    ::close(in);
    return ec;
  }
  std::error_code ec;
  bool done = false;
#ifdef __linux__
  done = ::ioctl(out, FICLONE, in) == 0;
  // Until the kernel has copied something, a refusal means it can't (another filesystem, an old
  // kernel), so the bytes are read and written instead.
  bool fresh = !done;
  while (!done) {
    const ssize_t n = ::copy_file_range(in, nullptr, out, nullptr, 1 << 30, 0);
    if (n > 0) {
      fresh = false;
    } else if (n == 0) {
      done = true;
    } else if (errno == EINTR) {
      continue;
    } else if (fresh && (errno == EXDEV || errno == EINVAL || errno == ENOSYS ||
                         errno == EOPNOTSUPP || errno == EPERM || errno == EBADF)) {
      break;
    } else {
      ec = Errno();
      break;
    }
  }
#endif
  if (!done && !ec) {
    std::vector<char> buffer(1 << 20);
    for (;;) {
      const ssize_t n = ::read(in, buffer.data(), buffer.size());
      if (n == 0) break;
      if (n < 0) {
        if (errno == EINTR) continue;
        ec = Errno();
        break;
      }
      for (ssize_t at = 0; at < n;) {
        const ssize_t wrote = ::write(out, buffer.data() + at, static_cast<size_t>(n - at));
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote < 0) {
          ec = Errno();
          break;
        }
        at += wrote;
      }
      if (ec) break;
    }
  }
  ::close(in);
  if (::close(out) != 0 && !ec) ec = Errno();
  if (!ec) fs::permissions(to, perms, ec);
  return ec;
}

}  // namespace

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

std::error_code CopyTree(const fs::path& from, const fs::path& to) {
  std::error_code ec;
  const fs::file_status status = fs::symlink_status(from, ec);
  if (ec) return ec;
  if (fs::is_symlink(status)) {
    const fs::path target = fs::read_symlink(from, ec);
    if (!ec) fs::create_symlink(target, to, ec);
    return ec;
  }
  if (fs::is_regular_file(status)) return CopyFileData(from, to, status.permissions());
  if (!fs::is_directory(status)) return std::make_error_code(std::errc::not_supported);
  if (!fs::create_directory(to, from, ec) && !ec)
    return std::make_error_code(std::errc::file_exists);
  if (ec) return ec;
  for (fs::directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
    if (const std::error_code copied = CopyTree(it->path(), to / it->path().filename()))
      return copied;
  }
  return ec;
}

}  // namespace mira::files
