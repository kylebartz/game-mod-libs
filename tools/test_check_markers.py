"""Tests for check_markers.py, the marker check (task markers)."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

import check_markers

SCRIPT = Path(__file__).resolve().parent / "check_markers.py"
CAST_MESSAGE = "a cast between an address and a pointer: only in src/base/"

CONFIG = check_markers.Config(
    folders=("src",),
    suffixes=(".cpp", ".hpp"),
    exclude=(),
    pages="docs/standards",
    page_names=frozenset({"threads", "game-memory"}),
    exceptions_page='docs/standards/README.md, "Exceptions"',
    check_names=False,
    rules=(
        check_markers.PathRule(
            re.compile("pro-type-reinterpret-cast|no-int-to-ptr"), ("src/base/",), CAST_MESSAGE
        ),
    ),
)


def check(text: str, path: str = "src/ue/x.cpp", config=CONFIG) -> list[str]:
    return [p.message for p in check_markers.check_text(path, text, config)]


class NolintTest(unittest.TestCase):
    def test_with_checks_and_a_reason_passes(self):
        self.assertEqual(check("x();  // NOLINT(bugprone-foo) -- the game needs it"), [])
        self.assertEqual(check("// NOLINTNEXTLINE(a-b,c-d) -- why"), [])
        self.assertEqual(check("// NOLINTBEGIN(*-explicit-*) -- why"), [])
        self.assertEqual(check("// NOLINTEND(a-b)"), [])
        self.assertEqual(check("// NOLINT(clang-analyzer-core.NullDereference) -- deliberate"), [])
        # cpplint's categories have a slash (cpplint reads the same NOLINT).
        self.assertEqual(check("long x;  // NOLINT(runtime/int) -- the API's type"), [])

    def test_without_checks_or_a_reason_fails(self):
        for text in (
            "x();  // NOLINT",
            "x();  // NOLINT(bugprone-foo)",
            "// NOLINTNEXTLINE -- why",
            "// NOLINTBEGIN(a-b) --",
            "// NOLINT(a-b) --   ",
            "// NOLINTEND",
        ):
            with self.subTest(text=text):
                self.assertEqual(len(check(text)), 1)

    def test_a_confined_check_passes_only_in_its_folders(self):
        cast = "// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- the C ABI"
        self.assertEqual(check(cast, "src/base/memory.cpp"), [])
        self.assertEqual(check(cast, "src/ue/x.cpp"), [CAST_MESSAGE])
        self.assertEqual(check("// NOLINT(a-b,performance-no-int-to-ptr) -- why"), [CAST_MESSAGE])
        self.assertEqual(check("// NOLINT(bugprone-foo) -- why", "src/ue/x.cpp"), [])

    def test_every_marker_on_a_line_is_checked(self):
        self.assertEqual(len(check("f();  // NOLINT(a-b) -- why; g();  // NOLINT")), 1)


class StdExceptionTest(unittest.TestCase):
    def test_names_a_page_and_gives_a_reason(self):
        self.assertEqual(check("// std-exception: game-memory -- the stack walk"), [])
        self.assertEqual(
            check("// std-exception: memory -- why"),
            ["std-exception names no page of docs/standards/: memory"],
        )
        self.assertEqual(len(check("// std-exception: game-memory")), 1)
        self.assertEqual(len(check("// std-exception: -- why")), 1)
        self.assertEqual(len(check("// std-exception: README -- why")), 1)

    def test_a_check_name_only_where_the_configuration_allows_it(self):
        text = "// std-exception: bugprone-foo -- why"
        self.assertEqual(len(check(text)), 1)
        allowing = check_markers.Config(**{**CONFIG.__dict__, "check_names": True})
        self.assertEqual(check(text, config=allowing), [])
        self.assertEqual(len(check("// std-exception: entry-pionts -- why", config=allowing)), 1)

    def test_until_an_issue(self):
        self.assertEqual(check("// std-exception: threads until #14 -- the old lock, for now"), [])
        self.assertEqual(len(check("// std-exception: threads until 14 -- why")), 1)
        self.assertEqual(len(check("// std-exception: threads until #14")), 1)


class CommandTest(unittest.TestCase):
    """The script as another repository runs it: a root, a configuration, its output."""

    def run_check(self, files: dict[str, str], *extra: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, text in files.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(text)
            (root / "markers.toml").write_text(
                '[sources]\nfolders = ["src"]\nsuffixes = [".cpp"]\n'
                'exclude = ["src/third_party/"]\n'
                '[std-exception]\npages = "docs/standards"\n'
                '[[nolint-rule]]\nchecks = "reinterpret-cast"\nallowed = ["src/base/"]\n'
                'message = "only in src/base/"\n'
            )
            return subprocess.run(
                [sys.executable, "-E", "-s", SCRIPT, root, root / "markers.toml", *extra],
                capture_output=True,
                text=True,
                check=False,
            )

    def test_reports_path_line_and_message_and_exits_1(self):
        result = self.run_check(
            {
                "docs/standards/threads.md": "# Threads\n",
                "src/a.cpp": "int a;\n// std-exception: threads -- why\nx();  // NOLINT\n",
                "src/ue/b.cpp": "// NOLINT(cppcoreguidelines-pro-type-reinterpret-cast) -- why\n",
                "src/base/c.cpp": "// NOLINT(cppcoreguidelines-pro-type-reinterpret-cast) -- why\n",
                "src/third_party/d.cpp": "// NOLINT\n",
                "src/e.txt": "// NOLINT\n",
                "other/f.cpp": "// NOLINT\n",
            }
        )
        self.assertEqual(result.returncode, 1)
        lines = result.stdout.splitlines()
        self.assertEqual(len(lines), 2)
        self.assertTrue(lines[0].startswith("src/a.cpp:3: NOLINT without its checks"))
        self.assertEqual(lines[1], "src/ue/b.cpp:1: only in src/base/")

    def test_exits_0_when_every_marker_is_right(self):
        result = self.run_check({"src/a.cpp": "x();  // NOLINT(a-b) -- why\n"})
        self.assertEqual((result.returncode, result.stdout), (0, ""))

    def test_lists_until_markers(self):
        result = self.run_check(
            {
                "docs/standards/threads.md": "",
                "src/a.cpp": "\n// std-exception: threads until #31 -- why\n",
            },
            "--until",
        )
        self.assertEqual((result.returncode, result.stdout), (0, "src/a.cpp:2: 31\n"))


if __name__ == "__main__":
    unittest.main()
