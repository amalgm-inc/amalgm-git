#!/bin/sh
# amalgm/build/linux.sh <prefix> [x86_64|arm64]
# A Git for Linux, built on Debian or Ubuntu. It links to the system's
# libcurl, zlib and libc, which every distribution has.
#   x86_64: apt install build-essential libcurl4-openssl-dev zlib1g-dev
#   arm64 from x86_64: apt install gcc-aarch64-linux-gnu, and (with arm64
#     added by dpkg --add-architecture arm64) libcurl4-openssl-dev:arm64
#     zlib1g-dev:arm64
. "$(dirname "$0")/common.sh"
PREFIX=${1:?usage: linux.sh <prefix> [x86_64|arm64]}
ARCH=${2:-$(uname -m)}

case $ARCH in
x86_64 | amd64) set -- ;;
arm64 | aarch64)
	if [ "$(uname -m)" = aarch64 ]; then
		set --
	else
		T=aarch64-linux-gnu
		set -- CC=$T-gcc AR=$T-ar STRIP=$T-strip uname_M=aarch64 \
			CURL_CONFIG=/bin/false \
			CURL_CFLAGS= CURL_LDFLAGS="-L/usr/lib/$T -lcurl" \
			ZLIB_PATH=/usr
	fi
	;;
*) echo "unknown arch $ARCH" >&2; exit 2 ;;
esac

rm -rf "$PREFIX"
# a distribution's Git reads /etc/gitattributes, and Debian's opens the
# `editor` and `pager` the system chose; where there are none, Git's own
build_into "$PREFIX" "$@" ETC_GITATTRIBUTES=/etc/gitattributes \
	DEFAULT_EDITOR='$$(command -v editor || echo vi)' \
	DEFAULT_PAGER='$$(command -v pager || echo less)'
stock_config "$PREFIX" linux
file "$PREFIX/bin/git"
echo "installed $(size "$PREFIX") in $PREFIX"
