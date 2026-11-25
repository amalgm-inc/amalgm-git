#!/bin/sh
# amalgm/build/package.sh <prefix> <platform-arch> <out-dir>
# Turns an install into the npm package @amalgm/git-<platform>-<arch>
# (Node's words: darwin-arm64, darwin-x64, linux-x64, linux-arm64,
# win32-x64) as <out-dir>/amalgm-git-<platform>-<arch>-<version>.tgz.
# An npm package carries neither hardlinks nor symlinks, so the package
# holds only plain files: each link becomes a two-line script naming the
# program it pointed to, and what only a server runs is left out. Nothing
# in it holds a path from the build machine (RUNTIME_PREFIX), so it runs
# from wherever it is unpacked; the runtime runs <package>/bin/git.
set -eu
PREFIX=${1:?usage: package.sh <prefix> <platform-arch> <out-dir>}
PA=${2:?platform-arch}
OUT=${3:?out-dir}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
X=; case $PA in win32-*) X=.exe ;; esac
# the version the build stamped, read without running the build (a cross
# build cannot run here)
VER=$(sed -n 's/^GIT_VERSION *= *//p' "$ROOT/GIT-VERSION-FILE")
[ -n "$VER" ] || { echo "no GIT_VERSION in $ROOT/GIT-VERSION-FILE" >&2; exit 1; }
# npm wants semver: 2.56.1.vfs.0.1.amalgm.4 -> 2.56.1-vfs.0.1.amalgm.4
NPMVER=$(echo "$VER" | sed 's/^\([0-9]*\.[0-9]*\.[0-9]*\)\./\1-/')
case $PA in
darwin-*) OS=darwin ;; linux-*) OS=linux ;; win32-*) OS=win32 ;;
*) echo "unknown platform $PA" >&2; exit 2 ;;
esac
CPU=${PA#*-}

STAGE=$(mktemp -d)
P=$STAGE/package
mkdir -p "$P"
(cd "$PREFIX" && tar cf - .) | (cd "$P" && tar xf -)

# what only a server or a mail client runs, and Perl's cvsserver
for f in bin/git-shell bin/git-cvsserver bin/scalar \
	libexec/git-core/git-shell libexec/git-core/git-cvsserver \
	libexec/git-core/scalar libexec/git-core/git-daemon \
	libexec/git-core/git-http-backend libexec/git-core/git-imap-send \
	libexec/git-core/git-remote-ftp libexec/git-core/git-remote-ftps; do
	rm -f "$P/$f" "$P/$f.exe"
done
rm -rf "$P/share/bash-completion"
# a child that runs `git` finds bin/git (exec-cmd.c puts git's own folder
# on PATH) and a local transport runs `git upload-pack` (connect.c), so
# the exec path needs no git, and Windows needs no dashed copies of it
rm -f "$P/libexec/git-core/git" "$P/libexec/git-core/git.exe"
case $PA in win32-*)
	rm -f "$P/bin/git-upload-pack.exe" "$P/bin/git-receive-pack.exe" \
		"$P/bin/git-upload-archive.exe" ;;
esac

# a Mac build is universal; each package keeps only its own processor
case $PA in darwin-*)
	A=$CPU; [ "$A" = x64 ] && A=x86_64
	find "$P" -type f | while read -r f; do
		if lipo -info "$f" 2>/dev/null | grep -q 'fat file'; then
			lipo -thin "$A" "$f" -output "$f.thin" && cat "$f.thin" >"$f" && rm "$f.thin"
		fi
	done ;;
esac

# each remaining link becomes a script that runs what it pointed to
find "$P" -type l | while read -r l; do
	t=$(readlink "$l")
	rm "$l"
	case $(basename "$l")/$(basename "$t") in
	# a dashed built-in (git-upload-pack -> git) runs as `git upload-pack`
	git-*/git) printf '#!/bin/sh\nexec "${0%%/*}/%s" %s "$@"\n' "$t" "$(basename "$l" | sed 's/^git-//')" ;;
	*) printf '#!/bin/sh\nexec "${0%%/*}/%s" "$@"\n' "$t" ;;
	esac >"$l"
	chmod 755 "$l"
done
if [ -n "$(find "$P" -type l)" ] || [ -n "$(find "$P" -type f -links +1)" ]; then
	echo "links left in the package" >&2; exit 1
fi

cp "$ROOT/COPYING" "$P/LICENSE"
cat >"$P/README.md" <<R
# @amalgm/git-$PA

Git $VER for $OS $CPU, built from https://github.com/amalgm-inc/amalgm-git
at tag v$VER. Run \`bin/git$X\`. Git is free software under the GNU
General Public License version 2 (LICENSE); share/licenses holds the
licence of every library bundled with it.
R
cat >"$P/package.json" <<J
{
  "name": "@amalgm/git-$PA",
  "version": "$NPMVER",
  "description": "Git $VER for $OS $CPU",
  "license": "GPL-2.0-only",
  "repository": "github:amalgm-inc/amalgm-git",
  "os": ["$OS"],
  "cpu": ["$CPU"],
  "preferUnplugged": true
}
J
mkdir -p "$OUT"
T="$OUT/amalgm-git-$PA-$NPMVER.tgz"
(cd "$STAGE" && tar czf - package) >"$T"
rm -rf "$STAGE"
ls -l "$T"
