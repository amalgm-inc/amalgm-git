# The Amalgm baton: the contract between our Git and the runtime

Amalgm keeps one Git repository the same on several computers. On each
computer the Amalgm runtime sometimes writes into a repository's Git
directory, to apply a change that came from another computer. While it
writes, no Git command on that computer may read or write the same
repository, or the command would see half of the change. And before a Git
command starts, the runtime may want to know which command it is.

The baton is how they take turns. This file is the whole contract.
`amalgm-baton.c` is our Git's side; the runtime's side lives in the Amalgm
runtime. This file states what our Git promises and what it expects. It
states no policy: which commands read or write, and when the runtime says
go, belong to the runtime.

## 1. A covered repository

A repository is **covered** when the `config` of its common Git directory
(`.git` for an ordinary checkout; the main checkout's `.git` for a linked
worktree; the directory itself for a bare repository) carries the tag:

```
[core]
	repositoryformatversion = 1
[extensions]
	amalgm = <id>
```

`<id>` is the repository's Amalgm identity: one token of 1 to 64 printable
characters with no space (the runtime uses a UUID). Our Git reads it and
sends it; it never interprets it.

| Mark | What it does |
| --- | --- |
| `extensions.amalgm = <id>` with version 1 | Our Git asks the runtime before it uses the repository (section 3). Every other Git refuses the repository ("unknown repository extension"), so no stock Git or libgit2 can write while the runtime is mid-change. |
| `<commondir>/.amalgm/baton/lock` and `gate` | Our Git also takes turns through these two files, so a Git that may not reach the runtime (inside an agent's sandbox, section 5) still never runs while the runtime writes. |

A repository without the tag is not covered: our Git asks nothing and locks
nothing, whatever files are there.

`.amalgm/` is a local-only folder: it never travels between computers, and
Git never reads it as repository state.

## 2. Where the runtime listens

Our Git reads one setting, from Git's **system** configuration only (the
file `git config --system` edits; `GIT_CONFIG_SYSTEM` names another file):

```
[amalgm]
	endpoint = <path>
```

- macOS and Linux: the path of a Unix stream socket.
- Windows: the name of a named pipe, `\\.\pipe\<name>`.

Setup writes it when it installs our Git. A setting in a repository's,
user's or global configuration is ignored, so a repository cannot point our
Git at another listener.

## 3. What our Git does

Every time a Git process first opens a covered repository (setup, a
submodule, a worktree, `-C`, `GIT_DIR`), it reads the repository's format
and then, before it reads anything else of the repository:

1. **Runtime's own Git?** If `AMALGM_BATON_RUNTIME` is set to anything,
   take nothing and go on.
2. **Already held?** The repository's key is `dev:ino` of the common Git
   directory (volume serial and file index on Windows). If this process
   already holds that key (the same repository reached by another path),
   go on.
3. **A child of a holder?** If the key is listed in `AMALGM_BATON`, a parent
   process (the Git that ran this hook, alias or `rebase` step) holds the
   baton. Take `lock` shared (step 5) and go on; do not ask and do not
   take `gate`.
