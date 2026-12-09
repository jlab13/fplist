#!/usr/bin/env bash
# Builds and installs fpl with Homebrew (macOS) from the working tree, and tests the formula:
#
#   tools/pkg/homebrew/build.sh     brew install of HomebrewFormula/fpl.rb, then brew test
#
# The formula downloads the release tarball of GitHub; here it goes into a local tap (local/fpl)
# with the url of a tarball of the files of the working tree (tracked and untracked, without the
# ignored ones), under the name the release tarball has. The dependencies of the formula are
# installed by brew. Afterwards:
#
#   fpl                                         (installed into the Homebrew prefix)
#   HOMEBREW_NO_AUTOREMOVE=1 brew uninstall fpl && brew untap local/fpl
#                                               (to remove it; without NO_AUTOREMOVE brew also
#                                               removes every other orphaned dependency)
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
WORK=$ROOT/build-homebrew # build-*/ is ignored
TAP=local/fpl
FORMULA=$ROOT/HomebrewFormula/fpl.rb

command -v brew >/dev/null || { echo "build.sh: no brew (https://brew.sh)" >&2; exit 1; }

version=$(sed -n 's/^project(fpl VERSION \([0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")
fversion=$(sed -n 's,^  url ".*/tags/v\([0-9.]*\)\.tar\.gz"$,\1,p' "$FORMULA")
if [ "$version" != "$fversion" ]; then
	echo "build.sh: HomebrewFormula/fpl.rb has v$fversion, CMakeLists.txt project(fpl VERSION $version)" >&2
	exit 1
fi

rm -rf "$WORK"
mkdir -p "$WORK/fplist-$version"
tarball=$WORK/fpl-$version.tar.gz
# the GitHub tarball has everything under fplist-<version>/; a deleted tracked file is left out
(cd "$ROOT" && git ls-files -z --cached --others --exclude-standard --deduplicate |
	while IFS= read -r -d '' f; do [ -e "$f" ] && printf '%s\0' "$f"; done |
	tar --null -T - -cf - | tar -xf - -C "$WORK/fplist-$version")
tar -czf "$tarball" -C "$WORK" "fplist-$version"
sha=$(shasum -a 256 "$tarball" | cut -d' ' -f1)

# a local tap without git; the formula with the url and sha256 of that tarball
brew tap "$TAP" >/dev/null 2>&1 || brew tap-new --no-git "$TAP" >/dev/null
formula=$(brew --repository "$TAP")/Formula/fpl.rb
mkdir -p "$(dirname "$formula")"
sed -e "s,^  url \".*/tags/v$version\.tar\.gz\"$,  url \"file://$tarball\"," \
	-e "s,^  sha256 \"[0-9a-f]*\"$,  sha256 \"$sha\"," \
	-e "/^  head /d" "$FORMULA" >"$formula"
grep -q "file://$tarball" "$formula" && grep -q "$sha" "$formula" ||
	{ echo "build.sh: could not point $formula at $tarball" >&2; exit 1; }

# no auto-update of Homebrew itself on every run; reinstall builds the new working tree again
export HOMEBREW_NO_AUTO_UPDATE=1
if brew list --formula "$TAP/fpl" >/dev/null 2>&1; then
	brew reinstall --build-from-source "$TAP/fpl"
else
	brew install --build-from-source "$TAP/fpl"
fi
brew test "$TAP/fpl"
brew linkage --test "$TAP/fpl"
echo "build.sh: fpl $version installed: $(command -v fpl)"
