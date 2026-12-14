#!/usr/bin/env bash
#
# release.sh -- build a release tarball from the committed sources and docs.
#
# Usage: scripts/release.sh [output-dir]
#
# The output directory defaults to <metahdl source root>/release
# (/Users/zh0019/works/m/metahdl/src/release here); MHDLC_RELEASE_DIR or the
# first argument overrides it. Creates <output-dir>/<YYYYMMDD>_<hhmm>_<hash>.tar.gz
# where <hhmm> is the release time and <hash> the 6-character git hash of HEAD
# (override the hash with RELEASE_REV=<hash>). The archive holds one top-level
# directory of the same base name.
#
# Contents: the tracked sources and user documentation needed to build and
# use the compiler (mhdlc/, vendored slang/, build/ helpers, scripts/, the
# user manual PDF and the analysis-mode protocol document). Development-only
# material is left out: tests/, AGENTS.md, .gitignore, docs/plans/,
# docs/specs/, docs/workbook.org, and everything under docs/user_manual
# except metahdl_doc.pdf. The archive is taken from HEAD, so uncommitted
# working-tree changes are not released.

set -euo pipefail

usage() {
  sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'
}

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEFAULT_OUT="${MHDLC_RELEASE_DIR:-$(cd "$ROOT/../.." && pwd)/release}"

case "${1:-}" in
  -h|--help) usage; exit 0 ;;
  "") OUT="$DEFAULT_OUT" ;;
  *) OUT="$1" ;;
esac
[ $# -le 1 ] || { echo "release.sh: too many arguments" >&2; exit 2; }

git -C "$ROOT" rev-parse --git-dir >/dev/null 2>&1 || {
  echo "release.sh: '$ROOT' is not a git worktree" >&2
  exit 1
}

mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"

REV="${RELEASE_REV:-$(git -C "$ROOT" rev-parse --short=6 HEAD)}"
NAME="$(date +%Y%m%d_%H%M)_${REV}"
TARBALL="$OUT/$NAME.tar.gz"

STAGE="$(mktemp -d "${TMPDIR:-/tmp}/mhdlc-release.XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT

# Package the committed tree, then prune development-only material.
mkdir -p "$STAGE/$NAME"
git -C "$ROOT" archive --format=tar HEAD | tar -x -C "$STAGE/$NAME"

rm -f "$STAGE/$NAME/AGENTS.md" "$STAGE/$NAME/.gitignore"
rm -rf "$STAGE/$NAME/tests" \
       "$STAGE/$NAME/docs/plans" \
       "$STAGE/$NAME/docs/specs"
rm -f "$STAGE/$NAME/docs/workbook.org"

# Only the user manual PDF ships; its org/tex sources, examples and the
# legacy tex material stay in the repository.
find "$STAGE/$NAME/docs/user_manual" -mindepth 1 -maxdepth 1 \
     ! -name metahdl_doc.pdf -exec rm -rf {} +

tar -C "$STAGE" -czf "$TARBALL" "$NAME"

echo "release: $TARBALL"
echo "  files: $(tar -tzf "$TARBALL" | wc -l | tr -d ' ')"
echo "  size:  $(du -h "$TARBALL" | awk '{print $1}')"
