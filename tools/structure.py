#!/usr/bin/env python3
"""Generates a repository's rules tables and checks its structure.

    python3 -I structure.py generate <repository root> <configuration.toml>
    python3 -I structure.py check <repository root> <configuration.toml> [--offline]

generate writes two tables between their markers: the rules table (one row for each page of the
standards, from its frontmatter, and one for each entry of the check registry that has a
read-when) and the checks table (one row for each entry of the registry). check fails when:

- a generated table is stale or its markers are missing;
- a CLAUDE.md is not exactly the shim;
- a page lacks its frontmatter (rule, read-when) or one of its sections;
- a registry entry's verify, implementation, pages or review doesn't resolve;
- a citation (a backticked path or a relative link) in the cited folders doesn't resolve;
- a file in a guarded folder names something it must not (an agent tool, a CI service);
- an "until #N" exception (from the marker check) or a debt entry naming (#N) waits on an issue
  that is closed. Without network access, or with --offline, this part is skipped with a notice.

Above the configured number of rows the rules table gives a warning, not a failure. Problems are
printed as "path:line: message" (or "path: message"), and the exit status is 1 if there was any.

The registry is a small part of YAML, read here with the standard library: a list of entries at
the left margin, each "- key: value" then "  key: value"; a value continues on the lines indented
further below it; a value is a plain string or a list "[a, b]"; a line whose first character
past the indentation is "#" is a comment. Anything else is an error, never a guess.

The configuration names the files, folders and patterns; see game-mod-libs' tools/structure.toml
for every key. This file holds nothing specific to one repository: game-mod-libs keeps the copy,
and other repositories run it from there with their own configuration. Standard library only,
Python 3.11 or later.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable
from dataclasses import dataclass
from dataclasses import field
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tomllib
import urllib.error
import urllib.request

ENTRY_KEYS = ("name", "rule", "verify", "implementation", "pages", "review", "read-when")
REQUIRED_KEYS = ("name", "rule", "verify", "implementation")
LIST_KEYS = ("implementation", "pages")


class RegistryError(Exception):
    pass


class Offline(Exception):
    pass


@dataclass(frozen=True)
class Problem:
    path: str
    line: int | None
    message: str

    def __str__(self) -> str:
        where = f"{self.path}:{self.line}" if self.line else self.path
        return f"{where}: {self.message}"


@dataclass(frozen=True)
class Forbidden:
    folders: tuple[str, ...]
    pattern: re.Pattern[str]
    message: str


@dataclass(frozen=True)
class Config:
    """The repository's settings (tools/structure.toml)."""

    registry: str
    pages: str
    page_sections: tuple[str, ...]
    taskfile: str
    rules_table: str
    checks_table: str
    generate_command: str
    max_rows: int
    shim: str
    citations: tuple[str, ...]
    citation_skip: tuple[str, ...]
    forbidden: tuple[Forbidden, ...]
    issues: str
    markers: str | None
    debt: tuple[str, ...]


@dataclass
class Entry:
    line: int
    values: dict[str, str | list[str]] = field(default_factory=dict)

    def text(self, key: str) -> str:
        value = self.values.get(key, "")
        return value if isinstance(value, str) else ", ".join(value)

    def items(self, key: str) -> list[str]:
        value = self.values.get(key, [])
        return value if isinstance(value, list) else [value]


@dataclass(frozen=True)
class Page:
    name: str
    path: str
    rule: str
    read_when: str


def load_config(file: Path) -> Config:
    with file.open("rb") as f:
        data = tomllib.load(f)

    table_settings = data["tables"]
    until = data.get("until", {})
    return Config(
        registry=data["registry"],
        pages=data["pages"]["folder"],
        page_sections=tuple(data["pages"].get("sections", [])),
        taskfile=data["taskfile"],
        rules_table=table_settings["rules"],
        checks_table=table_settings["checks"],
        generate_command=table_settings["command"],
        max_rows=table_settings.get("max-rows", 30),
        shim=data["shim"],
        citations=tuple(data.get("citations", {}).get("folders", [])),
        citation_skip=tuple(data.get("citations", {}).get("skip", [])),
        forbidden=tuple(
            Forbidden(tuple(f["folders"]), re.compile(f["pattern"]), f["message"])
            for f in data.get("forbidden", [])
        ),
        issues=until.get("repository", ""),
        markers=until.get("markers"),
        debt=tuple(until.get("debt", [])),
    )


# --- the registry ---


