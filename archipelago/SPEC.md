# archipelago: specification

What the Archipelago client core promises, to the players of a mod built on it and to whoever
changes it, and what a game integration has to do in return. The protocol itself is Archipelago's
[network
protocol](https://github.com/ArchipelagoMW/Archipelago/blob/main/docs/network%20protocol.md); this
document only covers the decisions a client has to make on top of it.

The library is a client core for native game mods: it connects to an Archipelago (AP) server,
keeps track of items and checks, and hands items to the game when the game is ready. It knows
nothing about any specific game, loader or tool, and takes every path it writes to from the game
integration.

## What the library is for

The library does two things, and only these:

1.  **Archipelago correctness**: the rules every mod has to get right and none should get
    differently. Checks are logged before they are sent and never lost; a save belongs to one
    slot; every item instance is given exactly once per save, in a way that survives reloading,
    crashes and reconnecting; a server that lost progress is detected. These are enforced, not
    configurable.
2.  **Access to the protocol**: a connection that stays up on its own thread, every server
    packet as data, and plain calls for every request.

Everything else is the mod's: how anything looks or is worded, what to show and when, what to
filter, which tags to set. **Options are kept to the minimum**: each one is a way for two mods to
behave differently where players expect them to behave the same, so one is added only when a
real game needs it. Shared helpers for presentation come later, and only once two mods have
written the same code.

What mods do themselves:

*   All text and UI: binding prompts, rollback notices, held-item reasons, "you sent X to Y",
    summaries of catch-up batches. Events carry codes and fields, never sentences.
*   Server messages (`PrintJSON`): they arrive unfiltered and unrendered, as typed parts. Which to
    show, how often, and how to render them is the mod's decision.
*   DeathLink and other tag-based features: `SetTags()`, `Bounce()` and the `Bounced` event are
    there; the meaning of a bounce, and filtering one's own echoes, is the mod's.
*   Counting or grouping items for display.
*   When to connect: before or after loading a save, from a menu or a config file.

## Targets

| Target | What | Depends on |
|---|---|---|
| `gml::archipelago-core` | the check log, save binding, item ledger and tracker, re-sync planning, location and item list caches: pure logic and file formats, no network, no threads | nothing |
| `gml::archipelago-session` | the protocol: one connection on its own I/O thread, server packets as events to pull, plain send calls (see [The session](#the-session)) | core (for `Item`), apclientpp, IXWebSocket, Mbed TLS, zlib, nlohmann/json |
| `gml::archipelago` | the client: a session and the core, wired together with the correctness rules enforced. This is what a mod normally uses | core, session |

A mod that wants to do its own bookkeeping can use the session (and, if it likes, pieces of the
core) without the client; it then owns every rule in part 1 itself.

[Part 1](#part-1-what-the-library-does) is what the library does and enforces.
[Part 2](#part-2-the-integration-contract) is what a game integration must, should and may do. In
part 2 the key words **MUST**, **MUST NOT**, **SHOULD**, **SHOULD NOT** and **MAY** are used as in
[RFC 2119](https://www.rfc-editor.org/rfc/rfc2119).

In one line each, for players:

*   **A save belongs to the slot it first connects to. Until then, it keeps its own checks.**
*   Checks are never lost: they are written down before they are sent, and sent again on every
    connection.
*   An item for your own world is given when you pick it up, online or offline. Items from other
    worlds arrive when you are connected.
*   An item the game can't give right now is held and given later; it never blocks the items after
    it.

## Words

*   **Slot**: one player in a multiworld, identified by the room's **seed** (`seed_name`) and the
    slot number. The slot name is what the player types to connect.
*   **Item**: something the server gives the slot. The server keeps every slot's items in one
    ordered list (the *ReceivedItems* list); an item is identified by its **index** in that list.
*   **Check**: a location the player has reached in the game (a chest opened, a boss killed).
    Sending it to the server is what releases the item placed there, to whichever world owns it.
*   **Own-world item**: an item placed in this slot's world for this same slot.
*   **Goal**: the slot's win condition. Reporting it is permanent.
*   **Save**: one of the game's save files. Each has a **binding**
    (`gml::archipelago::SaveBinding`), stored in the save, which says which slot the save belongs to
    and which items it has received.

## Part 1: what the library does

### Saves and slots

#### The binding

Every save gets a binding when it is created (`SaveBinding::Create()`). It holds:

| Field | Meaning |
|---|---|
| `save_id` | random, 16 hex digits, made at creation; names the save's own check log |
| `seed`, `slot`, `slot_name` | the slot the save belongs to; empty seed while **unbound** |
| `applied_count` (N) | entries `[0, N)` of the slot's item list are handled (received or held) |
| `held` | entries below N that are not applied yet, each with a kind and a reason |
| `held_found` | deferred Found items awaiting a server index, with location, item, flags, kind and reason |
| `fingerprint` | a running hash of entries `[0, N)` (item, location, finding player) |
| `pickups` | existing grants tracked separately until a matching receipt arrives or a differing indexed hold is applied. Includes own-world grants and items kept through a re-sync |

The binding is opaque to the mod: it stores the encoded string in its save and passes it back.
`Encode()` and `Decode()` give that one-line text form: `archipelago-save 1 id <id> applied <N> fp
<hex> slot <n> seed <seed> held <count> <index>:<t|u>:<reason> ... pickups <count>
<player>:<location>:<item> ... name <name>`, with the seed, the reasons and the name `%XX`-escaped.
In a pickup, player `-1` stands for the slot the save will bind to, and item `0` for "whichever item
the server has there". `Decode()` rejects a line that doesn't parse, or whose held entries aren't
below N.

`Encode()` uses version 2 when `held_found` is nonempty or an indexed hold reason is the
literal string `-`. Version 2 inserts
`held_found <count> <location> <item> <flags> <t|u> <reason> ...` before `name`, including the
count when it is zero. The finding player is the bound slot and the index is `-1`. Locations
are positive and unique in this list. A grant in `pickups` for the same slot and location can
coexist with a Found hold for a different item awaiting its server index. Version 2 requires
a reason token in either held list, with `-` for an empty reason and `%2D` for a literal dash.
Version 2 requires a single physical line and escapes any CR or LF in a reason.
Version 1 keeps its historical behavior: a reason that decodes to `-` means empty.
`Decode()` accepts both versions. The writer returns to version 1 once no version 2 data remains.
Readers that only support version 1 reject version 2.

For a carrier with a byte limit, start with the historical version 1 byte count of the same base
fields. If version 2 is needed, add at most 12 bytes plus the decimal digit count of the number
of held Found items (one digit for zero), plus 56 bytes and `max(1, 3 × reason bytes)` per held
Found entry, plus 2 bytes per indexed hold with a literal dash reason. Include any terminator or
framing required by the carrier. The existing fields and reasons are variable length.

#### Binding a save

A new save starts **unbound**. It binds to the first slot it successfully connects to:

*   While unbound, its checks go to its own log, `unbound-<save id>.checks`, in the same folder as
    the slot logs (see [the check log](#the-check-log-file)), and it receives no items.
*   On the first successful `Connected` with the save loaded, the library emits
    `event::BindProposed` (seed, slot, name, and how many checks the save has made). The game
    answers with `AnswerBind(proposal_id, decision)`. The answer applies only to that outstanding
    proposal. It returns false if the connection or proposal changed, the save was replaced, or
    the proposal was already answered. A current answer that fails reports an operational error
    through `Log` when possible. If binding could not commit, its checks remain available.
    Queueing a connection or disconnect request retires the previous connection for binding
    and queued progress immediately. Re-sync readiness also expires with the connection.
    With `Config::confirm_bind = false` it binds at once without
    asking. On an operational failure before automatic binding commits, the save stays unbound
    and can bind on the next connection. If the connection request could not be queued, the
    current connection and proposal stay active and the failure is logged when possible.
    `RequestDisconnect()` requests the same disconnect and returns false if it could not be
    queued. Its caller reports the error and can close the client to ensure the socket is stopped.
    `RequestConnect()` requests the same connection change as `Connect()` and returns false,
    logging nothing, if it could not be queued; the current connection and proposal then stay
    active and the earlier request stays the latest. True means only that the request was
    queued: its server can still be unreachable or refuse the slot, which a `Refused` event or
    no `Connected` shows. `IsConnected(connection_id)` says whether a `Connected` event's
    connection is the one the latest connection request asked for and is still connected: false
    as soon as a newer connection or disconnect request is queued, after a drop, and for the ID
    of another connection. Connection IDs are unique within one loaded copy
    of the library, so one kept from another `Client` of that copy is never connected; a copy
    loaded again (a reloaded module that links it) numbers from the start, so a game drops kept
    IDs on reload. With both, a game can tell whether a `Connected` it polled answers its own
    request before acting on it (for example before creating a save for that room).
    `IsDisconnected()` is true at startup and once the latest request has finished a manual
    disconnect. It is false from the moment a connection request is queued, including during
    automatic retries when `State()` can read `kDisconnected`. A request that fails to queue
    leaves the previous request in effect. If queueing the disconnect event fails after
    teardown, the stop still takes effect or the requested replacement connection proceeds.
    The client still handles the disconnect before any replacement handshake and releases
    pending confirmations. The library reports the failure through `Log` when possible.
    `IsProposalCurrent(proposal_id)` says whether `AnswerBind()` would reach that proposal now.
    It turns false once the proposal is declined or its confirmation commits, once the save is
    unloaded or any save is loaded (the same binding again included), and once its connection is
    retired. A confirmation that reached it but failed before committing leaves it current only
    if that failure did not replace it. When the confirmation's reread of the unbound log finds
    new checks, the proposal is retired and a new `BindProposed` (with a new ID) asks again,
    so the recovered checks need a fresh answer; if preparing that proposal fails, none is
    current. A game that polls a `BindProposed` and shows it later checks it before showing it.
*   Declined, the save stays unbound and is proposed again on the next `Connect()` (not again in
    the same connection).
*   Confirmed, the save binds: its own log is merged into the slot's log with an atomic file
    replacement, the merged checks are sent, own-world items the game gave while unbound are kept
    in `pickups` for the
    slot, the unbound file is renamed to `merged-<save id>-into-<seed>-<slot>.checks`
    (with `.2`, `.3`, ... if that name exists), and `event::SaveBound` carries the new binding. The
    file is never deleted: it shows which slot its checks went to. If the unbound log is
    unreadable or changed on disk before the merge, or the merged checks cannot be saved, the
    save stays unbound and its original log is kept in place. After repair, reloading the save
    reads the log again and keeps any checks held in memory for that save. Confirmation also rereads
    the source and requires another approval if that reveals new checks. If the slot replacement
    was installed but the merge cannot be verified afterwards, the client stays bound to that slot
    and leaves the source file in place for recovery.
*   Both orders work: connect and then start a new game, or start a new game, play offline and
    connect later.

#### A bound save

*   A bound save connects as its own slot (`slot_name`), whatever the configured name is.
*   A save bound to **another seed** is refused: the library sends nothing for it, offers it no
    server items, does not even send `Connect`, and emits `BindingProblem::kSeedMismatch` (with
    both seeds and slots). It never sends one multiworld's checks
    to another. A connection to another slot of the same seed is refused the same way
    (`kSlotMismatch`).
*   On every connection the library checks the server's list against the save's fingerprint (see
    [Server rollback](#server-rollback)).

### Items

#### Which items a save has received

The question the library answers exactly is "has this save received item instance X?":

*   Every item instance has a unique, stable identity: its **index** in the slot's ReceivedItems
    list. The server only appends to that list and never reorders it. Every
    `gml::archipelago::Item` the API hands out carries its `index`, `item`, `location`, finding
    `player` and `flags`.
*   For items from real locations, (finding player, location) is unique too. Items with special
    locations are only unique by index: Archipelago reserves location IDs ≤ 0, with `-1`
    (*Cheat Console*: `!getitem`, admin `/send`) and `-2` (*Server*: typically the starting
    inventory). Identical entries are distinct instances and are never deduplicated by content.
*   **Received(k) = k < N and k is not held.** That is exact: it never depends on how the game
    represents items (stacks, merged potions), so the game's own data is never consulted to decide
    what was received.

#### Handing items to the game

The game decides when an item can be applied. Items wait in the library until then, and there
can be many: joining a long-running multiworld can mean 10,000 items to replay.

*   The I/O thread parses and queues items. The game thread **pulls** them with
    `PendingItems(max)`; the library never pushes them.
*   A batch has up to `max` items, all of one **mode**, offered in this order:
    1.  **Found**: own-world items granted at pickup (see below). Their `index` is `-1`; report each
        with `MarkFound(location)` or `MarkFoundHeld(location, kind, reason)`.
    2.  **Retry**: held items that are due again.
    3.  **CatchUp**: the backlog from N after connecting or loading a save.
    4.  **Live**: entries that arrived during play.
*   `MarkApplied(index)` reports the next new entry (index N) or a held entry as applied.
    `MarkHeld(index, kind, reason)` reports that the next new entry, or a held one, can't be
    applied now: it is added to (or updated in) the held list and N moves on, so **later items keep
    flowing**. Kinds: `kTemporary` (no room, wrong place) and `kUnsupported` (this mod version can't
    apply it: an unknown item, a bug).
*   Held items are offered again after `RetryHeld()` and on loading the save. Indexed entries
    return as Retry; held Found items awaiting a server index return as Found, including
    offline with a matching cached list. `HeldItems()` lists both, with their kind and reason.
    If a retry request fails to queue, the client reports it to the mod's log and retains the
    previous retry state.
*   The modes are labels for the mod (a catch-up batch is a backlog, a live one arrived during
    play); nothing in the library depends on how the mod presents them.
*   N, the held lists, the pickups list and the fingerprint live in the binding, so they roll
    back with the save. The library also updates them when it reconciles server receipts.

What follows:

*   A **new save** receives every item the slot has ever received once it binds.
*   **Reloading an older save** restores its older N, so the items applied after that save are
    offered again. That is right, because the inventory rolled back too.
*   **Quitting without saving** loses the applied items with the rest of the unsaved progress; they
    are offered again next time.

#### Own-world items at pickup

Always on. When a **bound** save makes a check whose cached scout says the item there is for
**this exact slot**, the library offers that item at once as a Found item, online and offline.
The game applies it at its own safe point, like any other item, and reports
`MarkFound(location)`, which records (this slot, location, item) in the binding's `pickups`
list. If recording fails, `MarkFound` returns false and leaves the offer and any hold intact.
The game repeats the report without granting the item again before pulling more items.
`MarkFoundHeld(location, kind, reason)` defers the offered item by location, allowing later
items to flow. Calling it on a Found retry updates the kind and reason.

**The game gave it itself.** Some mods leave a game's native pickup in place when it holds an
own-world item, so the game gives the item. Such a check is reported as
`Check(location, OwnItem::kAlreadyGiven)`: the library records the pickup as if it had granted
it, and offers nothing. If the location isn't scouted yet, the record names no item and matches
whatever the server's entry has; if the scout says the item there is another player's, nothing
is recorded and a warning is logged. A matching hold is cleared whether it is still a Found hold
or already has a server index. With only a cached list or no verified list, the library saves
the game's location evidence for live reconciliation or re-sync. Before offering indexed
retries, a verified live receipt that matches the evidence clears the hold. If the receipt
differs, its kind and reason stay with the hold before and after index assignment, and the
already-given evidence stays in the binding until the hold is applied or re-sync resolves it.
The differing receipt is reported to the mod's log once per load while it stays held. If event
storage is unavailable, the warning stays pending for a later pull against the same loaded
save, even after the held receipt is applied.
Re-syncing the same save keeps the warning state when the held location, the game's item and
the server's item still match the earlier discrepancy. Preview and result lists still describe
the discrepancy. Loading a save starts a new warning history.
A later wildcard grant report replaces earlier item-specific evidence for that location if no
verified live list is available. An unbound save records the grant for the slot it binds to.

If recording the grant fails, `Check` returns `kRetryGrantReport` and the client keeps its
previous item state. The location check is still logged, and the failed call does not queue
it for sending. The game must repeat the same `Check(location, OwnItem::kAlreadyGiven)`
before pulling more items or saving the game's grant, without granting the item again.

When the server later sends its entry for that pickup (same finding player and location), and it
is the next entry, it counts as applied without granting it again: N moves on, the
location leaves the list, and `event::PickupsConfirmed` reports it as confirmed, not as a new
item. Received(k) stays exact. If there is no storage for the event, the client retains the
confirmation for a later pull against the same binding. Other items in the batch can still
be offered.

The rules:

*   Only items whose scouted receiver is exactly this slot. Items for item-link groups and other
    players' items wait for the server.
*   New Found offers require a scouted placement in the location cache. Held Found retries use
    the placement recorded in the binding. Both require the slot's item list (live or cached on
    disk) to match the save. A receipt in that list blocks the held Found retry, even when offline.
    The transfer to an indexed hold waits for the live list.
*   A location already in `pickups`, already queued or held as Found, or whose server entry the
    save already has (below N) is never queued as a new Found item.
*   On loading a bound save, own-world items of the slot's logged checks that the save doesn't
    have yet (not received, not in `pickups`) are offered the same way.
*   A Found item the game hasn't reported yet gives way to the server's entry if that arrives
    first: the item is then offered once, as a server entry.
*   A receipt for a held Found item takes precedence over a Found retry. When the receipt
    reaches N, the library transfers the kind and reason to the indexed held entry and
    advances N without applying it. If the Found item was due, that indexed entry is due as
    Retry. The server's item is used for the retry. If the game already applied the Found
    retry, the receipt follows the normal pickup grant path above.
*   If the server's entry for a pickup has a **different item** than was granted, the server's
    item is offered too and a warning is logged. A location that still has an indexed hold
    keeps its pickup evidence as described above.
*   Loading an older save: the list lives in the save, so an older save drops it together with
    the grant, and gets the item again (from its logged check at load, or from the server).
*   A log line deleted by hand after a grant means the server never sends that entry. The location
    stays in `pickups`; that is harmless and prevents a second grant.

#### Location contents

At every slot connection the library sends one `LocationScouts` for all of the slot's locations
(`create_as_hint` 0: no hints are created) and caches the answer on disk, per seed and slot, as
`locations-<seed>-<slot>.txt` in `Config::cache_dir` (default: the check log folder). Later
`LocationInfo` answers (to hint requests) update the entries they name and keep the rest.

`Lookup(location)` answers from that cache, offline too: the item and its name, the receiving
player and their name and game, whether it is for this world, and the item's flags
(progression, useful, trap).

The file is text with a header naming the seed, slot and entry count. A file that is damaged in
any way (a bad line, a wrong count, a location twice, another seed or slot, cut short) is not
used at all, and is rewritten at the next connection.

#### Names

Names come from Archipelago's data packages, one per game. The library only fetches what it
needs:

*   its **own game's** package (names of the items it receives, and of its own locations);
*   the packages of the **games that receive items from this slot's locations** (the names in the
    location cache, and in `CheckConfirmed`).

Packages are cached in `Config::cache_dir` as `datapackage-<game>.json` (the server's JSON for
that game). On connecting, a cached package whose checksum matches the room's is used without
fetching it; the others are fetched after the scout answer shows which games are needed. The own
game's cached package also names items offline.

Names may arrive after the contents: the scout answer can come before the packages, a package
may fail to arrive, or the cache may be new. An entry whose name is unknown is stored with an
empty name, and **filled in as soon as its package is known** (in this session, or a later one,
which fetches it again). Nothing stays empty for good while the server can still send the
package. `ItemName()`, `LocationName()`, `PlayerName()` and `PlayerGame()` answer from what
the session knows.

When a cached item's name is empty, `Lookup()` and `CheckConfirmed` can use a name the session
already knows. If resolving it fails, they keep the item ID and the empty name. The client
reports one operational error for that failed lookup through `Log` when possible. An unknown
name alone is expected while waiting for the data package.

Archipelago has **no item descriptions**: a data package holds item and location names, their
IDs, name groups and a checksum, nothing else. A mod that wants descriptions has to bring its
own.

#### Hints

`HintLocations(locations)` asks the server to hint locations of this slot, for example the
contents of a shop when the player opens it. The library:

*   sends them as `LocationScouts` with `create_as_hint` 2 (hints are created, and only new ones
    are announced), all locations asked for since the last turn of the I/O loop in **one**
    request;
*   leaves out locations that are already hinted on the server (it reads the slot's hints from
    data storage, `_read_hints_<team>_<slot>`, and follows changes to them), already checked, not
    this slot's, or already asked for in this connection;
*   waits for a connection, and for the slot's hints to be known, before sending.

Whether to hint at all is the mod's decision; nothing is hinted unless it asks.

#### The item list cache

The library also keeps the slot's item list on disk, `items-<seed>-<slot>.txt` in the
cache folder. It backs pickup grants offline, and it is the old list a re-sync matches against after
a server rollback.

```text
archipelago-items 1
seed 38274619283746 slot 2
0 77 -2 0 0
1 12 5900012 3 1
```

Each entry line is `<index> <item> <location> <finding player> <flags>`.

*   The server's list only grows, so the file only grows: new entries are **appended**, flushed to
    disk. It is never rewritten.
*   It is read like the check log: the header must name this seed and slot; blank lines and `#`
    lines are ignored; a last line with no line ending is torn and is cut off before the next
    append. A line that isn't the next entry (malformed, or a wrong index) is **damage**: the
    entries before it are still read as the old list, but the file is not appended to.
*   When the server's list stops matching the file (a rollback, below), or the file is damaged or
    foreign, the file is **kept** under the next free name `items-<seed>-<slot>.old-<n>.txt`, and a
    new file starts for the server's current list. Old files are never overwritten or deleted.

#### Server rollback

A rollback is the same seed and slot, but the server's progress went backwards: it was
restored from an older `.apsave`, or re-hosted without one. Its list no longer starts with the N
entries this save has handled.

*   **Detection:** on every connection (and every list change) the library compares the server's
    list with the binding: if it is shorter than N, or its first N entries don't match the
    fingerprint, the server rolled back. It then emits `event::ServerRollback` once (the save's N,
    the server's count, and whether a re-sync is possible), and `InServerRollback()` is
    true. While it lasts, **no items are given to the save**: no server entries, no retries, no
    pickup grants. Checks are still logged and sent. The list that comes with `Connected` is taken
    as the whole list (MultiServer sends both in one message); a server that sent it later would
    show a rollback until a full list arrives, which the re-sync probe's `Sync` asks for at once.
*   **Clearing it by restoring:** when the host restores the latest save and the game reconnects,
    the list matches the fingerprint again; the library emits `event::ServerRollbackResolved`
    (`by_resync = false`) and items flow as before. Nothing else is needed.
*   **Re-sync:** only when the mod calls it, never automatically. `PreviewResync()` returns what
    would happen (`ResyncPreview`), and `Resync()` does it and returns what it did:
    *   **matched**: entries of the server's current list that are in the save's old applied prefix,
        by Archipelago identity (finding player, location);
    *   **to grant**: entries of the server's current list that aren't (held with no reason, for
        the mod to word; entries the save held keep their kind and reason);
    *   **kept**: entries the save applied that the server doesn't have (yet). They go to the
        binding's `pickups` list, so when the server sends them again (the library resends every
        logged check on connect) they are applied silently, not given twice;
    *   **unmatched**: special-location entries (location ≤ 0: starting inventory, cheats, admin
        sends) can't be matched by identity. They are counted per item ID, and the counts that
        differ between the save and the server are listed. They are reported, never guessed at: none
        is granted or taken away.

    The re-sync rebuilds the binding against the server's current list: N is the list's length,
    the fingerprint is the list's, the held list holds the "to grant" entries (all due), and the
    pickups list holds the kept entries and the old pickups the server doesn't have yet. The "to
    grant" items are then delivered through the normal path, as Retry batches. A Found hold
    awaiting its first index stays held by location while its receipt is missing. Once a receipt
    has an index, it follows the indexed hold rules. If an explicit re-sync omits that receipt,
    the indexed hold is dropped. Re-sync offers nothing for the omitted receipt. A later receipt
    is processed normally, and a fresh delivery carries no previous hold kind or reason
    ([#39](https://github.com/kylebartz/game-mod-libs/issues/39)). Loading a save can separately
    recover a Found item from a logged check, a known own-world scout and a matching item list.
    If the Found item was applied during that recovery, its matching server receipt is absorbed.
    A receipt present at re-sync keeps the kind and reason when it still needs to be granted.
    A re-sync emits `event::ServerRollbackResolved` (`by_resync = true`).
*   **Readiness:** a re-sync is only meaningful once the server has processed the checks the
    client resent on connect, or their items would look missing. The library knows when that is,
    without timers: during a rollback, after each resend of the log it sends `Sync` and then a
    `Get` probe. MultiServer (0.6.8) handles one client's packets in order; it answers `Sync`
    with the whole list as it stands after the resent `LocationChecks`, and sends that reply before
    it answers the `Get` (the `ReceivedItems` that `LocationChecks` itself triggers is sent from a
    separate task, so its order against later replies isn't guaranteed; the `Sync` reply makes that
    harmless). When the probe's `Retrieved` comes back, the list is complete: the library emits
    `event::ResyncReady`. Before that, `PreviewResync()` reports `kNotReady`, and `Resync()` does
    nothing. A new connection or resend starts over.
*   The old applied prefix comes from the item list cache: whichever file (current or old) has N
    entries whose fingerprint matches the save. If none does (missing, damaged, or cut short
    before N), the preview's status is `kUnavailable`.
*   A preview can remain available even if `Resync()` temporarily cannot prepare its plan or
    retry queues. In that case, `Resync()` returns `kUnavailable` with empty result lists, keeps the
    binding, rollback and retry state, and emits no rollback-resolved event. It attempts to
    log the failure. The mod can call `Resync()` again to retry.
*   **Why the fingerprint, and not per-item identities in the save:** a save would have to store an
    identity per received item (tens of thousands in a long multiworld) in every save write, and
    identities can't describe special-location entries anyway. The fingerprint is 8 bytes and
    detects any change in the first N entries, special ones included. Detection is what every
    save needs; the identities a repair needs are already in the item list cache on disk, so the
    preview takes them from there and is unavailable if no matching cached list can be read.

### Checks belong to the slot, not to a save

A check is made once, in the world, and is permanent on the server. So the library keeps checks
in a **check log** on disk, one per slot (or per unbound save), outside the save:

1.  When the mod detects a check, the library appends it to the log and flushes it **before**
    sending it.
2.  Nothing the game does undoes a logged check: not reloading or deleting a save, not going
    offline, not quitting. (Editing the file by hand can; see
    [When the file changes under the game](#when-the-file-changes-under-the-game).)
3.  On every connection, the library sends the whole log, and the goal if it is logged.
    `LocationChecks` is idempotent, so there is no separate "unsent" queue. A queued check or goal
    for a closed connection is dropped rather than sent to a replacement connection.
4.  When the server confirms checks (`checked_locations`, or a `RoomUpdate`), the library records
    `confirmed <location>` lines in the log, so a check's state is known offline too: **pending**
    while it is logged but not confirmed. Each newly confirmed check raises
    `event::CheckConfirmed` with the location's contents (item, name, receiver, game, flags):
    **once per location, ever**. The `confirmed` line is what makes it once: resending the log,
    reconnecting, another session or another save of the slot don't raise it again. (If the line
    can't be written before the game quits, the next session raises it once more.) Right after a
    connection, confirmations wait until the scout answer and the data packages it needs are in,
    so they carry names; a lost connection releases them with what is known.
5.  Which pickups the world shows as collected comes from the log plus the server's
    `checked_locations` (which also holds checks made by a co-op partner, a release, or an admin),
    never from the save.

Consequences:

*   Redoing a logged check after reloading an older save sends a harmless duplicate and never
    yields a second item from the server.
*   A check the mod **failed** to detect (a bug) is not in the log, so once a fixed mod detects it,
    redoing it works.
*   Before sending, every logged ID is compared with the slot's locations from `Connected`.
    Unknown IDs are reported as warnings and not sent.
*   `Check()` returns `kSending`, `kSavedOffline` (logged without queuing a send in this call),
    `kSavedUnbound` (sends once the save is bound), `kNoSave`, or `kRetryGrantReport` (the
    already-given report must be repeated). `Checks()` lists every logged check as pending
    or confirmed, and `PendingCheckCount()` counts the pending ones.

The goal is logged like a check, sent at once if connected, and sent again on every connection
(`StatusUpdate` with `CLIENT_GOAL`, which the server treats as idempotent).

### The check log file

Plain UTF-8 text, one entry per line, so a player can read it, and so a crash can at worst tear
the last line.

```text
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

*   `<time>` is UTC, ISO 8601 (`YYYY-MM-DDTHH:MM:SSZ`). `<mod version>` is the version of the mod
    that detected the check, as the integration gives it, recorded so a later fix release can tell
    which unsent entries an older, broken release made.
*   `<seed>`, `<save id>` and `<mod version>` are single words. `<name>` is the rest of the line,
    so it may contain spaces. In all of them, `%`, control characters and (except in the name)
    spaces are written as `%XX` (hex of the UTF-8 byte); everything else is written as is.
*   A check append writes whole lines and flushes them to disk. Each (kind, location) appears at most
    once.
*   A write that fails (another program holds the file with a share mode that denies writers or
    an exclusive lock, the disk is full) is reported once as a warning. The entries stay in memory
    (and checks are still sent), go out with the next write, and are retried every second until
    the file can be written again; then a note says how many waiting entries were written. On
    Windows the log is opened sharing read and write, so readers that share writing too (Notepad,
    most editors) don't block it. If the game quits while the file is still locked, the entries
    that were waiting exist only on the server (if they were sent) until the check is made again.
*   **Location:** the integration picks the folder (`Config::check_log_dir`). Slot logs are
    `slot-<seed>-<slot>.checks`, unbound logs `unbound-<save id>.checks`, merged unbound logs
    `merged-<save id>-into-<seed>-<slot>.checks`, with any character a file system might refuse
    replaced.
*   The library **never deletes** a log, and has no "forget this seed" operation.

#### Reading it

The reader is strict and predictable, because players may open or hand-edit the file:

*   A UTF-8 byte order mark at the start and CRLF line endings are accepted.
*   Blank lines and lines starting with `#` are ignored.
*   A malformed or unknown line is skipped with a warning naming its line number, and is never
    guessed at. Extra fields at the end of a known line are ignored, so a later format can add
    fields without breaking older readers.
*   A last line with no line ending is used if it is a complete entry (Notepad saves files that
    way) and otherwise ignored as torn. The next append first ends that line.
*   A file that is not text (NUL bytes, UTF-16), whose first line is not
    `archipelago-checks <version>`, whose version is newer than the reader knows, or whose second
    line names another owner is **unreadable**: the library reports it and never writes to it.
    Checks are then kept in memory and still sent, but are only safe on the server until the file
    is fixed.
*   A `confirmed` line only affects what is shown as pending; every logged check is sent on every
    connection anyway.

#### When the file changes under the game

An editor left open can save an older copy over the file while the game appends to it. The
library keeps every entry it has seen this session in memory, and before each write checks that
the file is still what it last wrote (size and modification time). If not, it re-reads the file,
keeps everything in it (unknown lines too), adds the entries from memory that are missing, writes
the result to a new temporary file, and checks again that the log has not changed before replacing
it. A change at that check leaves the log intact and keeps the pending entries in memory.

What that protects, exactly:

*   Checks the server has are permanent: on connect they come back in `checked_locations`,
    whatever the file says.
*   Unsent checks live in the log. While the game runs, the library also keeps them in memory and
    restores them if the file is overwritten or lines are removed.
*   With the game closed, deleting a line really removes that unsent check: the pickup shows as
    uncollected and can be collected again.
*   Deleting lines for checks the server already has changes nothing.

There are no checksums or signatures. Archipelago trusts clients anyway (anyone can send
`LocationChecks` from a script), so the log adds no new way to cheat, and readability wins.

### The session

`gml::archipelago::Session` (`session.h`) is the protocol layer, usable on its own:

*   **Connecting:** nothing happens until `Connect(server, slot_name, password)`, because games
    differ in when that is. A bare `host[:port]` tries `wss://`, then `ws://`; the port is 38281 if
    none is given. On every `RoomInfo` the session sends `Connect` (with `items_handling` from its
    config, the tags from `SetTags()`, and the client version). After a drop it **always
    reconnects by itself**, with backoff, until `Disconnect()`.
*   **Its own I/O thread**, owned by the session: the WebSocket (pings every 25 s, so a
    connection survives long loading screens in which the game thread doesn't run), JSON parsing,
    the handshake and reconnects. TLS trusts the platform's roots unless `ca_file` says
    otherwise.
*   **Events to pull:** `Poll()` returns every server packet that matters as data: `RoomInfo`,
    `Connected`, `Refused`, `Disconnected`, `ItemsReceived`, `LocationInfo`, `LocationsChecked`,
    `PrintJSON` (typed parts, unfiltered), `Bounced`, `Retrieved`, `SetReply`, `DataPackage`, and
    `Log` for its own notes and apclientpp's. JSON values are JSON text. No callbacks run mod code.
*   **Malformed packets** never break the session. apclientpp drops one it can't read, and the
    rest of its message, with a `Log`. Where apclientpp would read a missing field as undefined
    behaviour instead, the session drops the whole message before apclientpp sees it, with a
    warning `Log`: a `ReceivedItems` or `LocationInfo` entry without `item`, `location` or
    `player`, or a `DataPackage` game without `item_name_to_id` or `location_name_to_id`. A
    cached package without them is fetched again.
*   **Plain sends:** `LocationChecks`, `LocationScouts` (with `create_as_hint`),
    `StatusUpdate`, `Say`, `SetTags`, `Bounce`, `Get`, `Set`, `SetNotify`, `Sync`,
    `RequestDataPackage`. They are queued for the I/O thread and never wait. One that meets a
    connection already closing is dropped, like any packet on a dying connection; the next
    connection resends the check log and the goal. `SendProgress()` takes the ID from
    `Connected` and sends its checks and goal only on that connection. Plain `LocationChecks`
    and `StatusUpdate` also apply only to the connection that was current at the call and report
    queueing errors through `Log` when possible. `SendProgress()` returns false if the send could
    not be queued. The client reports the failure and retains the progress in its log.
    Re-sync stays unavailable until a successful resend and its matching server probe.
*   **Names:** from the data packages it has (cached in `data_package_dir`, or fetched on request).

The client builds on it and keeps the parts that need the correctness rules to itself:
connecting (a bound save connects as its own slot, a save of another seed doesn't connect at
all), checks, the goal and scouts. It passes on `Connected`, `Disconnected`, `Refused`,
`PrintJSON`, `Bounced`, `Retrieved` (except its own), `SetReply` and `Log`, and forwards `Say`,
`SetTags`, `Bounce`, `Get`, `Set` and `SetNotify`.

### Threads

*   The network runs on the session's I/O thread; the client's bookkeeping for packets runs there
    too, under the client's lock.
*   Every `Client` and `Session` member function is thread-safe and never waits for the network.
    `LoadSave`, `Check`, `Goal`, `PreviewResync` and `Resync` touch the disk on the caller's
    thread. Confirmation through `AnswerBind()` or `ConfirmBind()` also opens, merges and renames
    logs and can read caches on the caller's thread. `Check()` syncs the log to disk before it
    returns. The I/O thread writes the caches and confirmations.
*   Sessions in one process may disconnect and be destroyed at the same time. They share the
    network library's process-wide state (Winsock, and Mbed TLS's crypto state), which the first
    one sets up and the last one releases.

### Events

`Client::Poll()` returns events with codes and fields only, no text for players:

| Event | When |
|---|---|
| `Connected` | slot connected (team, slot, seed, slot name, `slot_data` as JSON text, locations) |
| `Disconnected` | connection lost; the library reconnects by itself |
| `Refused` | the server refused the slot (wrong name, password, game, version) |
| `BindProposed` | the unbound save can bind to this slot: answer its proposal ID |
| `SaveBound` | the save was bound; store the binding |
| `BindingProblem` | the save belongs to another seed or slot (both seeds and slots) |
| `ServerRollback` | the server's item list no longer matches the save; no items until resolved |
| `ResyncReady` | during a rollback: the server has processed the resent checks |
| `ServerRollbackResolved` | the list matches again, or the save was re-synced |
| `CheckConfirmed` | the server confirmed one of this slot's logged checks; once per location, ever |
| `PickupsConfirmed` | server entries matched pickup grants and were applied silently |
| `PrintJSON` | a server message, as typed parts, unfiltered |
| `Bounced` | a Bounce for this slot (DeathLink and the like) |
| `Retrieved`, `SetReply` | answers to the mod's data storage requests |
| `Log` | a warning or note for the mod's log (the only text, and not for players) |

When a slot handshake proposes a binding, `BindProposed` immediately precedes its `Connected`
in the same `Poll()` batch. A proposal for a save loaded on an existing connection does not
repeat `Connected`. Check that the connection and proposal are still current before showing it.

Items are pulled (`PendingItems`, `PendingCount`), so there is no event for them.

## Part 2: the integration contract

### Connecting

*   The integration **MUST** call `Connect()` or `RequestConnect()` when the game is ready to
    connect. The library doesn't start a connection by itself. Before or after loading a save
    both work.
*   It **MUST NOT** reconnect on its own after a drop; the library does.

### Saves

*   The integration **MUST** create every new save's binding with `SaveBinding::Create()` and store
    it in that save from the start, unbound.
*   It **MUST** call `LoadSave()` with the save's binding whenever a save is loaded or started, and
    `UnloadSave()` when the player leaves it. If the library reports that a save could not be
    attached, `Binding()` has an empty save ID and the previous proposal is retired.
*   It **MUST** write `client.Binding()` (N, the held lists, the pickups list and the fingerprint)
    **in the same save write as the effects of the items it reported**. The two have to roll back
    together; this is what makes Received(k) exact.
*   It **SHOULD** store the binding inside the game's own save file. A separate file can get out of
    step with the save on a crash; an integration that has to use one **MUST** document that risk.
*   It **MUST** answer `BindProposed` with `AnswerBind(proposal_id, decision)` (for example from a
    prompt: "Bind this save to Player in this multiworld?"), unless it sets `confirm_bind = false`.
    The older `ConfirmBind()` and `DeclineBind()` answer the current proposal without checking
    its identity and remain available for existing integrations.
*   It **MUST** show `BindingProblem` events to the player, in its own words. It **MUST NOT** try
    to work around a refused save (for example by rebinding it silently).
*   It **MUST NOT** edit the binding's fields itself, other than storing and restoring it.

### Applying items

*   The integration **MUST** apply items only through `PendingItems()`, and **MUST** report every
    item of a batch before the next call, in batch order. For Found items, report by location
    with `MarkFound(location)` or `MarkFoundHeld(location, kind, reason)`. For the other modes,
    report by index with `MarkApplied(index)` or `MarkHeld(index, kind, reason)`.
*   It **MUST NOT** drop an item silently. An item it can't apply now **MUST** be held with a
    reason, or delivered in a form the save can always hold (storage, a mailbox) and marked
    applied.
*   It **SHOULD** call `RetryHeld()` at safe points where held items may now fit (after the player
    frees inventory space, at a rest point).
*   It **SHOULD** apply a budget per tick and continue next tick, rather than applying thousands of
    items in one frame.
*   It **SHOULD** apply catch-up batches silently with one summary, and notify per item only for
    Live and Found ones.
*   It **SHOULD** apply unique items (key items, abilities, upgrades, story flags) idempotently,
    as "make sure the player has X", never "add X". Replaying them is then harmless. Consumables
    can only be counted, so N is their only record.
*   It **MUST NOT** keep its own per-item "already granted" record: it would be a second copy of
    the truth that can drift.
*   It **MAY** offer a "re-apply unique items" action for support, walking `ReceivedItems()` and
    making sure the player has every unique item in it.
*   The item a pickup grants **MUST** be the one `PendingItems()` offers, not the game's own
    vanilla item for that location, unless the game gives the own-world item itself: then the
    check **MUST** be reported with `OwnItem::kAlreadyGiven`, so it isn't given twice.

### Showing a server rollback

*   The integration **SHOULD** show the rollback state to the player while `InServerRollback()` is
    true (from `event::ServerRollback` until `event::ServerRollbackResolved`), in its own words
    (for example: "The server has lost some progress, probably restored from an older backup. Ask
    the host to restore its latest save, then reconnect."), so that items not arriving never looks
    like a bug.
*   It **MAY** offer a re-sync. How to surface it, and whether to offer it at all, is the mod's
    decision. It **SHOULD** offer it only after `event::ResyncReady`, and **MUST NOT** wait on a
    timer instead. If it does, it **SHOULD** show `PreviewResync()` first (what will be granted,
    what is kept, and the unmatched counts), and recommend asking the host to restore the latest
    save instead, since that loses nothing.
*   After `Resync()`, it **MUST** store `client.Binding()` with the next save, like after any item.
*   It **SHOULD** show the unmatched counts to the player as they are, so starting items or admin
    sends can be settled by hand (for example by the host with `/send`).

### Checks

*   The integration **MUST** call `Check(location)` for every check the moment it is detected,
    online or offline, bound or not, and `Goal()` when the goal is reached.
*   It **MUST** set `Config::check_log_dir` to a folder that survives the game's updates and
    reinstalls; the convention is an `archipelago` folder beside the game's saves.
*   It **MUST** treat a location as collected if `Collected(location)` says so, so a pickup
    collected in any save (or by a co-op partner) doesn't come back.

### What the player sees

*   The integration **SHOULD** show the player what is pending: checks not confirmed by the server
    (`PendingCheckCount()`, `Checks()`), and held items with their reasons (`HeldItems()`),
    so that playing offline and items that can't be applied yet never look like bugs.
*   It **SHOULD** show the result of `Check()` when it isn't `kSending` (for example "saved; sends
    when connected").
*   It **MAY** use `Lookup(location)` to show what a location holds (on the map, in a tooltip,
    before a pickup). Whether and how to show it, and whether to hide other players' items, is the
    mod's decision.
*   It **MAY** call `HintLocations()` when the player sees what a set of locations holds (a
    shop's stock), so their receivers learn where their items are.
*   It **MAY** show `CheckConfirmed` as "sent X to Y"; it is raised once per location, so it needs
    no de-duplication of its own.
*   It decides which `PrintJSON` messages to show and how to render them. In a big multiworld most
    are about other players; a mod **SHOULD** filter and rate-limit them so they don't flood the
    screen. Names for items of games the library didn't fetch packages for are unknown; show the
    ID or leave such messages out.
*   How all of this is shown (an overlay, the game's own menus, notifications) is the mod's
    decision.

### Not built yet

*   Skipping still-unsent entries by mod version (the log records the version so this can come).
*   Names for games that neither send nor receive items through this slot (their data packages
    aren't fetched).
