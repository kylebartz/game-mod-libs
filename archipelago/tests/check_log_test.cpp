#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>
#include <gml/archipelago/check_log.hpp>

#include "../src/text.hpp"

namespace fs = std::filesystem;
using gml::archipelago::CheckLog;
using gml::archipelago::LogOwner;
using gml::archipelago::ParsedLog;

namespace {

const LogOwner kBinding{.seed = "38274619283746", .slot = 2, .slot_name = "Player", .save_id = {}};
const char* const kHeader = "archipelago-checks 1\nseed 38274619283746 slot 2 name Player\n";

fs::path temp_file(const char* name) {
  static std::atomic<int> n{0};
  auto dir = fs::temp_directory_path() /
             ("gml-archipelago-test-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
              std::to_string(n++));
  fs::create_directories(dir);
  return dir / name;
}

std::string read(const fs::path& p) {
  std::ifstream const in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void write(const fs::path& p, const std::string& text) {
  std::ofstream(p, std::ios::binary) << text;
}

// Make sure a rewrite is seen as a change even on file systems with coarse timestamps.
void touch_later(const fs::path& p) {
  fs::last_write_time(p, fs::last_write_time(p) + std::chrono::seconds(5));
}

}  // namespace

TEST_CASE("log_creates_file_with_header") {
  auto path = temp_file("checks.txt");
  CheckLog log;
  CHECK(log.open(path, kBinding) == CheckLog::OpenResult::Created);
  CHECK(read(path) == kHeader);
  CHECK(log.writable());
}

TEST_CASE("log_appends_and_reloads") {
  auto path = temp_file("checks.txt");
  {
    CheckLog log;
    log.open(path, kBinding);
    CHECK(log.append_check(5900012, "2026-12-21T18:04:11Z", "0.3.0"));
    CHECK(log.append_check(5900013, "2026-12-21T18:05:00Z", "0.3.0"));
    CHECK(!log.append_check(5900012, "2026-12-21T18:06:00Z", "0.3.0"));  // already logged
    CHECK(log.append_goal("2026-12-21T19:30:00Z", "0.3.0"));
    CHECK(!log.append_goal("2026-12-21T19:31:00Z", "0.3.0"));
    CHECK(log.take_warnings().empty());
  }

  CHECK(read(path) == std::string(kHeader) +
                          "check 5900012 2026-12-21T18:04:11Z 0.3.0\n"
                          "check 5900013 2026-12-21T18:05:00Z 0.3.0\n"
                          "goal 2026-12-21T19:30:00Z 0.3.0\n");

  CheckLog again;
  CHECK(again.open(path, kBinding) == CheckLog::OpenResult::Opened);
  CHECK(again.entries().size() == 3);
  CHECK(again.has_check(5900012));
  CHECK(again.has_check(5900013));
  CHECK(again.has_goal());
  CHECK(again.checks() == (std::vector<int64_t>{5900012, 5900013}));
}

TEST_CASE("log_parse_ignores_torn_last_line") {
  auto parsed = CheckLog::parse(std::string(kHeader) +
                                "check 5900012 2026-12-21T18:04:11Z 0.3.0\n"
                                "check 59000");

  CHECK(parsed.status == ParsedLog::Status::Ok);
  CHECK(parsed.entries.size() == 1);
  CHECK(parsed.warnings.size() == 1);
  CHECK(parsed.warnings[0].find("line 4") != std::string::npos);
  CHECK(!parsed.ends_with_newline);
}

TEST_CASE("log_parse_accepts_complete_unterminated_last_line") {
  // Notepad saves without a final line ending
  auto parsed = CheckLog::parse(std::string(kHeader) + "check 5900012 2026-12-21T18:04:11Z 0.3.0");
  CHECK(parsed.entries.size() == 1);
  CHECK(parsed.warnings.empty());
}

TEST_CASE("log_append_after_torn_line_ends_it_first") {
  auto path = temp_file("checks.txt");
  write(path, std::string(kHeader) + "check 5900012 2026-12-21T18:04:11Z 0.3.0\ncheck 59");
  CheckLog log;
  CHECK(log.open(path, kBinding) == CheckLog::OpenResult::Opened);
  CHECK(log.take_warnings().size() == 1);

  log.append_check(5900099, "2026-12-21T18:10:00Z", "0.3.1");

  auto parsed = CheckLog::parse(read(path));
  CHECK(parsed.entries.size() == 2);
  CHECK(parsed.entries.back().location == 5900099);
  CHECK(parsed.entries.back().mod_version == "0.3.1");
  CHECK(parsed.warnings.size() == 1);  // the torn "check 59" stays, skipped
}

TEST_CASE("log_version_header") {
  CHECK(CheckLog::parse("archipelago-checks 2\nseed 1 slot 1 name P\n").status ==
        ParsedLog::Status::Unreadable);
  CHECK(CheckLog::parse("archipelago-checks x\nseed 1 slot 1 name P\n").status ==
        ParsedLog::Status::Unreadable);
  CHECK(CheckLog::parse("check 1 2026-12-21T18:04:11Z 1\n").status ==
        ParsedLog::Status::Unreadable);
  CHECK(CheckLog::parse("archipelago-checks 1\n").status == ParsedLog::Status::Unreadable);

  auto ok = CheckLog::parse(kHeader);
  CHECK(ok.status == ParsedLog::Status::Ok);
  CHECK(ok.version == 1);
  CHECK(
      (ok.owner.seed == "38274619283746" && ok.owner.slot == 2 && ok.owner.slot_name == "Player"));
}

TEST_CASE("log_newer_version_is_never_written") {
  auto path = temp_file("checks.txt");
  std::string const text =
      "archipelago-checks 2\nseed 38274619283746 slot 2 name Player\nnew stuff\n";
  write(path, text);

  CheckLog log;
  CHECK(log.open(path, kBinding) == CheckLog::OpenResult::Unreadable);
  CHECK(!log.writable());

  log.append_check(5, "2026-12-21T18:04:11Z", "0.3.0");
  CHECK(log.has_check(5));  // kept in memory
  CHECK(read(path) == text);
  CHECK(!log.take_warnings().empty());
}

TEST_CASE("log_accepts_bom_and_crlf") {
  auto parsed = CheckLog::parse(
      "\xEF\xBB\xBF"
      "archipelago-checks 1\r\nseed 38274619283746 slot 2 name Player\r\n"
      "check 5900012 2026-12-21T18:04:11Z 0.3.0\r\n");

  CHECK(parsed.status == ParsedLog::Status::Ok);
  CHECK(parsed.owner.slot_name == "Player");
  CHECK((parsed.entries.size() == 1 && parsed.entries[0].mod_version == "0.3.0"));
  CHECK(parsed.warnings.empty());
}

TEST_CASE("log_skips_malformed_lines_with_line_numbers") {
  auto parsed = CheckLog::parse(std::string(kHeader) +
                                "check 5900012 2026-12-21T18:04:11Z 0.3.0\n"
                                "\n"
                                "# a comment\n"
                                "check twelve 2026-12-21T18:04:11Z 0.3.0\n"
                                "check 5900013 yesterday 0.3.0\n"
                                "chek 5900014 2026-12-21T18:04:11Z 0.3.0\n"
                                "check 5900015 2026-12-21T18:04:11Z\n"
                                "check 5900016 2026-12-21T18:04:11Z \xC3\n"
                                "check 5900017 2026-12-21T18:04:11Z 0.4.0 extra fields\n");

  CHECK(parsed.status == ParsedLog::Status::Ok);
  CHECK(parsed.entries.size() == 2);
  CHECK(parsed.entries[1].location == 5900017);
  CHECK(parsed.warnings.size() == 5);
  const std::array lines = {"line 6:", "line 7:", "line 8:", "line 9:", "line 10:"};
  for (size_t i = 0; i < 5 && i < parsed.warnings.size(); ++i) {
    CHECK(parsed.warnings[i].rfind(lines[i], 0) == 0);
  }
}

TEST_CASE("log_utf16_is_unreadable_and_kept") {
  auto path = temp_file("checks.txt");
  std::string utf16 = "\xFF\xFE";
  for (char const c : std::string(kHeader)) utf16 += std::string{c, '\0'};
  write(path, utf16);

  CheckLog log;
  CHECK(log.open(path, kBinding) == CheckLog::OpenResult::Unreadable);
  CHECK(log.error().find("UTF-16") != std::string::npos);

  log.append_check(5, "2026-12-21T18:04:11Z", "0.3.0");
  CHECK(read(path) == utf16);

  // NUL bytes without a BOM too
  CHECK(CheckLog::parse(std::string_view("archipelago-checks 1\0\n", 22)).status ==
        ParsedLog::Status::Unreadable);
}

TEST_CASE("log_for_another_slot_is_unreadable") {
  auto path = temp_file("checks.txt");
  write(path, "archipelago-checks 1\nseed 999 slot 2 name Player\n");
  CheckLog log;
  CHECK(log.open(path, kBinding) == CheckLog::OpenResult::Unreadable);
  CHECK(!log.writable());
}

TEST_CASE("log_escapes_names_and_seeds") {
  LogOwner const b{
      .seed = "seed with space", .slot = 3, .slot_name = "Name 100% \"odd\" Ä", .save_id = {}};
  std::string const header = CheckLog::format_header(b);
  CHECK(header ==
        "archipelago-checks 1\nseed seed%20with%20space slot 3 name Name 100%25 "
        "\"odd\" \xC3\x84\n");

  auto parsed = CheckLog::parse(header);
  CHECK((parsed.owner.seed == b.seed && parsed.owner.slot_name == b.slot_name));

  LogOwner const edge{.seed = "1", .slot = 1, .slot_name = " spaced ", .save_id = {}};
  CHECK(CheckLog::parse(CheckLog::format_header(edge)).owner.slot_name == " spaced ");

  CHECK(CheckLog::slot_file_name("38274619283746", 2) == "slot-38274619283746-2.checks");
  CHECK(CheckLog::slot_file_name("a/b:c", 1) == "slot-a%2Fb%3Ac-1.checks");
  CHECK(CheckLog::unbound_file_name("0123abcd") == "unbound-0123abcd.checks");
  CHECK(CheckLog::merged_file_name("0123abcd", "99", 2) == "merged-0123abcd-into-99-2.checks");
}

TEST_CASE("log_restores_checks_when_overwritten_by_an_older_copy") {
  auto path = temp_file("checks.txt");
  CheckLog log;
  log.open(path, kBinding);
  log.append_check(1, "2026-12-21T18:00:01Z", "0.3.0");

  std::string const older = read(path);  // an editor opened it here
  log.append_check(2, "2026-12-21T18:00:02Z", "0.3.0");
  // ... and saves its older copy with a note added by hand
  write(path, older + "# my note\nsomething unknown\n");
  touch_later(path);

  log.append_check(3, "2026-12-21T18:00:03Z", "0.3.0");

  auto warnings = log.take_warnings();
  CHECK((warnings.size() == 1 && warnings[0].find("changed outside") != std::string::npos));
  auto text = read(path);
  CHECK(text.find("# my note\nsomething unknown\n") != std::string::npos);  // kept as is
  auto parsed = CheckLog::parse(text);
  CHECK(parsed.entries.size() == 3);
  CHECK(log.checks() == (std::vector<int64_t>{1, 2, 3}));
  CHECK(!fs::exists(path.string() + ".tmp"));

  // and appends continue normally afterwards
  log.append_check(4, "2026-12-21T18:00:04Z", "0.3.0");
  CHECK(log.take_warnings().empty());
  CHECK(CheckLog::parse(read(path)).entries.size() == 4);
}

TEST_CASE("log_restores_removed_lines_and_takes_added_ones") {
  auto path = temp_file("checks.txt");
  CheckLog log;
  log.open(path, kBinding);
  log.append_check(1, "2026-12-21T18:00:01Z", "0.3.0");
  log.append_check(2, "2026-12-21T18:00:02Z", "0.3.0");

  write(path, std::string(kHeader) + "check 7 2026-12-21T18:00:07Z 0.2.0\n");  // 1, 2 removed
  touch_later(path);

  log.append_goal("2026-12-21T18:00:09Z", "0.3.0");

  CHECK(log.has_check(7));
  auto parsed = CheckLog::parse(read(path));
  CHECK(parsed.entries.size() == 4);
  CHECK(parsed.entries[0].location == 7);
}

TEST_CASE("log_recreates_a_deleted_file") {
  auto path = temp_file("checks.txt");
  CheckLog log;
  log.open(path, kBinding);
  log.append_check(1, "2026-12-21T18:00:01Z", "0.3.0");

  fs::remove(path);
  log.append_check(2, "2026-12-21T18:00:02Z", "0.3.0");

  CHECK(read(path) == std::string(kHeader) +
                          "check 1 2026-12-21T18:00:01Z 0.3.0\n"
                          "check 2 2026-12-21T18:00:02Z 0.3.0\n");
}

TEST_CASE("log_stops_writing_when_changed_to_unreadable") {
  auto path = temp_file("checks.txt");
  CheckLog log;
  log.open(path, kBinding);

  write(path, "not a check log\n");
  touch_later(path);

  log.append_check(1, "2026-12-21T18:00:01Z", "0.3.0");

  CHECK(read(path) == "not a check log\n");
  CHECK((!log.writable() && log.has_check(1)));
}

TEST_CASE("log_now_utc_is_parseable") {
  auto line = std::string(kHeader) + "goal " + gml::archipelago::text::now_utc() + " 1\n";
  CHECK(CheckLog::parse(line).entries.size() == 1);
}

TEST_CASE("log_records_confirmations_once") {
  auto path = temp_file("slot.checks");
  {
    CheckLog log;
    log.open(path, kBinding);
    log.append_check(1, "2026-12-21T18:00:01Z", "0.3.0");
    log.append_check(2, "2026-12-21T18:00:02Z", "0.3.0");
    std::vector<int64_t> server{1, 2, 99};  // 99: not ours (a co-op check), not recorded
    CHECK(log.append_confirmed(server, "2026-12-21T18:00:05Z") == 2);
    CHECK(log.append_confirmed(server, "2026-12-21T18:00:06Z") == 0);
  }

  CHECK(read(path) == std::string(kHeader) +
                          "check 1 2026-12-21T18:00:01Z 0.3.0\n"
                          "check 2 2026-12-21T18:00:02Z 0.3.0\n"
                          "confirmed 1 2026-12-21T18:00:05Z\n"
                          "confirmed 2 2026-12-21T18:00:05Z\n");

  CheckLog again;
  again.open(path, kBinding);
  CHECK((again.confirmed(1) && again.confirmed(2) && !again.confirmed(99)));
  CHECK(again.checks() == (std::vector<int64_t>{1, 2}));
}

TEST_CASE("log_unbound_header_and_merge") {
  auto dir = temp_file("x").parent_path();
  LogOwner const save{.seed = {}, .slot = -1, .slot_name = {}, .save_id = "0123abcd"};
  CheckLog unbound;
  CHECK(unbound.open(dir / CheckLog::unbound_file_name("0123abcd"), save) ==
        CheckLog::OpenResult::Created);
  unbound.append_check(5, "2026-12-21T18:00:01Z", "0.3.0");
  unbound.append_check(6, "2026-12-21T18:00:02Z", "0.3.0");
  unbound.append_goal("2026-12-21T18:00:03Z", "0.3.0");

  CHECK(read(unbound.path()) ==
        "archipelago-checks 1\nsave 0123abcd\n"
        "check 5 2026-12-21T18:00:01Z 0.3.0\ncheck 6 2026-12-21T18:00:02Z 0.3.0\n"
        "goal 2026-12-21T18:00:03Z 0.3.0\n");
  // the same file is not another save's, nor a slot's
  CheckLog other;
  CHECK(other.open(unbound.path(), LogOwner{{}, -1, {}, "ffff"}) ==
        CheckLog::OpenResult::Unreadable);
  CHECK(other.open(unbound.path(), kBinding) == CheckLog::OpenResult::Unreadable);

  CheckLog slot;
  slot.open(dir / "slot.checks", kBinding);
  slot.append_check(6, "2026-12-21T17:00:00Z", "0.2.0");  // already in the slot's log

  CHECK(slot.merge_from(unbound) == 2);  // 5 and the goal
  CHECK((slot.checks() == (std::vector<int64_t>{6, 5}) && slot.has_goal()));
  auto parsed = CheckLog::parse(read(slot.path()));
  CHECK(parsed.entries.size() == 3);
  CHECK(parsed.entries[0].time == "2026-12-21T17:00:00Z");  // the slot's own entry stays
}

TEST_CASE("log_keeps_failed_writes_and_retries_them") {
  auto path = temp_file("locked.checks");
  CheckLog log;
  CHECK(log.open(path, kBinding) == CheckLog::OpenResult::Created);
  log.take_warnings();
  CHECK(log.append_check(1, "2026-12-21T18:00:00Z", "t"));

  // the file can't be written (read-only stands in for a lock held by another program)
  fs::permissions(path, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read);
  bool const locked =
      !std::ofstream(path, std::ios::app);  // root can write anyway: skip the test then

  if (locked) {
    CHECK(log.append_check(2, "2026-12-21T18:00:01Z", "t"));
    CHECK(log.append_check(3, "2026-12-21T18:00:02Z", "t"));
    CHECK((log.unwritten() == 2 && log.has_check(2) && log.has_check(3)));
    CHECK(log.take_warnings().size() == 1);  // said once, not per entry
    CHECK((!log.retry_writes() && log.take_warnings().empty()));
  }

  fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
  CHECK((log.retry_writes() && log.unwritten() == 0));
  if (locked) CHECK(log.take_warnings().size() == 1);  // "wrote 2 entries that were waiting"

  auto parsed = CheckLog::parse(read(path));
  CHECK((parsed.entries.size() == 3 && parsed.entries[2].location == 3));
  CHECK((log.append_check(4, "2026-12-21T18:00:03Z", "t") && log.unwritten() == 0));
  CHECK(CheckLog::parse(read(path)).entries.size() == 4);
}
