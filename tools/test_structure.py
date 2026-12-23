"""Tests for structure.py, the structure check (task structure)."""

from pathlib import Path
import tempfile
import unittest

import structure

CONFIG = """
registry = "checks.yaml"
taskfile = "Taskfile.yaml"
shim = "@AGENTS.md\\n"

[pages]
folder = "docs/standards"
sections = ["Why"]

[tables]
rules = "AGENTS.md"
checks = "docs/standards/README.md"
command = "task generate"
max-rows = 3

[citations]
folders = [".agents"]
skip = ["build/"]

[[forbidden]]
folders = [".agents/review"]
pattern = '\\b(Claude|GitHub Actions)\\b'
message = "names an agent tool or a CI service"

[until]
repository = "someone/something"
markers = "tools/markers.toml"
debt = [".clang-tidy"]
"""

MARKERS = """
[sources]
folders = ["src"]
suffixes = [".cpp"]
[std-exception]
pages = "docs/standards"
"""

REGISTRY = """# the checks
- name: Formatting
  rule: everything formatted, the C++ and
    the CMake alike
  verify: task fmt-check
  implementation: [.clang-format]
  read-when: Always.

- name: The tests
  rule: every tier
  verify: task test
  implementation: [tests,
    tests/main.cpp]
  pages: [threads]
"""

TASKFILE = """version: "3"
tasks:
  fmt-check:
    cmds:
      - echo
  test:
    cmds:
      - echo
"""

PAGE = """---
rule: Threads are joined.
read-when: Starting a thread.
---

# Threads

## Why

Because.
"""

FILES = {
    "checks.yaml": REGISTRY,
    "Taskfile.yaml": TASKFILE,
    "CLAUDE.md": "@AGENTS.md\n",
    "AGENTS.md": "# Guide\n\n<!-- begin rules table -->\n<!-- end rules table -->\n",
    "docs/standards/README.md": (
        "# Standards\n\n<!-- begin checks table -->\n<!-- end checks table -->\n"
    ),
    "docs/standards/threads.md": PAGE,
    ".clang-format": "",
    "tests/main.cpp": "",
    "src/a.cpp": "",
    "tools/markers.toml": MARKERS,
    "tools/structure.toml": CONFIG,
    ".clang-tidy": "# Debt, counted:\n# - a-check (2): the fix (#7)\nChecks: '*'\n",
    ".agents/skills/s/SKILL.md": "Read `docs/standards/threads.md` and `build/out.json`.\n",
    ".agents/review/prompt.md": "Cite `schema.json`, from `<base>..<head>` with `git log`.\n",
    ".agents/review/schema.json": "{}\n",
}


def never_asked(repository: str, issue: int) -> str | None:
    raise AssertionError("GitHub was asked")


class Repository:
    """A repository in a temporary folder: FILES with the test's changes."""

    def __init__(self, test: unittest.TestCase, changes: dict[str, str] | None = None):
        folder = tempfile.TemporaryDirectory()
        test.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        for name, text in {**FILES, **(changes or {})}.items():
            self.write(name, text)
        self.config = structure.load_config(self.root / "tools/structure.toml")

    def write(self, name: str, text: str) -> None:
        (self.root / name).parent.mkdir(parents=True, exist_ok=True)
        (self.root / name).write_text(text, encoding="utf-8")

    def generate(self) -> list[str]:
        return [str(p) for p in structure.generate(self.root, self.config)]

    def check(self, state=never_asked) -> tuple[list[str], list[str]]:
        problems, notices = structure.check(self.root, self.config, state)
        return [str(p) for p in problems], notices


def open_issues(repository: str, issue: int) -> str | None:
    del repository, issue  # Unused: every issue is open.
    return "open"


