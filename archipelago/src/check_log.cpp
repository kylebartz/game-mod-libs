#include "apc/check_log.hpp"

#include <charconv>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <io.h>
#include <share.h>
#else
#include <unistd.h>
#endif

namespace apc {
namespace fs = std::filesystem;

namespace {

constexpr char kMagic[] = "archipelago-checks";
constexpr char kHex[] = "0123456789ABCDEF";

// %XX-encodes '%', control characters, and spaces unless allowed.
std::string encode(std::string_view in, bool allow_spaces) {
  std::string out;
  for (size_t i = 0; i < in.size(); ++i) {
    auto c = static_cast<unsigned char>(in[i]);
    bool edge = i == 0 || i + 1 == in.size();  // keep edge spaces visible to editors
    bool space_ok = allow_spaces && !edge;
    if (c == '%' || c < 0x20 || c == 0x7f || (c == ' ' && !space_ok)) {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 15];
    } else {
      out += static_cast<char>(c);
    }
  }
  return out;
}

int hex_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::optional<std::string> decode(std::string_view in) {
  std::string out;
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] != '%') {
      out += in[i];
      continue;
    }
    if (i + 2 >= in.size()) return std::nullopt;
    int hi = hex_value(in[i + 1]), lo = hex_value(in[i + 2]);
    if (hi < 0 || lo < 0) return std::nullopt;
    out += static_cast<char>(hi * 16 + lo);
    i += 2;
  }
  return out;
}

bool valid_utf8(std::string_view s) {
  for (size_t i = 0; i < s.size();) {
    auto c = static_cast<unsigned char>(s[i]);
    size_t extra = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : 4;
    if (extra == 4 || i + extra >= s.size()) return false;
    for (size_t k = 1; k <= extra; ++k) {
      if ((static_cast<unsigned char>(s[i + k]) >> 6) != 2) return false;
    }
    i += extra + 1;
  }
  return true;
}

bool valid_time(std::string_view t) {
  // YYYY-MM-DDTHH:MM:SSZ
  if (t.size() != 20) return false;
  for (size_t i = 0; i < t.size(); ++i) {
    char want = i == 4 || i == 7     ? '-'
                : i == 10            ? 'T'
                : i == 13 || i == 16 ? ':'
                : i == 19            ? 'Z'
                                     : 0;
    if (want ? t[i] != want : (t[i] < '0' || t[i] > '9')) return false;
  }
  return true;
}

std::vector<std::string_view> split_words(std::string_view line) {
  std::vector<std::string_view> words;
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    size_t start = i;
    while (i < line.size() && line[i] != ' ' && line[i] != '\t') ++i;
    if (i > start) words.push_back(line.substr(start, i - start));
  }
  return words;
}

template <typename T>
bool parse_int(std::string_view s, T& out) {
  auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc() && ptr == s.data() + s.size();
}

// The binding line: seed <seed> slot <n> name <rest of line>.
bool parse_binding(std::string_view line, LogBinding& out) {
  auto words = split_words(line);
  if (words.size() < 6 || words[0] != "seed" || words[2] != "slot" || words[4] != "name") {
    return false;
  }
  auto seed = decode(words[1]);
  if (!seed || seed->empty() || !parse_int(words[3], out.slot)) return false;
  size_t name_at = static_cast<size_t>(words[5].data() - line.data());
  auto name = decode(line.substr(name_at));
  if (!name) return false;
  out.seed = *seed;
  out.slot_name = *name;
  return true;
}

