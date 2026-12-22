# archipelago

The client core of an [Archipelago](https://archipelago.gg) multiworld mod: connects a game to an
Archipelago server, and keeps track of the items the game has to apply and the checks it has
made, so that reloading saves, playing offline and reconnecting all do the right thing.

It knows nothing about any specific game. A game integration tells it which save is loaded and
which checks the player made, and applies the items it hands out. [SPEC.md](SPEC.md) is the
specification: what the library does with items, checks and saves, and what an integration must
do in return. Read it before integrating a game.

## Using it in a project

With [game-mod-libs](../README.md) fetched (`GML_ARCHIPELAGO` on):

```cmake
target_link_libraries(my-mod PRIVATE gml::archipelago)
```

| Target | What |
|---|---|
| `gml::archipelago` | the client (`gml/archipelago/client.hpp`), with its network on its own thread |
| `gml::archipelago-core` | just the check log, item and cache logic (`gml/archipelago/check_log.hpp`, `items.hpp`, `item_list_cache.hpp`, `location_cache.hpp`), no dependencies |

Both are static libraries; the client's dependencies are built into it. They use the including
project's `CMAKE_MSVC_RUNTIME_LIBRARY`.

```cpp
#include <gml/archipelago/client.hpp>

namespace ap = gml::archipelago;

ap::Config config;
config.game = "My Game";                   // the apworld's game name
config.server = "archipelago.gg:38281";    // tries wss://, then ws://
config.slot_name = "Player";
config.mod_version = "0.3.0";
config.check_log_dir = save_dir / "archipelago";
ap::Client client(config);

// a new game: ap::SaveBinding::create(), stored in the save from the start
client.load_save(binding_from_save);

// every frame, on the game thread:
for (auto& event : client.poll()) {
  // show it; answer event::BindProposed with client.confirm_bind() or client.decline_bind()
}
if (game_can_take_items) {
  auto batch = client.pending_items(64);   // a budget per frame
  for (const auto& item : batch.items) {
    if (batch.mode == ap::ItemBatch::Mode::Found) {
      give(item.item);                     // an own-world item, granted at pickup
      client.mark_found(item.location);
    } else if (give(item.item)) {
      client.mark_applied(item.index);
    } else {
      client.mark_held(item.index, ap::HoldKind::Temporary, "inventory full");
    }
  }
}
// when the player opens a chest:
client.check(location_id);                 // saved to the check log, then sent
auto contents = client.lookup(location_id);  // what is there, offline too once connected
// at a safe point, e.g. after the player frees space:
client.retry_held();
// on event::ServerRollback: show its message; optionally offer client.preview_resync(), then
// client.resync()
// when the game saves, in the same write as the items' effects:
save.archipelago = client.binding().encode();
```

## Testing

The core is portable, so its tests run on Linux: `cmake --workflow --preset native` (in the Nix
dev shell) builds everything natively and runs the unit tests.

`tests/smoke-test.sh` (installed to `build/native/stage/bin`) runs a stand-in game
(`gml-archipelago-smoke`) against a real Archipelago server on localhost: binding new saves
(connected first, or played offline first; confirmed and declined), held items, own-world grants
at pickup online and offline, offline lookups, a server restart, an older save, a save from
another seed, and a server restored from an older backup (detected, cleared by restoring the
newer backup, and re-synced). It needs Archipelago's generator and server on PATH; the Nix dev
shell provides them on x86_64 Linux.

## Third-party code

Fetched by CMake at pinned versions (archive hashes in [CMakeLists.txt](CMakeLists.txt)) and
built into `gml::archipelago`. A mod that ships it must ship these licenses too.

| Project | Version | License | Used for |
|---|---|---|---|
| [apclientpp](https://github.com/black-sliver/apclientpp) | 0.6.6 | MIT | the Archipelago protocol |
| [IXWebSocket](https://github.com/machinezone/IXWebSocket) | 13.0.0 | BSD-3-Clause | WebSocket client |
| [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) | 3.6.8 | Apache-2.0 | TLS (`wss://`) |
| [zlib](https://github.com/madler/zlib) | 1.3.2 | zlib | WebSocket compression (permessage-deflate) |
| [nlohmann/json](https://github.com/nlohmann/json) | 3.12.0 | MIT | JSON |

apclientpp normally talks to its socket through [wswrap](https://github.com/black-sliver/wswrap)
(websocketpp, asio and OpenSSL). `src/wswrap/wswrap.hpp` implements wswrap's interface over
IXWebSocket instead; no wswrap code is used.

## License

MIT, see [LICENSE](../LICENSE).
