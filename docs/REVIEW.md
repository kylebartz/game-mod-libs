# Review

How a change is reviewed against this repository's standards. This page is the procedure, not a
standard: the rules are in [docs/standards/](standards/README.md) and the checks that hold the
rest are listed in [AGENTS.md](../AGENTS.md#rules). The run-review skill
(`.agents/skills/run-review/SKILL.md`) runs this procedure with the reviewer instructions in
`.agents/review/standards/prompt.md`; a person reviewing by hand follows the same steps. The
prompt, its schema and the skill name no agent tool or CI service, so any can run them, here and
in the repositories that copy them (`task structure` checks it).

## What review is for

What no check can judge. `task verify` has already held formatting, warnings, clang-tidy, the
markers and the tests; review doesn't repeat a check, and doesn't argue with one. It judges:

*   **The change does what was asked, and nothing else.** Every hunk serves the stated why; nothing
    the why needs is missing; nothing unrelated rides along.
*   **Boundaries hold.** What a page says may not cross (an exception across an interface, mod
    code on a library thread, a host type in an anonymous namespace) doesn't, including through code
    the diff only calls.
*   **Names mean what they say**, at the call site, in the words the specification uses.
*   **Tests assert observable effects**, with expectations from an independent source, and the
    change says how a new test was shown red.
*   **Deviations are justified.** A marker (`NOLINT`, `std-exception`) or a departure from a page
    gives a reason that holds, and it is the narrowest that works.

## Inputs

*   **The diff and its base revision.** The review is of `base..head`, not of a working tree that
    moved on: the code is read as of head, whatever the checkout holds.
*   **The why**: the issue the change answers, or its description and commit messages.
*   **The verification outcomes**: what each command showed (`task verify` passed; the fake-server
    tests went from 30.5 s to 31.7 s; the test was red on the old code), not only which commands
    ran. A description that names commands without their outcomes goes back before review.
*   **The standards as of the base**: `docs/standards/` and each library's `AGENTS.md` at the base
    revision. A change to a page is reviewed against the old page, and its own rule applies from
    the next change.

## Procedure

1.  Read the why and the outcomes. If either is missing, that is the first finding.
2.  Read the whole diff once, for what it does, before judging any line.
3.  Consider every page of `docs/standards/` (and the library's `AGENTS.md`) on every change.
    A page's `read-when` tells a writer when to open it; it is not a filter for the reviewer. Most
    pages find nothing on most changes; say nothing about those.
4.  Judge a construct larger than the diff as a whole: a hook, a thread, a lock, a module, a test
    fixture the diff touches is read in full, since a defect often sits next to the lines that
    changed (the join the new thread lacks, the caller that still throws).
5.  Apply each page's boundary test to what it covers in the change.
6.  Treat every stated reason as a claim to check against the code, not as an answer:
    *   **the why's claims**: a change that says it achieves something ("every caller now gets the
        error", "the cache is written once") achieves it everywhere it touches, or says where it
        doesn't. Every number and every part of a compound claim is checked, not only the one that
        is easiest to check ("moved 12 callers, 3 left" is two counts);
    *   **the causes it names**: when the why says what caused the problem it answers (a tool, a
        check, a process: "the writer ignores its errors, so the cache went stale") and the change
        doesn't fix that cause, it is a `follow-up-issue` finding, unless the why names the issue
        that holds it;
    *   **each marker's reason**: a `NOLINT` or `std-exception` whose reason doesn't describe what
        the code does is a defect, however reasonable it sounds.
7.  Write the findings. Then check each against the diff once more, and drop any that the code or
    the why already answers.

## Findings

Each finding:

*   **cites a page or a check by its filename** (`docs/standards/threads.md`,
    `hot-reload/AGENTS.md`, `.clang-tidy`, `docs/REVIEW.md` for a missing input);
*   gives **the location** (file and line in the head revision) and **the problem** in a sentence;
*   gives **the fix**: what to change, concretely enough to act on;
*   has one **disposition**:
    *   `fix-before-merge`: a defect in this change;
    *   `follow-up-issue`: real, but outside this change's why; it becomes an issue, not a change
        here;
    *   `not-a-defect`: looked like one and isn't, recorded so the next reviewer doesn't raise it
        again (use sparingly).

A finding without a citation is an opinion: either find the page it breaks, or propose the rule
as a change to the standards. No findings is a valid review.
