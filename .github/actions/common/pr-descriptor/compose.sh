#!/usr/bin/env bash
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

# Placeholder from the previous template version
author=$(printf '%s\n' "$author" | sed '/^Please include a summary of the changes and the related issue/d' | cat -s)

stripped=$(printf '%s\n' "$author" | sed -e 's/<!--.*-->//g' -e '/^Please describe /d')

has_heading=$(printf '%s\n' "$stripped" | grep -c '^### Description[[:space:]]*$' || true)

empty_sections=$(printf '%s\n' "$stripped" | awk '
  function check() {
    if (name ~ /^(Any Newly Introduced Dependencies|How Has This Been Tested\?)$/ && !filled) print name
  }
  /^### / { check(); name = $0; sub(/^### /, "", name); filled = 0; next }
  /^[[:space:]]*$/ || /^[[:space:]]*Fixes #/ || /^[[:space:]]*- \[/ { next }
  { filled = 1 }
  END { check() }')

unchecked=$(printf '%s\n' "$stripped" | grep -c '^[[:space:]]*- \[ \]' || true)

# Model output is untrusted: drop HTML comments (marker injection), cap length, defuse @mentions
summary_text=$(grep -v -e 'dls-pr-descriptor' -e '<!--' -e '-->' "$summary" | head -c 4000 | sed 's/@/@\xe2\x80\x8b/g')

purpose_part=$(printf '%s\n' "$summary_text" | awk '/^\*\*Missing\*\*/ { exit } { print }')
model_missing=$(printf '%s\n' "$summary_text" | awk 'f { print } /^\*\*Missing\*\*/ { f = 1 }')

missing=$({
  printf '%s\n' "$model_missing" | sed '/^[[:space:]]*$/d'
  while IFS= read -r section; do
    if [ -n "$section" ]; then echo "- Section \"$section\" is empty."; fi
  done <<< "$empty_sections"
  if [ "$unchecked" -gt 0 ]; then echo "- $unchecked checklist item(s) not ticked."; fi
})

block=$(mktemp)
trap 'rm -f "$block"' EXIT

{
  echo "$start_prefix diff=$diff_hash -->"
  visible=0
  if [ -n "$(printf '%s' "$purpose_part" | tr -d '[:space:]')" ]; then
    echo "_Generated from the diff by AI and may be inaccurate. Updated on code changes._"
    echo
    printf '%s\n' "$purpose_part"
    visible=1
  fi
  if [ -n "$missing" ]; then
    if [ "$visible" -eq 1 ]; then echo; fi
    echo "**Missing**"
    printf '%s\n' "$missing"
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
      while (e > h && (line[e] ~ /^[[:space:]]*$/ || line[e] ~ /^[[:space:]]*Fixes #/)) e--
      for (i = 1; i <= e; i++) print line[i]
      print ""
      while ((getline l < bf) > 0) print l
      print ""
      for (i = e + 1; i <= NR; i++) print line[i]
    }' | cat -s
else
  { printf '%s\n\n' "$author"; cat "$block"; } | cat -s
fi
