// Copyright 2026 Kyle Bartz
// SPDX-License-Identifier: MIT

// A stand-in for a game, driven by smoke-test.sh against a real Archipelago server: loads a
// "save" (a file holding the binding; a new save if it doesn't exist), connects, applies items,
// makes checks, and saves again.
//
//   gml-archipelago-smoke --server <url> --game <game> --slot <name> --dir <check log dir> --save
//   <file>
//             [--apply <n>|all] [--hold <n>] [--check <id>[,<id>...]|first-missing]
//             [--check-interval <ms>] [--goal]
//             [--bind confirm|decline|auto] [--game-gave] [--apply-online] [--lookup]
//             [--hint <id>[,<id>...]|others] [--resync] [--ca-file <pem>|NONE]
//             [--wait <seconds>] [--until-confirmed|--until-resolved] [--budget <n>]
//
// --hold n: the first n new items can't be applied (held, temporary); they come back next
// session. --game-gave: checks say the game already gave the own-world item there.
// --fail-grant-reports n: inject allocation failure at the first n native grant evidence appends.
// --apply-online: takes no items before the slot is connected. --lookup: prints what the
// missing locations hold (works offline from the cache). --hint: asks for hints once connected
// (twice: the second must be left out); "others": the missing locations with another player's
// item.
// --resync: on a server rollback, previews a re-sync once the library says it is ready
// (event::ResyncReady), and does it.
// Prints one line per event and a summary; the script greps them.
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <variant>
#include <vector>

#include "archipelago/tests/client_test_access.h"
#include "gml/archipelago/client.h"
#include "gml/archipelago/items.h"
#include "gml/archipelago/session.h"