// One entry line, or an error message.
std::optional<LogEntry> parse_entry(std::string_view line, std::string& error) {
  auto words = split_words(line);
  LogEntry e;
  size_t at = 1;
  if (words[0] == "check") {
    if (words.size() < 4)
      return error = "check needs <location> <time> <mod version>", std::nullopt;
    if (!parse_int(words[1], e.location)) return error = "bad location id", std::nullopt;
    e.kind = LogEntry::Kind::Check;
    at = 2;
  } else if (words[0] == "goal") {
    if (words.size() < 3) return error = "goal needs <time> <mod version>", std::nullopt;
    e.kind = LogEntry::Kind::Goal;
  } else {
    error = "unknown entry '" + std::string(words[0]) + "'";
    return std::nullopt;
  }
  if (!valid_time(words[at])) return error = "bad time (want YYYY-MM-DDTHH:MM:SSZ)", std::nullopt;
  e.time = words[at];
  auto version = decode(words[at + 1]);
  if (!version) return error = "bad mod version", std::nullopt;
  e.mod_version = *version;
  return e;
}

FILE* open_file(const fs::path& path, const char* mode) {
#ifdef _WIN32
  std::wstring wmode(mode, mode + std::char_traits<char>::length(mode));
  return _wfsopen(path.c_str(), wmode.c_str(), _SH_DENYNO);  // others may read and write
#else
  return std::fopen(path.c_str(), mode);
#endif
}

// Writes, flushes and syncs; false on any failure.
bool write_all(FILE* f, std::string_view data) {
  bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size() && std::fflush(f) == 0;
#ifdef _WIN32
  ok = ok && _commit(_fileno(f)) == 0;
#else
  ok = ok && fsync(fileno(f)) == 0;
#endif
  return std::fclose(f) == 0 && ok;
}

std::optional<std::string> read_file(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::ostringstream ss;
  ss << in.rdbuf();
  return std::move(ss).str();
}

bool same_entry(const LogEntry& a, const LogEntry& b) {
  return a.kind == b.kind && (a.kind == LogEntry::Kind::Goal || a.location == b.location);
}

}  // namespace

std::string CheckLog::file_name(std::string_view seed, int slot) {
  std::string safe;
  for (char c : seed) {
    bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              c == '-' || c == '_' || c == '.';
    if (ok) {
      safe += c;
    } else {
      auto u = static_cast<unsigned char>(c);
      safe += '%';
      safe += kHex[u >> 4];
      safe += kHex[u & 15];
    }
  }
  return "checks-" + safe + "-" + std::to_string(slot) + ".txt";
}

std::string CheckLog::format_header(const LogBinding& b) {
  return std::string(kMagic) + " " + std::to_string(kVersion) + "\nseed " + encode(b.seed, false) +
         " slot " + std::to_string(b.slot) + " name " + encode(b.slot_name, true) + "\n";
}

std::string CheckLog::format_entry(const LogEntry& e) {
  std::string version = encode(e.mod_version.empty() ? "unknown" : e.mod_version, false);
  if (e.kind == LogEntry::Kind::Goal) return "goal " + e.time + " " + version + "\n";
  return "check " + std::to_string(e.location) + " " + e.time + " " + version + "\n";
}

std::string CheckLog::now_utc() {
  std::time_t t = std::time(nullptr);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &t);
#else
  gmtime_r(&t, &tm);
#endif
  char buf[32];
  std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buf;
}

