#include "core/LogHub.h"

#include <algorithm>
#include <cctype>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <utility>

namespace mira::loghub {
namespace {

constexpr std::size_t kKeepLines = 4000;
// Finished channels held in memory; older ones are read back from their journal.
constexpr std::size_t kKeepEnded = 16;

struct Channel {
  std::deque<std::string> lines;
  std::uint64_t first = 0;  // sequence number of lines.front()
  std::string partial;      // text since the last '\n' or '\r'
  std::string redraw;       // the line a '\r' cut off, which the next text replaces
  std::string progress;     // the latest download progress line, which the next one replaces
  bool active = false;
  std::uint64_t ended = 0;  // when End last ran, by g_ends
  std::ofstream journal;    // open while the channel is being kept on disk (Journal)
};

std::mutex g_mutex;
std::filesystem::path g_journal_dir;  // empty: channels are kept in memory only
std::uint64_t g_ends = 0;

// <dir>/setup_office.log for "setup:office"; empty for channels that are not journaled.
std::filesystem::path JournalFile(std::string_view name) {
  if (g_journal_dir.empty() || name == "daemon" || name.starts_with("game:")) return {};
  std::string file(name);
  std::ranges::replace(file, ':', '_');
  return g_journal_dir / (file + ".log");
}
std::map<std::string, Channel, std::less<>>& Channels() {
  static std::map<std::string, Channel, std::less<>> channels;
  return channels;
}

Channel& Find(std::string_view name) {
  auto& channels = Channels();
  auto it = channels.find(name);
  if (it == channels.end()) it = channels.emplace(std::string(name), Channel{}).first;
  return it->second;
}

void Push(Channel& channel, std::string line) {
  if (channel.journal.is_open())
    channel.journal << line << std::endl;  // flushed: it has to survive a crash
  channel.lines.push_back(std::move(line));
  if (channel.lines.size() > kKeepLines) {
    channel.lines.pop_front();
    ++channel.first;
  }
}

// A download's progress readout, which repeats until it is done: wget's dots ("918750K ..........
// 99% 39.6M 1s"), legendary and gogdl's "Progress: 12.3% ... ETA:", or a line that starts with a
// percentage.
bool IsProgress(std::string_view line) {
  const std::size_t first = line.find_first_not_of(' ');
  if (first == std::string_view::npos) return false;
  line.remove_prefix(first);
  if (line.starts_with("Progress:") || line.find(" ETA:") != std::string_view::npos) return true;
  std::size_t i = 0;
  while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) ++i;
  if (i == 0) return false;
  if (i < line.size() && line[i] == '.') {
    ++i;
    while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) ++i;
  }
  if (i < line.size() && line[i] == '%') return true;  // "42% ..."
  // "918750K .......... .......... 99% 39.6M 1s"
  if (i < line.size() && (line[i] == 'K' || line[i] == 'M' || line[i] == 'G')) {
    const std::size_t dots = line.find("..........", i);
    return dots != std::string_view::npos && line.find('%', dots) != std::string_view::npos;
  }
  return false;
}

}  // namespace

void Begin(std::string_view name) {
  const std::lock_guard lock(g_mutex);
  Channel& channel = Find(name);
  channel.first += channel.lines.size();  // old cursors stay behind the new lines
  channel.lines.clear();
  channel.partial.clear();
  channel.redraw.clear();
  channel.progress.clear();
  channel.journal.close();
  if (const std::filesystem::path file = JournalFile(name); !file.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    channel.journal.open(file, std::ios::trunc);
  }
  channel.active = true;
}

void SetJournalDirectory(const std::filesystem::path& dir) {
  const std::lock_guard lock(g_mutex);
  g_journal_dir = dir;
}

void End(std::string_view name) {
  const std::lock_guard lock(g_mutex);
  Channel& channel = Find(name);
  if (!channel.progress.empty()) Push(channel, std::move(channel.progress));
  const std::string& last = channel.partial.empty() ? channel.redraw : channel.partial;
  if (!last.empty()) Push(channel, last);
  channel.partial.clear();
  channel.redraw.clear();
  channel.progress.clear();
  channel.active = false;
  channel.journal.close();
  channel.ended = ++g_ends;
  // The oldest finished channel with a journal to fall back on, past kKeepEnded.
  auto& channels = Channels();
  std::size_t ended = 0;
  auto oldest = channels.end();
  for (auto it = channels.begin(); it != channels.end(); ++it) {
    if (it->second.active || JournalFile(it->first).empty()) continue;
    ++ended;
    if (oldest == channels.end() || it->second.ended < oldest->second.ended) oldest = it;
  }
  if (ended > kKeepEnded) channels.erase(oldest);
}

void Append(std::string_view name, std::string_view text) {
  const std::lock_guard lock(g_mutex);
  Channel& channel = Find(name);
  for (char c : text) {
    if (c == '\r') {
      // The next text replaces this line: it is the live one until a newline makes it final.
      if (!channel.partial.empty()) channel.redraw = std::move(channel.partial);
      channel.partial.clear();
    } else if (c == '\n') {
      std::string line = std::move(channel.partial.empty() ? channel.redraw : channel.partial);
      channel.partial.clear();
      channel.redraw.clear();
      if (line.empty()) continue;
      if (IsProgress(line)) {
        // Replaces the last reading instead of adding a line.
        channel.progress = std::move(line);
        continue;
      }
      // Something else follows a download: its last reading stays, as the one line it was.
      if (!channel.progress.empty()) Push(channel, std::move(channel.progress));
      channel.progress.clear();
      Push(channel, std::move(line));
    } else {
      channel.partial.push_back(c);
      // Output that never ends a line (binary, a stuck progress bar) is cut into lines.
      if (channel.partial.size() >= 64 * 1024) Push(channel, std::exchange(channel.partial, {}));
    }
  }
}

Page Read(std::string_view name, const std::uint64_t* after, int tail) {
  const std::lock_guard lock(g_mutex);
  Page page;
  const auto it = Channels().find(name);
  if (it == Channels().end()) {
    // Not written since mirad started: what an earlier run kept on disk.
    if (const std::filesystem::path file = JournalFile(name); !file.empty()) {
      // Numbered from the file's first line, so a reader's cursor still means something.
      std::ifstream saved(file);
      std::deque<std::string> lines;
      std::uint64_t count = 0;
      for (std::string line; std::getline(saved, line); ++count) {
        if (after != nullptr && count < *after) continue;
        lines.push_back(std::move(line));
        if (lines.size() > static_cast<std::size_t>(tail)) lines.pop_front();
      }
      page.lines.assign(lines.begin(), lines.end());
      page.next = std::max(count, after != nullptr ? *after : 0);
    }
    return page;
  }
  const Channel& channel = it->second;
  const std::uint64_t end = channel.first + channel.lines.size();
  std::uint64_t from =
      after != nullptr ? *after : (end > static_cast<std::uint64_t>(tail) ? end - tail : 0);
  from = std::max(from, channel.first);
  for (std::uint64_t i = from; i < end; ++i) page.lines.push_back(channel.lines[i - channel.first]);
  page.next = end;
  page.active = channel.active || name == "daemon";  // always being written to
  page.live = !channel.partial.empty()  ? channel.partial
              : !channel.redraw.empty() ? channel.redraw
                                        : channel.progress;
  return page;
}

}  // namespace mira::loghub
