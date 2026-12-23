---
rule: A function reads like pseudo-code at one level of detail, and every layer, type and file pays for itself.
read-when: Writing or splitting a function, or adding a type, file, target or layer.
---

# Readability

A reader should be able to follow a function top to bottom without jumping elsewhere to learn
what a line does. Each line is a step at the same level: either all of them are "copy the mod,
load it, call its init, report the generation", or all of them are path manipulation and Win32
calls, not a mix.

- **Extract a step only when its name lets the reader stop there.** `remove_all_hooks()` is a
  good extraction: the name says all a caller needs. A helper whose name is `do_part_two()`, or
  that the reader must open to understand the caller, is worse than the inline code.
- **Short functions are not the goal.** A forty-line function that reads straight down is better
  than eight four-line functions that each need a jump. Split by level, not by length.
- **Every layer, type and file must pay for itself.** A wrapper that only forwards, an interface
  with one implementation and no test that replaces it, a file with one ten-line function: each
  costs the reader a hop. Add one when it removes more than it costs (a boundary, a test seam, a
  name for a concept the code keeps repeating). The Archipelago client's split into core, session
  and client pays: each is usable alone, and the core is tested without a network.
- **One way to do a thing.** When the codebase already has a helper (`text.hpp`'s escaping and
  file reading, the ledger's `mark_*`), use it rather than a second, slightly different one.

## Why

The libraries are read far more often than they are written, often by someone (or an agent)
arriving cold from a consumer's bug: a mod that lost an item, a host that didn't reload. Code
that mixes levels makes that reader hold byte-level detail and intent in their head at once.
Code split into many tiny pieces hides the order of operations, which is what matters when a
reload is half done or a reconnect races a check.

## Boundary test

*Can each line of the changed function be read without opening another function, at the same
level as its neighbours?*

- Passes: the host's reload calls unload, then load, each a step whose name is enough.
- Passes: a check log parser that is one loop over lines with no helpers: everything is at the
  line level.
- Fails: a client method that takes the lock, formats a check log line by hand, writes the file
  and builds the `LocationChecks` packet: four levels in one function.
- Fails: a new `SessionFacade` class whose methods each call one `Session` method.