namespace {

struct Args {
  std::string ca_file;  // Config::ca_file: "" (the platform's roots), a PEM path, or "NONE"
  std::string server, game, slot, dir, save, apply = "0", check, bind = "confirm";
  std::string hint;
  bool goal = false, until_confirmed = false, until_resolved = false, game_gave = false,
       apply_online = false, lookup = false, resync = false;
  double wait = 5;
  size_t budget = 100, hold = 0;
  size_t fail_grant_reports = 0;
  int check_interval = 0;  // ms between the checks of a --check list
};

[[noreturn]] void Usage() {
  std::fprintf(stderr, "usage: see the comment at the top of tests/smoke.cc\n");
  std::exit(2);  // NOLINT(concurrency-mt-unsafe) -- while parsing arguments, before any thread
}

// The number that is all of `text`, if it is one.
template <typename T>
std::optional<T> ToNumber(std::string_view text) {
  T value{};
  const char* const end = std::to_address(text.end());
  auto [last, error] = std::from_chars(std::to_address(text.begin()), end, value);
  if (error != std::errc() || last != end) return std::nullopt;
  return value;
}

// The number an argument holds; anything else is a usage error.
template <typename T>
T ArgumentNumber(std::string_view text) {
  std::optional<T> const number = ToNumber<T>(text);
  if (!number) Usage();
  return *number;
}

Args Parse(int argc, char** argv) {
  Args a;
  std::span<char*> const args(argv, static_cast<size_t>(argc));
  for (size_t i = 1; i < args.size(); ++i) {
    std::string const k = args[i];
    auto value = [&]() -> std::string {
      if (i + 1 >= args.size()) Usage();
      return args[++i];
    };
    if (k == "--server") {
      a.server = value();
    } else if (k == "--game") {
      a.game = value();
    } else if (k == "--slot") {
      a.slot = value();
    } else if (k == "--dir") {
      a.dir = value();
    } else if (k == "--save") {
      a.save = value();
    } else if (k == "--apply") {
      a.apply = value();
    } else if (k == "--hold") {
      a.hold = ArgumentNumber<size_t>(value());
    } else if (k == "--check") {
      a.check = value();
    } else if (k == "--check-interval") {
      a.check_interval = ArgumentNumber<int>(value());
    } else if (k == "--goal") {
      a.goal = true;
    } else if (k == "--bind") {
      a.bind = value();
    } else if (k == "--game-gave") {
      a.game_gave = true;
    } else if (k == "--fail-grant-reports") {
      a.fail_grant_reports = ArgumentNumber<size_t>(value());
    } else if (k == "--apply-online") {
      a.apply_online = true;
    } else if (k == "--hint") {
      a.hint = value();
    } else if (k == "--ca-file") {
      a.ca_file = value();
    } else if (k == "--lookup") {
      a.lookup = true;
    } else if (k == "--resync") {
      a.resync = true;
    } else if (k == "--wait") {
      a.wait = ArgumentNumber<double>(value());
    } else if (k == "--until-confirmed") {
      a.until_confirmed = true;
    } else if (k == "--until-resolved") {
      a.until_resolved = true;
    } else if (k == "--budget") {
      a.budget = ArgumentNumber<size_t>(value());
    } else {
      Usage();
    }
  }

  if (a.server.empty() || a.game.empty() || a.dir.empty() || a.save.empty()) Usage();
  return a;
}

std::string Join(const std::vector<int64_t>& ids) {
  std::string out;
  for (auto id : ids) out += (out.empty() ? "" : " ") + std::to_string(id);
  return out;
}

// Reports `item` as the game would: found, held (`hold`) or applied. False if the client
// refused, which is a bug: it is printed here and fails the run.
bool Report(gml::archipelago::Client& client, gml::archipelago::ItemBatch::Mode mode,
            const gml::archipelago::Item& item, bool hold) {
  bool accepted = false;
  if (mode == gml::archipelago::ItemBatch::Mode::kFound) {
    accepted = client.MarkFound(item.location);
  } else if (hold) {
    accepted = client.MarkHeld(item.index, gml::archipelago::HoldKind::kTemporary,
                               "smoke: inventory full");
  } else {
    accepted = client.MarkApplied(item.index);
  }
  if (!accepted) {
    std::fprintf(stderr,
                 "the client refused the report for entry %" PRId64 " (location %" PRId64 ")\n",
                 item.index, item.location);
  }
  return accepted;
}

const char* ModeName(gml::archipelago::ItemBatch::Mode mode) {
  switch (mode) {
    case gml::archipelago::ItemBatch::Mode::kCatchUp:
      return "catch-up";
    case gml::archipelago::ItemBatch::Mode::kLive:
      return "live";
    case gml::archipelago::ItemBatch::Mode::kRetry:
      return "retry";
    case gml::archipelago::ItemBatch::Mode::kFound:
      return "found";
  }
  return "?";
}

struct CheckProgress {
  int64_t location = -1;
  size_t next = 0;
  std::chrono::steady_clock::time_point next_at = std::chrono::steady_clock::now();
  bool retry_grant_report = false;
};

void ReportNextCheck(gml::archipelago::Client& client, const Args& args,
                     std::span<const std::string> check_list,
                     std::chrono::steady_clock::time_point deadline, CheckProgress& progress) {
  auto now = std::chrono::steady_clock::now();
  if (now >= deadline) return;
  if (!progress.retry_grant_report) {
    if (progress.next >= check_list.size() || now < progress.next_at) return;

    const auto& which = check_list[progress.next];
    if (which == "first-missing") {
      auto missing = client.MissingLocations();
      if (missing.empty() || !client.Lookup(missing.front())) return;  // wait for the scout
      progress.location = missing.front();
    } else {
      progress.location = ArgumentNumber<int64_t>(which);
    }
  }

  auto result =
      client.Check(progress.location, args.game_gave ? gml::archipelago::OwnItem::kAlreadyGiven
                                                     : gml::archipelago::OwnItem::kDeliver);
  if (result == gml::archipelago::CheckResult::kRetryGrantReport) {
    if (!progress.retry_grant_report) {
      std::printf("check %" PRId64 ": retrying native grant report\n", progress.location);
    }
    progress.retry_grant_report = true;
    return;
  }

  progress.retry_grant_report = false;
  ++progress.next;
  progress.next_at =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(args.check_interval);

  const std::array names = {"sending", "saved offline, sends on reconnect",
                            "saved unbound, sends once bound", "no save"};
  std::printf("check %" PRId64 ": %s\n", progress.location, names.at(static_cast<size_t>(result)));
  if (progress.next == check_list.size() && args.goal) client.Goal();
}

}  // namespace