def parse_value(text: str, number: int) -> str | list[str]:
    if text.startswith("["):
        if not text.endswith("]"):
            raise RegistryError(f"line {number}: a list runs from [ to ] on its lines")
        return [item.strip() for item in text[1:-1].split(",") if item.strip()]
    if text[:1] in "\"'{&*!|>%@`" or ": " in text or " #" in text:
        raise RegistryError(
            f"line {number}: only plain values and [lists] are read here "
            "(no quotes, no ': ' or ' #' inside a value)"
        )
    return text


def parse_registry(text: str) -> list[Entry]:
    entries: list[Entry] = []
    key, pending, key_line = None, "", 0

    def finish() -> None:
        if key is not None:
            entries[-1].values[key] = parse_value(pending, key_line)

    for number, line in enumerate(text.splitlines(), start=1):
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue

        indent = len(line) - len(line.lstrip(" "))
        if indent > 2 and key is not None:
            pending += " " + stripped
            continue

        m = re.fullmatch(r"(- |  )([a-z-]+):(?: (.*))?", line.rstrip())
        if not m or (m.group(1) == "  " and not entries):
            raise RegistryError(f"line {number}: expected '- key: value' or '  key: value'")
        finish()
        if m.group(1) == "- ":
            entries.append(Entry(number))
        key, pending, key_line = m.group(2), (m.group(3) or "").strip(), number
        if key not in ENTRY_KEYS:
            raise RegistryError(
                f"line {number}: unknown key {key} (one of " + ", ".join(ENTRY_KEYS) + ")"
            )
        if key in entries[-1].values:
            raise RegistryError(f"line {number}: {key} given twice")
    finish()

    for entry in entries:
        missing = [k for k in REQUIRED_KEYS if not entry.values.get(k)]
        if missing:
            raise RegistryError(f"line {entry.line}: the entry lacks " + ", ".join(missing))
        for k in entry.values:
            if k not in LIST_KEYS and isinstance(entry.values[k], list):
                raise RegistryError(f"line {entry.line}: {k} is one value, not a list")
    return entries


# --- the pages ---


def frontmatter(text: str) -> dict[str, str] | None:
    lines = text.splitlines()
    if not lines or lines[0] != "---" or "---" not in lines[1:]:
        return None
    end = lines.index("---", 1)
    values = {}
    for line in lines[1:end]:
        key, sep, value = line.partition(":")
        if sep:
            values[key.strip()] = value.strip()
    return values


def page_files(root: Path, config: Config) -> list[Path]:
    return sorted(p for p in (root / config.pages).glob("*.md") if p.name != "README.md")


def read_pages(root: Path, config: Config) -> tuple[list[Page], list[Problem]]:
    pages, problems = [], []
    for path in page_files(root, config):
        relative = path.relative_to(root).as_posix()
        text = path.read_text(encoding="utf-8")
        values = frontmatter(text) or {}

        missing = [k for k in ("rule", "read-when") if not values.get(k)]
        if missing:
            absent = " or ".join(missing)
            problems.append(Problem(relative, 1, f"no {absent} in its frontmatter"))
        for section in config.page_sections:
            if f"\n## {section}\n" not in text:
                problems.append(Problem(relative, None, f"no '## {section}' section"))

        pages.append(Page(path.stem, relative, values.get("rule", ""), values.get("read-when", "")))
    return pages, problems


# --- the tables ---


def cell(text: str) -> str:
    return text.replace("|", "\\|")


def link(target: str, table_file: str, text: str | None = None) -> str:
    path, _, anchor = target.partition("#")
    relative = os.path.relpath(path, os.path.dirname(table_file) or ".").replace(os.sep, "/")
    fragment = "#" + anchor if anchor else ""
    return f"[{text or Path(path).stem}]({relative}{fragment})"


def in_sentence(name: str) -> str:
    return name[0].lower() + name[1:] if name[1:2].islower() else name


def enforcement(entry: Entry) -> str:
    name, verify = entry.text("name"), entry.text("verify")
    return f"{in_sentence(name)} (`{verify}`)"


