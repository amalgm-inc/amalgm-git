#!/bin/sh
# amalgm/build/mac.sh <prefix>
# A universal Git (arm64 + x86_64) for macOS 12 and later, built on a Mac
# with the Xcode command line tools. It links only to the system's own
# libraries (libcurl, zlib, iconv, CommonCrypto), so it runs on any Mac.
. "$(dirname "$0")/common.sh"
PREFIX=${1:?usage: mac.sh <prefix>}
export MACOSX_DEPLOYMENT_TARGET=12.0
TMP=$(mktemp -d)

for arch in arm64 x86_64; do
	# the system iconv, not Homebrew's, so the Git runs where Homebrew is not
	build_into "$TMP/$arch" CFLAGS="-O2 -arch $arch" LDFLAGS="-arch $arch" \
		USE_HOMEBREW_LIBICONV= NEEDS_GOOD_LIBICONV= HOMEBREW_PREFIX=/nonexistent \
		ETC_GITATTRIBUTES=/Library/Developer/CommandLineTools/usr/share/git-core/gitattributes
done

rm -rf "$PREFIX"
mkdir -p "$PREFIX"
(cd "$TMP/arm64" && tar cf - .) | (cd "$PREFIX" && tar xf -)
cd "$TMP/arm64"
find . -type f | while read -r f; do
	if file "$f" | grep -q 'Mach-O'; then
		lipo -create "$TMP/arm64/$f" "$TMP/x86_64/$f" -output "$PREFIX/$f"
	fi
done
rm -rf "$TMP"
stock_config "$PREFIX" mac
"$PREFIX/bin/git" version
lipo -archs "$PREFIX/bin/git"
echo "installed $(size "$PREFIX") in $PREFIX"
