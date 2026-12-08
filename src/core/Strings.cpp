#include "core/Strings.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <format>
#include <regex>

namespace mira::strings {
namespace {

// Tokens that appear in repack and store directory names but never in the
// game's actual title. Matched case-insensitively as whole tokens.
constexpr std::string_view kNoiseTokens[] = {
    "repack",     "gog",      "goty",     "codex",      "plaza",      "skidrow",   "fitgirl",
    "dodi",       "elamigos", "rune",     "empress",    "tenoke",     "razor1911", "flt",
    "ankergames", "steamrip", "multi",    "proper",     "incl",       "dlc",       "update",
    "crack",      "cracked",  "portable", "win64",      "win32",      "x64",       "x86",
    "edition",    "deluxe",   "complete", "remastered", "definitive",
};

bool IsNoiseToken(std::string_view token) {
  const std::string lower = ToLower(token);
  return std::ranges::find(kNoiseTokens, lower) != std::end(kNoiseTokens);
}

// A multi-part version number ("v1.4.0.0", "1.20.3") is noise wherever it
// appears in the raw name; a bare number ("2020", "2") is not, since plenty
// of real titles end in one (Trackmania 2020, Half-Life 2, Portal 2). The
// distinguishing signal is the embedded dot, so this has to run on the raw
// string before generic dot-to-space normalisation would erase it.
std::string StripVersionNumbers(std::string_view input) {
  static const std::regex kVersion(R"(v?\d+(\.\d+)+)", std::regex::icase);
  return std::regex_replace(std::string(input), kVersion, " ");
}

}  // namespace

std::string ToLower(std::string_view input) {
  std::string out(input);
  std::ranges::transform(out, out.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
  return std::ranges::equal(
      a, b, [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
}

std::string TitleCase(std::string_view input) {
  static constexpr std::array<std::string_view, 16> kSmall = {
      "a",  "an",  "and", "as", "at", "but", "by", "for",
      "in", "nor", "of",  "on", "or", "the", "to", "vs"};
  std::string out(input);
  bool first = true;
  for (std::size_t start = 0; start < out.size();) {
    if (out[start] == ' ') {
      ++start;
      continue;
    }
    const std::size_t end = std::min(out.find(' ', start), out.size());
    const std::string_view word = std::string_view(out).substr(start, end - start);
    const bool lower = std::ranges::none_of(word, [](unsigned char c) { return std::isupper(c); });
    if (lower && std::islower(static_cast<unsigned char>(word.front())) &&
        (first || !std::ranges::contains(kSmall, word))) {
      out[start] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[start])));
    }
    first = false;
    start = end;
  }
  return out;
}

std::string Trim(std::string_view input) {
  const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
  while (!input.empty() && is_space(input.front())) input.remove_prefix(1);
  while (!input.empty() && is_space(input.back())) input.remove_suffix(1);
  return std::string(input);
}

std::string TrimPasted(std::string_view input) {
  std::string text = Trim(input);
  if (text.size() >= 2 && (text.front() == '"' || text.front() == '\'') &&
      text.back() == text.front())
    text = Trim(std::string_view(text).substr(1, text.size() - 2));
  return text;
}

std::vector<std::string> Split(std::string_view input, char delimiter) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (start <= input.size()) {
    const size_t end = input.find(delimiter, start);
    if (end == std::string_view::npos) {
      parts.emplace_back(input.substr(start));
      break;
    }
    parts.emplace_back(input.substr(start, end - start));
    start = end + 1;
  }
  return parts;
}

std::optional<std::pair<std::string_view, std::string_view>> SplitOnce(std::string_view text,
                                                                       char separator) {
  const size_t at = text.find(separator);
  if (at == std::string_view::npos) return std::nullopt;
  return std::pair{text.substr(0, at), text.substr(at + 1)};
}

