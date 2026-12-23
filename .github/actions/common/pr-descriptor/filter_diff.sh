#!/usr/bin/env bash
# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
# Usage: filter_diff.sh < full.diff  (shrinks a unified diff to limit the tokens sent to the LLM)
set -euo pipefail

awk -v max="${MAX_LINES_PER_FILE:-150}" '
  function omit(f) {
    return f ~ /(^|\/)(package-lock\.json|pnpm-lock\.yaml|yarn\.lock|poetry\.lock|Cargo\.lock)$/ \
        || f ~ /^thirdparty\// || f ~ /\.(svg|map|min\.js)$/
  }
  function end_file() {
    if (extra > 0) printf "... (%d more lines omitted)\n", extra
    extra = 0
  }
  /^diff --git / {
    end_file()
    file = $4; sub(/^b\//, "", file)
    lines = 0; skip = omit(file)
    print
    if (skip) print "(content omitted)"
    next
  }
  {
    if (skip) next
    if (lines < max) { print; lines++ } else extra++
  }
  END { end_file() }
'
