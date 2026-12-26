// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

#include "gml/archipelago/check_log.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "doctest/doctest.h"

#include "gml/archipelago/text.h"

namespace fs = std::filesystem;
using gml::archipelago::CheckLog;
using gml::archipelago::LogOwner;
using gml::archipelago::ParsedLog;

namespace {

const LogOwner kBinding{.seed = "38274619283746", .slot = 2, .slot_name = "Player", .save_id = {}};
const char* const kHeader = "archipelago-checks 1\nseed 38274619283746 slot 2 name Player\n";

fs::path TempFile(const char* name) {
  static std::atomic<int> n{0};
  auto dir = fs::temp_directory_path() /
             ("gml-archipelago-test-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
              std::to_string(n++));
  fs::create_directories(dir);
  return dir / name;
}

std::string Read(const fs::path& p) {
  std::ifstream const in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void Write(const fs::path& p, const std::string& text) {
  std::ofstream(p, std::ios::binary) << text;
}

// Make sure a rewrite is seen as a change even on file systems with coarse timestamps.
void TouchLater(const fs::path& p) {
  fs::last_write_time(p, fs::last_write_time(p) + std::chrono::seconds(5));
}

}  // namespace

TEST_CASE("log_open_rejects_an_unreadable_path") {
  const auto path = TempFile("directory.checks");
  REQUIRE(fs::create_directory(path));
  CheckLog log;
  CHECK(log.Open(path, kBinding) == CheckLog::OpenResult::kFailed);
  CHECK_FALSE(log.Writable());
  CHECK(fs::is_directory(path));
}

TEST_CASE("log_replacement_keeps_a_file_linked_from_the_temporary_path") {
  const auto destination = TempFile("slot.checks");
  const auto other = destination.parent_path() / "other.checks";
  auto temporary = destination;
  temporary += ".tmp";
  Write(destination, "existing destination");
  Write(other, "existing other log");
  fs::create_hard_link(other, temporary);

  std::string error;
  REQUIRE(gml::archipelago::text::ReplaceFileContents(destination, "replacement", error));
  CHECK_EQ(Read(destination), "replacement");
  CHECK_EQ(Read(other), "existing other log");
  CHECK_EQ(Read(temporary), "existing other log");
}

TEST_CASE("log_creates_file_with_header") {
  auto path = TempFile("checks.txt");
  CheckLog log;
  CHECK(log.Open(path, kBinding) == CheckLog::OpenResult::kCreated);
  CHECK(Read(path) == kHeader);
  CHECK(log.Writable());
}

TEST_CASE("log_rejects_a_wrong_owner_at_a_unicode_path") {
  const auto path = TempFile("x").parent_path() / u8"\u96EA.checks";
  Write(path, kHeader);
  const LogOwner save{.seed = {}, .slot = -1, .slot_name = {}, .save_id = "0123abcd"};
  CheckLog log;
  CHECK(log.Open(path, save) == CheckLog::OpenResult::kUnreadable);
  CHECK(log.Error().ends_with("\xE9\x9B\xAA.checks belongs to seed 38274619283746 slot 2"));
  CHECK_FALSE(log.Writable());
  CHECK_EQ(Read(path), kHeader);
}

#ifdef _WIN32
TEST_CASE("log_reports_failed_creation_when_the_path_is_not_valid_unicode") {
  const auto parent = TempFile("file");
  Write(parent, "existing file");
  const auto path = parent / L"\xD800.checks";

  CheckLog log;
  CHECK(log.Open(path, kBinding) == CheckLog::OpenResult::kFailed);
  CHECK(log.Error().ends_with("<path unavailable as UTF-8>"));
  CHECK_FALSE(log.Writable());
  CHECK_EQ(Read(parent), "existing file");
}

TEST_CASE("log_failed_replacement_at_a_unicode_path_removes_only_its_temporary") {
  const auto dir = TempFile("x").parent_path();
  const auto destination = dir / u8"\u96EA.checks";
  const auto occupied = dir / u8"\u96EA.checks.tmp";
  Write(destination, kHeader);
  Write(occupied, "occupied");
  CheckLog log;
  REQUIRE(log.Open(destination, kBinding) == CheckLog::OpenResult::kOpened);

  const auto unbound_path = TempFile("unbound-0123abcd.checks");
  const LogOwner save{.seed = {}, .slot = -1, .slot_name = {}, .save_id = "0123abcd"};
  Write(unbound_path, "archipelago-checks 1\nsave 0123abcd\ncheck 5 2026-12-21T18:00:01Z 0.3.0\n");
  CheckLog unbound;
  REQUIRE(unbound.Open(unbound_path, save) == CheckLog::OpenResult::kOpened);

  {
    // Permit reading for the merge but deny the delete access needed to replace the log.
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew
    auto* const handle =
        CreateFileW(destination.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(handle != INVALID_HANDLE_VALUE);
    const std::unique_ptr<void, decltype(&CloseHandle)> lock(handle, &CloseHandle);
    CHECK_EQ(log.MergeFrom(unbound), 1);
  }
  CHECK(log.HasCheck(5));
  CHECK_EQ(log.Unwritten(), 1);
  CHECK_EQ(Read(destination), kHeader);
  CHECK_EQ(Read(occupied), "occupied");
  CHECK_EQ(std::distance(fs::directory_iterator(dir), fs::directory_iterator{}), 2);
  const auto warnings = log.TakeWarnings();
  REQUIRE_EQ(warnings.size(), 1);
  CHECK(warnings.front().starts_with("can't replace "));
  CHECK(warnings.front().find("\xE9\x9B\xAA.checks") != std::string::npos);
}
#endif

TEST_CASE("log_appends_and_reloads") {
  auto path = TempFile("checks.txt");
  {
    CheckLog log;
    log.Open(path, kBinding);
    CHECK(log.AppendCheck(5900012, "2026-12-21T18:04:11Z", "0.3.0"));
    CHECK(log.AppendCheck(5900013, "2026-12-21T18:05:00Z", "0.3.0"));
    CHECK(!log.AppendCheck(5900012, "2026-12-21T18:06:00Z", "0.3.0"));  // already logged
    CHECK(log.AppendGoal("2026-12-21T19:30:00Z", "0.3.0"));
    CHECK(!log.AppendGoal("2026-12-21T19:31:00Z", "0.3.0"));
    CHECK(log.TakeWarnings().empty());
  }

  CHECK(Read(path) == std::string(kHeader) +
                          "check 5900012 2026-12-21T18:04:11Z 0.3.0\n"
                          "check 5900013 2026-12-21T18:05:00Z 0.3.0\n"
                          "goal 2026-12-21T19:30:00Z 0.3.0\n");

  CheckLog again;
  CHECK(again.Open(path, kBinding) == CheckLog::OpenResult::kOpened);
  CHECK_EQ(again.Entries().size(), 3);
  CHECK(again.HasCheck(5900012));
  CHECK(again.HasCheck(5900013));
  CHECK(again.HasGoal());
  CHECK(again.Checks() == (std::vector<int64_t>{5900012, 5900013}));
}

TEST_CASE("log_parse_ignores_torn_last_line") {
  auto parsed = CheckLog::Parse(std::string(kHeader) +
                                "check 5900012 2026-12-21T18:04:11Z 0.3.0\n"
                                "check 59000");

  CHECK(parsed.status == ParsedLog::Status::kOk);
  CHECK_EQ(parsed.entries.size(), 1);
  CHECK_EQ(parsed.warnings.size(), 1);
  CHECK(parsed.warnings[0].find("line 4") != std::string::npos);
  CHECK(!parsed.ends_with_newline);
}

TEST_CASE("log_parse_accepts_complete_unterminated_last_line") {
  // Notepad saves without a final line ending
  auto parsed = CheckLog::Parse(std::string(kHeader) + "check 5900012 2026-12-21T18:04:11Z 0.3.0");
  CHECK_EQ(parsed.entries.size(), 1);
  CHECK(parsed.warnings.empty());
}

TEST_CASE("log_append_after_torn_line_ends_it_first") {
  auto path = TempFile("checks.txt");
  Write(path, std::string(kHeader) + "check 5900012 2026-12-21T18:04:11Z 0.3.0\ncheck 59");
  CheckLog log;
  CHECK(log.Open(path, kBinding) == CheckLog::OpenResult::kOpened);
  CHECK_EQ(log.TakeWarnings().size(), 1);

  log.AppendCheck(5900099, "2026-12-21T18:10:00Z", "0.3.1");

  auto parsed = CheckLog::Parse(Read(path));
  CHECK_EQ(parsed.entries.size(), 2);
  CHECK_EQ(parsed.entries.back().location, 5900099);
  CHECK_EQ(parsed.entries.back().mod_version, "0.3.1");
  CHECK_EQ(parsed.warnings.size(), 1);  // the torn "check 59" stays, skipped
}

TEST_CASE("log_version_header") {
  CHECK(CheckLog::Parse("archipelago-checks 2\nseed 1 slot 1 name P\n").status ==
        ParsedLog::Status::kUnreadable);
  CHECK(CheckLog::Parse("archipelago-checks x\nseed 1 slot 1 name P\n").status ==
        ParsedLog::Status::kUnreadable);
  CHECK(CheckLog::Parse("check 1 2026-12-21T18:04:11Z 1\n").status ==
        ParsedLog::Status::kUnreadable);
  CHECK(CheckLog::Parse("archipelago-checks 1\n").status == ParsedLog::Status::kUnreadable);

  auto ok = CheckLog::Parse(kHeader);
  CHECK(ok.status == ParsedLog::Status::kOk);
  CHECK_EQ(ok.version, 1);
  CHECK(
      (ok.owner.seed == "38274619283746" && ok.owner.slot == 2 && ok.owner.slot_name == "Player"));
}

TEST_CASE("log_newer_version_is_never_written") {
  auto path = TempFile("checks.txt");
  std::string const text =
      "archipelago-checks 2\nseed 38274619283746 slot 2 name Player\nnew stuff\n";
  Write(path, text);

  CheckLog log;
  CHECK(log.Open(path, kBinding) == CheckLog::OpenResult::kUnreadable);
  CHECK(!log.Writable());

  log.AppendCheck(5, "2026-12-21T18:04:11Z", "0.3.0");
  CHECK(log.HasCheck(5));  // kept in memory
  CHECK(Read(path) == text);
  CHECK(!log.TakeWarnings().empty());
}

TEST_CASE("log_accepts_bom_and_crlf") {
  auto parsed = CheckLog::Parse(
      "\xEF\xBB\xBF"
      "archipelago-checks 1\r\nseed 38274619283746 slot 2 name Player\r\n"
      "check 5900012 2026-12-21T18:04:11Z 0.3.0\r\n");

  CHECK(parsed.status == ParsedLog::Status::kOk);
  CHECK_EQ(parsed.owner.slot_name, "Player");
  CHECK((parsed.entries.size() == 1 && parsed.entries[0].mod_version == "0.3.0"));
  CHECK(parsed.warnings.empty());
}

TEST_CASE("log_skips_malformed_lines_with_line_numbers") {
  auto parsed = CheckLog::Parse(std::string(kHeader) +
                                "check 5900012 2026-12-21T18:04:11Z 0.3.0\n"
                                "\n"
                                "# a comment\n"
                                "check twelve 2026-12-21T18:04:11Z 0.3.0\n"
                                "check 5900013 yesterday 0.3.0\n"
                                "chek 5900014 2026-12-21T18:04:11Z 0.3.0\n"
                                "check 5900015 2026-12-21T18:04:11Z\n"
                                "check 5900016 2026-12-21T18:04:11Z \xC3\n"
                                "check 5900017 2026-12-21T18:04:11Z 0.4.0 extra fields\n");

  CHECK(parsed.status == ParsedLog::Status::kOk);
  CHECK_EQ(parsed.entries.size(), 2);
  CHECK_EQ(parsed.entries[1].location, 5900017);
  CHECK_EQ(parsed.warnings.size(), 5);
  const std::array lines = {"line 6:", "line 7:", "line 8:", "line 9:", "line 10:"};
  for (size_t i = 0; i < 5 && i < parsed.warnings.size(); ++i) {
    CHECK_EQ(parsed.warnings[i].rfind(lines.at(i), 0), 0);
  }
}

TEST_CASE("log_utf16_is_unreadable_and_kept") {
  auto path = TempFile("checks.txt");
  std::string utf16 = "\xFF\xFE";
  for (char const c : std::string(kHeader)) utf16 += std::string{c, '\0'};
  Write(path, utf16);

  CheckLog log;
  CHECK(log.Open(path, kBinding) == CheckLog::OpenResult::kUnreadable);
  CHECK(log.Error().find("UTF-16") != std::string::npos);

  log.AppendCheck(5, "2026-12-21T18:04:11Z", "0.3.0");
  CHECK(Read(path) == utf16);

  // NUL bytes without a BOM too
  CHECK(CheckLog::Parse(std::string_view("archipelago-checks 1\0\n", 22)).status ==
        ParsedLog::Status::kUnreadable);
}

TEST_CASE("log_for_another_slot_is_unreadable") {
  auto path = TempFile("checks.txt");
  Write(path, "archipelago-checks 1\nseed 999 slot 2 name Player\n");
  CheckLog log;
  CHECK(log.Open(path, kBinding) == CheckLog::OpenResult::kUnreadable);
  CHECK(!log.Writable());
}

TEST_CASE("log_escapes_names_and_seeds") {
  LogOwner const b{
      .seed = "seed with space", .slot = 3, .slot_name = "Name 100% \"odd\" Ä", .save_id = {}};
  std::string const header = CheckLog::FormatHeader(b);
  CHECK_EQ(header,
           "archipelago-checks 1\nseed seed%20with%20space slot 3 name Name 100%25 "
           "\"odd\" \xC3\x84\n");

  auto parsed = CheckLog::Parse(header);
  CHECK((parsed.owner.seed == b.seed && parsed.owner.slot_name == b.slot_name));

  LogOwner const edge{.seed = "1", .slot = 1, .slot_name = " spaced ", .save_id = {}};
  CHECK_EQ(CheckLog::Parse(CheckLog::FormatHeader(edge)).owner.slot_name, " spaced ");

  CHECK_EQ(CheckLog::SlotFileName("38274619283746", 2), "slot-38274619283746-2.checks");
  CHECK_EQ(CheckLog::SlotFileName("a/b:c", 1), "slot-a%2Fb%3Ac-1.checks");
  CHECK_EQ(CheckLog::UnboundFileName("0123abcd"), "unbound-0123abcd.checks");
  CHECK_EQ(CheckLog::MergedFileName("0123abcd", "99", 2), "merged-0123abcd-into-99-2.checks");
}

TEST_CASE("log_restores_checks_when_overwritten_by_an_older_copy") {
  auto path = TempFile("checks.txt");
  CheckLog log;
  log.Open(path, kBinding);
  log.AppendCheck(1, "2026-12-21T18:00:01Z", "0.3.0");

  std::string const older = Read(path);  // an editor opened it here
  log.AppendCheck(2, "2026-12-21T18:00:02Z", "0.3.0");
  // ... and saves its older copy with a note added by hand
  Write(path, older + "# my note\nsomething unknown\n");
  TouchLater(path);

  log.AppendCheck(3, "2026-12-21T18:00:03Z", "0.3.0");

  auto warnings = log.TakeWarnings();
  CHECK((warnings.size() == 1 && warnings[0].find("changed outside") != std::string::npos));
  auto text = Read(path);
  CHECK(text.find("# my note\nsomething unknown\n") != std::string::npos);  // kept as is
  auto parsed = CheckLog::Parse(text);
  CHECK_EQ(parsed.entries.size(), 3);
  CHECK(log.Checks() == (std::vector<int64_t>{1, 2, 3}));
  CHECK(!fs::exists(path.string() + ".tmp"));

  // and appends continue normally afterwards
  log.AppendCheck(4, "2026-12-21T18:00:04Z", "0.3.0");
  CHECK(log.TakeWarnings().empty());
  CHECK_EQ(CheckLog::Parse(Read(path)).entries.size(), 4);
}

TEST_CASE("log_restores_removed_lines_and_takes_added_ones") {
  auto path = TempFile("checks.txt");
  CheckLog log;
  log.Open(path, kBinding);
  log.AppendCheck(1, "2026-12-21T18:00:01Z", "0.3.0");
  log.AppendCheck(2, "2026-12-21T18:00:02Z", "0.3.0");

  Write(path, std::string(kHeader) + "check 7 2026-12-21T18:00:07Z 0.2.0\n");  // 1, 2 removed
  TouchLater(path);

  log.AppendGoal("2026-12-21T18:00:09Z", "0.3.0");

  CHECK(log.HasCheck(7));
  auto parsed = CheckLog::Parse(Read(path));
  CHECK_EQ(parsed.entries.size(), 4);
  CHECK_EQ(parsed.entries[0].location, 7);
}

TEST_CASE("log_recreates_a_deleted_file") {
  auto path = TempFile("checks.txt");
  CheckLog log;
  log.Open(path, kBinding);
  log.AppendCheck(1, "2026-12-21T18:00:01Z", "0.3.0");

  fs::remove(path);
  log.AppendCheck(2, "2026-12-21T18:00:02Z", "0.3.0");

  CHECK(Read(path) == std::string(kHeader) +
                          "check 1 2026-12-21T18:00:01Z 0.3.0\n"
                          "check 2 2026-12-21T18:00:02Z 0.3.0\n");
}

TEST_CASE("log_stops_writing_when_changed_to_unreadable") {
  auto path = TempFile("checks.txt");
  CheckLog log;
  log.Open(path, kBinding);

  Write(path, "not a check log\n");
  TouchLater(path);

  log.AppendCheck(1, "2026-12-21T18:00:01Z", "0.3.0");

  CHECK_EQ(Read(path), "not a check log\n");
  CHECK((!log.Writable() && log.HasCheck(1)));
}

TEST_CASE("log_now_utc_is_parseable") {
  auto line = std::string(kHeader) + "goal " + gml::archipelago::text::NowUtc() + " 1\n";
  CHECK_EQ(CheckLog::Parse(line).entries.size(), 1);
}

TEST_CASE("log_records_confirmations_once") {
  auto path = TempFile("slot.checks");
  {
    CheckLog log;
    log.Open(path, kBinding);
    log.AppendCheck(1, "2026-12-21T18:00:01Z", "0.3.0");
    log.AppendCheck(2, "2026-12-21T18:00:02Z", "0.3.0");
    std::vector<int64_t> server{1, 2, 99};  // 99: not ours (a co-op check), not recorded
    CHECK_EQ(log.AppendConfirmed(server, "2026-12-21T18:00:05Z"), 2);
    CHECK_EQ(log.AppendConfirmed(server, "2026-12-21T18:00:06Z"), 0);
  }

  CHECK(Read(path) == std::string(kHeader) +
                          "check 1 2026-12-21T18:00:01Z 0.3.0\n"
                          "check 2 2026-12-21T18:00:02Z 0.3.0\n"
                          "confirmed 1 2026-12-21T18:00:05Z\n"
                          "confirmed 2 2026-12-21T18:00:05Z\n");

  CheckLog again;
  again.Open(path, kBinding);
  CHECK((again.Confirmed(1) && again.Confirmed(2) && !again.Confirmed(99)));
  CHECK(again.Checks() == (std::vector<int64_t>{1, 2}));
}

TEST_CASE("log_unbound_header_and_merge") {
  auto dir = TempFile("x").parent_path();
  LogOwner const save{.seed = {}, .slot = -1, .slot_name = {}, .save_id = "0123abcd"};
  CheckLog unbound;
  CHECK(unbound.Open(dir / CheckLog::UnboundFileName("0123abcd"), save) ==
        CheckLog::OpenResult::kCreated);
  unbound.AppendCheck(5, "2026-12-21T18:00:01Z", "0.3.0");
  unbound.AppendCheck(6, "2026-12-21T18:00:02Z", "0.3.0");
  unbound.AppendGoal("2026-12-21T18:00:03Z", "0.3.0");

  CHECK_EQ(Read(unbound.Path()),
           "archipelago-checks 1\nsave 0123abcd\n"
           "check 5 2026-12-21T18:00:01Z 0.3.0\ncheck 6 2026-12-21T18:00:02Z 0.3.0\n"
           "goal 2026-12-21T18:00:03Z 0.3.0\n");
  // the same file is not another save's, nor a slot's
  CheckLog other;
  CHECK(other.Open(unbound.Path(), LogOwner{{}, -1, {}, "ffff"}) ==
        CheckLog::OpenResult::kUnreadable);
  CHECK(other.Open(unbound.Path(), kBinding) == CheckLog::OpenResult::kUnreadable);

  CheckLog slot;
  slot.Open(dir / "slot.checks", kBinding);
  slot.AppendCheck(6, "2026-12-21T17:00:00Z", "0.2.0");  // already in the slot's log

  CHECK_EQ(slot.MergeFrom(unbound), 2);  // 5 and the goal
  CHECK((slot.Checks() == (std::vector<int64_t>{6, 5}) && slot.HasGoal()));
  auto parsed = CheckLog::Parse(Read(slot.Path()));
  CHECK_EQ(parsed.entries.size(), 3);
  CHECK_EQ(parsed.entries[0].time, "2026-12-21T17:00:00Z");  // the slot's own entry stays
}

TEST_CASE("log_creates_and_reopens_an_unbound_file_at_a_unicode_path") {
  const auto dir = TempFile("x").parent_path() / u8"\u96EA";
  const auto path = dir / "unbound-0123abcd.checks";
  const LogOwner save{.seed = {}, .slot = -1, .slot_name = {}, .save_id = "0123abcd"};
  CheckLog log;
  REQUIRE(log.Open(path, save) == CheckLog::OpenResult::kCreated);
  CHECK(log.AppendCheck(5, "2026-12-21T18:00:01Z", "0.3.0"));

  CheckLog reopened;
  REQUIRE(reopened.Open(path, save) == CheckLog::OpenResult::kOpened);
  CHECK(reopened.HasCheck(5));
}

#ifdef _WIN32
TEST_CASE("log_creates_an_unbound_file_when_crt_streams_are_exhausted") {
  const auto path = TempFile("unbound-0123abcd.checks");
  const LogOwner save{.seed = {}, .slot = -1, .slot_name = {}, .save_id = "0123abcd"};
  {
    std::vector<std::unique_ptr<std::FILE, int (*)(std::FILE*)>> streams;
    // _getmaxstdio bounds the number of stream slots in this process.
    // https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/getmaxstdio
    for (int i = 0; i < _getmaxstdio(); ++i) {
      std::unique_ptr<std::FILE, int (*)(std::FILE*)> stream(
          gml::archipelago::text::OpenFile("NUL", "wb"), &std::fclose);
      if (!stream) {
        REQUIRE_EQ(errno, EMFILE);
        break;
      }
      streams.push_back(std::move(stream));
    }
    REQUIRE_FALSE(streams.empty());
    CheckLog log;
    REQUIRE(log.Open(path, save) == CheckLog::OpenResult::kCreated);
  }
  CHECK_EQ(Read(path), "archipelago-checks 1\nsave 0123abcd\n");
}
#endif

TEST_CASE("log_keeps_failed_writes_and_retries_them") {
  auto path = TempFile("locked.checks");
  CheckLog log;
  CHECK(log.Open(path, kBinding) == CheckLog::OpenResult::kCreated);
  log.TakeWarnings();
  CHECK(log.AppendCheck(1, "2026-12-21T18:00:00Z", "t"));

  // the file can't be written (read-only stands in for a lock held by another program)
  fs::permissions(path, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read);
  bool const locked =
      !std::ofstream(path, std::ios::app);  // root can write anyway: skip the test then

  if (locked) {
    CHECK(log.AppendCheck(2, "2026-12-21T18:00:01Z", "t"));
    CHECK(log.AppendCheck(3, "2026-12-21T18:00:02Z", "t"));
    CHECK((log.Unwritten() == 2 && log.HasCheck(2) && log.HasCheck(3)));
    CHECK_EQ(log.TakeWarnings().size(), 1);  // said once, not per entry
    CHECK((!log.RetryWrites() && log.TakeWarnings().empty()));
  }

  fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
  CHECK((log.RetryWrites() && log.Unwritten() == 0));
  if (locked) CHECK_EQ(log.TakeWarnings().size(), 1);  // "wrote 2 entries that were waiting"

  auto parsed = CheckLog::Parse(Read(path));
  CHECK((parsed.entries.size() == 3 && parsed.entries[2].location == 3));
  CHECK((log.AppendCheck(4, "2026-12-21T18:00:03Z", "t") && log.Unwritten() == 0));
  CHECK_EQ(CheckLog::Parse(Read(path)).entries.size(), 4);
}