int main(int argc, char** argv) {
  Args args = Parse(argc, argv);
  std::setvbuf(stdout, nullptr, _IONBF, 0);

  std::optional<gml::archipelago::SaveBinding> loaded;
  if (std::ifstream in(args.save); in) {
    std::string line;
    std::getline(in, line);
    loaded = gml::archipelago::SaveBinding::Decode(line);
  }
  gml::archipelago::SaveBinding const binding =
      loaded ? *loaded : gml::archipelago::SaveBinding::Create();
  std::printf("save: %s%s\n", loaded ? "" : "new ", binding.Encode().c_str());

  gml::archipelago::Config cfg;
  cfg.game = args.game;
  cfg.mod_version = "smoke-1";
  cfg.check_log_dir = args.dir;
  cfg.ca_file = args.ca_file;
  cfg.confirm_bind = args.bind != "auto";

  using ClientTestAccess = gml::archipelago::ClientTestAccess;
  auto client = ClientTestAccess::WithFaults(cfg, [&](ClientTestAccess::Operation op) {
    if (op != ClientTestAccess::Operation::kRecordPickupEvidence || args.fail_grant_reports == 0) {
      return;
    }
    --args.fail_grant_reports;
    // std-exception: style -- Inject failure before appending a native grant on the real server
    // path.
    throw std::bad_alloc{};
  });
  client.LoadSave(binding);
  client.Connect(args.server, args.slot);

  bool connected = false;
  bool resolved = false;
  bool confirmed_ours = false;
  bool resynced = false;
  bool resync_ready = false;
  bool hinted = false;
  size_t applied = 0;
  size_t held = 0;
  bool all_accepted = true;

  size_t const apply_limit = args.apply == "all" ? SIZE_MAX : ArgumentNumber<size_t>(args.apply);
  auto start = std::chrono::steady_clock::now();
  auto deadline = start + std::chrono::milliseconds(static_cast<int>(args.wait * 1000));

  // --check a,b,c: one check per --check-interval
  std::vector<std::string> check_list;
  for (size_t at = 0; !args.check.empty() && at <= args.check.size();) {
    auto comma = args.check.find(',', at);
    if (comma == std::string::npos) comma = args.check.size();
    check_list.push_back(args.check.substr(at, comma - at));
    at = comma + 1;
  }

  CheckProgress checks;

  while (std::chrono::steady_clock::now() < deadline) {
    for (auto& ev : client.Poll()) {
      std::visit(
          [&](auto& e) {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, gml::archipelago::event::Connected>) {
              connected = true;
              std::printf("event: connected team %d slot %d\n", e.team, e.slot);
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::Disconnected>) {
              std::printf("event: disconnected\n");
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::Refused>) {
              std::printf("event: refused\n");
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::BindProposed>) {
              std::printf("event: bind proposed slot %d (%s), %zu checks\n", e.slot,
                          e.slot_name.c_str(), e.unbound_checks);
              if (args.bind == "confirm") client.ConfirmBind();
              if (args.bind == "decline") client.DeclineBind();
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::SaveBound>) {
              std::printf("event: save bound, %zu checks merged: %s\n", e.merged_checks,
                          e.binding.Encode().c_str());
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::ServerRollback>) {
              std::printf("event: server rollback: save %" PRId64 " items, server %" PRId64
                          ", re-sync %s, "
                          "pending items %zu\n",
                          e.save_items, e.server_items,
                          e.resync_available ? "available" : "unavailable", client.PendingCount());
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::ResyncReady>) {
              std::printf("event: resync ready (%s)\n", e.available ? "available" : "unavailable");
              resync_ready = true;
            } else if constexpr (std::is_same_v<T,
                                                gml::archipelago::event::ServerRollbackResolved>) {
              std::printf("event: server rollback resolved (%s)\n",
                          e.by_resync ? "re-synced" : "the server matches again");
              resolved = true;
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::BindingProblem>) {
              std::printf("event: binding problem %d: save %s/%d, server %s/%d\n",
                          static_cast<int>(e.kind), e.save_seed.c_str(), e.save_slot,
                          e.server_seed.c_str(), e.server_slot);
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::CheckConfirmed>) {
              if (e.contents) {
                std::printf("event: check confirmed %" PRId64 ": item %" PRId64
                            " \"%s\" for %s (%s)\n",
                            e.location, e.contents->item, e.contents->item_name.c_str(),
                            e.contents->player_name.c_str(), e.contents->game.c_str());
              } else {
                std::printf("event: check confirmed %" PRId64 ": contents unknown\n", e.location);
              }
              confirmed_ours = confirmed_ours || e.location == checks.location;
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::PickupsConfirmed>) {
              for (const auto& i : e.items) {
                std::printf("event: pickup confirmed: entry %" PRId64 " item %" PRId64
                            " location %" PRId64 "\n",
                            i.index, i.item, i.location);
              }
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::PrintJSON>) {
              std::string text;  // the mod renders it; here: names where the client has them
              for (const auto& part : e.parts) {
                std::optional<std::string> name;
                if (part.type == "item_id") {
                  name = client.ItemName(ToNumber<int64_t>(part.text).value_or(-1),
                                         client.PlayerGame(part.player));
                } else if (part.type == "player_id") {
                  name = client.PlayerName(ToNumber<int>(part.text).value_or(-1));
                }
                text += name ? *name : part.text;
              }
              std::printf("print [%s]: %s\n", e.type.c_str(), text.c_str());
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::Log>) {
              std::printf("log: %s\n", e.text.c_str());
            }
          },
          ev);
    }

    if (args.resync && resync_ready && !resynced) {
      resynced = true;
      auto print = [](const char* what, const gml::archipelago::ResyncPreview& p) {
        const std::array status = {"not needed", "available", "unavailable", "not ready"};
        std::printf("%s: %s, matched %zu, to grant %zu, kept %zu, unmatched %zu\n", what,
                    status.at(static_cast<size_t>(p.status)), p.matched.size(), p.to_grant.size(),
                    p.kept.size(), p.unmatched.size());
        for (const auto& i : p.to_grant) {
          std::printf("  to grant: entry %" PRId64 " item %" PRId64 " location %" PRId64
                      " player %d\n",
                      i.index, i.item, i.location, i.player);
        }
        for (const auto& c : p.unmatched) {
          std::printf("  unmatched: item %" PRId64 ", save %" PRId64 ", server %" PRId64 "\n",
                      c.item, c.save, c.server);
        }
        for (const auto& w : p.warnings) std::printf("  warning: %s\n", w.c_str());
      };
      print("resync preview", client.PreviewResync());
      print("resync", client.Resync());
    }

    // a check first, then the tick's items: an own-world item found now is granted now
    bool const late = std::chrono::steady_clock::now() - start > std::chrono::milliseconds(500);
    if (checks.retry_grant_report ||
        (client.Binding().Bound() ? connected || late
                                  : late && (!connected || args.bind != "confirm"))) {
      ReportNextCheck(client, args, check_list, deadline, checks);
    }

    if (!args.hint.empty() && connected && !hinted) {
      std::vector<int64_t> ids;
      if (args.hint == "others") {
        for (auto id : client.MissingLocations()) {
          if (auto c = client.Lookup(id); c && !c->own_world) ids.push_back(id);
        }
      } else {
        for (size_t at = 0; at <= args.hint.size();) {
          auto comma = args.hint.find(',', at);
          if (comma == std::string::npos) comma = args.hint.size();
          ids.push_back(
              ArgumentNumber<int64_t>(std::string_view(args.hint).substr(at, comma - at)));
          at = comma + 1;
        }
      }

      if (!ids.empty()) {
        hinted = true;
        std::printf("hint: %s\n", Join(ids).c_str());
        client.HintLocations(ids);
        client.HintLocations(ids);  // again at once: batched into one request
      }
    }

    // one budgeted batch per "tick"
    bool const may_apply = !args.apply_online || connected;
    if (!checks.retry_grant_report && applied < apply_limit && may_apply) {
      auto batch = client.PendingItems(std::min(args.budget, apply_limit - applied));
      if (!batch.items.empty()) {
        std::printf("apply %s: %zu items from entry %" PRId64 ":", ModeName(batch.mode),
                    batch.items.size(), batch.items.front().index);
        std::map<int64_t, int> counts;
        for (const auto& item : batch.items) ++counts[item.item];
        for (auto [id, n] : counts) {
          std::printf(" %dx%" PRId64, n, id);
        }
        std::printf("\n");

        for (const auto& item : batch.items) {
          bool const hold = batch.mode != gml::archipelago::ItemBatch::Mode::kFound &&
                            batch.mode != gml::archipelago::ItemBatch::Mode::kRetry &&
                            held < args.hold;
          all_accepted = Report(client, batch.mode, item, hold) && all_accepted;
          if (hold) {
            ++held;
            std::printf("held entry %" PRId64 "\n", item.index);
            continue;
          }
          ++applied;
        }
      }
    }

    if (!checks.retry_grant_report &&
        ((args.until_confirmed && confirmed_ours) || (args.until_resolved && resolved))) {
      break;
    }
    // NOLINTNEXTLINE(bugprone-unsafe-functions) -- the stand-in game's frame, at 60 a second
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }

  if (checks.retry_grant_report) {
    std::fprintf(stderr, "check %" PRId64 ": native grant report unresolved at deadline\n",
                 checks.location);
    return 1;
  }

  auto b = client.Binding();
  std::ofstream(args.save) << b.Encode() << "\n";  // the game's save write

  std::printf("state: %s\n", client.State() == gml::archipelago::ConnectionState::kConnected
                                 ? "connected"
                                 : "not connected");
  std::printf("bound: %s\n", b.Bound() ? "yes" : "no");
  std::printf("applied_count: %" PRId64 "\n", b.applied_count);
  std::printf("pickups: %zu\n", b.pickups.size());
  for (const auto& h : client.HeldItems()) {
    std::printf("held item: entry %" PRId64 " item %" PRId64 ": %s\n", h.item.index, h.item.item,
                h.reason.c_str());
  }
  std::printf("pending items: %zu\n", client.PendingCount());
  for (const auto& c : client.Checks()) {
    std::printf("logged check %" PRId64 ": %s\n", c.location,
                c.confirmed ? "confirmed" : "pending");
  }
  std::printf("pending checks: %zu\n", client.PendingCheckCount());
  auto missing = client.MissingLocations();
  std::printf("missing: %s\n", Join(missing).c_str());

  if (args.lookup) {
    for (auto id : missing) {
      if (auto c = client.Lookup(id)) {
        std::printf("lookup %" PRId64 ": %s for %s (%s, %s), flags %u\n", id, c->item_name.c_str(),
                    c->player_name.c_str(), c->game.c_str(),
                    c->own_world ? "own world" : "another world", c->flags);
      } else {
        std::printf("lookup %" PRId64 ": unknown\n", id);
      }
    }
  }
  return all_accepted ? 0 : 1;
}
