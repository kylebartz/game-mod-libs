#!/usr/bin/env bash
# Renovate's post-upgrade task for the CMake downloads (customManagers.json5): Renovate bumps the
# version in a FetchContent URL but can't compute the archive's hash, so this downloads each URL
# the update changed and writes its SHA256 into the URL_HASH line that follows it. The URL may be
# on the URL line or, as gersemi wraps a long one, alone on the next line. URLs the update
# didn't touch keep their hash: an archive that changed upstream must fail the build, not be
# re-pinned in passing.
#
# Runs from the repository root with the update applied but not committed (as Renovate runs it).
set -euo pipefail

changed=0
while IFS= read -r -d '' file; do
  while IFS= read -r url; do
    [[ -n $url ]] || continue
    sha=$(curl -fsSL --retry 3 "$url" | sha256sum | cut -d' ' -f1)
    awk -v url="$url" -v sha="$sha" '
      fix && $1 == "URL_HASH" { sub(/SHA256=[0-9a-fA-F]+/, "SHA256=" sha); fix = 0 }
      wrapped && $1 == url { fix = 1 }
      { wrapped = ($1 == "URL" && NF == 1) }
      $1 == "URL" && $2 == url { fix = 1 }
      { print }
    ' "$file" >"$file.tmp"
    mv "$file.tmp" "$file"
    echo "$file: $url -> SHA256=$sha"
    changed=$((changed + 1))
  done < <(git diff HEAD --unified=0 -- "$file" |
    sed -n 's/^+[[:space:]]*\(URL[[:space:]]\{1,\}\)\{0,1\}\(https:\/\/[^[:space:]]*\).*/\2/p')
done < <(git diff HEAD -z --name-only -- ':(glob)**/CMakeLists.txt' ':(glob)**/*.cmake')

echo "refreshed $changed hash(es)"
