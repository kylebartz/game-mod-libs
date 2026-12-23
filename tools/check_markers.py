#!/usr/bin/env python3
"""Checks the exception markers in a repository's C and C++ sources.

    python3 -I check_markers.py <repository root> <configuration.toml> [--until]

A marker is how a source says that a line breaks a rule on purpose (docs/standards/README.md,
"Exceptions"):

    // NOLINT(check[,check]) -- reason          (and NOLINTNEXTLINE, NOLINTBEGIN)
    // NOLINTEND(check[,check])                 (no reason: the BEGIN gave it)

where a check is a clang-tidy check (bugprone-...) or a cpplint category (runtime/int):
    // std-exception: <name> -- reason          (<name>: a page of the standards)
    // std-exception: <name> until #N -- reason (an exception that ends when issue N closes)

The check reports a marker without its checks or name, without a reason after " -- ", naming a
page that doesn't exist, or a NOLINT for a check that the configuration allows only in some
folders. It prints "path:line: message" for each and exits 1 if there was any. With --until it
prints "path:line: N" for each "until #N" marker instead, and checks nothing.

The configuration says which sources to read, where the pages are and which checks are confined
to which folders; see game-mod-libs' tools/markers.toml for every key. This file holds nothing
specific to one repository: game-mod-libs keeps the copy, and other repositories run it from
there with their own configuration. Standard library only, Python 3.11 or later.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import sys
import tomllib

# clang-tidy's modules, for a std-exception that names a check rather than a page (when the
# configuration allows it): https://clang.llvm.org/extra/clang-tidy/checks/list.html
CLANG_TIDY_MODULES = (
    "abseil",
    "altera",
    "android",
    "boost",
    "bugprone",
    "cert",
    "clang-analyzer",
    "concurrency",
    "cppcoreguidelines",
    "darwin",
    "fuchsia",
    "google",
    "hicpp",
    "linuxkernel",
    "llvm",
    "llvmlibc",
    "misc",
    "modernize",
    "mpi",
    "objc",
    "openmp",
    "performance",
    "portability",
    "readability",
    "zircon",
)

CHECKS = r"[A-Za-z0-9*.,_/-]+"  # clang-tidy checks, and cpplint categories (runtime/int)
REASON = r" -- [^*\s]"
NOLINT = re.compile(r"NOLINT(NEXTLINE|BEGIN|END)?\b(\((" + CHECKS + r")\))?(" + REASON + ")?")
STD_EXCEPTION = re.compile(
    r"std-exception:(?: (?P<name>[a-z0-9-]+)(?: until #(?P<issue>[0-9]+))?(?P<reason>"
    + REASON
    + ")?)?"
)


@dataclass(frozen=True)
class PathRule:
    checks: re.Pattern[str]
    allowed: tuple[str, ...]
    message: str


@dataclass(frozen=True)
class Config:
    folders: tuple[str, ...]
    suffixes: tuple[str, ...]
    exclude: tuple[str, ...]
    pages: str  # the folder, relative to the root
    page_names: frozenset[str]
    exceptions_page: str
    check_names: bool
    rules: tuple[PathRule, ...]


@dataclass(frozen=True)
class Problem:
    path: str
    line: int
    message: str

    def __str__(self) -> str:
        return f"{self.path}:{self.line}: {self.message}"


def load_config(root: Path, file: Path) -> Config:
    with file.open("rb") as f:
        data = tomllib.load(f)

    source_settings = data["sources"]
    exceptions = data["std-exception"]
    pages = exceptions["pages"]
    return Config(
        folders=tuple(source_settings["folders"]),
        suffixes=tuple(source_settings["suffixes"]),
        exclude=tuple(source_settings.get("exclude", [])),
        pages=pages,
        page_names=frozenset(p.stem for p in (root / pages).glob("*.md") if p.stem != "README"),
        exceptions_page=f'{pages}/README.md, "Exceptions"',
        check_names=exceptions.get("check-names", False),
        rules=tuple(
            PathRule(re.compile(r["checks"]), tuple(r["allowed"]), r["message"])
            for r in data.get("nolint-rule", [])
        ),
    )


def sources(root: Path, config: Config) -> list[Path]:
    found = []
    for folder in config.folders:
        for path in sorted((root / folder).rglob("*")):
            relative = path.relative_to(root).as_posix()
            if path.suffix in config.suffixes and path.is_file():
                if not any(relative.startswith(prefix) for prefix in config.exclude):
                    found.append(path)
    return found


def is_check_name(name: str) -> bool:
    return any(name.startswith(module + "-") for module in CLANG_TIDY_MODULES)


def check_nolint(m: re.Match[str], relative: str, config: Config) -> list[str]:
    kind, checks, reason = m.group(1), m.group(3), m.group(4)
    if kind == "END":
        return [] if checks else ["NOLINTEND without its checks in parentheses"]
    if not checks or not reason:
        return [
            f"NOLINT without its checks in parentheses and a reason after ' -- ' "
            f"({config.exceptions_page})"
        ]

    messages = []
    for rule in config.rules:
        confined = any(rule.checks.search(check) for check in checks.split(","))
        if confined and not any(relative.startswith(folder) for folder in rule.allowed):
            messages.append(rule.message)
    return messages


def check_std_exception(m: re.Match[str], config: Config) -> list[str]:
    name, reason = m.group("name"), m.group("reason")
    if not name or not reason:
        return [
            f"std-exception without '<page> -- <reason>' or '<page> until #<issue> -- <reason>' "
            f"({config.exceptions_page})"
        ]

    if name in config.page_names or (config.check_names and is_check_name(name)):
        return []
    return [f"std-exception names no page of {config.pages}/: {name}"]


def check_text(relative: str, text: str, config: Config) -> list[Problem]:
    problems = []
    for number, line in enumerate(text.splitlines(), start=1):
        for m in NOLINT.finditer(line):
            problems += [
                Problem(relative, number, msg) for msg in check_nolint(m, relative, config)
            ]
        for m in STD_EXCEPTION.finditer(line):
            problems += [Problem(relative, number, msg) for msg in check_std_exception(m, config)]
    return problems


def check_file(path: Path, root: Path, config: Config) -> list[Problem]:
    text = path.read_text(encoding="utf-8", errors="replace")
    return check_text(path.relative_to(root).as_posix(), text, config)


def until_markers(path: Path, root: Path) -> list[Problem]:
    relative = path.relative_to(root).as_posix()
    found = []
    text = path.read_text(encoding="utf-8", errors="replace")
    for number, line in enumerate(text.splitlines(), start=1):
        for m in STD_EXCEPTION.finditer(line):
            if m.group("issue"):
                found.append(Problem(relative, number, m.group("issue")))
    return found


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("root", type=Path, help="the repository's root folder")
    parser.add_argument("config", type=Path, help="its configuration (TOML)")
    parser.add_argument("--until", action="store_true", help="list the 'until #N' markers")
    args = parser.parse_args(argv)

    root = args.root.resolve()
    config = load_config(root, args.config)
    files = sources(root, config)

    if args.until:
        for marker in (m for path in files for m in until_markers(path, root)):
            print(marker)
        return 0

    problems = [p for path in files for p in check_file(path, root, config)]
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
