#!/usr/bin/env bash
# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
# Usage: compose.sh <summary.md> <current_body.md> <template.md> <diff_sha256>  (new PR body on stdout)
set -euo pipefail

summary=$1
current=$2
template=$3
diff_hash=$4

if ! [[ $diff_hash =~ ^[0-9a-f]{64}$ ]]; then
  echo "Invalid diff hash" >&2
  exit 1
fi

start_prefix='<!-- dls-pr-descriptor:start'
end='<!-- dls-pr-descriptor:end -->'

# Without the end marker the range delete would remove the rest of the author's text
if grep -q "$end" "$current"; then
  author=$(tr -d '\r' < "$current" | sed "/$start_prefix/,/$end/d")
else
  author=$(tr -d '\r' < "$current")
fi

# Only a completely empty body is replaced, so ticked checkboxes are never lost
if [ -z "$(printf '%s' "$author" | tr -d '[:space:]')" ]; then
  author=$(cat "$template")
fi

# Placeholders from the template: old Description hint and the unused Fixes line
author=$(printf '%s\n' "$author" | sed -e '/^Please include a summary of the changes and the related issue/d' -e '/^Fixes # (issue)[[:space:]]*$/d' | cat -s)

has_heading=$(printf '%s\n' "$author" | grep -c '^### Description[[:space:]]*$' || true)

# Model output is untrusted: drop HTML comments (marker injection), cap length, defuse @mentions
summary_text=$(grep -v -e 'dls-pr-descriptor' -e '<!--' -e '-->' "$summary" | head -c 4000 | sed 's/@/@\xe2\x80\x8b/g')

purpose_part=$(printf '%s\n' "$summary_text" | awk '/^\*\*Missing\*\*/ { exit } { print }')
missing=$(printf '%s\n' "$summary_text" | awk 'f { print } /^\*\*Missing\*\*/ { f = 1 }' | sed '/^[[:space:]]*$/d')

block=$(mktemp)
trap 'rm -f "$block"' EXIT

{
  echo "$start_prefix diff=$diff_hash -->"
  visible=0
  if [ -n "$(printf '%s' "$purpose_part" | tr -d '[:space:]')" ]; then
    printf '%s\n' "$purpose_part"
    visible=1
  fi
  if [ -n "$missing" ]; then
    if [ "$visible" -eq 1 ]; then echo; fi
    echo "**Missing**"
    printf '%s\n' "$missing"
    visible=1
  fi
  if [ "$visible" -eq 1 ]; then
    echo
    echo "_The Purpose, Key changes and Missing sections are generated from the diff by AI and may be inaccurate. They are updated when the code changes._"
  fi
  echo "$end"
} > "$block"

# The generated part goes at the end of the Description section, right after the author's text
if [ "$has_heading" -gt 0 ]; then
  printf '%s\n' "$author" | awk -v bf="$block" '
    { line[NR] = $0 }
    /^### Description[[:space:]]*$/ && !h { h = NR }
    h && NR > h && /^### / && !n { n = NR }
    END {
      if (!n) n = NR + 1
      e = n - 1
      while (e > h && line[e] ~ /^[[:space:]]*$/) e--
      for (i = 1; i <= e; i++) print line[i]
      print ""
      while ((getline l < bf) > 0) print l
      print ""
      for (i = e + 1; i <= NR; i++) print line[i]
    }' | cat -s
else
  { printf '%s\n\n' "$author"; cat "$block"; } | cat -s
fi
