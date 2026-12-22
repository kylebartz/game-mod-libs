# archipelago: specification

What the Archipelago client core promises, to the players of a mod built on it and to whoever
changes it, and what a game integration has to do in return. The protocol itself is
Archipelago's
[network protocol](https://github.com/ArchipelagoMW/Archipelago/blob/main/docs/network%20protocol.md);
this document only covers the decisions a client has to make on top of it.

The library is a client core for native game mods: it connects to an Archipelago (AP) server,
keeps track of items and checks, and hands items to the game when the game is ready. It knows
nothing about any specific game, loader or tool, and takes every path it writes to from the game
integration.

[Part 1](#part-1-what-the-library-does) is what the library does and enforces.
[Part 2](#part-2-the-integration-contract) is what a game integration must, should and may do. In
part 2 the key words **MUST**, **MUST NOT**, **SHOULD**, **SHOULD NOT** and **MAY** are used as in
[RFC 2119](https://www.rfc-editor.org/rfc/rfc2119).

In one line each, for players:

- **A save belongs to the slot it first connects to. Until then, it keeps its own checks.**
- Checks are never lost: they are written down before they are sent, and sent again on every
  connection.
- An item for your own world is given when you pick it up, online or offline. Items from other
  worlds arrive when you are connected.
- An item the game can't give right now is held and given later; it never blocks the items after
  it.

## Words

- **Slot**: one player in a multiworld, identified by the room's **seed** (`seed_name`) and the
  slot number. The slot name is what the player types to connect.
- **Item**: something the server gives the slot. The server keeps every slot's items in one
  ordered list (the *ReceivedItems* list); an item is identified by its **index** in that list.
- **Check**: a location the player has reached in the game (a chest opened, a boss killed).
  Sending it to the server is what releases the item placed there, to whichever world owns it.
- **Own-world item**: an item placed in this slot's world for this same slot.
- **Goal**: the slot's win condition. Reporting it is permanent.
- **Save**: one of the game's save files. Each has a **binding** (`gml::archipelago::SaveBinding`), stored in
  the save, which says which slot the save belongs to and which items it has received.

# Part 1: what the library does

## Saves and slots

### The binding

Every save gets a binding when it is created (`SaveBinding::create()`). It holds:

| Field | Meaning |
|---|---|
| `save_id` | random, 16 hex digits, made at creation; names the save's own check log |
| `seed`, `slot`, `slot_name` | the slot the save belongs to; empty seed while **unbound** |
| `applied_count` (N) | entries `[0, N)` of the slot's item list are handled (received or held) |
| `held` | entries below N that are not applied yet, each with a kind and a reason |
| `fingerprint` | a running hash of entries `[0, N)` (item, location, finding player) |
| `pickups` | own-world items granted at pickup whose server entry hasn't been applied yet |

`encode()` and `decode()` give a one-line text form:
`archipelago-save 1 id <id> applied <N> fp <hex> slot <n> seed <seed> held <count> <index>:<t|u>:<reason> ... pickups <count> <location>:<item> ... name <name>`,
with the seed, the reasons and the name `%XX`-escaped. `decode()` rejects a line that doesn't
parse, or whose held entries aren't below N.

### Binding a save

A new save starts **unbound**. It binds to the first slot it successfully connects to:

- While unbound, its checks go to its own log, `unbound-<save id>.checks`, in the same folder as
  the slot logs (see [the check log](#the-check-log-file)), and it receives no items.
- On the first successful `Connected` with the save loaded, the library emits
  `event::BindProposed` (seed, slot, name, and how many checks the save has made). The game
  answers with `confirm_bind()` or `decline_bind()`. With `Config::confirm_bind = false` it binds
  at once without asking.
- Declined, the save stays unbound and is proposed again on the next `connect()` (not again in
  the same connection).
- Confirmed, the save binds: its own log is merged into the slot's log (one write), the merged
  checks are sent, the unbound file is renamed to `merged-<save id>-into-<seed>-<slot>.checks`
  (with `.2`, `.3`, ... if that name exists), and `event::SaveBound` carries the new binding. The
  file is never deleted: it shows which slot its checks went to.
- Both orders work: connect and then start a new game, or start a new game, play offline and
  connect later.

### A bound save

- A bound save connects as its own slot (`slot_name`), whatever the configured name is.
- A save bound to **another seed** is refused: the library sends nothing for it, offers it no
  server items, and emits `BindingProblem::SeedMismatch`. It never sends one multiworld's checks
  to another. A connection to another slot of the same seed is refused the same way
  (`SlotMismatch`).
- On every connection the library checks the server's list against the save: if it is shorter
  than N, or its first N entries don't match the fingerprint (a room re-hosted without its save,
  or regenerated), it emits `BindingProblem::ServerRolledBack` once and offers no server items
  until the list matches again. Nothing is granted twice.

## Items

### Which items a save has received

The question the library answers exactly is "has this save received item instance X?":

- Every item instance has a unique, stable identity: its **index** in the slot's ReceivedItems
  list. The server only appends to that list and never reorders it. Every `gml::archipelago::Item` the API
  hands out carries its `index`, `item`, `location`, finding `player` and `flags`.
- For items from real locations, (finding player, location) is unique too. Items with special
  locations are only unique by index: Archipelago reserves location IDs ≤ 0, with `-1`
  (*Cheat Console*: `!getitem`, admin `/send`) and `-2` (*Server*: typically the starting
  inventory). Identical entries are distinct instances and are never deduplicated by content.
- **received(k) = k < N and k is not held.** That is exact: it never depends on how the game
  represents items (stacks, merged potions), so the game's own data is never consulted to decide
  what was received.

### Handing items to the game

The game decides when an item can be applied. Items wait in the library until then, and there
can be many: joining a long-running multiworld can mean 10,000 items to replay.

- The I/O thread parses and queues items. The game thread **pulls** them with
  `pending_items(max)`; the library never pushes them.
- A batch has up to `max` items, all of one **mode**, offered in this order:
  1. **Found**: own-world items granted at pickup (see below). Their `index` is `-1`; report each
     with `mark_found(location)`.
  2. **Retry**: held items that are due again.
  3. **CatchUp**: the backlog from N after connecting or loading a save.
  4. **Live**: entries that arrived during play.
- `mark_applied(index)` reports the next new entry (index N) or a held entry as applied.
  `mark_held(index, kind, reason)` reports that the next new entry, or a held one, can't be
  applied now: it is added to (or updated in) the held list and N moves on, so **later items keep
  flowing**. Kinds: `Temporary` (no room, wrong place) and `Unsupported` (this mod version can't
  apply it: an unknown item, a bug).
- Held entries are offered again (as Retry) after `retry_held()`, and in every new session (on
  loading the save). `held_items()` lists them with their kind and reason.
- `count_by_item(batch.items)` turns a batch into (item id, count) pairs, so a game can add 37 of
  one item in one call. The entries stay available where order matters (progressive items).
- N, the held list, the pickups list and the fingerprint change only through the game's reports
  and live in the binding, so they roll back with the save.

What follows:

- A **new save** receives every item the slot has ever received once it binds.
- **Reloading an older save** restores its older N, so the items applied after that save are
  offered again. That is right, because the inventory rolled back too.
- **Quitting without saving** loses the applied items with the rest of the unsaved progress; they
  are offered again next time.

### Own-world items at pickup

On by default (`Config::grant_own_items_at_pickup`). When a **bound** save makes a check whose
cached scout says the item there is for **this exact slot**, the library offers that item at
once as a Found item, online and offline. The game grants it and reports `mark_found(location)`,
which records the location in the binding's `pickups` list.

When the server later sends its entry for that pickup (player = this slot, location in the
list), and it is the next entry, it counts as applied without granting it again: N moves on, the
location leaves the list, and `event::PickupsConfirmed` reports it as confirmed, not as a new
item. received(k) stays exact.

The rules:

- Only items whose scouted receiver is exactly this slot. Items for item-link groups and other
  players' items wait for the server.
- No grant without the location cache (never connected, file missing or damaged, unbound save)
  or without the slot's item list (live, or cached on disk) matching the save: those items wait
  for the server.
- A location already in `pickups`, already handed out as Found, or whose server entry the save
  already has (below N) is never granted again.
- On loading a bound save, own-world items of the slot's logged checks that the save doesn't
  have yet (not received, not in `pickups`) are offered the same way.
- A Found item the game hasn't reported yet gives way to the server's entry if that arrives
  first: the item is then offered once, as a server entry.
- If the server's entry for a pickup has a **different item** than was granted, the server's
  item is offered too (never dropped), the location leaves the list, and a warning is logged.
- Rollback: the list lives in the save, so an older save drops it together with the grant, and
  gets the item again (from its logged check at load, or from the server).
- A log line deleted by hand after a grant means the server never sends that entry. The location
  stays in `pickups`; that is harmless and prevents a second grant.
- Off, every item waits for the server.

### Location contents

At every slot connection the library sends one `LocationScouts` for all of the slot's locations
(`create_as_hint` 0: no hints are created) and caches the answer on disk, per seed and slot, as
`locations-<seed>-<slot>.txt` in `Config::cache_dir` (default: the check log folder). It also
caches the slot's item list, `items-<seed>-<slot>.txt`, whenever it changes.

`lookup(location)` answers from that cache, offline too: the item and its name (from the data
package), the receiving player and their name and game, whether it is for this world, and the
item's flags (progression, useful, trap).

Both files are text with a header naming the seed, slot and entry count. A file that is damaged
in any way (a bad line, a wrong count, a location twice, another seed or slot, cut short) is not
used at all, and is rewritten at the next connection.

## Checks belong to the slot, not to a save

A check is made once, in the world, and is permanent on the server. So the library keeps checks
in a **check log** on disk, one per slot (or per unbound save), outside the save:

1. When the mod detects a check, the library appends it to the log and flushes it **before**
   sending it.
2. Nothing the game does undoes a logged check: not reloading or deleting a save, not going
   offline, not quitting. (Editing the file by hand can; see
   [When the file changes under the game](#when-the-file-changes-under-the-game).)
3. On every connection, the library sends the whole log, and the goal if it is logged.
   `LocationChecks` is idempotent, so there is no separate "unsent" queue.
4. When the server confirms checks (`checked_locations`, or a `RoomUpdate`), the library records
   `confirmed <location>` lines in the log, so a check's state is known offline too: **pending**
   while it is logged but not confirmed.
5. Which pickups the world shows as collected comes from the log plus the server's
   `checked_locations` (which also holds checks made by a co-op partner, a release, or an admin),
   never from the save.

Consequences:

- Redoing a logged check after reloading an older save sends a harmless duplicate and never
  yields a second item from the server.
- A check the mod **failed** to detect (a bug) is not in the log, so once a fixed mod detects it,
  redoing it works.
- Before sending, every logged ID is compared with the slot's locations from `Connected`.
  Unknown IDs are reported as warnings and not sent.
- `check()` returns `Sending`, `SavedOffline` (sends on reconnect), `SavedUnbound` (sends once the
  save is bound) or `NoSave`. `checks()` lists every logged check as pending or confirmed, and
  `pending_check_count()` counts the pending ones.

The goal is logged like a check, sent at once if connected, and sent again on every connection
(`StatusUpdate` with `CLIENT_GOAL`, which the server treats as idempotent).

## The check log file

Plain UTF-8 text, one entry per line, so a player can read it, and so a crash can at worst tear
the last line.

```
archipelago-checks 1
seed 38274619283746 slot 2 name Player
check 5900012 2026-12-21T18:04:11Z 0.3.0
confirmed 5900012 2026-12-21T18:04:12Z
goal 2026-12-21T19:30:00Z 0.3.0
```

| Line | Fields |
|---|---|
| `archipelago-checks <version>` | always first; the format version, `1` |
| `seed <seed> slot <n> name <name>` | always second in a slot's log |
| `save <save id>` | always second in an unbound save's log instead |
| `check <location id> <time> <mod version>` | one per check, in the order they were made |
| `confirmed <location id> <time>` | the server has the check; at most one per location |
| `goal <time> <mod version>` | at most one |

- `<time>` is UTC, ISO 8601 (`YYYY-MM-DDTHH:MM:SSZ`). `<mod version>` is the version of the mod
  that detected the check, as the integration gives it, recorded so a later fix release can tell
  which unsent entries an older, broken release made.
- `<seed>`, `<save id>` and `<mod version>` are single words. `<name>` is the rest of the line,
  so it may contain spaces. In all of them, `%`, control characters and (except in the name)
  spaces are written as `%XX` (hex of the UTF-8 byte); everything else is written as is.
- Each write appends whole lines and flushes them to disk. Each (kind, location) appears at most
  once.
- **Location:** the integration picks the folder (`Config::check_log_dir`). Slot logs are
  `slot-<seed>-<slot>.checks`, unbound logs `unbound-<save id>.checks`, merged unbound logs
  `merged-<save id>-into-<seed>-<slot>.checks`, with any character a file system might refuse
  replaced.
- The library **never deletes** a log, and has no "forget this seed" operation.

### Reading it

The reader is strict and predictable, because players may open or hand-edit the file:

- A UTF-8 byte order mark at the start and CRLF line endings are accepted.
- Blank lines and lines starting with `#` are ignored.
- A malformed or unknown line is skipped with a warning naming its line number, and is never
  guessed at. Extra fields at the end of a known line are ignored, so a later format can add
  fields without breaking older readers.
- A last line with no line ending is used if it is a complete entry (Notepad saves files that
  way) and otherwise ignored as torn. The next append first ends that line.
- A file that is not text (NUL bytes, UTF-16), whose first line is not
  `archipelago-checks <version>`, whose version is newer than the reader knows, or whose second
  line names another owner is **unreadable**: the library reports it and never writes to it.
  Checks are then kept in memory and still sent, but are only safe on the server until the file
  is fixed.
- A `confirmed` line only affects what is shown as pending; every logged check is sent on every
  connection anyway.

### When the file changes under the game

An editor left open can save an older copy over the file while the game appends to it. The
library keeps every entry it has seen this session in memory, and before each write checks that
the file is still what it last wrote (size and modification time). If not, it re-reads the file,
keeps everything in it (unknown lines too), adds the entries from memory that are missing, writes
the result to a temporary file, renames it over the log, and reports a warning.

What that protects, exactly:

- Checks the server has are permanent: on connect they come back in `checked_locations`,
  whatever the file says.
- Unsent checks live in the log. While the game runs, the library also keeps them in memory and
  restores them if the file is overwritten or lines are removed.
- With the game closed, deleting a line really removes that unsent check: the pickup shows as
  uncollected and can be collected again.
- Deleting lines for checks the server already has changes nothing.

There are no checksums or signatures. Archipelago trusts clients anyway (anyone can send
`LocationChecks` from a script), so the log adds no new way to cheat, and readability wins.

## Threads

- The network runs on **its own I/O thread**, owned by the library: the WebSocket, JSON parsing,
  the handshake, automatic replies (resync, resending checks) and reconnects. The connection
  survives long loading screens, during which the game thread does not run.
- Every `Client` member function is thread-safe and never waits for the network. Only
  `load_save`, `check` and `goal` touch the disk (small writes); the I/O thread writes the caches
  and confirmations.
- apclientpp's own messages go to `event::Log`, not to stdout.

## Events

`poll()` returns UI-agnostic events, so a game can show them natively or in an overlay:

| Event | When |
|---|---|
| `Connected` | slot connected (team, slot, `slot_data` as JSON text) |
| `Disconnected` | connection lost; the library reconnects by itself |
| `Refused` | the server refused the slot (wrong name, password, game, version) |
| `BindProposed` | the unbound save can bind to this slot: confirm or decline |
| `SaveBound` | the save was bound; store the binding |
| `BindingProblem` | the save belongs to another seed or slot, or the server rolled back |
| `ItemsAvailable` | `pending_items()` has items |
| `ChecksConfirmed` | the server confirmed logged checks |
| `PickupsConfirmed` | server entries matched pickup grants and were applied silently |
| `Print` | a chat or server message, as plain text (filtered to this slot, rate limited) |
| `DeathLink` | another player died (with DeathLink on); our own echoes are filtered out |
| `Log` | a warning or note for the mod's log |

# Part 2: the integration contract

## Saves

- The integration **MUST** create every new save's binding with `SaveBinding::create()` and store
  it in that save from the start, unbound.
- It **MUST** call `load_save()` with the save's binding whenever a save is loaded or started, and
  `unload_save()` when the player leaves it.
- It **MUST** write `client.binding()` (N, the held list, the pickups list and the fingerprint)
  **in the same save write as the effects of the items it reported**. The two have to roll back
  together; this is what makes received(k) exact.
- It **SHOULD** store the binding inside the game's own save file. A separate file can get out of
  step with the save on a crash; an integration that has to use one **MUST** document that risk.
- It **MUST** answer `BindProposed` with `confirm_bind()` or `decline_bind()` (for example from a
  prompt: "Bind this save to Player in this multiworld?"), unless it sets `confirm_bind = false`.
- It **MUST** show `BindingProblem` events to the player. It **MUST NOT** try to work around a
  refused save (for example by rebinding it silently).
- It **MUST NOT** edit the binding's fields itself, other than storing and restoring it.

## Items

- The integration **MUST** apply items only through `pending_items()`, and **MUST** report every
  item of a batch before the next call: `mark_found(location)` for Found items,
  `mark_applied(index)` or `mark_held(index, kind, reason)` for the others, in batch order.
- It **MUST NOT** drop an item silently. An item it can't apply now **MUST** be held with a
  reason, or delivered in a form the save can always hold (storage, a mailbox) and marked
  applied.
- It **SHOULD** call `retry_held()` at safe points where held items may now fit (after the player
  frees inventory space, at a rest point).
- It **SHOULD** apply a budget per tick and continue next tick, rather than applying thousands of
  items in one frame.
- It **SHOULD** apply catch-up batches silently with one summary, and notify per item only for
  Live and Found ones.
- It **SHOULD** apply unique items (key items, abilities, upgrades, story flags) idempotently,
  as "make sure the player has X", never "add X". Replaying them is then harmless. Consumables
  can only be counted, so N is their only record.
- It **MUST NOT** keep its own per-item "already granted" record: it would be a second copy of
  the truth that can drift.
- It **MAY** offer a "re-apply unique items" action for support, walking `received_items()` and
  making sure the player has every unique item in it.
- It **SHOULD** turn `grant_own_items_at_pickup` off if the moment of a pickup isn't a safe point
  to apply items in that game, or if the game prefers that every item comes from the server. It
  then **SHOULD** tell the player that own-world items arrive on connection.
- When the option is on, the item a pickup grants **MUST** be the one `pending_items()` offers,
  not the game's own vanilla item for that location.

## Checks

- The integration **MUST** call `check(location)` for every check the moment it is detected,
  online or offline, bound or not, and `goal()` when the goal is reached.
- It **MUST** set `Config::check_log_dir` to a folder that survives the game's updates and
  reinstalls; the convention is an `archipelago` folder beside the game's saves.
- It **MUST** treat a location as collected if `collected(location)` says so, so a pickup
  collected in any save (or by a co-op partner) doesn't come back.

## What the player sees

- The integration **SHOULD** show the player what is pending: checks not confirmed by the server
  (`pending_check_count()`, `checks()`), and held items with their reasons (`held_items()`),
  so that playing offline and items that can't be applied yet never look like bugs.
- It **SHOULD** show the result of `check()` when it isn't `Sending` (for example "saved; sends
  when connected").
- It **MAY** use `lookup(location)` to show what a location holds (on the map, in a tooltip,
  before a pickup). Whether and how to show it, and whether to hide other players' items, is the
  mod's decision.
- How all of this is shown (an overlay, the game's own menus, notifications) is the mod's
  decision.

## Not built yet

- Skipping still-unsent entries by mod version (the log records the version so this can come).
- Hints and data storage.