class RegistryTest(unittest.TestCase):
    def test_reads_entries_with_continued_values_and_lists(self):
        entries = structure.parse_registry(REGISTRY)
        self.assertEqual(len(entries), 2)
        self.assertEqual(
            entries[0].text("rule"), "everything formatted, the C++ and the CMake alike"
        )
        self.assertEqual(entries[1].items("implementation"), ["tests", "tests/main.cpp"])
        self.assertEqual(entries[1].items("pages"), ["threads"])
        self.assertEqual(entries[1].line, 9)

    def test_refuses_what_it_does_not_read(self):
        bad = {
            "unknown key": (
                "- name: a\n  rule: b\n  verify: c\n  implementation: [d]\n  colour: e\n"
            ),
            "missing key": "- name: a\n  rule: b\n  verify: c\n",
            "quoted": '- name: "a"\n  rule: b\n  verify: c\n  implementation: [d]\n',
            "colon": "- name: a\n  rule: b: c\n  verify: c\n  implementation: [d]\n",
            "comment in value": "- name: a\n  rule: b #c\n  verify: c\n  implementation: [d]\n",
            "unclosed list": "- name: a\n  rule: b\n  verify: c\n  implementation: [d\n",
            "list for one value": "- name: [a]\n  rule: b\n  verify: c\n  implementation: [d]\n",
            "twice": "- name: a\n  name: b\n  rule: b\n  verify: c\n  implementation: [d]\n",
            "no entry": "  name: a\n",
        }
        for case, text in bad.items():
            with self.subTest(case), self.assertRaises(structure.RegistryError):
                structure.parse_registry(text)


class TablesTest(unittest.TestCase):
    def test_generated_tables_pass_and_hold_every_row(self):
        repo = Repository(self)
        self.assertEqual(repo.generate(), [])
        self.assertEqual(repo.check(open_issues)[0], [])

        agents = (repo.root / "AGENTS.md").read_text()
        self.assertIn(
            "| Threads are joined ([threads](docs/standards/threads.md)) | Starting a thread. "
            "| review; the tests (`task test`) |",
            agents,
        )
        self.assertIn("| Always. | formatting (`task fmt-check`) |", agents)
        self.assertNotIn("every tier", agents)

        readme = (repo.root / "docs/standards/README.md").read_text()
        self.assertIn(
            "| The tests | every tier ([threads](threads.md)) | `tests`, `tests/main.cpp`"
            " | `task test` |",
            readme,
        )

    def test_a_changed_page_makes_the_table_stale(self):
        repo = Repository(self)
        repo.generate()
        repo.write("docs/standards/threads.md", PAGE.replace("are joined", "are owned"))
        self.assertEqual(
            repo.check(open_issues)[0], ["AGENTS.md: the rules table is stale: run task generate"]
        )

    def test_missing_markers_are_reported(self):
        repo = Repository(self, {"AGENTS.md": "# Guide\n"})
        self.assertEqual(repo.generate(), ["AGENTS.md: no single pair of rules table markers"])

    def test_too_many_rows_warn_without_failing(self):
        repo = Repository(self)
        for name in ("a", "b", "c"):
            repo.write(f"docs/standards/{name}.md", PAGE)
        repo.generate()
        problems, notices = repo.check(open_issues)
        self.assertEqual(problems, [])
        self.assertTrue(any("has 5 rows, above 3" in n for n in notices), notices)


