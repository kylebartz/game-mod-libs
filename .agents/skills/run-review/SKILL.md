---
name: run-review
description: Review a change against this repository's standards (docs/REVIEW.md) with a read-only reviewer, and write its findings to build/review/standards.json. Use on the current diff, a commit range or a pull request, before a change is pushed or merged.
---

# Run the standards review

Runs the review in `docs/REVIEW.md` on one change, with the reviewer instructions in
`.agents/review/standards/prompt.md`, and writes the findings (the shape in
`.agents/review/standards/output.schema.json`) to `build/review/standards.json`.

## 1. The change

From what you were asked to review:

- **Nothing named**: the uncommitted changes against `HEAD` (head: "working tree"); if there are
  none, the commits since the branch left the default branch
  (`git merge-base <default branch> HEAD`..`HEAD`).
- **A commit range** `<base>..<head>`, or one commit `<c>` (`<c>~1..<c>`).
- **A pull request**: fetch its head and use its base branch's merge base as the base.

Record both revisions as commit ids.

## 2. The inputs

The reviewer needs what the prompt's frontmatter lists:

- **diff**: `git diff <base> <head>` (or `git diff <base>` for the working tree);
- **why**: the issue the change answers and its description: the pull request's text, or the
  commit messages (`git log <base>..<head>`) and the issue they name;
- **outcomes**: what each verification showed, from the same place. Pass on what is there; don't
  run anything to fill a gap, and don't invent one. A gap is the reviewer's first finding.

## 3. The reviewer

Start a fresh reviewer that can read the repository and run read-only commands (`git show`,
`git log`, reading files) and nothing else: no edits, no builds, no network. Give it
`.agents/review/standards/prompt.md` exactly as it is, as its instructions, followed by the
inputs, each under its frontmatter name. Don't add advice, summaries of the pages or hints about
what to look for: the review is only as independent as its inputs.

## 4. The findings

- Check the reply is one JSON object that matches `.agents/review/standards/output.schema.json` (the required fields, a
  disposition from the list). If it doesn't, ask the reviewer once to correct the shape only.
- Write it to `build/review/standards.json` (create `build/review/`; `build/` is not tracked),
  replacing an earlier review.
- Report to whoever asked: the summary, then each finding as `cites`, `path:line`, problem and
  fix, grouped by disposition (`fix-before-merge` first). Report the findings as the reviewer
  gave them; if you disagree with one, say so separately.
