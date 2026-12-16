#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
if [[ $# != 1 || ($1 != --dry-run && $1 != --publish) ]]; then
  echo "Usage: $0 --dry-run | --publish" >&2
  exit 2
fi
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
npm ci --include=dev --no-fund --no-audit
npm test
args=(deploy --config wrangler.jsonc)
if [[ $1 == --dry-run ]]; then
  args+=(--dry-run)
else
  args+=(--message "Website $(git rev-parse --short=12 HEAD)")
fi
exec ./node_modules/.bin/wrangler "${args[@]}"