def rules_rows(pages: list[Page], entries: list[Entry], config: Config) -> list[str]:
    table_file = config.rules_table
    rows = []
    for page in pages:
        holders = [enforcement(e) for e in entries if page.name in e.items("pages")]
        rule = page.rule.rstrip(".") + f" ({link(page.path, table_file)})"
        enforced = "; ".join(["review", *holders])
        rows.append(f"| {cell(rule)} | {cell(page.read_when)} | {cell(enforced)} |")

    for entry in entries:
        if not entry.text("read-when"):
            continue
        enforced = enforcement(entry)
        if entry.text("review"):
            review = entry.text("review")
            enforced += f"; review ({link(review, table_file, review)})"
        rule, read_when = entry.text("rule"), entry.text("read-when")
        rows.append(f"| {cell(rule)} | {cell(read_when)} | {cell(enforced)} |")
    return rows


def checks_rows(entries: list[Entry], config: Config) -> list[str]:
    rows = []
    for entry in entries:
        rule = entry.text("rule")
        if entry.items("pages"):
            pages = ", ".join(
                link(f"{config.pages}/{p}.md", config.checks_table) for p in entry.items("pages")
            )
            rule += f" ({pages})"
        where = ", ".join(f"`{p}`" for p in entry.items("implementation"))
        name, verify = entry.text("name"), entry.text("verify")
        rows.append(f"| {cell(name)} | {cell(rule)} | {cell(where)} | `{verify}` |")
    return rows


def table(kind: str, header: str, rows: list[str], config: Config) -> list[str]:
    columns = header.count("|") - 1
    return [
        f"<!-- begin {kind} table: {config.generate_command} writes it -->",
        header,
        "|" + "---|" * columns,
        *rows,
        f"<!-- end {kind} table -->",
    ]


def tables(root: Path, config: Config) -> dict[str, tuple[str, list[str]]]:
    entries = parse_registry((root / config.registry).read_text(encoding="utf-8"))
    pages, _ = read_pages(root, config)
    return {
        config.rules_table: (
            "rules",
            table(
                "rules",
                "| Rule | Read when | Enforced by |",
                rules_rows(pages, entries, config),
                config,
            ),
        ),
        config.checks_table: (
            "checks",
            table(
                "checks",
                "| Check | Rule it holds | Where | Run by |",
                checks_rows(entries, config),
                config,
            ),
        ),
    }


def replace_table(text: str, kind: str, lines: list[str]) -> str | None:
    old = text.splitlines()
    begins = [i for i, line in enumerate(old) if line.startswith(f"<!-- begin {kind} table")]
    ends = [i for i, line in enumerate(old) if line == f"<!-- end {kind} table -->"]
    if len(begins) != 1 or len(ends) != 1 or ends[0] < begins[0]:
        return None
    return "\n".join([*old[: begins[0]], *lines, *old[ends[0] + 1 :]]) + "\n"


def generate(root: Path, config: Config) -> list[Problem]:
    problems = []
    for file, (kind, lines) in tables(root, config).items():
        path = root / file
        new = replace_table(path.read_text(encoding="utf-8"), kind, lines)
        if new is None:
            problems.append(Problem(file, None, f"no single pair of {kind} table markers"))
        else:
            path.write_text(new, encoding="utf-8")
    return problems


def check_tables(root: Path, config: Config) -> list[Problem]:
    problems = []
    for file, (kind, lines) in tables(root, config).items():
        text = (root / file).read_text(encoding="utf-8")
        new = replace_table(text, kind, lines)
        if new is None:
            problems.append(Problem(file, None, f"no single pair of {kind} table markers"))
        elif new != text:
            problems.append(
                Problem(file, None, f"the {kind} table is stale: run {config.generate_command}")
            )
    return problems


def row_warning(root: Path, config: Config) -> str | None:
    rows = len(tables(root, config)[config.rules_table][1]) - 4
    if rows <= config.max_rows:
        return None
    return (
        f"warning: {config.rules_table}'s rules table has {rows} rows, above {config.max_rows}: "
        "a reader no longer takes it in at once"
    )


# --- the files ---


def repository_files(root: Path) -> list[str]:
    if (root / ".git").exists():
        out = subprocess.run(
            [
                "git",
                "-C",
                str(root),
                "ls-files",
                "-z",
                "--cached",
                "--others",
                "--exclude-standard",
            ],
            check=True,
            capture_output=True,
        ).stdout
        return sorted(p for p in out.decode().split("\0") if p and (root / p).is_file())
    return sorted(
        p.relative_to(root).as_posix()
        for p in root.rglob("*")
        if p.is_file() and not any(part.startswith(".git") for part in p.relative_to(root).parts)
    )


def check_shims(root: Path, files: list[str], config: Config) -> list[Problem]:
    problems = []
    for file in files:
        if (
            Path(file).name == "CLAUDE.md"
            and (root / file).read_text(encoding="utf-8") != config.shim
        ):
            problems.append(Problem(file, None, f"not exactly the shim {config.shim!r}"))
    return problems