std::vector<std::string> SplitArgs(std::string_view text) {
  std::vector<std::string> args;
  std::string current;
  bool have_token = false;
  char quote = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (quote != 0) {
      if (c == quote) {
        quote = 0;
      } else if (c == '\\' && quote == '"' && i + 1 < text.size() &&
                 (text[i + 1] == '"' || text[i + 1] == '\\')) {
        current += text[++i];
      } else {
        current += c;
      }
    } else if (c == '"' || c == '\'') {
      quote = c;
      have_token = true;
    } else if (c == ' ' || c == '\t') {
      if (have_token) args.push_back(std::move(current));
      current.clear();
      have_token = false;
    } else {
      current += c;
      have_token = true;
    }
  }
  if (have_token) args.push_back(std::move(current));
  return args;
}

std::string JoinArgs(const std::vector<std::string>& args) {
  std::string out;
  for (const std::string& arg : args) {
    if (!out.empty()) out += ' ';
    const bool plain = !arg.empty() && arg.find_first_of(" \t\"'\\") == std::string::npos;
    if (plain) {
      out += arg;
      continue;
    }
    out += '"';
    for (const char c : arg) {
      if (c == '"' || c == '\\') out += '\\';
      out += c;
    }
    out += '"';
  }
  return out;
}

std::string ShellQuote(std::string_view arg) {
  std::string out = "'";
  for (const char c : arg) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
  return out + "'";
}

std::string DesktopExecArg(std::string_view arg) {
  // Inside quotes ", `, $ and \ take a backslash, which the key's own string escaping doubles; % is
  // a field code.
  std::string out = "\"";
  for (const char c : arg) {
    if (c == '"' || c == '`' || c == '$') out += "\\\\";
    if (c == '\\') out += "\\\\\\";
    if (c == '%') out += '%';
    if (c == '\n' || c == '\t' || c == '\r') {  // the key's string escapes
      out += c == '\n' ? "\\n" : c == '\t' ? "\\t" : "\\r";
      continue;
    }
    out += c;
  }
  return out + "\"";
}

