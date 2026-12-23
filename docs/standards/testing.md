---
rule: A test takes its expectations from an independent source, drives the public surface, is proven red once, and is never weakened to get green.
read-when: Writing or changing a test, or changing code a test covers.
---

# Testing

The tiers (each library's README says how to run them; `task verify` runs every one that runs on
the platform):

*   **Unit tests** (`gml-archipelago-unit-tests`): the Archipelago core, with no network and no
    threads, natively on Linux and on Windows.
*   **Fake-server tests** (`gml-archipelago-fake-server-tests`): the client against a scripted
    server in the same process, for what a real server can't be made to do on demand (rollbacks,
    drops at chosen moments, malformed packets).
*   **The smoke test** (`smoke-test.sh`): a stand-in game against a real Archipelago server.
*   **The reload test** (`reload-test.ps1`): the hot-reload host in a fake game on Windows, with a
    sample mod rebuilt, reloaded and commanded.
*   **The hook test** (`gml-hook-test`): the host's hooks on hand-assembled functions, on Windows.

The tests that run in CTest also run under the sanitizers, so a memory error, undefined
behaviour or a data race fails them even when every expectation holds: `native` builds with
AddressSanitizer and UndefinedBehaviorSanitizer, `native-tsan` with ThreadSanitizer, `msvc-asan`
with MSVC's AddressSanitizer. `task test` runs the sanitizer build that goes with its preset. A
finding is fixed like a failed expectation, never suppressed to get to green.

The archipelago tests use doctest (`TEST_CASE`, `CHECK`, `REQUIRE`): a failed `CHECK` prints its
values and carries on, a failed `REQUIRE` ends the test, for what the rest of it reads (an
optional's value, an element by index). One expectation per `CHECK` reads best on failure; a
`CHECK((a && b))` in double parentheses still works, without the values.

A rule SPEC.md states is covered by the cheapest tier that can show it, and by the smoke test when
the real server's behaviour is part of the rule.

The rules:

*   **Expectations come from an independent source**: SPEC.md, Archipelago's protocol
    documentation, a file written by hand in the test, what a real server sent. Never from running
    the code under test and copying its output into the assertion.
*   **Drive the public surface.** Test what the header and SPEC.md promise, not private helpers or
    the order of internal calls. A refactor that keeps behaviour must not break a test.
*   **Prove a new test red once.** Before trusting it, break the code it covers (or the fixture) and
    see it fail. A test that can't fail tests nothing. Say how it was shown red in the commit or
    issue.
*   **Never weaken a red test to get to green.** A failing test is either right (fix the code) or
    wrong (fix the expectation from its source, and say why). Loosening a bound, deleting a check
    or skipping it to pass is not allowed.
*   **Real dependency, then fake, then mock.** Use the real thing when it runs in the test (the real
    check log on a temporary folder, the real server in the smoke test). Otherwise a fake that
    behaves like it (the fake server speaks the protocol over a real socket). A mock that checks
    calls is the last resort.
*   **No wall-clock waits.** Wait on the condition with a timeout that only fires on failure
    (`RunUntil`, `fake::WaitUntil`). A fixed wait (`RunFor`) is only for showing that something
    does *not* happen, after the test has synchronised on something that did. clang-tidy bans
    sleeps in the test folders; the few that are a frame (a game polling the client) or the pacing
    under test carry a `NOLINT(bugprone-unsafe-functions)` that says which.
*   **Test names say the behaviour** (`fake_bound_save_of_another_seed_is_refused`), so a failure
    in CI reads as the broken rule.

## Why

A test whose expectation came from the code passes on the bug it was meant to catch. A test that
was never red may not run at all. A test weakened to pass hides exactly the regression it was
written for. Sleeps make tests slow on fast machines and flaky on slow ones, and CI runners are
slow. For a library whose promise is "checks are never lost, items are given exactly once", the
tests are the evidence the promise holds.

## Boundary test

*For each new or changed assertion: where does the expected value come from, and how was the
test shown red?*

*   Passes: a check log test whose input file and expected entries are written by hand from
    SPEC.md's format, shown red by dropping the flush before the send.
*   Fails: an expected binding string copied from `Encode()`'s own output.
*   Fails: a test that was red and now passes because `CHECK(applied.size() == 3)` became
    `CHECK(applied.size() >= 1)`.
