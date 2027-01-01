#!/usr/bin/env bash
# Self-test for scripts/collect-changelog.sh, on a throwaway git repository.

set -uo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

TMP="$(mktemp -d)" || { echo "mktemp failed" >&2; exit 1; }
trap 'rm -rf "$TMP"' EXIT

# The script reads the repository it lives in, so the fixture gets its own copy.
mkdir "$TMP/scripts"
cp scripts/collect-changelog.sh "$TMP/scripts/"
cd "$TMP" || exit 1
git init -q
commit() {
  git -c user.name=Fixture -c user.email=fixture@example.invalid -c commit.gpgsign=false \
    -c core.hooksPath=/dev/null commit -q --allow-empty -m "$1" || exit 1
}

commit 'chore: root'
git -c tag.gpgsign=false tag v0
commit 'feat: wrapped

Changelog: A wrapped entry keeps its second line
  and its third
  line.'
commit 'feat: one line

Changelog: A one-line entry stays as it is.'
commit 'fix: two trailers

Changelog: The first of two entries
  is wrapped.
Changelog: The second is kept too.'
commit 'fix: blank line before the co-author

Changelog: An entry cut off from the last paragraph
still counts, indented or not.

Co-Authored-By: Fixture <fixture@example.invalid>'
commit 'fix: nothing to report

Changelog: none'
commit 'perf: no trailer'
missing="$(git rev-parse HEAD | cut -c1-9)"

cat > expected <<EOF
# draft changelog for v0..HEAD

### Added
- A wrapped entry keeps its second line and its third line.
- A one-line entry stays as it is.

### Fixed
- The first of two entries is wrapped.
- The second is kept too.
- An entry cut off from the last paragraph still counts, indented or not.


# NO Changelog trailer — decide whether each of these belongs in the notes:
  $missing  perf: no trailer
EOF

bash scripts/collect-changelog.sh v0 > actual 2>&1
if diff -u expected actual; then
  echo "collect-changelog self-test: passed"
else
  echo "collect-changelog self-test: FAILED" >&2
  exit 1
fi
