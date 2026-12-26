# archipelago

The client core of an [Archipelago](https://archipelago.gg) multiworld mod: connects a game to an
Archipelago server, and keeps track of the items the game has to apply and the checks it has
made, so that reloading saves, playing offline and reconnecting all do the right thing.

It knows nothing about any specific game, and does two things only: it enforces Archipelago's
correctness rules (checks are never lost, a save belongs to one slot, every item is given exactly
once per save, a server that lost progress is detected), and it gives access to the protocol.
Everything players see (text, prompts, which server messages to show, DeathLink) is the mod's.
Options are kept to the minimum, so mods built on it behave alike. [SPEC.md](SPEC.md) is the
specification: what the library does with items, checks and saves, and what an integration must
do in return. Read it before integrating a game.

## Using it in a project

With [game-mod-libs](../README.md) fetched (`GML_ARCHIPELAGO` on):

```cmake
target_link_libraries(my-mod PRIVATE gml::archipelago)
```

| Target | What |
|---|---|
| `gml::archipelago` | the client (`gml/archipelago/client.h`): the session and the core, with the correctness rules enforced. What a mod normally uses |
| `gml::archipelago-session` | just the protocol (`gml/archipelago/session.h`): one connection on its own thread, server packets as events to pull, plain send calls |
| `gml::archipelago-core` | just the check log, item and cache logic (`check_log.h`, `items.h`, `item_list_cache.h`, `location_cache.h`), no network, no threads, no dependencies |

All are static libraries; the session's dependencies are built into it. They use the including
project's `CMAKE_MSVC_RUNTIME_LIBRARY`.

```cpp
#include "gml/archipelago/client.h"

namespace ap = gml::archipelago;

ap::Config config;
config.game = "My Game";                   // the apworld's game name
config.mod_version = "0.3.0";
config.check_log_dir = save_dir / "archipelago";
ap::Client client(config);

// a new game: ap::SaveBinding::Create(), stored in the save from the start
client.LoadSave(binding_from_save);
// when the game is ready to connect (before or after loading a save); reconnects by itself
client.Connect("archipelago.gg:38281", "Player");

// every frame, on the game thread:
for (auto& event : client.Poll()) {
  // Show events in the game's own words. Keep the proposal ID while asking the player.
  // Answer with client.AnswerBind(proposal_id, ap::BindDecision::kConfirm) or kDecline.
  // A false result means the proposal expired. Discard that answer.
}
if (game_can_take_items) {
  auto batch = client.PendingItems(64);   // a budget per frame
  for (const auto& item : batch.items) {
    const bool given = Give(item.item);
    bool reported = false;
    if (batch.mode == ap::ItemBatch::Mode::kFound) {
      reported = given ? client.MarkFound(item.location)
                       : client.MarkFoundHeld(item.location, ap::HoldKind::kTemporary,
                                              "inventory full");
    } else {
      reported = given ? client.MarkApplied(item.index)
                       : client.MarkHeld(item.index, ap::HoldKind::kTemporary, "inventory full");
    }
    if (!reported) {
      // Stop delivery and resolve the failed report before pulling another batch.
      HandleItemReportFailure(item, given);
      break;
    }
  }
}
// when the player opens a chest:
(void)client.Check(location_id);           // kDeliver, saved to the check log, then sent
// ... or, if the game's own pickup gave the player the own-world item already:
if (client.Check(location_id, ap::OwnItem::kAlreadyGiven) == ap::CheckResult::kRetryGrantReport) {
  // Retry only Check with kAlreadyGiven at this location before pulling items or saving.
  RetryNativeGrantReport(location_id);
}
auto contents = client.Lookup(location_id);  // what is there, offline too once connected
// when a shop opens: let the receivers know where their items are
client.HintLocations(shop_location_ids);
// at a safe point, e.g. after the player frees space:
client.RetryHeld();
// on event::ServerRollback: tell the player; optionally offer client.PreviewResync(), then
// client.Resync()
// when the game saves, in the same write as the items' effects:
save.archipelago = client.Binding().Encode();
```

## Testing

The core is portable, so its tests run on Linux: `cmake --workflow --preset native` (in the Nix
dev shell) builds everything natively and runs the tests under AddressSanitizer and
UndefinedBehaviorSanitizer, `--preset native-tsan` under ThreadSanitizer.

`gml-archipelago-fake-server-tests` (in CTest too, on Linux and Windows, one CTest test per case
so they run side by side; `ctest -R <name>` runs one) runs the client against
a scripted fake server in the same process (`tests/fake_server.h`: IXWebSocket's server side,
plain `ws://` on 127.0.0.1, an ephemeral port), for what a real server can't be made to do on
demand: server rollbacks and re-syncs (matched by identity; unavailable without the item list
cache; waiting for the readiness probe), connections dropped mid-items, between a check and its
answer, during connect and while a bind is proposed, sends racing a closing socket, a backlog of
10,000 items (it prints timings and memory), malformed and out-of-order packets, and binding to
another seed or slot. Both test programs are doctest's: `-tc=<name>` runs one test,
`-tc='*part*'` those matching, `--help` lists the rest.

`tests/smoke-test.sh` (installed to `build/native/stage/bin`) runs a stand-in game
(`gml-archipelago-smoke`) against a real Archipelago server on localhost: binding new saves
(connected first, or played offline first; confirmed and declined), held items, own-world grants
at pickup online and offline, offline lookups, a server restart, an older save, a save from
another seed, and a server restored from an older backup (detected, cleared by restoring the
newer backup, and re-synced). A second, two-player seed covers hints for the other player's items
at our locations, names that arrive after the confirmation they belong to, a confirmation raised
once across sessions, and an own-world item the game gave itself. It needs Archipelago's
generator and server on PATH; the Nix dev shell provides them on x86_64 Linux. `SMOKE_RUNNER`
runs the client elsewhere (another machine); see the script.

## Third-party code

Fetched by CMake at pinned versions (archive hashes in [CMakeLists.txt](CMakeLists.txt)) and
built into `gml::archipelago-session`. A mod that ships it must ship these licenses too.

| Project | Version | License | Used for |
|---|---|---|---|
| [apclientpp](https://github.com/black-sliver/apclientpp) | 0.6.6 | MIT | the Archipelago protocol |
| [IXWebSocket](https://github.com/machinezone/IXWebSocket) | 13.0.0 | BSD-3-Clause | WebSocket client |
| [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) | 3.6.8 | Apache-2.0 | TLS (`wss://`) |
| [zlib](https://github.com/madler/zlib) | 1.4 | zlib | WebSocket compression (permessage-deflate) |
| [nlohmann/json](https://github.com/nlohmann/json) | 3.12.0 | MIT | JSON |
| [doctest](https://github.com/doctest/doctest) | 2.5.3 | MIT | the tests only (never in a library) |

apclientpp normally talks to its socket through [wswrap](https://github.com/black-sliver/wswrap)
(websocketpp, asio and OpenSSL). `src/wswrap/wswrap.hpp` implements wswrap's interface over
IXWebSocket instead; no wswrap code is used.

## License

MIT, see [LICENSE](../LICENSE).
