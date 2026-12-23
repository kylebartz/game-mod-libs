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
// --apply-online: takes no items before the slot is connected. --lookup: prints what the
// missing locations hold (works offline from the cache). --hint: asks for hints once connected
// (twice: the second must be left out); "others": the missing locations with another player's
// item.
// --resync: on a server rollback, previews a re-sync once the library says it is ready
// (event::ResyncReady), and does it.
// Prints one line per event and a summary; the script greps them.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <variant>
#include <vector>

#include <gml/archipelago/client.hpp>
#include <gml/archipelago/items.hpp>
#include <gml/archipelago/session.hpp>

namespace {

struct Args {
  std::string ca_file;  // Config::ca_file: "" (the platform's roots), a PEM path, or "NONE"
  std::string server, game, slot, dir, save, apply = "0", check, bind = "confirm";
  std::string hint;
  bool goal = false, until_confirmed = false, until_resolved = false, game_gave = false,
       apply_online = false, lookup = false, resync = false;
  double wait = 5;
  size_t budget = 100, hold = 0;
  int check_interval = 0;  // ms between the checks of a --check list
};

[[noreturn]] void usage() {
  std::fprintf(stderr, "usage: see the comment at the top of tests/smoke.cpp\n");
  std::exit(2);  // NOLINT(concurrency-mt-unsafe) -- while parsing arguments, before any thread
}

Args parse(int argc, char** argv) {
  Args a;
  std::span<char*> const args(argv, static_cast<size_t>(argc));
  for (size_t i = 1; i < args.size(); ++i) {
    std::string const k = args[i];
    auto value = [&]() -> std::string {
      if (i + 1 >= args.size()) usage();
      return args[++i];
    };
    if (k == "--server")
      a.server = value();
    else if (k == "--game")
      a.game = value();
    else if (k == "--slot")
      a.slot = value();
    else if (k == "--dir")
      a.dir = value();
    else if (k == "--save")
      a.save = value();
    else if (k == "--apply")
      a.apply = value();
    else if (k == "--hold")
      a.hold = std::stoul(value());
    else if (k == "--check")
      a.check = value();
    else if (k == "--check-interval")
      a.check_interval = std::stoi(value());
    else if (k == "--goal")
      a.goal = true;
    else if (k == "--bind")
      a.bind = value();
    else if (k == "--game-gave")
      a.game_gave = true;
    else if (k == "--apply-online")
      a.apply_online = true;
    else if (k == "--hint")
      a.hint = value();
    else if (k == "--ca-file")
      a.ca_file = value();
    else if (k == "--lookup")
      a.lookup = true;
    else if (k == "--resync")
      a.resync = true;
    else if (k == "--wait")
      a.wait = std::stod(value());
    else if (k == "--until-confirmed")
      a.until_confirmed = true;
    else if (k == "--until-resolved")
      a.until_resolved = true;
    else if (k == "--budget")
      a.budget = std::stoul(value());
    else
      usage();
  }

  if (a.server.empty() || a.game.empty() || a.dir.empty() || a.save.empty()) usage();
  return a;
}

std::string join(const std::vector<int64_t>& ids) {
  std::string out;
  for (auto id : ids) out += (out.empty() ? "" : " ") + std::to_string(id);
  return out;
}

const char* mode_name(gml::archipelago::ItemBatch::Mode mode) {
  switch (mode) {
    case gml::archipelago::ItemBatch::Mode::CatchUp:
      return "catch-up";
    case gml::archipelago::ItemBatch::Mode::Live:
      return "live";
    case gml::archipelago::ItemBatch::Mode::Retry:
      return "retry";
    case gml::archipelago::ItemBatch::Mode::Found:
      return "found";
  }
  return "?";
}

}  // namespace

