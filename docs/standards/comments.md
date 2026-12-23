---
rule: No comments by default; a header comment summarises the body and the contract a caller can't see, and every fact forced by a protocol, a platform or a dependency keeps a comment with its source.
read-when: Writing a comment, a public header, or code shaped by Archipelago, Windows or a dependency's behaviour.
---

# Comments

The code says what it does; a comment says what the code can't.

- **None by default.** A comment that repeats the line below it (`// increment the count`) is
  removed. If a line needs one to be understood, rename or restructure first (readability,
  naming).
- **Public header docs** (the comment before a declaration in `include/`) say, in a sentence or
  two, what the function gives the caller and the contract the signature can't express: which
  thread may call it, whether it waits or touches the disk, what it returns when the thing is
  absent, who owns what. Example: `mod.h`'s "Never store pointers into the mod's own code or data
  here: those change on reload." Behaviour the specification already states points at SPEC.md
  rather than repeating it.
- **Facts forced from outside keep a comment with their source.** Archipelago's protocol and
  MultiServer's behaviour (and the version it was seen in), a Windows or toolchain quirk, a
  dependency's behaviour: each says where it comes from. Example: "apclientpp's sends throw when
  the socket is already closed (WSWRAP_SEND_EXCEPTIONS)", or the top-level `CMakeLists.txt`'s
  account of why clang-cl's anonymous-namespace names break reproducible builds.
- **Workarounds say what they work around**: "give calls already inside a trampoline time to
  leave it before freeing it."
- **No history in comments** ("changed from X", "used to be"): that is git's job. No commented-out
  code.
- **A file starts with one comment** saying what the file is for, if the name doesn't.

## Why

Comments that restate code drift from it and then lie. The facts that do need a comment here are
the ones nobody can rederive from the code: why a send is wrapped in `try`, why the host keeps
old copies of the mod mapped, why a type must not be in an anonymous namespace. Without their
source, the next version of the server, the compiler or a dependency breaks them and nobody knows
where to look.

## Boundary test

*Does each new comment say something the code can't, and does each new outside fact cite where it
came from?*

- Passes: `// MultiServer (0.6.8) answers Sync before the Get that follows it: SPEC.md, "Readiness"`
- Fails: `// wait for the server` above a readiness check.
- Fails: `// loop over hooks` above `for (void* target : targets)`.
