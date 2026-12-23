#!/usr/bin/env bash
# Checks the exception markers in C and C++ sources (docs/standards/README.md, "Exceptions"):
# a NOLINT names its checks and gives a reason after " -- " (NOLINTEND only names them), and a
# `std-exception: <page> -- <reason>` names a page of docs/standards/ and gives a reason.
# With no arguments it checks every tracked or new source file; otherwise the files given.
set -euo pipefail
cd "$(dirname "$0")/.."

if (($# > 0)); then
  files=("$@")
else
  mapfile -t files < <(git ls-files --cached --others --exclude-standard -- \
    '*.c' '*.h' '*.cpp' '*.hpp')
fi

checks='[A-Za-z0-9*.,_-]+'
reason=' -- [^*[:space:]]'
bad=0
report() {
  echo "$1: $2" >&2
  bad=1
}
for file in "${files[@]}"; do
  [[ -f $file ]] || continue
  while IFS= read -r hit; do
    line=${hit#*:}
    where="$file:${hit%%:*}"
    if [[ $line =~ NOLINTEND ]]; then
      [[ $line =~ NOLINTEND\($checks\) ]] || report "$where" "NOLINTEND without its checks"
    elif ! [[ $line =~ NOLINT(NEXTLINE|BEGIN)?\($checks\)$reason ]]; then
      report "$where" "NOLINT without its checks in parentheses and a reason after ' -- '"
    fi
  done < <(grep -n 'NOLINT' "$file" || true)
  while IFS= read -r hit; do
    line=${hit#*:}
    where="$file:${hit%%:*}"
    if [[ $line =~ std-exception:\ ([a-z-]+)$reason ]]; then
      page=${BASH_REMATCH[1]}
      [[ -f docs/standards/$page.md ]] || report "$where" "std-exception names no page: $page"
    else
      report "$where" "std-exception without '<page> -- <reason>'"
    fi
  done < <(grep -n 'std-exception' "$file" || true)
done
exit "$bad"
