#!/bin/sh
# Run only from the producer. An up-to-date build must never renew a record.
set -eu
cmake=$1
shift
if [ "$1" = compile ]; then
  shift
  # CMake 3.22 does not support POST_BUILD on OBJECT libraries.
  output=
  previous=
  for arg do
    if [ "$previous" = -o ]; then
      if [ -n "$output" ]; then
        echo "Ambiguous registration object output" >&2
        exit 1
      fi
      output=$arg
    fi
    previous=$arg
  done
  case "$output" in
    *.o) ;;
    *) echo "Expected -o <registration object>.o" >&2; exit 1 ;;
  esac
  case "$output" in
    /*) ;;
    *) output=$PWD/$output ;;
  esac
  "$@"
  set -- "$output"
fi

record=$1.plugin-sha256
"$cmake" -E sha256sum "$@" > "$record.tmp"
mv -f "$record.tmp" "$record"