4. **Ask.** Connect to the endpoint and write one line:

   ```
   amalgm 1 <id> <command> <commondir>\n
   ```

   - `<id>`: the tag's value.
   - `<command>`: the name of the Git command this process runs, as Git
     knows it (`status`, `commit`, `upload-pack`, `fsmonitor--daemon`),
     after aliases. `-` when the process is not a Git command (a program
     linked with Git's library).
   - `<commondir>`: the absolute path of the common Git directory as this
     Git sees it, last, so it may hold spaces. A path with a newline is
     not asked; Git warns and goes on to step 5.

   Then read one byte. **Any byte means go.** Git writes nothing more and
   reads nothing more, and it keeps the connection open until the process
   ends. The runtime learns that the command ended when the connection
   closes, however it ends: exit, crash, `kill -9`. The connection is never
   inherited by a child process.

   How the ask can end:

   | What happens | Meaning | Git does |
   | --- | --- | --- |
   | A byte arrives | go | step 5 without `gate` |
   | No endpoint is set | no runtime on this computer | step 5 |
   | No such socket or pipe; the socket refuses (`ENOENT`, `ECONNREFUSED`, `ERROR_FILE_NOT_FOUND`) | nobody listening | step 5 |
   | Not allowed to connect (`EPERM`, `EACCES`, `ERROR_ACCESS_DENIED`, or `socket()` itself refused) | a sandbox stands between Git and the runtime | one warning (section 6), then step 5 |
   | The runtime closes without a byte | the runtime let this Git go without a turn | step 5 |
   | No byte by the deadline | the runtime is stuck | warning; run uncovered (step 7) |

   A busy Windows pipe (`ERROR_PIPE_BUSY`) is waited for within the
   deadline.
5. **Lock.** If `<commondir>/.amalgm/baton/` exists: unless this Git was
   told go or is a child, take `gate` shared; take `lock` shared; let go of
   `gate`. Never block: try, and sleep 1, 2, 4, 4, 4… milliseconds while
   either is held exclusive.
6. **Tell the children.** Add the key to `AMALGM_BATON`, so every process
   this Git starts takes `lock` only (step 3).
7. **The deadline.** Steps 4 and 5 share one deadline,
   `AMALGM_BATON_WAIT_MS` milliseconds (default 60000). When it passes, Git
   warns, closes its connection, lets go of what it took, does not list the
   key in `AMALGM_BATON`, and runs uncovered.
8. **Read the format again.** Once it holds the baton, Git reads the
   repository's format a second time, so a change the runtime made while
   Git waited is seen.

The baton (the open connection and `lock`) is kept until the process
exits. The operating system closes the connection and lets go of every
lock when a process ends, however it ends.

Two places let go early, because the process stays alive with no more work
on the repository:

- **The pager.** When Git has written all its output and only waits for
  `less` to be closed (`wait_for_pager_atexit`).
- **The fsmonitor daemon.** It watches the repository for hours and never
  writes it, so it lets go at start.

Letting go closes the connection and lets go of `lock`. A process that let
go never takes the baton again.

### Locks

Locks are `flock()` on macOS and Linux, and `LockFileEx()` on one byte at
offset 4 GiB on Windows. Our Git opens `lock` and `gate` read-only and never
creates, writes or removes them, so a Git under a read-only `.git` (a
sandbox) can still take them.

### Environment variables

| Variable | Set by | Meaning |
| --- | --- | --- |
| `AMALGM_BATON` | our Git, for its children | Newline-separated keys of the batons this process tree holds. Never set it by hand. Listed only after a successful take. |
| `AMALGM_BATON_RUNTIME` | the runtime, for the Git commands it runs itself | Any non-empty value: this Git asks nothing and takes nothing. |
| `AMALGM_BATON_WAIT_MS` | anyone (tests) | The deadline of step 7. |

## 4. What the runtime does

### Listen: `git amalgm-runtime`

The runtime is plain Node, which cannot lock a file the way Git does and
cannot set who may open a Windows pipe. So our Git ships one helper for it:

```
AMALGM_BATON_RUNTIME=1 git amalgm-runtime <endpoint>
```

One per computer. It listens on `<endpoint>` (a Unix socket made with mode
0600, or a named pipe that the user, sandboxed processes of the user and
app containers may open), and speaks to the runtime in lines on its
standard input and output. Every line is words separated by one space; a
path is always last. A line ends with LF; the helper also takes CRLF.

From the helper:

| Line | Meaning |
| --- | --- |
| `ready` | listening |
| `ask <n> <id> <command> <commondir>` | Git number `<n>` asked (section 3, step 4) |
| `exit <n>` | Git `<n>` closed its connection: it ended or let go |
| `held <commondir>` | the runtime now holds `gate` and `lock` exclusive |
| `released <commondir>` | the runtime holds neither, or a pending `hold` was cancelled |
| `error <words>` | a line the helper could not act on |

To the helper:

| Line | Meaning |
| --- | --- |
| `go <n>` | send Git `<n>` its byte |
| `hold <commondir>` | take `gate` exclusive, then wait for `lock` exclusive; answer `held` |
| `release <commondir>` | let go of `lock` and `gate`, or cancel a pending `hold`; answer `released` |

The helper waits for nothing on its own: with no `hold` pending it costs
nothing. When its standard input closes, it lets go of everything and
exits; the runtime's death therefore lets go of every baton.

### Cover a repository

1. Make `<commondir>/.amalgm/baton/` with empty `gate` and `lock`.
2. With its own Git, set `core.repositoryformatversion = 1` and
   `extensions.amalgm = <id>`.

Uncover in the other order: take the tag off, then remove
`<commondir>/.amalgm/`.

### Write

A Git the runtime let go keeps its turn until it ends: the runtime never
writes under it. A write therefore goes in two rounds:

1. Note the Gits it already let go for this repository. Until each of them
   has an `exit`, keep answering new asks `go`: a commit with its editor
   open may stay for minutes, and holding back a `git status` meanwhile
   would not let the write start any sooner.
2. Then hold back the `go` of every new ask for this repository, and wait
   for the `exit` of every Git let go since step 1.
3. `hold <commondir>`, which also waits for any Git that could not ask.
4. Write; `release`; then answer the asks it held back.

Step 2 waits only for Gits that started after step 1, so a stream of short
Gits never keeps a write out. Measured on Mac, Linux and Windows
(`handoffs/git-baton-20261124`, holes H1): a write behind a commit whose
editor stayed open 3 s held 1 ms after the commit ended, statuses run in the
meantime took 3 to 6 ms, and a write under four loops of back-to-back Gits
held within 4 ms.

### Copies

A copy of a Git directory (`cp -R`, unzip, a Docker build context) carries
the same tag. The runtime tells it apart: `<commondir>` in an ask is a
directory whose `dev:ino` is not the one it recorded for `<id>`. What to
answer a copy is the runtime's choice. A copy's `lock` is a file the
runtime never holds, so a copy's Gits never wait on it.

### Two batons

One Git process may hold several batons at once: a superproject and its
submodules, or several repositories named with `-C`. To make a deadlock
impossible:

> **The runtime holds at most one baton at a time, never waits for another
> baton while it holds one, and never holds back an ask for one repository
> until a Git that holds another one ends.**

Our Git's deadline (section 3, step 7) breaks any cycle the runtime's own
waits might make.

## 5. Sandboxes

Agents often run Git inside a sandbox. What such a Git can reach, measured
on 2026-11-24 (`handoffs/git-baton-20261124`, sandbox probes):

| Sandbox | Ask the runtime | Take `lock` shared on a read-only `.git` |
| --- | --- | --- |
| Codex, macOS (Seatbelt), default | not allowed | yes |
| Codex, Linux (bwrap and Landlock), default | not allowed | yes |
| Codex, Windows (restricted token), default pipe | not allowed | yes |
| Codex, Windows, pipe opened to sandboxed processes by the helper | yes | yes |
| Codex, any system, network access on | yes | yes |
| Claude Code sandbox, macOS and Linux, default | not allowed | yes |
| Claude Code sandbox with the endpoint in `allowUnixSockets` | yes | yes |
| bwrap with `.git` read-only, Landlock with no socket rule | yes | yes |

A Git that is not allowed to ask still never runs while the runtime writes
(the locks), but the runtime does not learn its command, and it warns once.
Setup should let agents ask: add the endpoint to each agent's sandbox
allowance. The helper opens the Windows pipe to sandboxed processes itself.

## 6. Warnings

Our Git never fails a command because of the baton. When something is wrong
it says so once, on standard error, and goes on:

| Situation | Warning |
| --- | --- |
| Not allowed to reach the runtime | `amalgm: not allowed to reach the runtime at '<endpoint>' (<reason>); taking the baton by its lock only` |
| The ask failed some other way | `amalgm: cannot ask the runtime at '<endpoint>' (<reason>); taking the baton by its lock only` |
| `<commondir>` holds a newline | `amalgm: cannot name '<dir>' to the runtime; taking the baton by its lock only` |
| The tag is not a valid id | `amalgm: '<dir>' has a bad extensions.amalgm; running uncovered` |
| `lock` or `gate` cannot be opened, or the disk cannot lock | `amalgm: cannot lock the baton of '<dir>' (<reason>); running uncovered` |
| The deadline passed | `amalgm: no answer for the baton of '<dir>'; running anyway` |

## 7. Taking the tag off by hand

On a computer with only stock Git, stock Git refuses a tagged repository.
Stock Git can take the tag off itself, because `git config -f <file>` edits
a file without opening the repository:

```
git config -f .git/config --unset extensions.amalgm
git config -f .git/config core.repositoryformatversion 0
rm -rf .git/.amalgm
```

## 8. What the baton does not cover

- Programs that read `.git` without our Git: libgit2 (Xcode's source
  control, Cargo, older GitKraken), JGit (Eclipse), go-git, dulwich,
  isomorphic-git. The tag keeps out those that check extensions (libgit2,
  go-git, dulwich); JGit and isomorphic-git ignore it.
- A stock Git that someone runs on a repository whose tag was taken off.
- A Git that opens a repository, lets go in the pager, and then writes again
  (no Git command does this).
- Git sends the command name only. The first word after it (`stash push`,
  `remote add`) would cost nothing to send, but options may stand before it
  (`git stash -q list`), so it is not sent.
