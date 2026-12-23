---
rule: Functions are short and focused as Google asks, read at one level of detail, in paragraphs with one blank line between steps, and every layer, type and file pays for itself.
read-when: Writing or splitting a function, or adding a type, file, target or layer.
---

# Readability

Google's guide asks for [short, focused
functions](https://google.github.io/styleguide/cppguide.html#Write_Short_Functions) (past about 40
lines, see whether it splits without harming the structure) and [blank
lines](https://google.github.io/styleguide/cppguide.html#Vertical_Whitespace) that "separate code
into closely related chunks, analogous to paragraph breaks in prose". This page says how this
repository applies both; the [Core
Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#f2-a-function-should-perform-a-single-logical-operation)
give the same reasons (F.2, F.3).

A reader should be able to follow a function top to bottom without jumping elsewhere to learn
what a line does. Each line is a step at the same level: either all of them are "copy the mod,
load it, call its init, report the generation", or all of them are path manipulation and Win32
calls, not a mix.

*   **Extract a step only when its name lets the reader stop there.** `RemoveAllHooks()` is a
    good extraction: the name says all a caller needs. A helper whose name is `do_part_two()`, or
    that the reader must open to understand the caller, is worse than the inline code.
*   **Split by level, then by length.** Past Google's forty lines, split where a step has a name
    of its own; eight four-line functions that each need a jump are worse than one that reads
    straight down.
*   **Every layer, type and file must pay for itself.** A wrapper that only forwards, an interface
    with one implementation and no test that replaces it, a file with one ten-line function: each
    costs the reader a hop. Add one when it removes more than it costs (a boundary, a test seam, a
    name for a concept the code keeps repeating). The Archipelago client's split into core, session
    and client pays: each is usable alone, and the core is tested without a network.
*   **A function body reads in paragraphs** (Google's "paragraph breaks in prose"). The statements
    of one step sit together, a call with its error check included, and one blank line separates one
    step from the next (lock and check, shut down, unhook, forget; arrange, act, assert in a test).
    A step worth naming becomes a function; a step too small to name stays a paragraph. No blank
    line between every statement, none in a one-step function (one guard and its return, one loop,
    one `switch`), and no comment that only labels a paragraph. clang-format removes two blank lines
    in a row and one at the start or end of a block.
*   **One way to do a thing.** When the codebase already has a helper (`gml/archipelago/text.h`'s
    escaping and file reading, the ledger's `Mark*`), use it rather than a second, slightly
    different one.

`Unload` in the host (`hot-reload/host/host.cc`), in paragraphs: take the lock and return if
nothing is loaded; call the mod's shutdown and report a crash in it; remove what the mod left
behind; forget the module and say so.

```cpp
void Unload() {
  std::scoped_lock const lock(mod_mutex);
  if (!mod_loaded) return;

  DWORD exception = 0;
  if (!CallShutdown(mod_shutdown, &exception)) {
    Logf("ERROR", "the mod crashed in {} (exception {:#010x})", GML_MOD_SHUTDOWN_NAME, exception);
  }

  RemoveAllHooks();
  ForgetCommandHandler();

  // The module is deliberately not freed (see the top of this file).
  mod_module = nullptr;
  mod_shutdown = nullptr;
  mod_loaded = false;
  Logf("INFO", "unloaded the mod");
}
```

The same body as one block makes the reader find the steps by decoding every line. A blank line
between `CallShutdown` and the `Logf` that reports its failure would split one step in two.
The comment says why the module stays mapped; it doesn't label the paragraph.

Review enforces the paragraphs: a linter can only place blank lines by syntax (before every
`return`, around every `if`), not by step.

## Why

The libraries are read far more often than they are written, often by someone (or an agent)
arriving cold from a consumer's bug: a mod that lost an item, a host that didn't reload. Code
that mixes levels makes that reader hold byte-level detail and intent in their head at once.
Code split into many tiny pieces hides the order of operations, which is what matters when a
reload is half done or a reconnect races a check. A blank line between steps shows that order at
a glance; a body without any makes the reader find the steps line by line, and one after every
statement hides them again.

## Boundary test

*Can each line of the changed function be read without opening another function, at the same
level as its neighbours, and does each blank line fall between two steps?*

*   Passes: the host's reload calls unload, then load, each a step whose name is enough.
*   Passes: a check log parser that is one loop over lines with no helpers: everything is at the
    line level.
*   Passes: `Unload` above, four paragraphs; `text::SplitWords`, one loop and its result with no
    blank line.
*   Fails: a twenty-line function with no blank line, or one with a blank line after every
    statement.
*   Fails: a blank line between a call and the check of its result.
*   Fails: a client method that takes the lock, formats a check log line by hand, writes the file
    and builds the `LocationChecks` packet: four levels in one function.
*   Fails: a new `SessionFacade` class whose methods each call one `Session` method.
