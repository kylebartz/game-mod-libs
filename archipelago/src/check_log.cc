// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/archipelago/check_log.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "gml/archipelago/text.h"

namespace gml::archipelago {
namespace fs = std::filesystem;

namespace {

constexpr const char* kMagic = "archipelago-checks";

// Line two: "seed <seed> slot <n> name <rest of line>" or "save <id>".
bool ParseOwner(std::string_view line, LogOwner& out) {
  auto words = text::SplitWords(line);
  if (words.size() == 2 && words[0] == "save") {
    auto id = text::Decode(words[1]);
    if (!id || id->empty()) return false;
    out.save_id = *id;
    return true;
  }

  if (words.size() < 6 || words[0] != "seed" || words[2] != "slot" || words[4] != "name") {
    return false;
  }

  auto seed = text::Decode(words[1]);
  if (!seed || seed->empty() || !text::ParseInt(words[3], out.slot)) return false;
  auto const name_at = static_cast<size_t>(words[5].data() - line.data());
  auto name = text::Decode(line.substr(name_at));
  if (!name) return false;
  out.seed = *seed;
  out.slot_name = *name;
  return true;
}

std::optional<LogEntry> ParseEntry(std::string_view line, std::string& error) {
  auto words = text::SplitWords(line);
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
    if (!text::ParseInt(words[1], e.location)) return fail("bad location id");
    if (!text::ValidTime(words[2])) return fail("bad time (want YYYY-MM-DDTHH:MM:SSZ)");
    e.kind = check ? LogEntry::Kind::kCheck : LogEntry::Kind::kConfirmed;
    e.time = words[2];
    if (check) {
      auto version = text::Decode(words[3]);
      if (!version) return fail("bad mod version");
      e.mod_version = *version;
    }
    return e;
  }

  if (words[0] == "goal") {
    if (words.size() < 3) return fail("goal needs <time> <mod version>");
    if (!text::ValidTime(words[1])) return fail("bad time (want YYYY-MM-DDTHH:MM:SSZ)");
    auto version = text::Decode(words[2]);
    if (!version) return fail("bad mod version");
    e.kind = LogEntry::Kind::kGoal;
    e.time = words[1];
    e.mod_version = *version;
    return e;
  }

  error = "unknown entry '" + std::string(words[0]) + "'";
  return std::nullopt;
}

bool SameEntry(const LogEntry& a, const LogEntry& b) {
  return a.kind == b.kind && (a.kind == LogEntry::Kind::kGoal || a.location == b.location);
}

}  // namespace

std::string CheckLog::SlotFileName(std::string_view seed, int slot) {
  return "slot-" + text::FileSafe(seed) + "-" + std::to_string(slot) + ".checks";
}

std::string CheckLog::UnboundFileName(std::string_view save_id) {
  return "unbound-" + text::FileSafe(save_id) + ".checks";
}

std::string CheckLog::MergedFileName(std::string_view save_id, std::string_view seed, int slot) {
  return "merged-" + text::FileSafe(save_id) + "-into-" + text::FileSafe(seed) + "-" +
         std::to_string(slot) + ".checks";
}

std::string CheckLog::FormatHeader(const LogOwner& o) {
  std::string const head = std::string(kMagic) + " " + std::to_string(kVersion) + "\n";
  if (o.Unbound()) return head + "save " + text::Encode(o.save_id) + "\n";
  return head + "seed " + text::Encode(o.seed) + " slot " + std::to_string(o.slot) + " name " +
         text::Encode(o.slot_name, true) + "\n";
}

std::string CheckLog::FormatEntry(const LogEntry& e) {
  std::string const version = text::Encode(e.mod_version.empty() ? "unknown" : e.mod_version);
  switch (e.kind) {
    case LogEntry::Kind::kGoal:
      return "goal " + e.time + " " + version + "\n";
    case LogEntry::Kind::kConfirmed:
      return "confirmed " + std::to_string(e.location) + " " + e.time + "\n";
    case LogEntry::Kind::kCheck:
      break;
  }
  return "check " + std::to_string(e.location) + " " + e.time + " " + version + "\n";
}

