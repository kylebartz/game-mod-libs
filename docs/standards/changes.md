---
rule: A change says why in a past-tense commit message, holds no one's own setup, pins each download by URL and hash with its license listed, bumps project(VERSION) for an incompatible public header after building code-vein-ap against it, and never makes a release need the hot-reload host.
read-when: Committing, adding a file, path, tool or dependency, changing anything under include/ or a target, or anything about installing or loading the host.
---

# Changes

What a change must hold as a whole, beyond its code.

*   **The commit message** is in the past tense, like the history ("Added …", "Fixed …"), and says
    why: the failure or the issue it answers, and what each verification showed. A reviewer has the
    diff; the message is the only place the reason survives.
*   **No one's own setup**: no machine names, user names, home folders or local paths, in code,
    configuration, documentation or tooling. A path is relative to the repository or comes from
    the environment (`$WINSDK_DIR`), as the presets and the Taskfile do.
*   **Public headers are an API.** Anything under `include/`, and every target a consumer links,
    is used by other projects at a pinned commit. An incompatible change bumps `project(VERSION)`
    and says so in the commit. Before pushing, code-vein-ap builds against the change (configured
    with `-DFETCHCONTENT_SOURCE_DIR_GAME-MOD-LIBS=<this checkout>`); consumers move their pins
    themselves. The mod contract has its own, stricter rule:
    [hot-reload/AGENTS.md](../../hot-reload/AGENTS.md).
*   **Downloads are pinned by URL and hash.** Every download is a GitHub `URL` with its version
    in it (a release, or a commit for a repository without one) plus `URL_HASH`, and is listed
    with its license in its library's README. Self-hosted Renovate (`.renovaterc.json5`,
    `.renovate/`, the `Renovate` workflow) finds it by that URL, opens an update pull request and
    refreshes the hash (`.renovate/refresh-url-hashes.sh`); nothing merges by itself. Not a git
    commit: some downloads are release assets that no commit holds (safetyhook's amalgamated zip,
    nlohmann/json's headers), a commit pin clones a history (nlohmann/json, Mbed TLS) on every clean
    configure where an archive is one file, and `URL_HASH` is SHA-256 of exactly the bytes built. A
    consumer pins game-mod-libs the same way (README, "Using it in a project").
*   **The hot-reload host is never shipped**, and nothing may make a release need it: no loader,
    installer or `mod_abi.h` member that only works with the host
    ([hot-reload/AGENTS.md](../../hot-reload/AGENTS.md)).

## Why

These are the failures a diff hides. A message that says what but not why leaves the next reader
to guess whether the old behaviour mattered. A local path works for one person and breaks the
build for everyone else, and CI may not notice. A public header that changes under a pinned
commit breaks code-vein-ap only when it next moves its pin, far from the change. A download
without a hash builds different bytes on a different day. The host is a development tool with a
command port: a release that needs it ships that port.

## Boundary test

*Could someone else build, review and consume this change without asking its author anything?*

*   Passes: "Fixed the session dropping a Bounced packet it couldn't read: apclientpp threw …;
    the fake-server test is red on the old code."
*   Fails: "Update stuff", or a message that names `task verify` without saying it passed.
*   Fails: `set(WINSDK_DIR /home/someone/sdk)` in a CMake file.
*   Fails: a renamed function in `include/gml/archipelago/` with no `project(VERSION)` bump.
*   Fails: `GIT_REPOSITORY … GIT_TAG main` for a new dependency.
