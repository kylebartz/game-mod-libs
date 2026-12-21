# archipelago: design contract

What the Archipelago client core promises, to the players of a mod built on it and to whoever
changes it. The protocol itself is Archipelago's
[network protocol](https://github.com/ArchipelagoMW/Archipelago/blob/main/docs/network%20protocol.md);
this document only covers the decisions a client has to make on top of it.

The library is a client core for native game mods: it connects to an Archipelago (AP) server,
keeps track of items and checks, and hands them to the game when the game is ready. It knows
nothing about any specific game, loader or tool, and takes every path it writes to from the game
integration.

## Words

- **Slot**: one player in a multiworld, identified by the room's **seed** (`seed_name`) and the
  slot number. The slot name is what the player types to connect.
- **Item**: something the server gives the slot. The server keeps every slot's items in one
  ordered list (the *ReceivedItems* list); an item is identified by its **index** in that list.
- **Check**: a location the player has reached in the game (a chest opened, a boss killed).
  Sending it to the server is what releases the item placed there, to whichever world owns it.
- **Goal**: the slot's win condition. Reporting it is permanent.

## Items come only from the server

The library connects with `items_handling = 0b111`: items from other worlds, items from the
player's own world, and the starting inventory all arrive through the one indexed list. The game
never grants anything at pickup time; a pickup only sends a check, and the item placed there
comes back from the server, even when it belongs to the player's own world.

So there are no offline item grants. Playing offline, the player still finds pickups and their
checks are kept (see below), but the items behind them arrive on the next connection.

### Which items a save has received

The question the library answers exactly is "has this save received item instance X?".

- Every item instance has a unique, stable identity: its **index** in the slot's ReceivedItems
  list. The server only ever appends to that list and never reorders it. Every item the API hands
  out (`apc::Item`) carries its `index`.
- For items from real locations, (finding player, location) is unique too. Items with special
  locations are only unique by index: the spec reserves IDs ≤ 0 for Archipelago and names
  location `-1` (*Cheat Console*: `!getitem`, admin `/send`) and `-2` (*Server*: typically the
  starting inventory). Identical entries (same item, location and finder) are distinct
  instances and are never deduplicated by content.
- Items are applied **strictly in order**, so the instances a save has received are always the
  first N of the list. `applied_count` *is* that set, stored as one number: exact, not an
  approximation. It never depends on how the game represents items (stacks, merged potions), so
  the game's own data is never consulted to decide what was received.
- Out of order is not allowed. If the game can't apply an item right now, the integration either
  waits (later items queue behind it), or delivers it in a form the save can always hold
  (storage, a mailbox), which counts as applied.

A game save is **bound** to one slot. The binding (`apc::SaveBinding`) stores:

| Field | Meaning |
|---|---|
| `seed` | the room's `seed_name` |
| `slot`, `slot_name` | the slot number, and the name used to connect |
| `applied_count` | how many entries of the slot's item list this save has applied |

The real requirement: **`applied_count` is saved in the same save write as the items' effects**,
so the two always roll back together. The game stores the binding in its save; the library
offers `encode()` / `decode()` for a one-line text form.

On every connect (and resync) the server sends its whole list. The library replays it from the
save's `applied_count`: every item at index `applied_count` and later is offered to the game, in
order, and each one the game applies moves `applied_count` up by one.

What follows from that:

- A **new save** starts unbound with `applied_count = 0`. It is bound to the slot at its first
  successful connection and then receives every item the slot has ever received.
- **Reloading an older save** restores its older `applied_count`, so the items applied after
  that save are offered again. That is right, because the inventory rolled back too.
- **Quitting without saving** loses the applied items with the rest of the unsaved progress; they
  are offered again next time.
- A save bound to **another seed or slot** is refused, not mixed: the library sends nothing for it
  and offers it no items, and reports a binding problem the game shows to the player. It never
  sends one multiworld's checks to another.
- If the server's list is **shorter than `applied_count`** (a different or regenerated room under
  the same seed, or one re-hosted without its save), the save is refused the same way: the
  library offers nothing and reports `ServerRolledBack` instead of granting anything twice. (A
  re-hosted room whose list has since grown past `applied_count` again can't be told apart from
  the right one; that would need a hash of the applied entries in the binding, which isn't built.)

### Handing items to the game

The game decides when an item can be applied (not during a loading screen, a cutscene, a menu,
or while the player is dead). Items wait in the library until then, and a slot can have many:
joining a long-running multiworld can mean 10,000 items to replay.

- The I/O thread parses and queues items. The game thread **pulls** them when it is ready; the
  library never pushes them.
- `pending_items(max)` returns a batch of up to `max` items, in list order, all of one **mode**:
  - **Catch-up**: the backlog from `applied_count`, after connecting or loading a save. Apply it
    silently and show one summary ("received 37 items").
  - **Live**: items that arrived during play. Only these deserve a notification each.
- The game sets its own **budget per tick**: it takes up to N items, or stops when its time is
  up, reports how many it applied with `mark_applied(count)`, and continues next tick. Order is
  kept.
- `count_by_item(batch.items)` turns a batch into (item id, count) pairs, so a game can add 37 of
  one item in one call. The entries stay available for items where order matters (progressive
  items).
- `applied_count` advances only for items the game reports applied, and is written only by the
  game's own save, together with the items' effects; never one save per item. If the game
  crashes mid-batch, both roll back to the last save and the items are offered again.
- What happens at an inventory cap is the game's policy, but it must not be silent:
  `report_overflow(item, what)` logs it. The game then either leaves the item pending (later
  items wait behind it) and retries, or delivers it in a form the save can always hold (storage,
  a mailbox, a conversion) and marks it applied. Items are never dropped silently.

On the network side the same scale applies: the library sends one batched `LocationScouts` for
all of the slot's locations at connect (never one per pickup; `scouted(location)` answers from
it), apclientpp caches each game's data package by checksum in Archipelago's shared cache, and
prints for the UI are filtered to the ones that involve this slot and rate limited (see
`Config`).