ParsedLog CheckLog::Parse(std::string_view input) {
  ParsedLog out;
  auto unreadable = [&](std::string why) {
    out.status = ParsedLog::Status::kUnreadable;
    out.error = std::move(why);
    return out;
  };

  if (input.size() >= 2 &&
      ((input[0] == '\xFF' && input[1] == '\xFE') || (input[0] == '\xFE' && input[1] == '\xFF'))) {
    return unreadable("not UTF-8 text (it looks like UTF-16)");
  }
  if (input.find('\0') != std::string_view::npos) {
    return unreadable("not text (it holds NUL bytes)");
  }

  auto lines = text::SplitLines(input, out.ends_with_newline);
  if (lines.empty()) return unreadable("empty file");

  auto magic = text::SplitWords(lines[0]);
  if (magic.size() != 2 || magic[0] != kMagic || !text::ParseInt(magic[1], out.version) ||
      out.version < 1) {
    return unreadable("first line is not 'archipelago-checks <version>'");
  }
  if (out.version > kVersion) {
    return unreadable("format version " + std::to_string(out.version) +
                      " is newer than this mod knows (" + std::to_string(kVersion) + ")");
  }
  if (lines.size() < 2 || !ParseOwner(lines[1], out.owner)) {
    return unreadable("second line is not 'seed <seed> slot <n> name <name>' or 'save <id>'");
  }

  for (size_t i = 2; i < lines.size(); ++i) {
    std::string_view const line = lines[i];
    auto words = text::SplitWords(line);
    if (words.empty() || words[0][0] == '#') continue;

    bool const last_unterminated = i + 1 == lines.size() && !out.ends_with_newline;
    std::string error;
    std::optional<LogEntry> entry;
    if (!text::ValidUtf8(line)) {
      error = "not valid UTF-8";
    } else {
      entry = ParseEntry(line, error);
    }

    if (!entry) {
      out.warnings.push_back("line " + std::to_string(i + 1) + ": " +
                             (last_unterminated ? "incomplete last line ignored (" : "") + error +
                             (last_unterminated ? ")" : "") + ", skipped");
      continue;
    }

    bool duplicate = false;
    for (const auto& e : out.entries) duplicate = duplicate || SameEntry(e, *entry);
    if (!duplicate) out.entries.push_back(std::move(*entry));
  }
  return out;
}

void CheckLog::Swap(CheckLog& other) noexcept {
  auto swap_member = [&]<typename T>(T CheckLog::* member) noexcept {
    static_assert(std::is_nothrow_swappable_v<T>);
    using std::swap;
    swap(this->*member, other.*member);
  };
  swap_member(&CheckLog::path_);
  swap_member(&CheckLog::owner_);
  swap_member(&CheckLog::open_);
  swap_member(&CheckLog::writable_);
  swap_member(&CheckLog::replacement_installed_);
  swap_member(&CheckLog::ends_with_newline_);
  swap_member(&CheckLog::error_);
  swap_member(&CheckLog::entries_);
  swap_member(&CheckLog::unwritten_);
  swap_member(&CheckLog::checks_);
  swap_member(&CheckLog::confirmed_);
  swap_member(&CheckLog::goal_);
  swap_member(&CheckLog::warnings_);
  swap_member(&CheckLog::size_);
  swap_member(&CheckLog::mtime_);
}

