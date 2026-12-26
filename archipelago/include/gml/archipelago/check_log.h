// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// The check log: every check a slot (or a save not bound to a slot yet) has made, in a plain text
// file beside the game's saves. See SPEC.md ("The check log file") for the format and rules.
#ifndef ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_CHECK_LOG_H_
#define ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_CHECK_LOG_H_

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

  [[nodiscard]] bool Unbound() const { return seed.empty(); }
  [[nodiscard]] bool SameOwner(const LogOwner& o) const {
    return Unbound() ? o.Unbound() && save_id == o.save_id
                     : !o.Unbound() && seed == o.seed && slot == o.slot;
  }
};

struct LogEntry {
  enum class Kind : uint8_t {
    kCheck,      // the mod detected a check
    kGoal,       // the mod detected the goal
    kConfirmed,  // the server has the check (from checked_locations)
  };
  Kind kind = Kind::kCheck;
  int64_t location = 0;     // Check and Confirmed
  std::string time;         // UTC, YYYY-MM-DDTHH:MM:SSZ
  std::string mod_version;  // Check and Goal
};

// The result of reading a log's text. Pure: no file access.
struct ParsedLog {
  enum class Status : uint8_t {
    kOk,
    kUnreadable,  // not text, not a check log, or a newer format: never write to it
  };
  Status status = Status::kOk;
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
  static std::string SlotFileName(std::string_view seed, int slot);
  static std::string UnboundFileName(std::string_view save_id);
  // What an unbound log is renamed to once merged into its slot's log.
  static std::string MergedFileName(std::string_view save_id, std::string_view seed, int slot);

  static ParsedLog Parse(std::string_view input);
  static std::string FormatHeader(const LogOwner& owner);
  static std::string FormatEntry(const LogEntry& entry);

  enum class OpenResult : uint8_t {
    kCreated,     // there was no file; a new one with the header was written
    kOpened,      // read an existing file
    kUnreadable,  // the file exists but can't be used (see Error()): it is never written to
    kFailed,      // couldn't create or read the file (see Error())
  };

  void Swap(CheckLog& other) noexcept;

  // Opens the log at `path` for `owner`, creating it (and its folder) if missing. A file naming
  // another owner is Unreadable.
  OpenResult Open(const std::filesystem::path& path, const LogOwner& owner);

  // Appends a check (or the goal) and flushes it to disk. Returns false if it was already logged
  // (nothing is written). Kept in memory either way, so it is never forgotten while the log is
  // open, even if writing fails (see Writable() and TakeWarnings()).
  bool AppendCheck(int64_t location, std::string_view time, std::string_view mod_version);
  bool AppendGoal(std::string_view time, std::string_view mod_version);
  // Records the server's confirmation of logged checks, in one write. Returns how many were new.
  size_t AppendConfirmed(std::span<const int64_t> locations, std::string_view time);
  // Adds the checks and goal of another log (an unbound save's) that this one lacks, in one
  // replacement of the destination file. Returns how many were added in memory.
  size_t MergeFrom(const CheckLog& other);

  [[nodiscard]] bool HasCheck(int64_t location) const { return checks_.contains(location); }
  [[nodiscard]] bool Confirmed(int64_t location) const { return confirmed_.contains(location); }
  [[nodiscard]] bool HasGoal() const { return goal_; }
  [[nodiscard]] const std::vector<LogEntry>& Entries() const { return entries_; }
  [[nodiscard]] std::vector<int64_t> Checks() const;  // in the order they were made

  [[nodiscard]] bool IsOpen() const { return open_; }
  [[nodiscard]] bool Writable() const { return open_ && writable_; }
  [[nodiscard]] const std::string& Error() const { return error_; }
  [[nodiscard]] const std::filesystem::path& Path() const { return path_; }
  [[nodiscard]] const LogOwner& Owner() const { return owner_; }
  // Whether the file still has the size and timestamp of the last successful read or write.
  [[nodiscard]] bool FileUnchanged() const;
  // Whether the last write installed a replacement, even if verification then failed.
  [[nodiscard]] bool ReplacementInstalled() const { return replacement_installed_; }

  // Entries that couldn't be written yet (the file was locked, the disk full, ...). They are kept
  // in memory, written with the next write, and RetryWrites() tries again on its own.
  [[nodiscard]] size_t Unwritten() const { return unwritten_.size(); }
  bool RetryWrites();  // true if nothing is left unwritten

  // Warnings since the last call (skipped lines, a file changed under us, failed writes).
  std::vector<std::string> TakeWarnings();

 private:
  bool Remember(const LogEntry& entry);  // false if already known
  bool Write(const std::vector<LogEntry>& entries, bool replace = false);
  bool MergeAndRewrite(std::string& why, bool changed);
  void RememberFileState();
  [[nodiscard]] bool RememberWrittenFile(uintmax_t expected_size);
  void Warn(std::string message);

  std::filesystem::path path_;
  LogOwner owner_;
  bool open_ = false;
  bool writable_ = false;
  bool replacement_installed_ = false;
  bool ends_with_newline_ = true;
  std::string error_;
  std::vector<LogEntry> entries_;
  std::vector<LogEntry> unwritten_;  // remembered, not on disk yet (a write failed)
  std::set<int64_t> checks_, confirmed_;
  bool goal_ = false;
  std::vector<std::string> warnings_;
  // What the file looked like after our last write.
  uintmax_t size_ = 0;
  std::filesystem::file_time_type mtime_;
};

}  // namespace gml::archipelago

#endif  // ARCHIPELAGO_INCLUDE_GML_ARCHIPELAGO_CHECK_LOG_H_