ParsedLog CheckLog::parse(std::string_view text) {
  ParsedLog out;
  auto unreadable = [&](std::string why) {
    out.status = ParsedLog::Status::Unreadable;
    out.error = std::move(why);
    return out;
  };
  if (text.size() >= 2 &&
      ((text[0] == '\xFF' && text[1] == '\xFE') || (text[0] == '\xFE' && text[1] == '\xFF'))) {
    return unreadable("not UTF-8 text (it looks like UTF-16)");
  }
  if (text.find('\0') != std::string_view::npos) return unreadable("not text (it holds NUL bytes)");
  if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);

  std::vector<std::string_view> lines;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string_view::npos) {
      lines.push_back(text.substr(start));
      out.ends_with_newline = false;
      break;
    }
    lines.push_back(text.substr(start, end - start));
    start = end + 1;
  }
  for (auto& line : lines) {
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
  }

  if (lines.empty()) return unreadable("empty file");
  auto magic = split_words(lines[0]);
  if (magic.size() != 2 || magic[0] != kMagic || !parse_int(magic[1], out.version) ||
      out.version < 1) {
    return unreadable("first line is not 'archipelago-checks <version>'");
  }
  if (out.version > kVersion) {
    return unreadable("format version " + std::to_string(out.version) +
                      " is newer than this mod knows (" + std::to_string(kVersion) + ")");
  }
  if (lines.size() < 2 || !parse_binding(lines[1], out.binding)) {
    return unreadable("second line is not 'seed <seed> slot <n> name <name>'");
  }

  for (size_t i = 2; i < lines.size(); ++i) {
    std::string_view line = lines[i];
    auto words = split_words(line);
    if (words.empty() || words[0][0] == '#') continue;
    bool last_unterminated = i + 1 == lines.size() && !out.ends_with_newline;
    std::string where = "line " + std::to_string(i + 1) + ": ";
    std::string error;
    std::optional<LogEntry> entry;
    if (!valid_utf8(line)) {
      error = "not valid UTF-8";
    } else {
      entry = parse_entry(line, error);
    }
    if (!entry) {
      out.warnings.push_back(where + (last_unterminated ? "incomplete last line ignored (" : "") +
                             error + (last_unterminated ? ")" : "") + ", skipped");
      continue;
    }
    bool duplicate = false;
    for (const auto& e : out.entries) duplicate = duplicate || same_entry(e, *entry);
    if (!duplicate) out.entries.push_back(std::move(*entry));
  }
  return out;
}

CheckLog::OpenResult CheckLog::open(const fs::path& path, const LogBinding& binding) {
  *this = CheckLog();
  path_ = path;
  binding_ = binding;
  open_ = true;
  std::error_code ec;
  if (!fs::exists(path, ec)) {
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    FILE* f = open_file(path, "wb");
    if (!f || !write_all(f, format_header(binding))) {
      error_ = "can't create " + path.string();
      return OpenResult::Failed;
    }
    writable_ = true;
    remember_file_state();
    return OpenResult::Created;
  }
  auto text = read_file(path);
  if (!text) {
    error_ = "can't read " + path.string();
    return OpenResult::Failed;
  }
  auto parsed = parse(*text);
  for (auto& w : parsed.warnings) warn(path.filename().string() + " " + w);
  if (parsed.status == ParsedLog::Status::Unreadable) {
    error_ = path.string() + " is unreadable: " + parsed.error;
    return OpenResult::Unreadable;
  }
  if (parsed.binding.seed != binding.seed || parsed.binding.slot != binding.slot) {
    error_ = path.string() + " belongs to seed " + parsed.binding.seed + " slot " +
             std::to_string(parsed.binding.slot);
    return OpenResult::Unreadable;
  }
  if (parsed.binding.slot_name != binding.slot_name) {
    warn(path.filename().string() + " names slot '" + parsed.binding.slot_name + "', not '" +
         binding.slot_name + "'");
  }
  for (auto& e : parsed.entries) {
    if (e.kind == LogEntry::Kind::Goal) goal_ = e;
    if (e.kind == LogEntry::Kind::Check) checks_.insert(e.location);
  }
  entries_ = std::move(parsed.entries);
  ends_with_newline_ = parsed.ends_with_newline;
  writable_ = true;
  remember_file_state();
  return OpenResult::Opened;
}

bool CheckLog::append_check(int64_t location, std::string_view time, std::string_view mod_version) {
  if (has_check(location)) return false;
  LogEntry e{LogEntry::Kind::Check, location, std::string(time), std::string(mod_version)};
  checks_.insert(location);
  append(e);
  return true;
}

bool CheckLog::append_goal(std::string_view time, std::string_view mod_version) {
  if (has_goal()) return false;
  LogEntry e{LogEntry::Kind::Goal, 0, std::string(time), std::string(mod_version)};
  goal_ = e;
  append(e);
  return true;
}

