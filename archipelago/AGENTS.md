# archipelago: rules for changing it

[SPEC.md](SPEC.md) binds the client: Part 1 is what the library does and enforces, Part 2 what an
integration must do. Read it before changing anything here. The structure is in
[docs/ARCHITECTURE.md](../docs/ARCHITECTURE.md#archipelago). The repository's standards apply;
these rules are this library's own.

*   **A behaviour change updates SPEC.md in the same commit.** The specification is what consumers
    build against; code that does something SPEC.md doesn't say is a bug in one of the two.
*   **The correctness rules are enforced, not configurable** (SPEC.md, "What the library is for").
    An option is added only when a real game needs it, since each option is a way for two mods to
    behave differently where players expect the same.
*   **No text for players.** Events carry codes and fields; the only text is `event::Log`, for the
    mod's log. Presentation, filtering and wording are the mod's.
*   **The core stays pure**: no network, no threads, no dependencies, so it builds and is tested
    natively. The session knows the protocol and nothing about saves or checks.
*   **Every `Client` and `Session` member function is thread-safe and never waits for the network.**
    The list of calls that touch the disk on the caller's thread is in SPEC.md ("Threads"); adding
    to it is a specification change ([threads](../docs/standards/threads.md)).
*   **File formats are versioned and read strictly** (SPEC.md, "Reading it"): a reader never guesses
    at a line, and a format change bumps the version in its first line. Nothing the library writes
    is ever deleted.
*   **Each SPEC.md rule has a test** in the cheapest tier that can show it: unit, fake server, or
    the smoke test against a real server ([testing](../docs/standards/testing.md)).
*   A dependency added or updated goes in README.md's third-party table, with its license.
