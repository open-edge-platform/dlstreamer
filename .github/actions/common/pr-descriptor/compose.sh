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

author=$(sed "/$start_prefix/,/$end/d" "$current")

# Only a completely empty body is replaced, so ticked checkboxes are never lost
if [ -z "$(printf '%s' "$author" | tr -d '[:space:]')" ]; then
  author=$(cat "$template")
fi

stripped=$(printf '%s\n' "$author" | sed 's/<!--.*-->//g')

empty_sections=$(printf '%s\n' "$stripped" | awk '
  function check() {
    if (name ~ /^(Description|Any Newly Introduced Dependencies|How Has This Been Tested\?)$/ && !filled) print name
  }
  /^### / { check(); name = $0; sub(/^### /, "", name); filled = 0; next }
  /^[[:space:]]*$/ || /^[[:space:]]*Fixes #/ || /^[[:space:]]*- \[/ { next }
  { filled = 1 }
  END { check() }')

unchecked=$(printf '%s\n' "$stripped" | grep -c '^[[:space:]]*- \[ \]' || true)

# Model output is untrusted: drop HTML comments (marker injection), cap length, defuse @mentions
summary_text=$(grep -v -e 'dls-pr-descriptor' -e '<!--' -e '-->' "$summary" | head -c 4000 | sed 's/@/@\xe2\x80\x8b/g')

{
  echo "$start_prefix diff=$diff_hash -->"
  echo "### Summary (auto-generated)"
  echo
  printf '%s\n' "$summary_text"
  if [ -n "$empty_sections" ] || [ "$unchecked" -gt 0 ]; then
    echo
    echo "**PR description**"
    while IFS= read -r section; do
      if [ -n "$section" ]; then echo "- Section \"$section\" is empty."; fi
    done <<< "$empty_sections"
    if [ "$unchecked" -gt 0 ]; then echo "- $unchecked checklist item(s) not ticked."; fi
  fi
  echo
  echo "_Generated from the diff by AI and may be inaccurate. Updated on every push; edit the text outside this block._"
  echo "$end"
  echo
  printf '%s\n' "$author"
}
