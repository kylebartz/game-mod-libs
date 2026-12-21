// A stand-in for a game, driven by smoke-test.sh against a real Archipelago server: loads a
// "save" (a file holding the binding), connects, applies items, makes checks, and saves again.
//
//   apc-smoke --server <url> --game <game> --slot <name> --dir <check log dir> --save <file>
//             [--apply <n>|all] [--check <id>|first-missing] [--goal] [--wait <seconds>]
//             [--until-confirmed] [--budget <n>]
//
// Prints one line per event and a summary; the script greps them.
#include <apc/client.hpp>

#include <algorithm>
#include <filesystem>
#include <type_traits>
#include <variant>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

namespace {

struct Args {
  std::string server, game, slot, dir, save, apply = "0", check;
  bool goal = false, until_confirmed = false;
  double wait = 5;
  size_t budget = 100;
};

[[noreturn]] void usage() {
  std::fprintf(stderr, "usage: see the comment at the top of tests/smoke.cpp\n");
  std::exit(2);
}

Args parse(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string k = argv[i];
    auto value = [&]() -> std::string {
      if (i + 1 >= argc) usage();
      return argv[++i];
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
    else if (k == "--check")
      a.check = value();
    else if (k == "--goal")
      a.goal = true;
    else if (k == "--wait")
      a.wait = std::stod(value());
    else if (k == "--until-confirmed")
      a.until_confirmed = true;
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

}  // namespace

int main(int argc, char** argv) {
  Args args = parse(argc, argv);
  std::setvbuf(stdout, nullptr, _IONBF, 0);

  apc::SaveBinding binding;
  if (std::ifstream in(args.save); in) {
    std::string line;
    std::getline(in, line);
    if (auto b = apc::SaveBinding::decode(line)) binding = *b;
  }
  std::printf("save: %s\n", binding.bound() ? binding.encode().c_str() : "new");

  apc::Config cfg;
  cfg.game = args.game;
  cfg.server = args.server;
  cfg.slot_name = args.slot;
  cfg.mod_version = "smoke-1";
  cfg.print_others_items = true;
  cfg.check_log_path = [dir = args.dir](const std::string& seed, int slot) {
    return std::filesystem::path(dir) / apc::CheckLog::file_name(seed, slot);
  };
  apc::Client client(cfg);
  client.load_save(binding);

  bool connected = false, checked = false, confirmed_ours = false;
  int64_t our_check = -1;
  size_t applied = 0;
  size_t apply_limit = args.apply == "all" ? SIZE_MAX : std::stoul(args.apply);
  auto start = std::chrono::steady_clock::now();
  auto deadline = start + std::chrono::milliseconds(static_cast<int>(args.wait * 1000));

  auto do_check = [&] {
    if (checked || args.check.empty()) return;
    if (args.check == "first-missing") {
      auto missing = client.missing_locations();
      if (missing.empty()) return;
      our_check = missing.front();
    } else {
      our_check = std::stoll(args.check);
    }
    checked = true;
    auto r = client.check(our_check);
    const char* names[] = {"sending", "saved offline, sends on reconnect", "held", "no save"};
    std::printf("check %lld: %s\n", static_cast<long long>(our_check), names[static_cast<int>(r)]);
    if (args.goal) client.goal();
  };

  while (std::chrono::steady_clock::now() < deadline) {
    for (auto& ev : client.poll()) {
      std::visit(
          [&](auto& e) {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, apc::event::Connected>) {
              connected = true;
              std::printf("event: connected team %d slot %d\n", e.team, e.slot);
            } else if constexpr (std::is_same_v<T, apc::event::Disconnected>) {
              std::printf("event: disconnected\n");
            } else if constexpr (std::is_same_v<T, apc::event::Refused>) {
              std::printf("event: refused\n");
            } else if constexpr (std::is_same_v<T, apc::event::SaveBound>) {
              std::printf("event: save bound: %s\n", e.binding.encode().c_str());
            } else if constexpr (std::is_same_v<T, apc::event::BindingProblem>) {
              std::printf("event: binding problem %d: %s\n", static_cast<int>(e.kind),
                          e.message.c_str());
            } else if constexpr (std::is_same_v<T, apc::event::ItemsAvailable>) {
              std::printf("event: items available %zu\n", e.count);
            } else if constexpr (std::is_same_v<T, apc::event::ChecksConfirmed>) {
              std::printf("event: checks confirmed %s\n", join(e.locations).c_str());
              for (auto id : e.locations) confirmed_ours = confirmed_ours || id == our_check;
            } else if constexpr (std::is_same_v<T, apc::event::Print>) {
              std::printf("print [%s]: %s\n", e.type.c_str(), e.text.c_str());
            } else if constexpr (std::is_same_v<T, apc::event::DeathLink>) {
              std::printf("event: death link from %s\n", e.source.c_str());
            } else if constexpr (std::is_same_v<T, apc::event::Log>) {
              std::printf("log: %s\n", e.text.c_str());
            }
          },
          ev);
    }
    // one budgeted batch per "tick"
    if (applied < apply_limit) {
      auto batch = client.pending_items(std::min(args.budget, apply_limit - applied));
      if (!batch.items.empty()) {
        bool catch_up = batch.mode == apc::ItemBatch::Mode::CatchUp;
        std::printf("apply %s: %zu items from entry %lld:", catch_up ? "catch-up" : "live",
                    batch.items.size(), static_cast<long long>(batch.items.front().index));
        for (auto [id, n] : apc::count_by_item(batch.items)) {
          std::printf(" %lldx%lld", static_cast<long long>(n), static_cast<long long>(id));
        }
        std::printf("\n");
        client.mark_applied(batch.items.size());
        applied += batch.items.size();
      }
    }
    if (connected) do_check();
    if (!connected && client.binding().bound() && !args.check.empty() &&
        args.check != "first-missing" &&
        std::chrono::steady_clock::now() - start > std::chrono::milliseconds(500)) {
      do_check();  // offline
    }
    if (args.until_confirmed && confirmed_ours) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }

  auto b = client.binding();
  if (b.bound()) std::ofstream(args.save) << b.encode() << "\n";
  std::printf("state: %s\n",
              client.state() == apc::ConnectionState::Connected ? "connected" : "not connected");
  std::printf("applied_count: %lld\n", static_cast<long long>(b.applied_count));
  auto pending = client.pending_items();
  std::printf("pending items: %zu\n", pending.items.size() + pending.remaining);
  for (const auto& c : client.checks()) {
    std::printf("logged check %lld: %s\n", static_cast<long long>(c.location),
                c.confirmed ? "confirmed" : "pending");
  }
  std::printf("pending checks: %zu\n", client.pending_check_count());
  std::printf("missing: %s\n", join(client.missing_locations()).c_str());
  return 0;
}