CheckLog::OpenResult CheckLog::Open(const fs::path& path, const LogOwner& owner) {
  *this = CheckLog();
  path_ = path;
  owner_ = owner;
  open_ = true;

  std::error_code ec;
  if (!fs::exists(path, ec)) {
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    const auto header = FormatHeader(owner);
    if (text::WriteNewFile(path, header) != text::WriteNewResult::kWritten ||
        !RememberWrittenFile(header.size())) {
      error_ = "can't create " + text::Narrow(path);
      return OpenResult::kFailed;
    }
    writable_ = true;
    return OpenResult::kCreated;
  }

  RememberFileState();
  auto content = text::ReadFile(path);
  if (!content) {
    error_ = "can't read " + text::Narrow(path);
    return OpenResult::kFailed;
  }

  auto parsed = Parse(*content);
  if (!FileUnchanged()) {
    error_ = text::Narrow(path) + " changed while it was being read";
    return OpenResult::kFailed;
  }
  for (auto& w : parsed.warnings) Warn(text::Narrow(path.filename()) + " " + w);
  if (parsed.status == ParsedLog::Status::kUnreadable) {
    error_ = text::Narrow(path) + " is unreadable: " + parsed.error;
    return OpenResult::kUnreadable;
  }
  if (!parsed.owner.SameOwner(owner)) {
    error_ = text::Narrow(path) + " belongs to " +
             (parsed.owner.Unbound()
                  ? "save " + parsed.owner.save_id
                  : "seed " + parsed.owner.seed + " slot " + std::to_string(parsed.owner.slot));
    return OpenResult::kUnreadable;
  }

  if (!owner.Unbound() && parsed.owner.slot_name != owner.slot_name) {
    Warn(text::Narrow(path.filename()) + " names slot '" + parsed.owner.slot_name + "', not '" +
         owner.slot_name + "'");
  }

  for (auto& e : parsed.entries) Remember(e);
  ends_with_newline_ = parsed.ends_with_newline;
  writable_ = true;
  return OpenResult::kOpened;
}

bool CheckLog::Remember(const LogEntry& e) {
  switch (e.kind) {
    case LogEntry::Kind::kCheck:
      if (!checks_.insert(e.location).second) return false;
      break;
    case LogEntry::Kind::kConfirmed:
      if (!confirmed_.insert(e.location).second) return false;
      break;
    case LogEntry::Kind::kGoal:
      if (goal_) return false;
      goal_ = true;
      break;
  }

  entries_.push_back(e);
  return true;
}

bool CheckLog::AppendCheck(int64_t location, std::string_view time, std::string_view mod_version) {
  LogEntry const e{.kind = LogEntry::Kind::kCheck,
                   .location = location,
                   .time = std::string(time),
                   .mod_version = std::string(mod_version)};
  if (!Remember(e)) return false;
  Write({e});
  return true;
}

bool CheckLog::AppendGoal(std::string_view time, std::string_view mod_version) {
  LogEntry const e{.kind = LogEntry::Kind::kGoal,
                   .location = 0,
                   .time = std::string(time),
                   .mod_version = std::string(mod_version)};
  if (!Remember(e)) return false;
  Write({e});
  return true;
}

size_t CheckLog::AppendConfirmed(std::span<const int64_t> locations, std::string_view time) {
  std::vector<LogEntry> added;
  for (auto id : locations) {
    LogEntry e{.kind = LogEntry::Kind::kConfirmed,
               .location = id,
               .time = std::string(time),
               .mod_version = {}};
    if (HasCheck(id) && Remember(e)) added.push_back(std::move(e));
  }

  if (!added.empty()) Write(added);
  return added.size();
}

size_t CheckLog::MergeFrom(const CheckLog& other) {
  std::vector<LogEntry> added;
  for (const auto& e : other.Entries()) {
    if (e.kind != LogEntry::Kind::kConfirmed && Remember(e)) added.push_back(e);
  }
  if (!added.empty()) Write(added, /*replace=*/true);
  return added.size();
}

std::vector<int64_t> CheckLog::Checks() const {
  std::vector<int64_t> out;
  for (const auto& e : entries_) {
    if (e.kind == LogEntry::Kind::kCheck) out.push_back(e.location);
  }
  return out;
}

std::vector<std::string> CheckLog::TakeWarnings() { return std::exchange(warnings_, {}); }

void CheckLog::Warn(std::string message) { warnings_.push_back(std::move(message)); }

bool CheckLog::RetryWrites() { return unwritten_.empty() || Write({}); }

