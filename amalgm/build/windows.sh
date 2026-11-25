#!/bin/sh
# amalgm/build/windows.sh <prefix>
# A Git for Windows x86_64, built in the Git for Windows SDK's UCRT64 shell
# (https://github.com/git-for-windows/build-extra/releases, git-sdk-64).
# Run as: MSYSTEM=UCRT64 bash -l amalgm/build/windows.sh /c/amalgm-git
# It copies the DLLs it needs from /ucrt64/bin beside the programs. SSH is
# Windows' own OpenSSH (C:\Windows\System32\OpenSSH), found on PATH.
. "$(dirname "$0")/common.sh"
PREFIX=${1:?usage: windows.sh <prefix>}

rm -rf "$PREFIX"
# Windows has no symlinks for everyone: links stay as copies of git.exe
# only where Git needs them (SKIP_DASHED_BUILT_INS keeps those few).
FLAGS=$(echo "$FLAGS" | sed 's/INSTALL_SYMLINKS=1//')
# Git for Windows keeps its system configuration one folder above its
# prefix (../etc/gitconfig, for its /mingw64 layout); ours is inside the
# install, beside bin, as on the other systems
# and reads Git for Windows' attributes (its Word and PDF diff lines)
build_into "$PREFIX" ETC_GITCONFIG=etc/gitconfig \
	ETC_GITATTRIBUTES="C:/Program Files/Git/etc/gitattributes"
stock_config "$PREFIX" windows

# every DLL the programs need, and the DLLs those need, from the SDK. A
# program names each DLL it imports as text; a name that is no DLL in the
# SDK (a Windows DLL, or text that only looks like one) is passed over.
need() { grep -aoE '[A-Za-z0-9_+.-]+\.dll' "$1" | sort -u; }
todo=$(for f in "$PREFIX"/bin/*.exe "$PREFIX"/libexec/git-core/*.exe; do need "$f"; done | sort -u)
seen=
while [ -n "$todo" ]; do
	next=
	for d in $todo; do
		case " $seen " in *" $d "*) continue ;; esac
		seen="$seen $d"
		[ -e "/ucrt64/bin/$d" ] && next="$next $(need "/ucrt64/bin/$d")"
	done
	todo=$(echo $next | tr ' ' '\n' | sort -u)
done
for d in $seen; do
	if [ -e "/ucrt64/bin/$d" ]; then
		cp "/ucrt64/bin/$d" "$PREFIX/bin/"
		cp "/ucrt64/bin/$d" "$PREFIX/libexec/git-core/"
	fi
done
# the licence of every DLL bundled (amalgm/notices/README.md lists them)
cp -R "$ROOT/amalgm/notices/windows/." "$PREFIX/share/licenses/"
# HTTPS needs the certificate list curl was built to read
mkdir -p "$PREFIX/etc/ssl/certs" "$PREFIX/ssl/certs"
cp /ucrt64/etc/ssl/certs/ca-bundle.crt "$PREFIX/ssl/certs/" 2>/dev/null ||
	cp /usr/ssl/certs/ca-bundle.crt "$PREFIX/ssl/certs/"
"$PREFIX/bin/git.exe" version
echo "installed $(size "$PREFIX") in $PREFIX"