## Checks belong to the slot, not to a save

A check is made once, in the world, and is permanent on the server. So the library keeps checks
in a **check log** on disk, one per slot, outside the save:

1. When the mod detects a check, the library appends it to the log and flushes it **before**
   trying to send it.
2. Nothing the game does undoes a logged check: not reloading or deleting a save, not going
   offline, not quitting. (Editing the file by hand can; see
   [When the file changes under the game](#when-the-file-changes-under-the-game).)
3. On every connect, the library sends the whole log, and the goal if it is logged. The server's
   `LocationChecks` is idempotent, so there is no separate "unsent" queue: a check is **pending**
   while it is in the log but not yet in the server's `checked_locations`.
4. Which pickups the world shows as collected comes from the log plus the server's
   `checked_locations` (which also holds checks made by a co-op partner, a release, or an admin),
   never from the save.

Consequences:

- Redoing a logged check after reloading an older save sends a harmless duplicate and never
  yields a second item: the item list is the server's, and the server gives each location's item
  once.
- A check the mod **failed** to detect (a bug) is not in the log, so once a fixed mod detects it,
  redoing it works.
- Before sending, every logged ID is compared with the slot's locations from `Connected`
  (`missing_locations` ∪ `checked_locations`). Unknown IDs are reported as warnings and not sent.

### Offline must not look like a bug

Because items only come from the server, a player offline sees pickups that give nothing. The
library gives the UI what it needs to say why:

- `check()` returns whether the check is being **sent** now or was **saved and sends on
  reconnect**.
- `checks()` lists every logged check as pending or confirmed by the server, and
  `pending_check_count()` counts the pending ones. Confirmation comes from the server's
  `checked_locations`, so it is only known once connected in this session: offline, after a
  restart, every logged check counts as pending until the next connection says otherwise.

### The goal

Reaching the goal is logged like a check, sent at once if connected, and sent again on every
connect (`StatusUpdate` with `CLIENT_GOAL`, which the server also treats as idempotent).

## The check log file

Plain UTF-8 text, one entry per line, so a player can read it, and so a crash can at worst tear
the last line.

```
archipelago-checks 1
seed 38274619283746 slot 2 name Player
check 5900012 2026-12-21T18:04:11Z 0.3.0
goal 2026-12-21T19:30:00Z 0.3.0
```

| Line | Fields |
|---|---|
| `archipelago-checks <version>` | always first; the format version, `1` |
| `seed <seed> slot <n> name <name>` | always second; the slot the file belongs to |
| `check <location id> <time> <mod version>` | one per check, in the order they were made |
| `goal <time> <mod version>` | at most one |

- `<time>` is UTC, ISO 8601 (`YYYY-MM-DDTHH:MM:SSZ`). `<mod version>` is the version of the mod
  that detected the check, as the game integration gives it. It is recorded so a later fix
  release can tell which still-unsent entries an older, broken release made (skipping them is not
  built yet).
- `<seed>` and `<mod version>` are single words. `<name>` is the rest of the line, so it may
  contain spaces. In all three, `%`, control characters and (except in the name) spaces are
  written as `%XX` (hex of the UTF-8 byte); everything else, other languages included, is
  written as is.
- Each entry is one append of one whole line, flushed to disk. Each location appears at most
  once; a check that is already logged is not written again.
- **Location:** the game integration picks the directory; the convention is an `archipelago/`
  folder beside the game's saves. `CheckLog::file_name(seed, slot)` gives the file name
  (`checks-<seed>-<slot>.txt`). One file per seed and slot.
- The library **never deletes** a log, and has no "forget this seed" operation.

### Reading it

The reader is strict and predictable, because players may open or hand-edit the file:

- A UTF-8 byte order mark at the start and CRLF line endings (both of which Notepad may add) are
  accepted.
- Blank lines and lines starting with `#` are ignored.
- A malformed or unknown line is skipped with a warning naming its line number, and is never
  guessed at. The rest of the file still loads. Extra fields at the end of a known line are
  ignored, so a later format can add fields without breaking older readers.
- A last line with no line ending is used if it is a complete entry (Notepad saves files that
  way) and otherwise ignored as torn. The next append first ends that line.
- A file that is not text at all (it holds NUL bytes, for example because it was saved as
  UTF-16), whose first line is not `archipelago-checks <version>`, whose version is newer than the
  reader knows, or whose second line names another seed or slot is **unreadable**: the library
  reports it and never writes to it. Checks are then kept in memory and still sent, but are only
  safe on the server until the file is fixed.
- Every version can read every older version's files. The version number only changes if a
  change would make older readers misread a file; new kinds of lines don't change it.

### When the file changes under the game

An editor left open can save an older copy over the file while the game appends to it. The
library keeps every check it has seen this session in memory, and before each append checks
that the file is still what it last wrote (its size and modification time). If it is not, the
library re-reads the file, keeps everything in it (unknown lines too), adds the checks from
memory that are missing, writes the result to a temporary file and renames it over the log, and
reports a warning.

What that protects, exactly:

- Checks the server has received are permanent: on connect they come back in
  `Connected.checked_locations`, whatever the file says.
- Unsent checks live in the log. While the game runs, the library also keeps them in memory and
  restores them if the file is overwritten or lines are removed.
- With the game closed, deleting a line really removes that unsent check. On the next start it is
  as if it never happened: the pickup shows as uncollected and can be collected again.
- Deleting lines for checks the server already has changes nothing.

There are no checksums or signatures. Archipelago trusts clients anyway (anyone can send
`LocationChecks` from a script), so the log adds no new way to cheat, and readability wins.

## Saves that are not bound yet

A new save is bound at its first connection. Checks it makes before that (playing a new save
offline) have no log to go to yet: the library keeps them in memory and writes them to the log
when the save is bound. They are lost if the game quits first, so a game integration should
connect before a new save starts making checks.

## Threads

- The network runs on **its own I/O thread**, owned by the library: the WebSocket, JSON
  parsing, the handshake, automatic replies (resync, resending checks on connect) and reconnects.
  The connection survives long loading screens, during which the game thread does not run.
- The **game thread** calls `poll()` (once a frame is fine) and gets the events since the last
  call. Every call the game makes (`check`, `goal`, `say`, `send_death`, `load_save`, ...) is
  thread-safe and never waits for the network. Only `check()` and `goal()` touch the disk (one
  small append each).
- Items are applied only when the game says so: it takes `pending_items()` and reports what it
  applied with `mark_applied(count)`, in order, on its own thread.

## Events

`poll()` returns UI-agnostic events, so a game can show them natively or in an overlay:

| Event | When |
|---|---|
| `Connected` | slot connected (team, slot, `slot_data` as JSON text) |
| `Disconnected` | connection lost; the library reconnects by itself |
| `Refused` | the server refused the slot (wrong name, password, game, version) |
| `SaveBound` | a new save was bound; store the binding |
| `BindingProblem` | the loaded save belongs to another seed or slot, or the server rolled back |
| `ItemsAvailable` | `pending_items()` has items to apply |
| `ChecksConfirmed` | the server confirmed logged checks |
| `Print` | a chat or server message, as plain text |
| `DeathLink` | another player died (with DeathLink on); our own echoes are filtered out |
| `Log` | a warning or note for the mod's log (check log warnings, unknown IDs, ...) |

## Integrating a game

Guidance for the code between this library and a game.

- The only thing a game saves about received items is `applied_count` (in the binding). There
  is no per-item "already granted" cache: it would be a second copy of the truth that can drift.
- As extra protection (not the mechanism: that is `applied_count`), apply **unique items** (key
  items, abilities, upgrades, story flags) idempotently, as "make sure the player has X", never
  "add X". Replaying them is then harmless, and a wrong `applied_count` caused by a bug fixes
  itself for them. **Consumables** can only be counted, so `applied_count` is their only record.
- Store the binding **inside the game's own save** if at all possible, so it is written in the same
  save as the items' effects. A separate file can get out of step with the save on a crash; a game
  that has to use one must document that risk.
- Treat `ServerRolledBack` (`applied_count` greater than the server's item count: a different or
  regenerated room) like a seed or slot mismatch: refuse the save with a clear message.
- Optionally, offer a "re-apply unique items" action for support: walk `received_items()` and
  make sure the player has every unique item in it. It is safe because it is idempotent, and it
  fixes saves broken by a bug without duplicating consumables.
- Connect before a new save starts making checks (see
  [Saves that are not bound yet](#saves-that-are-not-bound-yet)).

## Not built yet

- Skipping still-unsent entries by mod version (the log records the version so this can come).
- Hints, data storage, location scouts and the data package's names in events.
