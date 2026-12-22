// The check log: every check a slot (or a save not bound to a slot yet) has made, in a plain text
// file beside the game's saves. See SPEC.md ("The check log file") for the format and rules.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gml::archipelago {

// Whose log it is (its second line): a slot, or a save that isn't bound to one yet.
struct LogOwner {
  std::string seed;  // empty: an unbound save's log
  int slot = -1;
  std::string slot_name;
  std::string save_id;  // unbound logs only

  bool unbound() const { return seed.empty(); }
  bool same_owner(const LogOwner& o) const {
    return unbound() ? o.unbound() && save_id == o.save_id
                     : !o.unbound() && seed == o.seed && slot == o.slot;
  }
};

struct LogEntry {
  enum class Kind {
    Check,      // the mod detected a check
    Goal,       // the mod detected the goal
    Confirmed,  // the server has the check (from checked_locations)
  };
  Kind kind = Kind::Check;
  int64_t location = 0;     // Check and Confirmed
  std::string time;         // UTC, YYYY-MM-DDTHH:MM:SSZ
  std::string mod_version;  // Check and Goal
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
  LogOwner owner;
  std::vector<LogEntry> entries;  // at most one per (kind, location)
  std::vector<std::string> warnings;
  bool ends_with_newline = true;
};

class CheckLog {
 public:
  static constexpr int kVersion = 1;

  // slot-<seed>-<slot>.checks and unbound-<save id>.checks, safe for any file system.
  static std::string slot_file_name(std::string_view seed, int slot);
  static std::string unbound_file_name(std::string_view save_id);
  // What an unbound log is renamed to once merged into its slot's log.
  static std::string merged_file_name(std::string_view save_id, std::string_view seed, int slot);

  static ParsedLog parse(std::string_view text);
  static std::string format_header(const LogOwner& owner);
  static std::string format_entry(const LogEntry& entry);

  enum class OpenResult {
    Created,     // there was no file; a new one with the header was written
    Opened,      // read an existing file
    Unreadable,  // the file exists but can't be used (see error()): it is never written to
    Failed,      // couldn't create or read the file (see error())
  };

  // Opens the log at `path` for `owner`, creating it (and its folder) if missing. A file naming
  // another owner is Unreadable.
  OpenResult open(const std::filesystem::path& path, const LogOwner& owner);

  // Appends a check (or the goal) and flushes it to disk. Returns false if it was already logged
  // (nothing is written). Kept in memory either way, so it is never forgotten while the log is
  // open, even if writing fails (see writable() and take_warnings()).
  bool append_check(int64_t location, std::string_view time, std::string_view mod_version);
  bool append_goal(std::string_view time, std::string_view mod_version);
  // Records the server's confirmation of logged checks, in one write. Returns how many were new.
  size_t append_confirmed(std::span<const int64_t> locations, std::string_view time);
  // Adds the checks and goal of another log (an unbound save's) that this one lacks, in one
  // write. Returns how many were added.
  size_t merge_from(const CheckLog& other);

  bool has_check(int64_t location) const { return checks_.count(location) != 0; }
  bool confirmed(int64_t location) const { return confirmed_.count(location) != 0; }
  bool has_goal() const { return goal_; }
  const std::vector<LogEntry>& entries() const { return entries_; }
  std::vector<int64_t> checks() const;  // in the order they were made

  bool is_open() const { return open_; }
  bool writable() const { return open_ && writable_; }
  const std::string& error() const { return error_; }
  const std::filesystem::path& path() const { return path_; }
  const LogOwner& owner() const { return owner_; }

  // Entries that couldn't be written yet (the file was locked, the disk full, ...). They are kept
  // in memory, written with the next write, and retry_writes() tries again on its own.
  size_t unwritten() const { return unwritten_.size(); }
  bool retry_writes();  // true if nothing is left unwritten

  // Warnings since the last call (skipped lines, a file changed under us, failed writes).
  std::vector<std::string> take_warnings();

 private:
  bool remember(const LogEntry& entry);  // false if already known
  bool write(const std::vector<LogEntry>& entries);
  bool file_unchanged() const;
  bool merge_and_rewrite(std::string& why);
  void remember_file_state();
  void warn(std::string text);

  std::filesystem::path path_;
  LogOwner owner_;
  bool open_ = false;
  bool writable_ = false;
  bool ends_with_newline_ = true;
  std::string error_;
  std::vector<LogEntry> entries_;
  std::vector<LogEntry> unwritten_;  // remembered, not on disk yet (a write failed)
  std::set<int64_t> checks_, confirmed_;
  bool goal_ = false;
  std::vector<std::string> warnings_;
  // What the file looked like after our last write.
  std::uintmax_t size_ = 0;
  std::filesystem::file_time_type mtime_{};
};

}  // namespace gml::archipelago
