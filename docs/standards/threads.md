---
rule: Every thread a library starts is owned, stopped and joined by what started it; shared state is guarded and says by what; consumer code never runs on a library's thread, and no call waits for the network or for a game thread that may be waiting for it.
read-when: Starting a thread, adding shared state or a lock, waiting on another thread, or adding a call a consumer makes from its game thread.
---

# Threads

Threads in this repository ([ARCHITECTURE.md](../ARCHITECTURE.md#threads)): the Archipelago
session's I/O thread, and the hot-reload host's start, command and watch threads. Consumers call
in from their own threads, usually the game thread, at any time.

The rules:

*   **A thread is owned by what starts it**, which signals it to stop and joins it: the session's
    I/O thread is joined in the session's destructor. No detached threads. The host's threads live
    as long as the process (the host is never unloaded), and say so where they start.
*   **Shared state is guarded or atomic, and says by what.** Group it under a comment naming its
    mutex, as `Session::Impl` does ("shared with the game thread (under m)" and "I/O thread only").
*   **Consumer code never runs on a library's thread.** The client hands out events to `Poll()`
    instead of calling back into the mod (SPEC.md, "The session"). The host is the exception by
    design: it calls the mod's init, shutdown and command handler on its threads, and its contract
    (`mod_abi.h`) says which thread and that they never overlap.
*   **A call from the game thread never waits for the network.** Sends are queued for the I/O thread
    (SPEC.md, "Threads"). Disk work on the caller's thread is listed in SPEC.md; adding to that list
    is a specification change.
*   **Never wait on a thread that may be waiting for you.** Holding the client's lock while waiting
    for the I/O thread, which takes that lock to handle a packet, deadlocks the game.
*   **No sleeps to wait for something.** Wait on a condition variable with a timeout. A sleep is for
    pacing (a reconnect backoff, a file watcher's poll) and says so.
*   **Every public member function of `Client` and `Session` is thread-safe** (SPEC.md); a new one
    is too.

## Why

A thread still running when its owner is destroyed touches freed memory: in a game that is a crash
minutes later, far from the cause. A callback into the mod on the I/O thread makes every consumer
write thread-safe game code, which none of them will. A game thread waiting on the network freezes
the game on a bad connection. A deadlock with the game thread freezes it with nothing in the log.
Each is cheap to prevent in the design and expensive to find in a running game.

## Boundary test

*For each new thread: where is it joined? For each new shared member: which mutex guards it, and
does the comment say so? For each new public call: can it block on the network or on another
thread?*

*   Passes: a new event type queued by the I/O thread under `m` and returned by `Poll()`.
*   Fails: a `std::function` callback in `Config` that the I/O thread calls when an item arrives.
*   Fails: `std::thread(...).detach()`, or a public call that waits for a server reply.