// Entries are already in memory; this puts them on disk, with any that failed before. A failed
// write keeps them as unwritten (said once, not on every retry) until a write succeeds.
bool CheckLog::Write(const std::vector<LogEntry>& entries, bool replace) {
  const bool verify_previous = replacement_installed_ && !unwritten_.empty();
  replacement_installed_ = false;
  if (!open_) return false;
  if (!writable_) {
    Warn("check log not written (" + error_ + "); kept in memory and still sent");
    return false;
  }

  bool const was_failing = !unwritten_.empty();
  unwritten_.insert(unwritten_.end(), entries.begin(), entries.end());

  bool ok = false;
  std::string why;
  const bool changed = !FileUnchanged();
  if (replace || verify_previous || changed) {
    ok = MergeAndRewrite(why, changed);
  } else {
    std::string lines = ends_with_newline_ ? "" : "\n";
    for (const auto& e : unwritten_) lines += FormatEntry(e);
    std::FILE* f = text::OpenFile(path_, "ab");
    ok = (f != nullptr) && text::WriteAll(f, lines);
    if (ok) {
      ends_with_newline_ = true;
      ok = RememberWrittenFile(size_ + lines.size());
      if (!ok) why = path_.string() + " changed while it was being appended";
    } else {
      why = "can't append to " + path_.string() +
            ((f != nullptr) ? "" : " (it is locked or read-only)");
      // A partial append leaves the file changed: the next try merges and rewrites it.
    }
  }

  if (ok) {
    if (was_failing) {
      Warn("wrote " + std::to_string(unwritten_.size()) + " check log entr" +
           (unwritten_.size() == 1 ? "y" : "ies") + " that were waiting to " +
           path_.filename().string());
    }
    unwritten_.clear();
    return true;
  }

  if (!was_failing) {
    Warn(why + "; kept in memory, still sent, and written as soon as the file can be written");
  }
  replacement_installed_ = replacement_installed_ || verify_previous;
  return false;
}

bool CheckLog::FileUnchanged() const {
  std::error_code ec1;
  std::error_code ec2;
  auto size = fs::file_size(path_, ec1);
  auto mtime = fs::last_write_time(path_, ec2);
  return !ec1 && !ec2 && size == size_ && mtime == mtime_;
}

void CheckLog::RememberFileState() {
  std::error_code ec;
  size_ = fs::file_size(path_, ec);
  mtime_ = fs::last_write_time(path_, ec);
}

bool CheckLog::RememberWrittenFile(uintmax_t expected_size) {
  const auto state = text::ReadFileState(path_);
  if (!state || !state->exists || state->size != expected_size) return false;
  size_ = state->size;
  mtime_ = state->modified;
  return true;
}

// Keep everything on disk and add what we know that it lacks before replacing it.
bool CheckLog::MergeAndRewrite(std::string& why, bool changed) {
  const auto expected = text::ReadFileState(path_);
  if (!expected) {
    why = "can't inspect " + path_.string() + " to merge it";
    return false;
  }

  std::string content;
  ParsedLog parsed;
  if (expected->exists) {
    auto read = text::ReadFile(path_);
    if (!read) {
      why = "can't read " + path_.string() + " to merge it";
      return false;
    }
    content = std::move(*read);
    parsed = Parse(content);
    if (parsed.status == ParsedLog::Status::kUnreadable || !parsed.owner.SameOwner(owner_)) {
      writable_ = false;
      error_ = path_.string() + " was changed outside the game and is now unreadable" +
               (parsed.error.empty() ? "" : ": " + parsed.error);
      Warn(error_ + "; it is left alone, and checks are kept in memory and still sent");
      return false;
    }
  } else {
    content = FormatHeader(owner_);
  }
  if (!content.empty() && content.back() != '\n') content += '\n';

  for (const auto& e : parsed.entries) Remember(e);  // added by hand, or by another copy

  int restored = 0;
  for (const auto& m : entries_) {
    bool present = false;
    for (const auto& e : parsed.entries) present = present || SameEntry(m, e);
    if (!present) {
      content += FormatEntry(m);
      ++restored;
    }
  }

  const auto replacement = text::ReplaceFileContents(path_, content, why, expected);
  if (!replacement) return false;
  replacement_installed_ = true;
  size_ = replacement->size;
  mtime_ = replacement->modified;
  if (!FileUnchanged()) {
    why = path_.string() + " changed during replacement";
    return false;
  }
  ends_with_newline_ = true;
  if (changed) {
    Warn(path_.filename().string() + " was changed outside the game; rewrote it with " +
         std::to_string(restored) + " entr" + (restored == 1 ? "y" : "ies") + " it was missing");
  }
  return true;
}

}  // namespace gml::archipelago