def heading_anchors(text: str) -> set[str]:
    anchors = set()
    for line in text.splitlines():
        if line.startswith("#"):
            title = line.lstrip("#").strip().lower()
            anchors.add(re.sub(r"[^\w\- ]", "", title).replace(" ", "-"))
    return anchors


def resolves(root: Path, base: Path, target: str) -> bool:
    path, _, anchor = target.partition("#")
    for folder in dict.fromkeys((base, root)):
        candidate = folder / path
        if anchor and candidate.is_file():
            return anchor in heading_anchors(candidate.read_text(encoding="utf-8"))
        if candidate.exists() or (any(c in path for c in "*?[") and any(folder.glob(path))):
            return True
    return False


# --- the registry's entries ---


def task_names(root: Path, config: Config) -> set[str]:
    lines = (root / config.taskfile).read_text(encoding="utf-8").splitlines()
    if "tasks:" not in lines:
        return set()
    names, indent = set(), None
    for line in lines[lines.index("tasks:") + 1 :]:
        m = re.fullmatch(r"( +)([\w:.-]+):\s*", line)
        if m and (indent is None or len(m.group(1)) == indent):
            indent = len(m.group(1))
            names.add(m.group(2))
        elif line and not line.startswith(" ") and not line.startswith("#"):
            break
    return names


def check_registry(root: Path, config: Config, pages: list[Page]) -> list[Problem]:
    file = config.registry
    try:
        entries = parse_registry((root / file).read_text(encoding="utf-8"))
    except RegistryError as e:
        return [Problem(file, None, str(e))]

    tasks = task_names(root, config)
    page_names = {p.name for p in pages}
    problems = []
    for entry in entries:
        name = entry.text("name")
        words = shlex.split(entry.text("verify"))
        if words[0] == "task":
            if len(words) < 2 or words[1] not in tasks:
                problems.append(
                    Problem(
                        file,
                        entry.line,
                        f"{name}: no such task in {config.taskfile}: " + entry.text("verify"),
                    )
                )
        elif not (root / words[0]).exists():
            problems.append(
                Problem(file, entry.line, f"{name}: verify runs nothing that exists: {words[0]}")
            )

        for path in entry.items("implementation"):
            if not resolves(root, root, path):
                problems.append(
                    Problem(file, entry.line, f"{name}: no such implementation: {path}")
                )
        for page in entry.items("pages"):
            if page not in page_names:
                problems.append(
                    Problem(file, entry.line, f"{name}: no page {page} in {config.pages}")
                )
        if entry.text("review") and not resolves(root, root, entry.text("review")):
            problems.append(
                Problem(
                    file, entry.line, f"{name}: no such review document: " + entry.text("review")
                )
            )
    return problems


# --- citations and names ---

BACKTICKED = re.compile(r"`([^`\s]+)`")
LINK = re.compile(r"\]\(([^)\s]+)\)")
PATHLIKE = re.compile(r"[\w./-]*/[\w./-]*|[\w.-]+\.(md|json|toml|ya?ml|py|cmake|sh|ps1|txt)")


def citations(line: str, skip: tuple[str, ...]) -> list[str]:
    found = []
    for m in BACKTICKED.finditer(line):
        target = re.sub(r":\d+$", "", m.group(1))
        if PATHLIKE.fullmatch(target) and not target.startswith(skip) and ".." not in target:
            found.append(target)
    for m in LINK.finditer(line):
        target = m.group(1)
        if not re.match(r"[a-z]+:", target) and not target.startswith("#"):
            found.append(target)
    return found


def in_folders(file: str, folders: tuple[str, ...]) -> bool:
    return any(file == f or file.startswith(f.rstrip("/") + "/") for f in folders)


def check_citations(root: Path, files: list[str], config: Config) -> list[Problem]:
    problems = []
    for file in (f for f in files if in_folders(f, config.citations)):
        text = (root / file).read_text(encoding="utf-8", errors="replace")
        for number, line in enumerate(text.splitlines(), start=1):
            for target in citations(line, config.citation_skip):
                if not resolves(root, (root / file).parent, target):
                    problems.append(Problem(file, number, f"cites {target}, which doesn't exist"))
    return problems


