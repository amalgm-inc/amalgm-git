# Sourced by the per-system build scripts. Gives ROOT, JOBS, FLAGS and build_into.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)

# The smallest Git that still clones and pushes over HTTPS and SSH:
# no Perl, Python, Tcl/Tk, translations, Rust or WebDAV push (http-push),
# built-in commands only as `git <cmd>`, links as symlinks, and a Git that
# finds its own files wherever its folder is moved (RUNTIME_PREFIX).
FLAGS="NO_PERL=1 NO_PYTHON=1 NO_TCLTK=1 NO_GETTEXT=1 NO_RUST=1 NO_EXPAT=1
	SKIP_DASHED_BUILT_INS=1 INSTALL_SYMLINKS=1 RUNTIME_PREFIX=1
	NO_INSTALL_HARDLINKS=1"

# build_into <prefix> [make args...]: clean, build, strip and install.
build_into() {
	prefix=$1; shift
	make -C "$ROOT" clean >/dev/null
	# shellcheck disable=SC2086
	make -C "$ROOT" -j"$JOBS" $FLAGS "$@" prefix="$prefix" all strip
	# shellcheck disable=SC2086
	make -C "$ROOT" $FLAGS "$@" prefix="$prefix" install
	# documentation tools and shell completion are not needed to run Git
	rm -rf "$prefix/share/gitweb" "$prefix/share/perl5"
	mkdir -p "$prefix/share/licenses/git"
	cp "$ROOT/COPYING" "$ROOT/LGPL-2.1" "$prefix/share/licenses/git/"
	# the system configuration the runtime writes its endpoint into with
	# `git config --system`; Git makes the file but not its folder
	mkdir -p "$prefix/etc"
	[ -e "$prefix/etc/gitconfig" ] || : >"$prefix/etc/gitconfig"
}

# stock_config <prefix> <mac|linux|windows>: the system configuration that
# makes ours answer as the Git the system already has (stock/README.md)
stock_config() {
	cp "$ROOT/amalgm/build/stock/$2.gitconfig" "$1/etc/gitconfig"
}

# size <dir>: bytes of its files, links counted once (Git for Windows' SDK has no du)
size() {
	find "$1" -type f -exec cat {} + | wc -c | awk '{printf "%.1f MB\n", $1 / 1048576}'
}
