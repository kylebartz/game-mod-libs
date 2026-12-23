---
rule: A function that can fail says so in its result, marked [[nodiscard]]; no exception crosses a public interface or the C ABI; a failure is reported once, where it is handled.
read-when: Writing a function that can fail, calling a library that throws, or reporting an error.
---

# Errors

One convention for both libraries:

*   **A fallible function says so in its result**: `std::optional` when the only failure is
    "absent or unreadable" (`SaveBinding::Decode`, `Lookup`), an enum when the caller acts on which
    outcome it was (`CheckResult`), `bool` when it doesn't. Richer errors are `std::expected<T,
    std::string>` where the code is C++23 (the host: `CreateHook`). The public headers stay usable
    at C++20 (#8), so they keep these three until a standard bump.
*   **`[[nodiscard]]`** on every fallible function, so a dropped result is a compile warning (an
    error in `task verify`); clang-tidy (`modernize-use-nodiscard`) asks for it on every const
    member function that returns a value too, since dropping a query is a mistake as well. A result
    that only informs (`CheckLog::AppendCheck`'s "already logged", `Client::Check`'s outcome) goes
    without it.
*   **No exception crosses a public interface or the C ABI.** A consumer's game can't handle one,
    and through `gml_mod_host` it is undefined behaviour. Code that calls a throwing dependency
    (apclientpp's sends, nlohmann/json's parse, `std::filesystem`) uses the non-throwing overload or
    catches at that call and turns it into a result or a log line, with a comment saying what
    throws (session.cc's `RunCommand`).
*   **Report once, where the failure is handled.** Inner functions return the failure; they don't
    also log it. In the host that is one log line (and `lastError` for `status`); in the Archipelago
    client it is one `event::Log`, or a typed event when the mod must act on it (`BindingProblem`).
*   **The library never speaks to players.** Errors and warnings are codes and fields, or
    `event::Log` text for the mod's log, never sentences to show (SPEC.md). Neither library writes
    to stdout or stderr: the client's log is its events, the host's is its log file.
*   **Absent is not an error.** A lookup that finds nothing returns an empty result; the caller
    decides whether that is a failure.

## Why

A failure logged at three levels makes the log say the same thing three times, and the reader
can't tell how many failures there were. A result ignored by its caller fails later, somewhere
unrelated, usually inside a game. An exception thrown on a game thread, or through the host's C
interface, ends the game. One convention makes "what happens if this fails?" answerable from the
signature.

## Boundary test

*For each new fallible function: does its signature carry the failure and say `[[nodiscard]]`?
For each call into a throwing dependency: where is the throw caught? For each new log line about a
failure: is it the one place that failure is handled?*

*   Passes: `[[nodiscard]] std::optional<SaveBinding> Decode(std::string_view text)`, whose caller
    emits one `event::Log` when it is empty.
*   Fails: a parser that emits "bad line 4" and also returns false to a caller that emits "the log
    can't be read".
*   Fails: a new `json::parse(text)` (the throwing overload) on data from the server, outside a
    `try`.