bool GlobMatch(std::string_view pattern, std::string_view text) {
  size_t p = 0, t = 0, star = std::string_view::npos, retry = 0;
  while (t < text.size()) {
    if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
      ++p;
      ++t;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star = p++;
      retry = t;
    } else if (star != std::string_view::npos) {
      p = star + 1;
      t = ++retry;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}

std::string FolderName(std::string name) {
  std::ranges::replace(name, '/', '-');
  const auto first = name.find_first_not_of(". ");
  return first == std::string::npos ? std::string() : name.substr(first);
}

std::string Slugify(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  bool last_was_dash = false;
  for (const unsigned char c : input) {
    if (std::isalnum(c)) {
      out += static_cast<char>(std::tolower(c));
      last_was_dash = false;
    } else if (!last_was_dash && !out.empty()) {
      out += '-';
      last_was_dash = true;
    }
  }
  while (!out.empty() && out.back() == '-') out.pop_back();
  return out.empty() ? "game" : out;
}

namespace {

// The next code point of UTF-8 `text` at `i`, moving `i` past it; U+FFFD for a byte that isn't
// valid UTF-8.
char32_t NextCodePoint(std::string_view text, std::size_t& i) {
  const auto byte = [&](std::size_t at) { return static_cast<unsigned char>(text[at]); };
  const unsigned char first = byte(i);
  const int extra = first < 0x80           ? 0
                    : (first >> 5) == 0x6  ? 1
                    : (first >> 4) == 0xE  ? 2
                    : (first >> 3) == 0x1E ? 3
                                           : -1;
  if (extra < 0 || i + extra >= text.size() + (extra == 0 ? 1 : 0)) {
    ++i;
    return 0xFFFD;
  }
  char32_t cp = extra == 0 ? first : first & (0x3F >> extra);
  for (int k = 1; k <= extra; ++k) {
    if ((byte(i + k) & 0xC0) != 0x80) {
      ++i;
      return 0xFFFD;
    }
    cp = (cp << 6) | (byte(i + k) & 0x3F);
  }
  i += extra + 1;
  // Overlong forms, surrogates and past Unicode's end aren't characters.
  constexpr char32_t kLeast[] = {0, 0x80, 0x800, 0x10000};
  if (cp < kLeast[extra] || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return 0xFFFD;
  return cp;
}

void AppendUtf8(std::string& out, char32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

// A Latin letter with an accent as its plain letters; empty for any other code point.
std::string_view PlainLatin(char32_t cp) {
  // U+00C0..U+017F, in order.
  static constexpr std::string_view kLatin[] = {
      "a", "a", "a",  "a",  "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i",  "i",
      "d", "n", "o",  "o",  "o", "o", "o",  "",  "o", "u", "u", "u", "u", "y", "th", "ss",
      "a", "a", "a",  "a",  "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i",  "i",
      "d", "n", "o",  "o",  "o", "o", "o",  "",  "o", "u", "u", "u", "u", "y", "th", "y",
      "a", "a", "a",  "a",  "a", "a", "c",  "c", "c", "c", "c", "c", "c", "c", "d",  "d",
      "d", "d", "e",  "e",  "e", "e", "e",  "e", "e", "e", "e", "e", "g", "g", "g",  "g",
      "g", "g", "g",  "g",  "h", "h", "h",  "h", "i", "i", "i", "i", "i", "i", "i",  "i",
      "i", "i", "ij", "ij", "j", "j", "k",  "k", "k", "l", "l", "l", "l", "l", "l",  "l",
      "l", "l", "l",  "n",  "n", "n", "n",  "n", "n", "n", "n", "n", "o", "o", "o",  "o",
      "o", "o", "oe", "oe", "r", "r", "r",  "r", "r", "r", "s", "s", "s", "s", "s",  "s",
      "s", "s", "t",  "t",  "t", "t", "t",  "t", "u", "u", "u", "u", "u", "u", "u",  "u",
      "u", "u", "u",  "u",  "w", "w", "y",  "y", "y", "z", "z", "z", "z", "z", "z",  "s"};
  static_assert(std::size(kLatin) == 0x180 - 0xC0);
  if (cp >= 0xC0 && cp <= 0x17F) return kLatin[cp - 0xC0];
  return {};
}

// Lowercase for the scripts that have case beyond Latin; any other code point as it is.
char32_t Lower(char32_t cp) {
  if (cp >= 0x410 && cp <= 0x42F) return cp + 0x20;                 // Cyrillic А..Я
  if (cp >= 0x400 && cp <= 0x40F) return cp + 0x50;                 // Cyrillic Ѐ..Џ
  if (cp >= 0x391 && cp <= 0x3AB && cp != 0x3A2) return cp + 0x20;  // Greek Α..Ϋ
  if (cp == 0x386) return 0x3AC;                                    // accented Greek capitals
  if (cp >= 0x388 && cp <= 0x38A) return cp + 0x25;
  if (cp == 0x38C) return 0x3CC;
  if (cp == 0x38E || cp == 0x38F) return cp + 0x3F;
  // Latin Extended Additional (Vietnamese and others): capitals are the even code points.
  if (((cp >= 0x1E00 && cp <= 0x1E95) || (cp >= 0x1EA0 && cp <= 0x1EFF)) && cp % 2 == 0)
    return cp + 1;
  if (cp >= 0x531 && cp <= 0x556) return cp + 0x30;                  // Armenian
  if (cp >= 0x2160 && cp <= 0x216F) return cp + 0x10;                // Roman numerals Ⅰ..Ⅿ
  if (cp >= 0x1C4 && cp <= 0x1CB) return cp - (cp - 0x1C4) % 3 + 2;  // Ǆ, ǅ, Ǉ, ǈ, Ǌ, ǋ
  if (cp >= 0x1F08 && cp <= 0x1F6F) {  // Greek Extended capitals sit eight above the lowercase
    const char32_t row = (cp >> 4) & 0xF, col = cp & 0xF;
    if (col >= 8 && (row != 5 || col % 2 == 1) && row != 7) return cp - 8;
  }
  return cp;
}

// Whether a non-ASCII code point is part of a word: not punctuation, a symbol, an emoji, a
// joiner or an accent mark on its own.
bool WordCodePoint(char32_t cp) {
  if (cp < 0xC0 || cp == 0xD7 || cp == 0xF7) return false;  // Latin-1 punctuation, × and ÷
  if (cp >= 0x300 && cp <= 0x36F) return false;             // combining accents
  if (cp >= 0x2160 && cp <= 0x216F) return true;            // Roman numerals Ⅰ..Ⅿ
  if (cp >= 0x2000 && cp <= 0x2BFF) return false;    // punctuation, arrows, symbols, dingbats
  if (cp >= 0x3000 && cp <= 0x303F) return false;    // CJK punctuation
  if (cp >= 0xFE00 && cp <= 0xFE0F) return false;    // variation selectors
  if (cp >= 0xFF00 && cp <= 0xFF0F) return false;    // fullwidth punctuation
  if (cp >= 0x1F000 && cp <= 0x1FAFF) return false;  // emoji and pictographs
  if (cp >= 0xE0000) return false;                   // tags
  return cp != 0xFFFD && cp != 0xFEFF;
}

}  // namespace

std::string IdSlug(std::string_view name) {
  std::string out;
  bool dash = false;
  const auto word = [&](std::string_view part) {
    if (dash && !out.empty()) out += '-';
    dash = false;
    out += part;
  };
  for (std::size_t i = 0; i < name.size();) {
    const char32_t cp = NextCodePoint(name, i);
    if (cp < 0x80 && std::isalnum(static_cast<int>(cp))) {
      word(std::string(1, static_cast<char>(std::tolower(static_cast<int>(cp)))));
    } else if (const std::string_view plain = PlainLatin(cp); !plain.empty()) {
      word(plain);
    } else if (cp >= 0x300 && cp <= 0x36F) {
      // An accent stored apart from its letter (as macOS names files): dropped, not a break.
    } else if (cp >= 0x80 && WordCodePoint(cp)) {
      std::string encoded;
      AppendUtf8(encoded, Lower(cp));
      word(encoded);
    } else {
      dash = true;
    }
  }
  return out.empty() ? "game-" + StableHash(name).substr(0, 8) : out;
}

std::string UnitSafe(std::string_view id) {
  const bool ascii = std::ranges::all_of(id, [](unsigned char c) { return c < 0x80; });
  return ascii ? Slugify(id) : std::format("{}-{}", Slugify(id), StableHash(id).substr(0, 8));
}

std::string CleanGameName(std::string_view directory_name) {
  std::string working = StripVersionNumbers(directory_name);
  std::ranges::replace(working, '_', ' ');
  std::ranges::replace(working, '.', ' ');

  // Hyphens separate tokens in repack names but also appear inside real
  // titles, so only split on them when a noise token follows.
  std::string spaced;
  for (size_t i = 0; i < working.size(); ++i) {
    spaced += (working[i] == '-') ? ' ' : working[i];
  }

  std::vector<std::string> kept;
  for (const std::string& token : Split(spaced, ' ')) {
    const std::string trimmed = Trim(token);
    if (trimmed.empty()) continue;
    if (IsNoiseToken(trimmed)) continue;
    // "(64bit)", "(12345)": GOG installers' build and architecture tags.
    if (trimmed.starts_with('(') && trimmed.ends_with(')')) continue;
    kept.push_back(trimmed);
  }
  // An installer's own words ("setup_crate_escape", "Celeste-Installer") aren't the game's name.
  const auto installer_word = [](const std::string& token) {
    const std::string lower = ToLower(token);
    return lower == "setup" || lower == "install" || lower == "installer" || lower == "offline";
  };
  // Only at the ends, and "offline" only at the end ("Game Offline Installer"), so "Offline
  // Chronicles" and "Quest Setup Pack" keep theirs.
  while (kept.size() > 1 && installer_word(kept.back())) kept.pop_back();
  while (kept.size() > 1 && installer_word(kept.front()) && ToLower(kept.front()) != "offline")
    kept.erase(kept.begin());
  if (kept.size() == 1 && installer_word(kept.front())) kept.clear();
  if (kept.empty()) return Trim(directory_name);

  std::string out;
  for (const std::string& token : kept) {
    if (!out.empty()) out += ' ';
    out += token;
  }
  // An all-lowercase folder name reads as a title once each word is capitalised; any capital means
  // the casing was chosen ("inFAMOUS") and stays.
  if (std::ranges::none_of(out, [](unsigned char c) { return std::isupper(c); })) {
    bool word_start = true;
    for (char& c : out) {
      if (word_start && std::isalpha(static_cast<unsigned char>(c)))
        c = static_cast<char>(std::toupper(c));
      word_start = c == ' ';
    }
  }
  return out;
}

double Similarity(std::string_view a, std::string_view b) {
  const std::string lhs = ToLower(a), rhs = ToLower(b);
  if (lhs.empty() || rhs.empty()) return 0.0;
  if (lhs == rhs) return 1.0;

  // Containment scores highly: "CelesteLauncher" in a "Celeste" folder is a
  // strong signal, and a full edit distance would under-rate it.
  if (lhs.contains(rhs) || rhs.contains(lhs)) {
    const double shorter = static_cast<double>(std::min(lhs.size(), rhs.size()));
    const double longer = static_cast<double>(std::max(lhs.size(), rhs.size()));
    return 0.5 + (0.5 * (shorter / longer));
  }

  // Otherwise fall back to a cheap common-prefix ratio.
  size_t common = 0;
  while (common < lhs.size() && common < rhs.size() && lhs[common] == rhs[common]) ++common;
  return static_cast<double>(common) / static_cast<double>(std::max(lhs.size(), rhs.size()));
}

std::optional<std::pair<std::string, std::string>> ParseGithubUrl(std::string_view url) {
  static const std::regex kUrl(
      R"(https://github\.com/([\w.-]+/[\w.-]+?)(?:\.git)?/?(?:/releases/tag/([^/?#\s]+))?)");
  if (url.size() > 512) return std::nullopt;  // std::regex recurses per character
  std::match_results<std::string_view::const_iterator> match;
  if (!std::regex_match(url.begin(), url.end(), match, kUrl)) return std::nullopt;
  return std::pair{match[1].str(), match[2].str()};
}

std::string GithubRepo(std::string_view text) {
  const auto parsed = ParseGithubUrl(text);
  return parsed ? parsed->first : std::string(text);
}

std::string StableHash(std::string_view text) {
  std::uint64_t hash = 0xcbf29ce484222325ULL;
  for (const unsigned char c : text) {
    hash ^= c;
    hash *= 0x100000001b3ULL;
  }
  return std::format("{:016x}", hash);
}

std::string EscapeUrl(std::string_view url) {
  constexpr std::string_view kUnsafe = "\"<>\\^`{|}";
  std::string out;
  out.reserve(url.size());
  for (const char c : url) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte <= 0x20 || byte >= 0x7f || kUnsafe.find(c) != std::string_view::npos) {
      out += std::format("%{:02X}", byte);
    } else {
      out += c;
    }
  }
  return out;
}

bool IsGenericName(std::string_view name) {
  static constexpr std::string_view kGeneric[] = {
      "",      "setup",    "install", "installer", "autorun", "launcher", "game",      "games",
      "bin",   "binaries", "app",     "program",   "release", "data",     "downloads", "win64",
      "win32", "x64",      "x86",     "windows",   "content", "files",    "new folder"};
  const std::string lower = ToLower(Trim(name));
  return lower.size() < 2 || std::ranges::find(kGeneric, lower) != std::end(kGeneric);
}

}  // namespace mira::strings
