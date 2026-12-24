---
rule: Comments follow Google's Comments rules; every fact forced by a protocol, a platform or a dependency keeps a comment with its source.
read-when: Writing a comment, a public header, or code shaped by Archipelago, Windows or a dependency's behaviour.
---

# Comments

Comments follow [Google's rules](https://google.github.io/styleguide/cppguide.html#Comments):

*   **A file** starts with its license lines (`// Copyright …` and
    `// SPDX-License-Identifier: MIT`, which cpplint checks), then a comment saying what the file
    is for when its name doesn't, or what it collects when it holds more than one abstraction.
*   **A declaration** has a comment saying what it does and what a caller can't see in its
    signature, unless it is simple and obvious (an accessor, a trivial constructor): which thread
    may call it, whether it waits or touches the disk, what it returns when the thing is absent,
    who owns what. Example: `mod_abi.h`'s "Never store pointers into the mod's own code or data
    here: those change on reload." A class says what it is for and its threading assumptions.
    Behaviour SPEC.md already states points at it rather than repeating it.
*   **An implementation comment** explains the tricky, the non-obvious and the why, before the
    code it is about. Not the obvious: a comment that repeats the line below it
    (`// increment the count`) is removed.
*   **`TODO(…)`** names an issue: `// TODO(#N): …`.

This repository adds what Google leaves to each project:

*   **Facts forced from outside keep a comment with their source.** Archipelago's protocol and
    MultiServer's behaviour (and the version it was seen in), a Windows or toolchain quirk, a
    dependency's behaviour: each says where it comes from. Example: "apclientpp's sends throw
    when the socket is already closed (WSWRAP_SEND_EXCEPTIONS)", or the top-level
    `CMakeLists.txt`'s account of why clang-cl's anonymous-namespace names break reproducible
    builds.
*   **Workarounds say what they work around**: "The kernel copies, so no instrumented store
    touches the code (or AddressSanitizer's shadow of it) while threads are suspended", on the
    host's write of a hook's jump.
*   **No history in comments** ("changed from X", "used to be"): that is git's job. No
    commented-out code.

## Why

The facts that most need a comment here are the ones nobody can rederive from the code: why a
send is wrapped in `try`, why the host keeps old copies of the mod mapped, why a type must not be
in an anonymous namespace. Without their source, the next version of the server, the compiler or
a dependency breaks them and nobody knows where to look. A comment that restates the code drifts
from it and then lies.

## Boundary test

*Does each new declaration say what it does unless that is obvious, and does each new outside
fact cite where it came from?*

*   Passes:
    `// MultiServer (0.6.8) answers Sync before the Get that follows it: SPEC.md, "Readiness"`
*   Fails: `// wait for the server` above a readiness check.
*   Fails: a new `std::optional<Item> Client::Scouted(int64_t location)` with no comment saying
    whether it asks the server or what it returns for a location it doesn't know.
