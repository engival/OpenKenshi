#!/bin/bash
case "${1:-}" in -h|--help) echo "usage: ${0##*/} [args]"; sed -n '2,9{/^#/s/^# \{0,1\}//p}' "$0"; exit 0 ;; esac # early --help / -h (kenshi-k16.15.98)
# Link check: every docs/... or findings/... .md path named in the docs must exist.
# Run from anywhere; prints "BROKEN <path>" per missing target, nothing when clean.
cd "$(dirname "$0")/.." || exit 1
grep -rhoE '(docs|findings)/[A-Za-z0-9_./-]+\.md' CLAUDE.md client/CLAUDE.md docs ~/git/kenshi/kenshi-inspect/CLAUDE.md ~/git/kenshi/kenshi-inspect/docs | sort -u | while read p; do [ -e "$p" ] || [ -e "$HOME/git/kenshi/kenshi-inspect/$p" ] || echo "BROKEN $p"; done
