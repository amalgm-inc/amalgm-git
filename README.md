# Amalgm's Git

This is the Git that Amalgm installs. It is
[microsoft/git](https://github.com/microsoft/git) with one small addition:
before it reads a repository that Amalgm keeps in sync, it takes turns with
the Amalgm runtime, so a Git command never sees half of a change that the
runtime is writing.

Everything else is microsoft/git unchanged, and so Git: the same commands,
the same files, the same licence (GPLv2, see `COPYING`). Microsoft's own
README is `README.microsoft-git.md`.

## Base

| | |
| --- | --- |
| Base tag | microsoft/git `v2.56.1.vfs.0.1` |
| Branch `base` | exactly that tag |
| Branch `main` | `base` plus our commits |
| Our versions | `<base tag>.amalgm.N`, for example `v2.56.1.vfs.0.1.amalgm.1` |

`git log base..main` shows every line we changed.

## What we add

- `amalgm-baton.c` and `amalgm-baton.h`: taking turns with the runtime.
- Two calls in `setup.c` and `repository.c`: ask for the turn before a
  repository's `config` is read, and accept `extensions.amalgm`.
- One call in `git.c` before a dashed command (`git-submodule`, `git-lfs`)
  starts: ask for the repository it runs in, as a builtin does.
- One call in `builtin/fsmonitor--daemon.c`: the file watcher lets go of its
  turn at start.
- `builtin/amalgm-runtime.c`: `git amalgm-runtime`, a helper that listens
  where Git asks and relays asks and answers to the runtime as lines; on
  Windows its pipe lets a sandboxed Git ask, which Node cannot arrange. It is listed in `git.c`, `builtin.h`,
  `Makefile` and `meson.build`.
- `amalgm/build/`: how we build it for each system.
- `amalgm/notices/`: what each package bundles and under which licence.
- `AMALGM.md`: the exact contract between this Git and the runtime. Read it
  before changing either side.

A repository Amalgm does not cover (no `extensions.amalgm` in its config)
behaves exactly as in microsoft/git. The cost on a covered one is one
connection to the runtime and one byte back.

## Build

Each script builds the smallest Git that still clones, fetches and pushes over
HTTPS and SSH (no Perl, Python, Tcl/Tk or translations), strips it, and
installs it into the folder you name. The installed folder can be moved
anywhere: Git finds its own files relative to itself.

| System | Run on | Command |
| --- | --- | --- |
| macOS, universal (Apple silicon and Intel) | a Mac with the Xcode command line tools | `amalgm/build/mac.sh /tmp/amalgm-git` |
| Linux x86_64 | Debian or Ubuntu x86_64 | `amalgm/build/linux.sh /tmp/amalgm-git` |
| Linux arm64 | Debian or Ubuntu, arm64 or x86_64 with a cross compiler | `amalgm/build/linux.sh /tmp/amalgm-git arm64` |
| Windows x86_64 | the Git for Windows SDK, UCRT64 shell | `amalgm/build/windows.sh /c/amalgm-git` |

Each script's first lines list the packages it needs. There is no CI: build
on the system you ship to, and run the tests below there.

## Test

Git's own tests run as usual (`make test`). Our addition has its own tests
in the Amalgm runtime's harness; the contract they check is `AMALGM.md`.

## Moving to a newer microsoft/git tag

1. Fetch the new tag from microsoft/git and point `base` at it:
   `git fetch https://github.com/microsoft/git tag v<new>` then
   `git branch -f base v<new>`.
2. Rebase our commits onto it: `git rebase --onto base <old tag> main`.
   Our changes add a few lines to a handful of Git's files; a conflict is
   usually a moved line.
3. Set `DEF_VER` in `GIT-VERSION-GEN` to `v<new>.amalgm.1`.
4. Build on each system and run the tests.
5. Tag `v<new>.amalgm.1` and push `base`, `main` and the tag.
