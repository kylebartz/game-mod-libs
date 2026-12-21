// The check log: every check a slot has made, in a plain text file beside the game's saves.
// See DESIGN.md ("The check log file") for the format and the rules this follows.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace apc {

// The slot a log belongs to (its second line).
struct LogBinding {
  std::string seed;
  int slot = -1;
  std::string slot_name;
};

struct LogEntry {
  enum class Kind { Check, Goal };
  Kind kind = Kind::Check;
  int64_t location = 0;  // checks only
  std::string time;      // UTC, YYYY-MM-DDTHH:MM:SSZ
  std::string mod_version;
};

// The result of reading a log's text. Pure: no file access.
struct ParsedLog {
  enum class Status {
    Ok,
    Unreadable,  // not text, not a check log, or a newer format: never write to it
  };
  Status status = Status::Ok;
  std::string error;  // why it is unreadable
  int version = 0;
  LogBinding binding;
  std::vector<LogEntry> entries;  // unique per check location; at most one goal
  std::vector<std::string> warnings;
  bool ends_with_newline = true;
};

class CheckLog {
 public:
  static constexpr int kVersion = 1;

  // checks-<seed>-<slot>.txt, with the seed made safe for any file system.
  static std::string file_name(std::string_view seed, int slot);

  static ParsedLog parse(std::string_view text);
  static std::string format_header(const LogBinding& binding);
  static std::string format_entry(const LogEntry& entry);
  // The current time as the log writes it.
  static std::string now_utc();

  enum class OpenResult {
    Created,     // there was no file; a new one with the header was written
    Opened,      // read an existing file
    Unreadable,  // the file exists but can't be used (see error()): it is never written to
    Failed,      // couldn't create or read the file (see error())
  };

  // Opens the log at `path` for `binding`, creating it (and its directory) if missing. A file
  // naming another seed or slot is Unreadable.
  OpenResult open(const std::filesystem::path& path, const LogBinding& binding);

  // Appends a check (or the goal) and flushes it to disk. Returns false if it was already logged
  // (nothing is written). Kept in memory either way, so it is never forgotten this session, even
  // if writing fails (see writable() and take_warnings()).
  bool append_check(int64_t location, std::string_view time, std::string_view mod_version);
  bool append_goal(std::string_view time, std::string_view mod_version);

  bool has_check(int64_t location) const { return checks_.count(location) != 0; }
  bool has_goal() const { return goal_.has_value(); }
  const std::vector<LogEntry>& entries() const { return entries_; }
  std::vector<int64_t> checks() const;

  bool is_open() const { return open_; }
  bool writable() const { return open_ && writable_; }
  const std::string& error() const { return error_; }
  const std::filesystem::path& path() const { return path_; }

  // Warnings since the last call (skipped lines, a file changed under us, failed writes).
  std::vector<std::string> take_warnings();

 private:
  bool append(const LogEntry& entry);
  bool file_unchanged() const;
  bool merge_and_rewrite();
  void remember_file_state();
  void warn(std::string text);

  std::filesystem::path path_;
  LogBinding binding_;
  bool open_ = false;
  bool writable_ = false;
  bool ends_with_newline_ = true;
  std::string error_;
  std::vector<LogEntry> entries_;
  std::set<int64_t> checks_;
  std::optional<LogEntry> goal_;
  std::vector<std::string> warnings_;
  // What the file looked like after our last write.
  std::uintmax_t size_ = 0;
  std::filesystem::file_time_type mtime_{};
};

}  // namespace apc
