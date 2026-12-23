#include "gml/archipelago/check_log.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "text.hpp"

namespace gml::archipelago {
namespace fs = std::filesystem;

namespace {

constexpr const char* kMagic = "archipelago-checks";

// Line two: "seed <seed> slot <n> name <rest of line>" or "save <id>".
bool parse_owner(std::string_view line, LogOwner& out) {
  auto words = text::split_words(line);
  if (words.size() == 2 && words[0] == "save") {
    auto id = text::decode(words[1]);
    if (!id || id->empty()) return false;
    out.save_id = *id;
    return true;
  }

  if (words.size() < 6 || words[0] != "seed" || words[2] != "slot" || words[4] != "name") {
    return false;
  }

  auto seed = text::decode(words[1]);
  if (!seed || seed->empty() || !text::parse_int(words[3], out.slot)) return false;
  auto const name_at = static_cast<size_t>(words[5].data() - line.data());
  auto name = text::decode(line.substr(name_at));
  if (!name) return false;
  out.seed = *seed;
  out.slot_name = *name;
  return true;
}

std::optional<LogEntry> parse_entry(std::string_view line, std::string& error) {
  auto words = text::split_words(line);
  LogEntry e;
  auto fail = [&](const char* why) {
    error = why;
    return std::nullopt;
  };

  if (words[0] == "check" || words[0] == "confirmed") {
    bool const check = words[0] == "check";
    if (words.size() < (check ? 4U : 3U)) {
      return check ? fail("check needs <location> <time> <mod version>")
                   : fail("confirmed needs <location> <time>");
    }
    if (!text::parse_int(words[1], e.location)) return fail("bad location id");
    if (!text::valid_time(words[2])) return fail("bad time (want YYYY-MM-DDTHH:MM:SSZ)");
    e.kind = check ? LogEntry::Kind::Check : LogEntry::Kind::Confirmed;
    e.time = words[2];
    if (check) {
      auto version = text::decode(words[3]);
      if (!version) return fail("bad mod version");
      e.mod_version = *version;
    }
    return e;
  }

  if (words[0] == "goal") {
    if (words.size() < 3) return fail("goal needs <time> <mod version>");
    if (!text::valid_time(words[1])) return fail("bad time (want YYYY-MM-DDTHH:MM:SSZ)");
    auto version = text::decode(words[2]);
    if (!version) return fail("bad mod version");
    e.kind = LogEntry::Kind::Goal;
    e.time = words[1];
    e.mod_version = *version;
    return e;
  }

  error = "unknown entry '" + std::string(words[0]) + "'";
  return std::nullopt;
}

bool same_entry(const LogEntry& a, const LogEntry& b) {
  return a.kind == b.kind && (a.kind == LogEntry::Kind::Goal || a.location == b.location);
}

}  // namespace

std::string CheckLog::slot_file_name(std::string_view seed, int slot) {
  return "slot-" + text::file_safe(seed) + "-" + std::to_string(slot) + ".checks";
}

std::string CheckLog::unbound_file_name(std::string_view save_id) {
  return "unbound-" + text::file_safe(save_id) + ".checks";
}

std::string CheckLog::merged_file_name(std::string_view save_id, std::string_view seed, int slot) {
  return "merged-" + text::file_safe(save_id) + "-into-" + text::file_safe(seed) + "-" +
         std::to_string(slot) + ".checks";
}

std::string CheckLog::format_header(const LogOwner& o) {
  std::string const head = std::string(kMagic) + " " + std::to_string(kVersion) + "\n";
  if (o.unbound()) return head + "save " + text::encode(o.save_id) + "\n";
  return head + "seed " + text::encode(o.seed) + " slot " + std::to_string(o.slot) + " name " +
         text::encode(o.slot_name, true) + "\n";
}

std::string CheckLog::format_entry(const LogEntry& e) {
  std::string const version = text::encode(e.mod_version.empty() ? "unknown" : e.mod_version);
  switch (e.kind) {
    case LogEntry::Kind::Goal:
      return "goal " + e.time + " " + version + "\n";
    case LogEntry::Kind::Confirmed:
      return "confirmed " + std::to_string(e.location) + " " + e.time + "\n";
    case LogEntry::Kind::Check:
      break;
  }
  return "check " + std::to_string(e.location) + " " + e.time + " " + version + "\n";
}

ParsedLog CheckLog::parse(std::string_view input) {
  ParsedLog out;
  auto unreadable = [&](std::string why) {
    out.status = ParsedLog::Status::Unreadable;
    out.error = std::move(why);
    return out;
  };

  if (input.size() >= 2 &&
      ((input[0] == '\xFF' && input[1] == '\xFE') || (input[0] == '\xFE' && input[1] == '\xFF'))) {
    return unreadable("not UTF-8 text (it looks like UTF-16)");
  }
  if (input.find('\0') != std::string_view::npos)
    return unreadable("not text (it holds NUL bytes)");

  auto lines = text::split_lines(input, out.ends_with_newline);
  if (lines.empty()) return unreadable("empty file");

  auto magic = text::split_words(lines[0]);
  if (magic.size() != 2 || magic[0] != kMagic || !text::parse_int(magic[1], out.version) ||
      out.version < 1) {
    return unreadable("first line is not 'archipelago-checks <version>'");
  }
  if (out.version > kVersion) {
    return unreadable("format version " + std::to_string(out.version) +
                      " is newer than this mod knows (" + std::to_string(kVersion) + ")");
  }
  if (lines.size() < 2 || !parse_owner(lines[1], out.owner)) {
    return unreadable("second line is not 'seed <seed> slot <n> name <name>' or 'save <id>'");
  }

  for (size_t i = 2; i < lines.size(); ++i) {
    std::string_view const line = lines[i];
    auto words = text::split_words(line);
    if (words.empty() || words[0][0] == '#') continue;

    bool const last_unterminated = i + 1 == lines.size() && !out.ends_with_newline;
    std::string error;
    std::optional<LogEntry> entry;
    if (!text::valid_utf8(line)) {
      error = "not valid UTF-8";
    } else {
      entry = parse_entry(line, error);
    }

    if (!entry) {
      out.warnings.push_back("line " + std::to_string(i + 1) + ": " +
                             (last_unterminated ? "incomplete last line ignored (" : "") + error +
                             (last_unterminated ? ")" : "") + ", skipped");
      continue;
    }

    bool duplicate = false;
    for (const auto& e : out.entries) duplicate = duplicate || same_entry(e, *entry);
    if (!duplicate) out.entries.push_back(std::move(*entry));
  }
  return out;
}

CheckLog::OpenResult CheckLog::open(const fs::path& path, const LogOwner& owner) {
  *this = CheckLog();
  path_ = path;
  owner_ = owner;
  open_ = true;

  std::error_code ec;
  if (!fs::exists(path, ec)) {
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    std::FILE* f = text::open_file(path, "wb");
    if ((f == nullptr) || !text::write_all(f, format_header(owner))) {
      error_ = "can't create " + path.string();
      return OpenResult::Failed;
    }
    writable_ = true;
    remember_file_state();
    return OpenResult::Created;
  }

  auto content = text::read_file(path);
  if (!content) {
    error_ = "can't read " + path.string();
    return OpenResult::Failed;
  }

  auto parsed = parse(*content);
  for (auto& w : parsed.warnings) warn(path.filename().string() + " " + w);
  if (parsed.status == ParsedLog::Status::Unreadable) {
    error_ = path.string() + " is unreadable: " + parsed.error;
    return OpenResult::Unreadable;
  }
  if (!parsed.owner.same_owner(owner)) {
    error_ = path.string() + " belongs to " +
             (parsed.owner.unbound()
                  ? "save " + parsed.owner.save_id
                  : "seed " + parsed.owner.seed + " slot " + std::to_string(parsed.owner.slot));
    return OpenResult::Unreadable;
  }

  if (!owner.unbound() && parsed.owner.slot_name != owner.slot_name) {
    warn(path.filename().string() + " names slot '" + parsed.owner.slot_name + "', not '" +
         owner.slot_name + "'");
  }

  for (auto& e : parsed.entries) remember(e);
  ends_with_newline_ = parsed.ends_with_newline;
  writable_ = true;
  remember_file_state();
  return OpenResult::Opened;
}

bool CheckLog::remember(const LogEntry& e) {
  switch (e.kind) {
    case LogEntry::Kind::Check:
      if (!checks_.insert(e.location).second) return false;
      break;
    case LogEntry::Kind::Confirmed:
      if (!confirmed_.insert(e.location).second) return false;
      break;
    case LogEntry::Kind::Goal:
      if (goal_) return false;
      goal_ = true;
      break;
  }

  entries_.push_back(e);
  return true;
}

bool CheckLog::append_check(int64_t location, std::string_view time, std::string_view mod_version) {
  LogEntry const e{.kind = LogEntry::Kind::Check,
                   .location = location,
                   .time = std::string(time),
                   .mod_version = std::string(mod_version)};
  if (!remember(e)) return false;
  write({e});
  return true;
}

bool CheckLog::append_goal(std::string_view time, std::string_view mod_version) {
  LogEntry const e{.kind = LogEntry::Kind::Goal,
                   .location = 0,
                   .time = std::string(time),
                   .mod_version = std::string(mod_version)};
  if (!remember(e)) return false;
  write({e});
  return true;
}

size_t CheckLog::append_confirmed(std::span<const int64_t> locations, std::string_view time) {
  std::vector<LogEntry> added;
  for (auto id : locations) {
    LogEntry e{.kind = LogEntry::Kind::Confirmed,
               .location = id,
               .time = std::string(time),
               .mod_version = {}};
    if (has_check(id) && remember(e)) added.push_back(std::move(e));
  }

  if (!added.empty()) write(added);
  return added.size();
}

size_t CheckLog::merge_from(const CheckLog& other) {
  std::vector<LogEntry> added;
  for (const auto& e : other.entries()) {
    if (e.kind != LogEntry::Kind::Confirmed && remember(e)) added.push_back(e);
  }
  if (!added.empty()) write(added);
  return added.size();
}

std::vector<int64_t> CheckLog::checks() const {
  std::vector<int64_t> out;
  for (const auto& e : entries_) {
    if (e.kind == LogEntry::Kind::Check) out.push_back(e.location);
  }
  return out;
}

std::vector<std::string> CheckLog::take_warnings() { return std::exchange(warnings_, {}); }

void CheckLog::warn(std::string message) { warnings_.push_back(std::move(message)); }

bool CheckLog::retry_writes() { return unwritten_.empty() || write({}); }

// Entries are already in memory; this puts them on disk, with any that failed before. A failed
// write keeps them as unwritten (said once, not on every retry) until a write succeeds.
bool CheckLog::write(const std::vector<LogEntry>& entries) {
  if (!open_) return false;
  if (!writable_) {
    warn("check log not written (" + error_ + "); kept in memory and still sent");
    return false;
  }

  bool const was_failing = !unwritten_.empty();
  unwritten_.insert(unwritten_.end(), entries.begin(), entries.end());

  bool ok = false;
  std::string why;
  if (!file_unchanged()) {
    ok = merge_and_rewrite(why);  // writes everything we know, unwritten entries included
  } else {
    std::FILE* f = text::open_file(path_, "ab");
    std::string lines = ends_with_newline_ ? "" : "\n";
    for (const auto& e : unwritten_) lines += format_entry(e);
    ok = (f != nullptr) && text::write_all(f, lines);
    if (ok) {
      ends_with_newline_ = true;
      remember_file_state();
    } else {
      why = "can't append to " + path_.string() +
            ((f != nullptr) ? "" : " (it is locked or read-only)");
      // A partial append leaves the file changed: the next try merges and rewrites it.
    }
  }

  if (ok) {
    if (was_failing) {
      warn("wrote " + std::to_string(unwritten_.size()) + " check log entr" +
           (unwritten_.size() == 1 ? "y" : "ies") + " that were waiting to " +
           path_.filename().string());
    }
    unwritten_.clear();
    return true;
  }

  if (!was_failing) {
    warn(why + "; kept in memory, still sent, and written as soon as the file can be written");
  }
  return false;
}

bool CheckLog::file_unchanged() const {
  std::error_code ec1;
  std::error_code ec2;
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
bool CheckLog::merge_and_rewrite(std::string& why) {
  std::error_code ec;
  std::string content;
  ParsedLog parsed;
  if (fs::exists(path_, ec)) {
    auto read = text::read_file(path_);
    if (!read) {
      why = "can't read " + path_.string() + " to merge it";
      return false;
    }
    content = std::move(*read);
    parsed = parse(content);
    if (parsed.status == ParsedLog::Status::Unreadable || !parsed.owner.same_owner(owner_)) {
      writable_ = false;
      error_ = path_.string() + " was changed outside the game and is now unreadable" +
               (parsed.error.empty() ? "" : ": " + parsed.error);
      warn(error_ + "; it is left alone, and checks are kept in memory and still sent");
      return false;
    }
  } else {
    content = format_header(owner_);
  }
  if (!content.empty() && content.back() != '\n') content += '\n';

  for (const auto& e : parsed.entries) remember(e);  // added by hand, or by another copy

  int restored = 0;
  for (const auto& m : entries_) {
    bool present = false;
    for (const auto& e : parsed.entries) present = present || same_entry(m, e);
    if (!present) {
      content += format_entry(m);
      ++restored;
    }
  }

  if (!text::replace_file(path_, content, why)) return false;
  ends_with_newline_ = true;
  remember_file_state();
  warn(path_.filename().string() + " was changed outside the game; rewrote it with " +
       std::to_string(restored) + " entr" + (restored == 1 ? "y" : "ies") + " it was missing");
  return true;
}

}  // namespace gml::archipelago
