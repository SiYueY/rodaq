#!/usr/bin/env bash
# Archive a fresh installation without changing the original prefix.
set -euo pipefail
if (( $# != 2 )); then
  echo "Usage: package.sh PREFIX ARCHIVE.tar.xz" >&2
  exit 2
fi
prefix=$(realpath -e "$1")
output=$(realpath -m "$2")
if [[ ! -d "$prefix" || "$prefix" == / || "$output" == "$prefix/"* || -e "$output" ]]; then
  echo "Use a dedicated prefix and a new archive outside that prefix" >&2
  exit 2
fi
if [[ -d "$prefix/plugins" ]]; then
  while IFS= read -r -d '' link; do
    target=$(readlink -- "$link")
    if [[ $target == /* ]] || ! resolved=$(realpath -e -- "$link") ||
       [[ $resolved != "$prefix/"* ]] || [[ -d $link && $link == "$resolved/"* ]]; then
      echo "Non-relocatable plugin link: $link" >&2
      exit 1
    fi
  done < <(find "$prefix/plugins" -type l -print0)
  tools=$(cd "$(dirname "$0")" && pwd)
  if [[ -x "$prefix/bin/plugin-check" ]]; then
    "$prefix/bin/plugin-check" "$prefix/plugins"
  elif [[ -x "$tools/plugin-check" ]]; then
    "$tools/plugin-check" "$prefix/plugins"
  else
    plugin-check "$prefix/plugins"
  fi
fi
tar -C "$prefix" --sort=name --owner=0 --group=0 --numeric-owner -cJf "$output" .
(cd "$(dirname "$output")" && sha256sum "$(basename "$output")" > "$(basename "$output").sha256")