std::vector<int64_t> CheckLog::checks() const { return {checks_.begin(), checks_.end()}; }

std::vector<std::string> CheckLog::take_warnings() { return std::exchange(warnings_, {}); }

void CheckLog::warn(std::string text) { warnings_.push_back(std::move(text)); }

bool CheckLog::append(const LogEntry& entry) {
  entries_.push_back(entry);
  if (!open_) return false;
  if (!writable_) {
    warn("check log not written (" + error_ + "); the check is kept in memory and still sent");
    return false;
  }
  if (!file_unchanged()) return merge_and_rewrite();
  FILE* f = open_file(path_, "ab");
  std::string line = (ends_with_newline_ ? "" : "\n") + format_entry(entry);
  if (!f || !write_all(f, line)) {
    warn("can't append to " + path_.string() + "; the check is kept in memory and still sent");
    return false;
  }
  ends_with_newline_ = true;
  remember_file_state();
  return true;
}

bool CheckLog::file_unchanged() const {
  std::error_code ec1, ec2;
  auto size = fs::file_size(path_, ec1);
  auto mtime = fs::last_write_time(path_, ec2);
  return !ec1 && !ec2 && size == size_ && mtime == mtime_;
}

void CheckLog::remember_file_state() {
  std::error_code ec;
  size_ = fs::file_size(path_, ec);
  mtime_ = fs::last_write_time(path_, ec);
}

// The file changed since our last write (an editor saved an older copy, lines were removed, or
// it was deleted). Keep everything that is in it and add what we know that it lacks.
bool CheckLog::merge_and_rewrite() {
  std::error_code ec;
  std::string text;
  ParsedLog parsed;
  if (fs::exists(path_, ec)) {
    auto read = read_file(path_);
    if (!read) {
      warn("can't read " + path_.string() + " to merge it; checks are kept in memory");
      return false;
    }
    text = std::move(*read);
    parsed = parse(text);
    if (parsed.status == ParsedLog::Status::Unreadable || parsed.binding.seed != binding_.seed ||
        parsed.binding.slot != binding_.slot) {
      writable_ = false;
      error_ = path_.string() + " was changed outside the game and is now unreadable" +
               (parsed.error.empty() ? "" : ": " + parsed.error);
      warn(error_ + "; it is left alone, and checks are kept in memory and still sent");
      return false;
    }
  } else {
    text = format_header(binding_);
  }
  if (!text.empty() && text.back() != '\n') text += '\n';

  // What the file has that we didn't know (added by hand, or by another copy of the game).
  for (const auto& e : parsed.entries) {
    bool known = false;
    for (const auto& m : entries_) known = known || same_entry(m, e);
    if (!known) {
      entries_.push_back(e);
      if (e.kind == LogEntry::Kind::Check) checks_.insert(e.location);
      if (e.kind == LogEntry::Kind::Goal) goal_ = e;
    }
  }
  int restored = 0;
  for (const auto& m : entries_) {
    bool present = false;
    for (const auto& e : parsed.entries) present = present || same_entry(m, e);
    if (!present) {
      text += format_entry(m);
      ++restored;
    }
  }

  fs::path tmp = path_;
  tmp += ".tmp";
  FILE* f = open_file(tmp, "wb");
  if (!f || !write_all(f, text)) {
    warn("can't write " + tmp.string() + "; checks are kept in memory");
    return false;
  }
  fs::rename(tmp, path_, ec);
  if (ec) {
    warn("can't replace " + path_.string() + " (" + ec.message() + "); checks are kept in memory");
    return false;
  }
  ends_with_newline_ = true;
  remember_file_state();
  warn(path_.filename().string() + " was changed outside the game; rewrote it with " +
       std::to_string(restored) + " entr" + (restored == 1 ? "y" : "ies") + " it was missing");
  return true;
}

}  // namespace apc