def check_forbidden(root: Path, files: list[str], config: Config) -> list[Problem]:
    problems = []
    for rule in config.forbidden:
        for file in (f for f in files if in_folders(f, rule.folders)):
            text = (root / file).read_text(encoding="utf-8", errors="replace")
            for number, line in enumerate(text.splitlines(), start=1):
                for m in rule.pattern.finditer(line):
                    problems.append(Problem(file, number, f"{m.group(0)}: {rule.message}"))
    return problems


# --- exceptions and debt that wait on an issue ---

ISSUE = re.compile(r"(?<![\w#&])#([0-9]+)\b")
MARKER_LINE = re.compile(r"(.+):([0-9]+): ([0-9]+)")


def until_markers(root: Path, config: Config) -> list[tuple[str, int, int]]:
    script = Path(__file__).resolve().with_name("check_markers.py")
    out = subprocess.run(
        [sys.executable, "-I", str(script), str(root), str(root / config.markers), "--until"],
        check=True,
        capture_output=True,
        text=True,
    ).stdout
    found = []
    for line in out.splitlines():
        m = MARKER_LINE.fullmatch(line)
        if m:
            found.append((m.group(1), int(m.group(2)), int(m.group(3))))
    return found


def debt_issues(root: Path, config: Config) -> list[tuple[str, int, int]]:
    found = []
    for file in config.debt:
        in_debt = False
        for number, line in enumerate(
            (root / file).read_text(encoding="utf-8").splitlines(), start=1
        ):
            if re.match(r"#\s*Debt\b", line):
                in_debt = True
            elif not line.startswith("#"):
                in_debt = False
            if in_debt:
                found += [(file, number, int(m.group(1))) for m in ISSUE.finditer(line)]
    return found


def github_state(repository: str, issue: int) -> str | None:
    request = urllib.request.Request(
        f"https://api.github.com/repos/{repository}/issues/{issue}",
        headers={"Accept": "application/vnd.github+json", "User-Agent": "structure-check"},
    )
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(request, timeout=10) as response:
            return json.load(response)["state"]
    except urllib.error.HTTPError as e:
        if e.code == 404:
            return None
        raise Offline(f"GitHub answered {e.code}") from e
    except (urllib.error.URLError, TimeoutError, OSError) as e:
        raise Offline(str(e)) from e


def check_until(
    references: list[tuple[str, int, int]],
    config: Config,
    state: Callable[[str, int], str | None],
) -> list[Problem]:
    states: dict[int, str | None] = {}
    problems = []
    for file, line, issue in references:
        if issue not in states:
            states[issue] = state(config.issues, issue)
        if states[issue] is None:
            problems.append(
                Problem(file, line, f"waits on #{issue}, which {config.issues} doesn't have")
            )
        elif states[issue] == "closed":
            problems.append(
                Problem(
                    file,
                    line,
                    f"waits on #{issue}, which is closed: end the exception or the debt, or name"
                    " the issue that holds it now",
                )
            )
    return problems


# --- the commands ---


def check(
    root: Path, config: Config, state: Callable[[str, int], str | None] | None
) -> tuple[list[Problem], list[str]]:
    files = repository_files(root)
    pages, problems = read_pages(root, config)

    problems += check_registry(root, config, pages)
    if not any(p.path == config.registry for p in problems):
        problems += check_tables(root, config)
    problems += check_shims(root, files, config)
    problems += check_citations(root, files, config)
    problems += check_forbidden(root, files, config)

    notices = []
    if not any(p.path == config.registry for p in problems):
        warning = row_warning(root, config)
        notices += [warning] if warning else []

    references = (until_markers(root, config) if config.markers else []) + debt_issues(root, config)
    if references and state is None:
        notices.append(f"notice: --offline: {len(references)} reference(s) to issues not checked")
    elif references:
        try:
            problems += check_until(references, config, state)
        except Offline as e:
            notices.append(
                f"notice: GitHub is out of reach ({e}): {len(references)} reference(s) to issues"
                " not checked"
            )
    return problems, notices


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("command", choices=["generate", "check"])
    parser.add_argument("root", type=Path, help="the repository's root folder")
    parser.add_argument("config", type=Path, help="its configuration (TOML)")
    parser.add_argument("--offline", action="store_true", help="don't ask GitHub about issues")
    args = parser.parse_args(argv)

    root = args.root.resolve()
    config = load_config(args.config)
    if args.command == "generate":
        problems, notices = generate(root, config), []
    else:
        problems, notices = check(root, config, None if args.offline else github_state)

    for notice in notices:
        print(notice, file=sys.stderr)
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
