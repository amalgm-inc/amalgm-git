# What each package ships, and under which licence

Every package carries Git's licence, GPL version 2 (`COPYING`, with
`LGPL-2.1` for the parts of Git under that licence), in
`share/licenses/git/`. The build scripts copy it there.

## macOS (universal)

Nothing else is bundled. The Git links only to libraries every Mac has:
libcurl, zlib, libiconv and CommonCrypto from macOS itself.

## Linux (x86_64, arm64)

Nothing else is bundled. The Git links to the system's libcurl, zlib and
libc, which every distribution installs.

## Windows (x86_64)

The build copies these DLLs from the Git for Windows SDK (UCRT64) beside
the programs, and their licences from `windows/` here into
`share/licenses/`:

| DLL | Project | Licence |
| --- | --- | --- |
| libcurl-4.dll | curl 8.23.0 | curl (MIT-style) |
| libssl-4-x64.dll, libcrypto-4-x64.dll | OpenSSL | Apache 2.0 |
| libssh2-1.dll | libssh2 | BSD 3-clause |
| zlib1.dll, libz-1.dll | zlib 1.4 | zlib |
| libzstd.dll | Zstandard | BSD 3-clause (or GPL 2) |
| libbrotlidec.dll, libbrotlicommon.dll | Brotli | MIT |
| libpsl-5.dll | libpsl | MIT |
| libidn2-0.dll | libidn2 | LGPL 3+ or GPL 2+ |
| libunistring-5.dll | libunistring | LGPL 3+ or GPL 2+ |
| libiconv-2.dll | GNU libiconv | LGPL 2.1+ |
| libintl-8.dll | GNU gettext runtime | LGPL 2.1+ |
| libpcre2-8-0.dll | PCRE2 | BSD 3-clause with exception |

The licence texts in `windows/` come from Git for Windows'
`ucrt64/share/licenses`, which ships the same packages. The LGPL libraries
are shipped unmodified as separate DLLs; their sources are the MSYS2
packages of the same name.