class FilesTest(unittest.TestCase):
    def setUp(self):
        self.repo = Repository(self)
        self.repo.generate()

    def problems(self) -> list[str]:
        return self.repo.check(open_issues)[0]

    def test_a_claude_md_other_than_the_shim_fails(self):
        self.repo.write("lib/CLAUDE.md", "Read AGENTS.md.\n")
        self.assertEqual(self.problems(), ["lib/CLAUDE.md: not exactly the shim '@AGENTS.md\\n'"])

    def test_a_page_without_its_frontmatter_or_a_section_fails(self):
        self.repo.write("docs/standards/naming.md", "# Naming\n\nNo frontmatter.\n")
        problems = self.problems()
        self.assertIn(
            "docs/standards/naming.md:1: no rule or read-when in its frontmatter", problems
        )
        self.assertIn("docs/standards/naming.md: no '## Why' section", problems)

    def test_registry_entries_that_do_not_resolve_fail(self):
        text = REGISTRY.replace("task test", "task tests").replace(
            "[.clang-format]", "[.clang-fmt]"
        )
        self.repo.write("checks.yaml", text.replace("[threads]", "[threading]"))
        self.assertEqual(
            self.problems(),
            [
                "checks.yaml:2: Formatting: no such implementation: .clang-fmt",
                "checks.yaml:9: The tests: no such task in Taskfile.yaml: task tests",
                "checks.yaml:9: The tests: no page threading in docs/standards",
            ],
        )

    def test_a_review_anchor_must_name_a_heading(self):
        self.repo.write("checks.yaml", REGISTRY + "  review: docs/standards/threads.md#how\n")
        self.assertEqual(
            self.problems(),
            ["checks.yaml:9: The tests: no such review document: docs/standards/threads.md#how"],
        )
        self.repo.write("checks.yaml", REGISTRY + "  review: docs/standards/threads.md#why\n")
        self.repo.generate()
        self.assertEqual(self.problems(), [])

    def test_a_citation_that_does_not_resolve_fails(self):
        self.repo.write(
            ".agents/skills/s/SKILL.md", "Read `docs/standards/thread.md` and [it](../x.md).\n"
        )
        self.assertEqual(
            self.problems(),
            [
                ".agents/skills/s/SKILL.md:1: cites docs/standards/thread.md, which doesn't exist",
                ".agents/skills/s/SKILL.md:1: cites ../x.md, which doesn't exist",
            ],
        )

    def test_a_forbidden_name_fails_only_where_it_is_forbidden(self):
        self.repo.write(".agents/review/prompt.md", "Run it in GitHub Actions.\n")
        self.repo.write(".agents/skills/s/SKILL.md", "Claude can run this.\n")
        self.assertEqual(
            self.problems(),
            [".agents/review/prompt.md:1: GitHub Actions: names an agent tool or a CI service"],
        )


class UntilTest(unittest.TestCase):
    def setUp(self):
        self.repo = Repository(self)
        self.repo.generate()
        self.repo.write("src/a.cpp", "x();  // std-exception: threads until #5 -- the old loop\n")
        self.asked: list[int] = []

    def answer(self, states: dict[int, str | None]):
        def state(repository: str, issue: int) -> str | None:
            self.assertEqual(repository, "someone/something")
            self.asked.append(issue)
            return states[issue]

        return state

    def test_open_issues_pass(self):
        self.assertEqual(self.repo.check(self.answer({5: "open", 7: "open"}))[0], [])
        self.assertEqual(sorted(self.asked), [5, 7])

    def test_a_closed_issue_fails_the_marker_and_the_debt_entry(self):
        problems, _ = self.repo.check(self.answer({5: "closed", 7: "closed"}))
        self.assertEqual(len(problems), 2)
        self.assertTrue(
            problems[0].startswith("src/a.cpp:1: waits on #5, which is closed"), problems
        )
        self.assertTrue(
            problems[1].startswith(".clang-tidy:2: waits on #7, which is closed"), problems
        )

    def test_an_issue_that_does_not_exist_fails(self):
        problems, _ = self.repo.check(self.answer({5: None, 7: "open"}))
        self.assertEqual(
            problems, ["src/a.cpp:1: waits on #5, which someone/something doesn't have"]
        )

    def test_offline_it_skips_with_a_notice(self):
        def unreachable(repository: str, issue: int) -> str | None:
            raise structure.Offline("no network")

        problems, notices = self.repo.check(unreachable)
        self.assertEqual(problems, [])
        self.assertTrue(any("GitHub is out of reach (no network)" in n for n in notices), notices)

        problems, notices = self.repo.check(None)
        self.assertEqual(problems, [])
        self.assertTrue(any("--offline: 2 reference(s)" in n for n in notices), notices)

    def test_only_the_debt_list_counts(self):
        self.repo.write(
            ".clang-tidy", "# See #9 for history.\n# Debt:\n# - a (1): (#7)\nChecks: '*' # #8\n"
        )
        self.repo.write("src/a.cpp", "")
        self.repo.check(self.answer({7: "open"}))
        self.assertEqual(self.asked, [7])


if __name__ == "__main__":
    unittest.main()
