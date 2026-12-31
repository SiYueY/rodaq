#!/usr/bin/env bash
set -euo pipefail

root=$(git rev-parse --show-toplevel)
cd "$root"
if [[ ! -s .clang-format ]]; then
    echo "Missing repository .clang-format" >&2
    exit 1
fi
clang-format-14 --version

# NUL delimiters preserve paths containing spaces or newlines. Skip removed files.
git ls-files -z --cached --others --exclude-standard -- \
    '*.c' '*.h' '*.cpp' '*.hpp' '*.cc' '*.cxx' '*.hxx' '*.inc' ':!third_party/**' |
    while IFS= read -r -d '' file; do
        if [[ -f "$file" && ! -L "$file" ]]; then
            printf '%s\0' "./$file"
        fi
    done |
    xargs -0 -r clang-format-14 --dry-run --Werror --style=file