int main(int argc, char** argv) {
  Args args = parse(argc, argv);
  std::setvbuf(stdout, nullptr, _IONBF, 0);

  std::optional<gml::archipelago::SaveBinding> loaded;
  if (std::ifstream in(args.save); in) {
    std::string line;
    std::getline(in, line);
    loaded = gml::archipelago::SaveBinding::decode(line);
  }
  gml::archipelago::SaveBinding const binding =
      loaded ? *loaded : gml::archipelago::SaveBinding::create();
  std::printf("save: %s%s\n", loaded ? "" : "new ", binding.encode().c_str());

  gml::archipelago::Config cfg;
  cfg.game = args.game;
  cfg.mod_version = "smoke-1";
  cfg.check_log_dir = args.dir;
  cfg.ca_file = args.ca_file;
  cfg.confirm_bind = args.bind != "auto";

  gml::archipelago::Client client(cfg);
  client.load_save(binding);
  client.connect(args.server, args.slot);

  bool connected = false;
  bool checked = false;
  bool resolved = false;
  bool confirmed_ours = false;
  bool resynced = false;
  bool resync_ready = false;
  bool hinted = false;
  int64_t our_check = -1;
  size_t applied = 0;
  size_t held = 0;

  size_t const apply_limit = args.apply == "all" ? SIZE_MAX : std::stoul(args.apply);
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

  size_t next_check = 0;
  auto next_check_at = std::chrono::steady_clock::now();
  auto do_check = [&] {
    if (next_check >= check_list.size() || std::chrono::steady_clock::now() < next_check_at) {
      return;
    }

    const auto& which = check_list[next_check];
    if (which == "first-missing") {
      auto missing = client.missing_locations();
      if (missing.empty() || !client.lookup(missing.front())) return;  // wait for the scout
      our_check = missing.front();
    } else {
      our_check = std::stoll(which);
    }

    ++next_check;
    next_check_at =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(args.check_interval);
    checked = next_check == check_list.size();

    auto r = client.check(our_check, args.game_gave ? gml::archipelago::OwnItem::AlreadyGiven
                                                    : gml::archipelago::OwnItem::Deliver);
    const std::array names = {"sending", "saved offline, sends on reconnect",
                              "saved unbound, sends once bound", "no save"};
    std::printf("check %lld: %s\n", static_cast<long long>(our_check),
                names.at(static_cast<size_t>(r)));
    if (checked && args.goal) client.goal();
  };

  while (std::chrono::steady_clock::now() < deadline) {
    for (auto& ev : client.poll()) {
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
              if (args.bind == "confirm") client.confirm_bind();
              if (args.bind == "decline") client.decline_bind();
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::SaveBound>) {
              std::printf("event: save bound, %zu checks merged: %s\n", e.merged_checks,
                          e.binding.encode().c_str());
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::ServerRollback>) {
              std::printf(
                  "event: server rollback: save %lld items, server %lld, re-sync %s, "
                  "pending items %zu\n",
                  static_cast<long long>(e.save_items), static_cast<long long>(e.server_items),
                  e.resync_available ? "available" : "unavailable", client.pending_count());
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
                std::printf("event: check confirmed %lld: item %lld \"%s\" for %s (%s)\n",
                            static_cast<long long>(e.location),
                            static_cast<long long>(e.contents->item), e.contents->item_name.c_str(),
                            e.contents->player_name.c_str(), e.contents->game.c_str());
              } else {
                std::printf("event: check confirmed %lld: contents unknown\n",
                            static_cast<long long>(e.location));
              }
              confirmed_ours = confirmed_ours || e.location == our_check;
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::PickupsConfirmed>) {
              for (const auto& i : e.items) {
                std::printf("event: pickup confirmed: entry %lld item %lld location %lld\n",
                            static_cast<long long>(i.index), static_cast<long long>(i.item),
                            static_cast<long long>(i.location));
              }
            } else if constexpr (std::is_same_v<T, gml::archipelago::event::PrintJSON>) {
              std::string text;  // the mod renders it; here: names where the client has them
              for (const auto& part : e.parts) {
                std::optional<std::string> name;
                if (part.type == "item_id") {
                  name = client.item_name(std::stoll(part.text), client.player_game(part.player));
                } else if (part.type == "player_id") {
                  name = client.player_name(std::stoi(part.text));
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
          std::printf("  to grant: entry %lld item %lld location %lld player %d\n",
                      static_cast<long long>(i.index), static_cast<long long>(i.item),
                      static_cast<long long>(i.location), i.player);
        }
        for (const auto& c : p.unmatched) {
          std::printf("  unmatched: item %lld, save %lld, server %lld\n",
                      static_cast<long long>(c.item), static_cast<long long>(c.save),
                      static_cast<long long>(c.server));
        }
        for (const auto& w : p.warnings) std::printf("  warning: %s\n", w.c_str());
      };
      print("resync preview", client.preview_resync());
      print("resync", client.resync());
    }

    // a check first, then the tick's items: an own-world item found now is granted now
    bool const late = std::chrono::steady_clock::now() - start > std::chrono::milliseconds(500);
    if (client.binding().bound() ? connected || late
                                 : late && (!connected || args.bind != "confirm")) {
      do_check();  // bound (once connected, if it will), or offline, or staying unbound
    }

    if (!args.hint.empty() && connected && !hinted) {
      std::vector<int64_t> ids;
      if (args.hint == "others") {
        for (auto id : client.missing_locations()) {
          if (auto c = client.lookup(id); c && !c->own_world) ids.push_back(id);
        }
      } else {
        for (size_t at = 0; at <= args.hint.size();) {
          auto comma = args.hint.find(',', at);
          if (comma == std::string::npos) comma = args.hint.size();
          ids.push_back(std::stoll(args.hint.substr(at, comma - at)));
          at = comma + 1;
        }
      }

      if (!ids.empty()) {
        hinted = true;
        std::printf("hint: %s\n", join(ids).c_str());
        client.hint_locations(ids);
        client.hint_locations(ids);  // again at once: batched into one request
      }
    }

    // one budgeted batch per "tick"
    bool const may_apply = !args.apply_online || connected;
    if (applied < apply_limit && may_apply) {
      auto batch = client.pending_items(std::min(args.budget, apply_limit - applied));
      if (!batch.items.empty()) {
        std::printf("apply %s: %zu items from entry %lld:", mode_name(batch.mode),
                    batch.items.size(), static_cast<long long>(batch.items.front().index));
        std::map<int64_t, int> counts;
        for (const auto& item : batch.items) ++counts[item.item];
        for (auto [id, n] : counts) {
          std::printf(" %dx%lld", n, static_cast<long long>(id));
        }
        std::printf("\n");

        for (const auto& item : batch.items) {
          if (batch.mode == gml::archipelago::ItemBatch::Mode::Found) {
            client.mark_found(item.location);
          } else if (batch.mode != gml::archipelago::ItemBatch::Mode::Retry && held < args.hold) {
            ++held;
            client.mark_held(item.index, gml::archipelago::HoldKind::Temporary,
                             "smoke: inventory full");
            std::printf("held entry %lld\n", static_cast<long long>(item.index));
            continue;
          } else {
            client.mark_applied(item.index);
          }
          ++applied;
        }
      }
    }

    if (args.until_confirmed && confirmed_ours) break;
    if (args.until_resolved && resolved) break;
    // NOLINTNEXTLINE(bugprone-unsafe-functions) -- the stand-in game's frame, at 60 a second
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }

  auto b = client.binding();
  std::ofstream(args.save) << b.encode() << "\n";  // the game's save write

  std::printf("state: %s\n", client.state() == gml::archipelago::ConnectionState::Connected
                                 ? "connected"
                                 : "not connected");
  std::printf("bound: %s\n", b.bound() ? "yes" : "no");
  std::printf("applied_count: %lld\n", static_cast<long long>(b.applied_count));
  std::printf("pickups: %zu\n", b.pickups.size());
  for (const auto& h : client.held_items()) {
    std::printf("held item: entry %lld item %lld: %s\n", static_cast<long long>(h.item.index),
                static_cast<long long>(h.item.item), h.reason.c_str());
  }
  std::printf("pending items: %zu\n", client.pending_count());
  for (const auto& c : client.checks()) {
    std::printf("logged check %lld: %s\n", static_cast<long long>(c.location),
                c.confirmed ? "confirmed" : "pending");
  }
  std::printf("pending checks: %zu\n", client.pending_check_count());
  auto missing = client.missing_locations();
  std::printf("missing: %s\n", join(missing).c_str());

  if (args.lookup) {
    for (auto id : missing) {
      if (auto c = client.lookup(id)) {
        std::printf("lookup %lld: %s for %s (%s, %s), flags %u\n", static_cast<long long>(id),
                    c->item_name.c_str(), c->player_name.c_str(), c->game.c_str(),
                    c->own_world ? "own world" : "another world", c->flags);
      } else {
        std::printf("lookup %lld: unknown\n", static_cast<long long>(id));
      }
    }
  }
  return 0;
}
