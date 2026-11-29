# The Amalgm turn: the contract between our Git and the runtime

Amalgm keeps one Git repository the same on several computers. On each
computer the Amalgm runtime sometimes writes into a repository's Git
directory, to apply a change that came from another computer. While it
writes, no Git command on that computer may read or write the same
repository, or the command would see half of the change. And before a Git
command starts, the runtime may want to know which command it is.

Our Git asks the runtime for a **turn** before it uses a covered
repository, and keeps that turn until it exits. This file is the whole
contract. `amalgm-baton.c` is our Git's side; the runtime's side lives in
the Amalgm runtime. This file states what our Git promises and what it
expects. Which commands read is our Git's one list (section 3), sent with
every ask; when to say go belongs to the runtime.

There are no lock files, no turn files and no polling. The turn is one
connection.

## 1. A covered repository

A repository is **covered** when the `config` of its common Git directory
(`.git` for an ordinary checkout; the main checkout's `.git` for a linked
worktree; the directory itself for a bare repository) carries the **tag**,
`extensions.amalgm`, at any format version. `git config --remove-section
core` or `--unset core.repositoryformatversion` takes the version away, and
the repository stays covered: our Git still asks, and every other Git still
stops at the object format.

Amalgm puts on the whole **gate**:

```
[core]
	repositoryformatversion = 2
[extensions]
	amalgm = <id>
	objectFormat = run-amalgm-setup-or-use-amalgm-git
[index]
	version = 4
```

and its index is written at version 4.

- `extensions.amalgm = <id>` is the **tag**. `<id>` is one token of 1 to
  64 printable characters with no space. Our Git sends it in its ask and
  never interprets it; the runtime may ignore it and tell repositories
  apart by their common directory.
- `repositoryformatversion = 2` is a version no other Git reads. Our Git
  reads version 2 only when the tag is there.
- `objectFormat = run-amalgm-setup-or-use-amalgm-git` names the hash (SHA-1); a SHA-256
  repository carries `run-amalgm-setup-or-use-amalgm-git-sha256`. Our Git reads these two
  names as SHA-1 and SHA-256. Every other Git stops at the value and prints
  it, so the person reads what to do:

  ```
  error: invalid value for 'extensions.objectformat': 'run-amalgm-setup-or-use-amalgm-git'
  fatal: bad config line 9 in file .git/config
  ```

- Index version 4 is a floor, for isomorphic-git, which checks no format:
  it cannot read a version 4 index, so its `status` and `commit` fail.

Every other reader refuses the gate before it reads or writes anything:
stock Git, Apple's and Git for Windows (`config --get` included), libgit2
(pygit2, LibGit2Sharp), JGit, go-git, dulwich and gitoxide
(`handoffs/git-baton-20261124/results/s4`). isomorphic-git's `log` still
reads, and its `branch`, `tag`, `deleteBranch`, `renameBranch`, `writeRef`,
`setConfig`, `addRemote` and `fetch` still write refs, config and packs
(`handoffs/git-baton-20261124/results/s5/clients`).

**Putting the gate on.** Our Git refuses a half-made gate (version 2
without the tag), so the order is fixed:

```
git config index.version 4
git update-index --index-version 4
git config core.repositoryformatversion 1
git config extensions.amalgm <id>
git config core.repositoryformatversion 2
git config extensions.objectFormat run-amalgm-setup-or-use-amalgm-git    # or run-amalgm-setup-or-use-amalgm-git-sha256
```

Taking it off is section 8.

**What keeps the gate.** `git init` run again in a covered repository keeps
version 2 and the gate's object format. `git worktree add` shares the
common directory, so a new worktree is covered. A copy of the folder
carries the gate. A clone does not: the runtime puts the gate on a clone in
its ground when it registers it, as on any new `.git`. A template directory
that carries the tag is not copied (`git init` warns `not copying templates
from '<dir>': it has extensions.amalgm`), so no new repository is born with
another's tag.

A repository without the tag is not covered: our Git asks nothing.

## 2. Where the runtime listens

Each repository names the runtime that keeps it, in one file inside its
common Git directory:

```
<commondir>/.amalgm/endpoint
```

Its first line is the endpoint (a trailing CR or LF is dropped):

- macOS and Linux: the path of a Unix stream socket.
- Windows: the name of a named pipe, `\\.\pipe\<name>`.

The runtime that tags a repository writes this file beside the tag and
removes it when the tag comes off. `.amalgm` is local-only to Amalgm, so the
file never travels: a computer that receives a tagged repository has no
endpoint for it until its own runtime keeps it and writes its own. Nothing
in the install, the user's or any Git configuration names an endpoint, so
two runtimes on one computer (two homes, or two runtimes of one person) each
hear only the Gits of the repositories they keep, and restarting one never
touches another. Whoever can write a repository's `.amalgm/endpoint` can
already write its hooks, so the file gives no one a reach they lacked.

## 3. What our Git does

Every time a Git process first opens a covered repository (setup, a
submodule, a worktree, `-C`, `GIT_DIR`), it reads the repository's format
and then, before it reads anything else of the repository:

1. **Runtime's own Git?** If `AMALGM_BATON_RUNTIME` is set to anything,
   ask nothing and go on.
2. **Already asked?** The repository's key is `dev:ino` of the common Git
   directory (volume serial and file index on Windows). If this process
   already asked for that key (the same repository reached by another
   path), go on.
3. **A child of a holder?** `AMALGM_BATON` holds one line per turn a
   parent process holds: `<key> <pid> <start>`, the holder's process id and
   its start time as the system reports it. If a line names this key and its
   holder is still the same running process, a parent (the Git that ran
   this hook, alias or `rebase` step) holds the turn: go on without asking.
   A line whose holder has ended, or whose pid now names another process,
   counts for nothing, so a child that outlives its parent asks for itself.
   When the system will not say (no permission to look), the line
   counts. A child that reaches a different covered repository asks for
   it.
4. **Ask.** Connect to the endpoint and write one line:

   ```
   amalgm 2 <id> <read|write> <command> <commondir>\n
   ```

   - `<id>`: the tag's value.
   - `<read|write>`: whether this command only reads, by our Git's one list
     (below, "Which commands read"). The runtime acts on this word and keeps
     no list of its own.
   - `<command>`: the name of the Git command this process runs, as Git
     knows it (`status`, `commit`, `upload-pack`, `fsmonitor--daemon`),
     after aliases. `alias` for a `!` alias, which runs a shell command. The
     command's own name for a dashed command Git starts as a child
     (`submodule`, `lfs`): when `git-<command>` is on Git's path, Git finds
     the repository it runs in, asks for it before the child starts, and
     holds the turn until the child ends. When it is not, the name is an
     alias and asks as one.
     `-` when the process is not a Git command (a program linked with Git's
     library).
   - `<commondir>`: the absolute path of the common Git directory as this
     Git sees it, last, so it may hold spaces. A path with a newline is
     not asked; Git warns and goes on without a turn.

   Then read bytes:

   - **`w`** means still waiting. It restarts the deadline. On the first
     `w`, Git prints one line on standard error:
     `amalgm: waiting for this project's turn`.
   - **`g`, or any other byte,** means go.

   After go, Git writes nothing more and reads nothing more, and it keeps
   the connection open until the process ends. The runtime learns that the
   command ended when the connection closes, however it ends: exit, crash,
   `kill -9`. The connection is closed in every program Git runs, so no
   child keeps it open.

   How the ask can end:

   | What happens | Meaning | Git does |
   | --- | --- | --- |
   | `g` or any byte but `w` | go | holds the turn; step 5 |
   | No endpoint file | no runtime keeps this repository here | goes on, silently |
   | No such socket or pipe; the socket refuses (`ENOENT`, `ECONNREFUSED`, `ERROR_FILE_NOT_FOUND`) | nobody listening | goes on, silently |
   | Not allowed to connect (`EPERM`, `EACCES`, `ERROR_ACCESS_DENIED`, or `socket()` itself refused) | a sandbox stands between Git and the runtime | a write stops; a read runs, silently, with optional locks off (below) |
   | The runtime closes without a byte | the runtime stopped mid-ask | one warning; runs without a turn |
   | No byte by the deadline | the runtime is stuck | one warning; runs without a turn |
   | `w` keeps coming past the overall cap | the runtime keeps this Git out too long | one warning; runs without a turn |

   A tag that is not a valid id cannot be asked for, and is met like a
   refused connection.

   **The stop.** When the ask is not allowed, a command that would change
   the repository fails before it has touched anything: Git asks while it
   opens the repository, before it reads or writes anything of it. It exits
   128 with the message of section 6, and the repository stays byte for
   byte as it was. The person, or the agent, runs the same command again
   outside the sandbox, where it asks and goes. A read whose ask is not
   allowed runs, says nothing, and runs as `GIT_OPTIONAL_LOCKS=0` does, so a
   `status` nobody asked to write does not rewrite the index. Only the first repository
   a process opens can stop it; a repository it reaches later (a
   submodule, after work began) warns and runs without a turn, so a stop
   never leaves a command half done. A runtime that is not there
   (`ENOENT`, `ECONNREFUSED`, no endpoint file) stops nothing.

   **Which commands read** is decided from the command line alone, by the
   command and its arguments (`amalgm_command_reads`, the one list: the
   runtime reads the verdict from the ask and keeps none): `status`, `log`,
   `diff`, `show`, `rev-parse`, `ls-files` and the other commands that never
   write; `config --get`, `branch` and `tag` that only list, `stash list`,
   `worktree list`, `remote -v`, `submodule status` and the like. Any
   command or form not named is a write. So is a command line Git would
   read only by guessing: an abbreviated option (`config --unse`), an option
   the list does not know, or a program that never names its command.
   Helpers and servers that run under a command that already asked
   (`remote-*`, `credential-*`, `http-fetch`, `daemon`, `http-backend`)
   read.

   A busy Windows pipe (`ERROR_PIPE_BUSY`) is waited for within the
   deadline. On macOS a full listen queue also answers `ECONNREFUSED`, so
   Git tries again for 50 ms before it reads that as nobody listening.
5. **Tell the children.** Only after go: add `<key> <pid> <start>` to
   `AMALGM_BATON`, so every process this Git starts goes on for this
   repository without asking (step 3). A Git that runs without a turn lists
   nothing, so its children ask for themselves.
6. **The deadline.** `AMALGM_BATON_WAIT_MS` milliseconds (default 60000),
   from the ask and again from each `w`. However many `w` come, Git waits
   no more than `AMALGM_BATON_MAX_WAIT_MS` (default 600000) in all.
7. **Read the format again.** Once it asked, Git reads the repository's
   format a second time, so a change the runtime made while Git waited is
   seen.

One place closes the connection early: the fsmonitor daemon watches the
repository for hours and never writes it, so it lets go at start. Letting go
also takes its lines out of `AMALGM_BATON`, and it never asks again. A
pager, like an editor, keeps the turn until it closes.

A Git that detaches into the background (`git maintenance run --detach`,
`gc --auto`) becomes a new process. If it held a turn, it keeps the same
connection and lists itself under its new pid. If it ran under a parent's
turn, it asks for its own, because its parent may end first.

### Environment variables

| Variable | Set by | Meaning |
| --- | --- | --- |
| `AMALGM_BATON` | our Git, for its children | One line per held turn: `<key> <pid> <start>` (step 3). Listed only after go. Never set it by hand. |
| `AMALGM_BATON_RUNTIME` | the runtime, for the Git commands it runs itself | Any non-empty value: this Git asks nothing. |
| `AMALGM_BATON_WAIT_MS` | anyone (tests) | The deadline of step 6. |
| `AMALGM_BATON_MAX_WAIT_MS` | anyone (tests) | The overall cap of step 6. |

## 4. What the runtime does

The runtime may listen on the endpoint itself and speak section 3's wire,
or run our helper.

### The helper: `git amalgm-runtime`

Node cannot set who may open a Windows named pipe, and a pipe with the
default security cannot be opened by a Git inside an agent's sandbox
(section 5). So our Git ships one helper:

```
AMALGM_BATON_RUNTIME=1 git amalgm-runtime <endpoint>
```

One per runtime. It listens on `<endpoint>` (a Unix socket made with mode
0600, or a named pipe that the user, sandboxed processes of the user and
app containers may open; remote clients are refused), and speaks to the
runtime in lines on its standard input and output. Every line is words
separated by one space; a path is always last. A line ends with LF; the
helper also takes CRLF.

From the helper:

| Line | Meaning |
| --- | --- |
| `ready` | listening |
| `ask <n> <id> <read\|write> <command> <commondir>` | Git number `<n>` asked (section 3, step 4) |
| `exit <n>` | Git `<n>` closed its connection: it ended or let go |
| `error <words>` | a line the helper could not act on, or the endpoint is in use |

To the helper:

| Line | Meaning |
| --- | --- |
| `go <n>` | send Git `<n>` the byte `g` |
| `wait <n>` | send Git `<n>` the byte `w` |

The helper decides nothing and waits for nothing on its own, with one
exception. When its standard input closes, the runtime is gone: the helper
answers `go` to every Git still waiting and to every new ask, keeps its
endpoint, and exits once every Git it let go has ended. Until then a new
helper gets `error endpoint in use`, so a runtime that starts again never
writes under a Git an earlier runtime let go; it starts its helper again
until it gets `ready`.

The runtime sends `w` to a Git it holds back after 1 s and then every
10 s, well inside the deadline.

### Write

A Git the runtime let go keeps its turn until it ends: the runtime never
writes under it. A write therefore goes in two rounds:

1. Note the Gits it already let go for this repository. Until each of them
   has an `exit`, keep answering new asks `go`: a commit with its editor
   open may stay for minutes, and holding back a `git status` meanwhile
   would not let the write start any sooner.
2. Then hold back every new ask for this repository (answer `w` now and
   then, so it does not reach its deadline), and wait for the `exit` of
   every Git let go since step 1.
3. Write; then answer the asks it held back.

Step 2 waits only for Gits that started after step 1, so a stream of short
Gits never keeps a write out.

### Copies

A copy of a Git directory (`cp -R`, unzip, a Docker build context) carries
the same tag. The runtime tells it apart by `<commondir>`, a directory it
did not record. What to answer a copy is the runtime's choice.

### Two repositories

One Git process may hold several turns at once: a superproject and its
submodules, or several repositories named with `-C`. To make a deadlock
impossible:

> **The runtime writes one repository at a time, and never holds back an
> ask for one repository until a Git that holds another one ends.**

Our Git's deadline breaks any cycle the runtime's own waits might make.

## 5. Sandboxes

Agents often run Git inside a sandbox. What such a Git can reach, measured
on 2026-11-24 (`handoffs/git-baton-20261124`, sandbox probes):

| Sandbox | Ask the runtime |
| --- | --- |
| Codex, macOS (Seatbelt), default | not allowed |
| Codex, Linux (bwrap and Landlock), default | not allowed |
| Codex, Windows (restricted token), pipe with the default security | not allowed |
| Codex, Windows, the helper's pipe | yes |
| Codex, any system, network access on | yes |
| Claude Code sandbox, macOS and Linux, default | not allowed |
| Claude Code sandbox with the endpoint in `allowUnixSockets` | yes |
| bwrap with `.git` read-only, Landlock with no socket rule | yes |

The Windows rows were measured with a Python client, not Git: under
Codex's Windows sandbox, started from an ssh session, no Git started at all
(stock Git for Windows included; exit 0xC0000142, a DLL that failed to
initialize), so no Windows Git row below was measured inside that sandbox.

What a covered project's writes did inside each sandbox, at
`v2.56.1.vfs.0.1.amalgm.7`, default settings, measured on 2026-11-24
(`results/s2/*-sbx2-7.txt`, `linux-s7.txt`): add, commit, checkout, merge,
stash and fetch.

| Sandbox | Ran | Asked | Why it did not run |
| --- | --- | --- | --- |
| None, macOS, Linux, Windows | all six | every one | |
| Codex, macOS and Linux, read-only and workspace-write | none | none | the sandbox keeps `.git` read-only (`index.lock`, `ORIG_HEAD.lock`, `FETCH_HEAD`: not permitted) |
| Claude Code sandbox, macOS | all six | none | |
| Claude Code sandbox, Linux | five | none | stash: the sandbox puts a device over `.bash_profile` in the project, and Git refuses it |
| Codex, Windows | not measured | | no Git starts there from an ssh session |

Every Git that ran or was refused without asking printed the one warning
(section 6) and nothing else from Amalgm. How an agent behaves when its
sandbox refuses Git: not seen in these runs.

Since `amalgm.9` (stage 5), a write that is not allowed to ask stops
instead (section 3, "The stop"); since `amalgm.10` a read runs without a
turn, silently, with optional locks off; since `amalgm.11` `diff` and
`describe --dirty` honour that too, so a fenced read never rewrites the
index. To let agents write without leaving their sandbox, add the endpoint
to each agent's sandbox allowance; on Windows, serve the endpoint with the
helper.

## 6. Warnings and the stop

Our Git fails a command because of the turn in one case only: a write that
is not allowed to ask (section 3, "The stop"). It exits 128 and prints five
lines, each starting `amalgm:`, written for the agent that ran it:

```
fatal: amalgm: 'git <command>' changes '<worktree>', a repository Amalgm keeps in sync, so Git must first ask the Amalgm runtime for its turn. This sandbox does not let it reach '<endpoint>' (<reason>). Nothing was changed.
amalgm: to go on, run this same command again outside the sandbox; the person approves it. Run again inside the sandbox, it fails the same way.
amalgm: until then the person approves it each time.
amalgm: do not use another Git, edit .git/config or its extensions, set variables to skip the turn, or change sandbox settings yourself.
amalgm: how to fix this for good: the amalgm-files skill, references/git.md, "Git refused in a sandbox"
```

Two lines follow the agent, told apart by what each agent sets for the
commands it runs (`CODEX_SANDBOX` or `CODEX_SANDBOX_NETWORK_DISABLED` for
Codex, `CLAUDECODE=1` for Claude Code; both or neither: the lines above):

- Codex: `amalgm: to go on, run this same command again with escalated
  permissions; the person approves it. ...`
- Claude Code on macOS: `amalgm: to stop this for good, ask the person to run
  'amalgm setup', which lets Git ask from inside the sandbox.` (Setup names
  the endpoint in Claude Code's `sandbox.network.allowUnixSockets`.)

A write whose tag is not a valid id stops with `fatal: amalgm: '<gitdir>' has
an extensions.amalgm that is not a valid tag, so Git cannot ask for its
turn. Nothing was changed.`

Otherwise, when something is wrong it says so once, on standard error, and
goes on without a turn:

| Situation | Warning |
| --- | --- |
| A later repository of a write not allowed to ask | `amalgm: This sandbox does not let it reach '<endpoint>' (<reason>); running without a turn` (a read says nothing) |
| The tag is not a valid id (a read, or a later repository) | `amalgm: '<gitdir>' has an extensions.amalgm that is not a valid tag; running without a turn` |
| The ask failed some other way | `amalgm: cannot ask the runtime at '<endpoint>' (<reason>); running without a turn` |
| The deadline passed | `amalgm: no answer from the runtime for '<dir>'; running without a turn` |
| The runtime closed without a byte | `amalgm: the runtime closed without answering for '<dir>'; running without a turn` |
| `w` past the overall cap | `amalgm: waited too long for the turn on '<dir>'; running without a turn` |
| `<commondir>` holds a newline | `amalgm: cannot name '<dir>' to the runtime; running without a turn` |
| The common directory cannot be identified | `amalgm: cannot identify '<dir>'; running without a turn` |

And one line that is not a warning, on the first `w`:
`amalgm: waiting for this project's turn`.

## 7. Telling our Git apart

`git version` prints `git version <base>.amalgm.<n>`, for example
`git version 2.56.1.vfs.0.1.amalgm.13`. `.amalgm.` in that line means the
Git is ours.

## 8. Taking the gate off

Take off only what the gate put on, in this order, so that no Git ever
reads a half-made gate as an ordinary repository:

```
git config -f <gitdir>/config core.repositoryformatversion 1
git config -f <gitdir>/config --unset extensions.objectFormat    # SHA-256: set it to sha256
git config -f <gitdir>/config --unset extensions.amalgm
git config -f <gitdir>/config core.repositoryformatversion 0     # only if no other extensions.* remains
```

Our Git runs these inside the repository. Stock Git runs them too, from
outside it (`-f` edits the file, but inside the repository stock Git first
reads the gate and stops at its object format). Another extension the
repository had (`worktreeConfig`, `refStorage`) stays, at version 1. The
index stays at version 4, which every Git reads.

## 9. What the turn does not cover

- A read that may not ask (section 5), a later repository of a write, and a
  Git that gets no answer by the deadline run without a turn.
- A sandbox that hides the endpoint (a private `/tmp`, another mount
  namespace) makes the runtime look absent (`ENOENT`), and a write runs
  without a turn instead of stopping. Measured in section 5.
- Programs that read `.git` without our Git: libgit2 (Xcode's source
  control, Cargo, older GitKraken), JGit (Eclipse), go-git, dulwich,
  isomorphic-git. The tag keeps out those that check extensions (libgit2,
  go-git, dulwich); JGit and isomorphic-git ignore it.
- A stock Git that someone runs on a repository whose tag was taken off.
- A hook in another pid namespace (`bwrap --unshare-pid`) cannot see its
  holder, so it asks for itself. If the runtime holds that ask back until
  the holder ends, the hook waits out its deadline and runs without a
  turn.
- Git sends the command name only. The first word after it (`stash push`,
  `remote add`) would cost nothing to send, but options may stand before it
  (`git stash -q list`), so it is not sent.

## 10. The install

Each system's install is one folder that runs from wherever it is put: no
file in it names a path from the build machine (RUNTIME_PREFIX). The runtime
runs `<install>/bin/git` (`bin\git.exe` and its DLLs on Windows) and reads
the system configuration from `<install>/etc/gitconfig`. The package ships
that file holding the stock lines below, and nothing writes to it after:
the install carries no runtime's state (section 2).
It ships as the npm package `@amalgm/git-<platform>-<arch>` (darwin-arm64,
darwin-x64, linux-x64, linux-arm64, win32-x64), built by
`amalgm/build/package.sh`, with that folder at the package's top, Git's
licence as `LICENSE` and each bundled library's licence under
`share/licenses`. An npm package carries no links, so there are no dashed
copies of builtins: each link of the install becomes a two-line script.

A person who switches to our Git should see no difference, so the shipped
`etc/gitconfig` makes ours answer as the Git the system already has
(`amalgm/build/stock/`):

- `[include] path` names each stock Git's system configuration at its
  default place (Linux `/etc/gitconfig`; on a Mac the Command Line Tools',
  Xcode's and Homebrew's; Git for Windows' for everyone and for one person).
  Git passes over an include whose file is not there, so one list serves
  every machine, and the stock Git's password helper, line endings,
  symlinks, long paths, file cache and TLS backend apply to ours.
- `amalgm.path` names the folders where those Gits keep the programs their
  settings name (a password helper, git-lfs, `sh`). Ours searches them after
  its own folders and before the `PATH` it was given, so
  `credential.helper=osxkeychain` or `manager` runs the stock Git's own
  helper, the one the keychain already trusts. Ours reads `amalgm.path`
  from the system file only (`exec-cmd.c`).
- Each build fixes the stock attributes file (`ETC_GITATTRIBUTES`), and the
  Linux build opens the `editor` and `pager` the distribution chose, else
  `vi` and `less`, as Debian's Git does.

Setup therefore writes nothing to the install when the stock Git is at its
default place; a stock Git kept anywhere else needs one more
`[include] path` line and one more `amalgm.path` line.

Two changes keep it whole without them:

- A child that runs `git` (a remote helper, auto maintenance, an internal
  command) finds the same git: after the exec path, the folder git runs
  from goes on `PATH` (`exec-cmd.c`).
- A local clone, fetch, push or `archive --remote` runs this git's own
  `upload-pack`, `receive-pack` or `upload-archive` as `git <builtin>`,
  with no shell and no dashed program on `PATH` (`connect.c`). A configured
  `--upload-pack` or `--receive-pack` still runs through the shell, as does
  every program over ssh, where the server names its own.

The Windows install has no `sh`. Git runs a hook, a `!` alias, an editor or
a pager directly when its command line holds no shell metacharacter (space,
quote, backslash, `$`, `|`, `;` and the like); one that needs a shell uses
Git for Windows' `sh` through `amalgm.path` when Git for Windows is
installed, else an `sh` on `PATH`. With neither, it fails with `error:
cannot spawn sh: No such file or directory` (`run-command.c`), never a
crash. So do the commands Git itself writes in shell (`git submodule`, `git
mergetool`, `git filter-branch`, and the rest of Git's `git-*.sh`). An `sh`
shipped beside ours would cost 683,520 bytes (busybox-w32, one file) or
5,846,589 bytes (MSYS2 `sh.exe` and `msys-2.0.dll`, which also needs a
`tmp` folder beside it); either runs every such case.

### Measured (amalgm.7, 2026-11-25)

Package sizes, as npm `.tgz`:

| Package | Packed bytes | Unpacked bytes | Files |
| --- | ---: | ---: | ---: |
| darwin-arm64 | 6,318,080 | 12,407,345 | 75 |
| darwin-x64 | 6,778,880 | 13,259,167 | 75 |
| linux-arm64 | 6,874,704 | 13,736,157 | 75 |
| linux-x64 | 7,057,058 | 14,196,260 | 75 |
| win32-x64 | 21,262,954 | 46,880,837 | 118 |

Transports, each checked against github.com:

- HTTPS `ls-remote` returns the tag on Linux, Mac and Windows
  (`git-remote-https` ships in every package).
- SSH runs the system `ssh` (Linux OpenSSH 9.2p1, Mac OpenSSH 9.9p2,
  Windows `C:\Windows\System32\OpenSSH\ssh.exe`) and reaches GitHub, which
  answers `Permission denied (publickey)` to a box with no key. Stock Git
  answers the same.
- On Windows, a `GIT_SSH_COMMAND` holding a space (`ssh -o BatchMode=yes`)
  needs an `sh` (above). amalgm.7 ended with 0xC0000005 when none was
  found; amalgm.8 fails with `error: cannot spawn sh` and `fatal: unable to
  fork`. A bare program path works without one.

Time per command, as a median over 200 runs (40 for `status` on the large
repository). Covered means tagged, with the stand-in runtime listening.

| System | Command | Stock | Ours, untagged | Ours, covered |
| --- | --- | ---: | ---: | ---: |
| Linux (Fly shared CPU, stock 2.39.5) | rev-parse, small | 1.54 ms | 1.92 ms | 2.16 ms |
| | status, small | 2.07 ms | 2.31 ms | 2.56 ms |
| | rev-parse, large | 1.50 ms | 1.87 ms | 2.12 ms |
| | status, large | 15.74 ms | 15.70 ms | 15.80 ms |
| Mac (AWS M-series, stock 2.56.1) | rev-parse, small | 2.80 ms | 2.56 ms | 2.71 ms |
| | status, small | 3.53 ms | 3.12 ms | 3.27 ms |
| | rev-parse, large | 3.00 ms | 2.73 ms | 2.90 ms |
| | status, large | 14.18 ms | 13.30 ms | 13.47 ms |
| Windows (AWS, stock 2.56.0.windows.4, named pipe) | rev-parse, small | 29.56 ms | 16.69 ms | 17.11 ms |
| | status, small | 33.47 ms | 19.19 ms | 18.60 ms |
| | rev-parse, large | 30.77 ms | 24.11 ms | 18.27 ms |
| | status, large | 71.50 ms | 173.87 ms | 172.57 ms |

The ask adds about 0.25 ms on Linux and 0.15 ms on Mac. On Windows the
difference is inside run-to-run noise (between -0.6 and +0.4 ms on the small
repository).

Stock's large-repository `status` on Windows was 175 to 186 ms in the
Stage 1b runs and 71.5 ms in this one, while ours stayed at 165 to 174 ms.
Git for Windows' system configuration sets `core.fscache=true` (along with
`core.symlinks`, `core.longpaths`, `core.autocrlf`, `http.sslBackend=schannel`
and `credential.helper=manager`). amalgm.7 set none of these. amalgm.8
includes that file, so ours takes them: large-repository `status`, median of
40, is 38.14 ms for ours and 62.12 ms for stock (204.25 and 231.45 ms with
`core.fscache=false`).

Setting and clearing the tag:

| System | Through `git config`, median of 4 | One atomic rename |
| --- | ---: | ---: |
| Linux | 68.1 ms | 0.457 ms |
| Mac | 13.9 ms | 1.0 ms |
| Windows | 81.1 ms | 2.763 ms |

On Windows the rename can fail with `Access is denied` while a reader holds
`config` open. This happened in every Windows run of `mark.py`, both in
Stage 1b and here. A reader that races the mark never failed: 245 of 245
reads succeeded.

A runtime write that waits for its turn behind a stream of `git status`
commands waited 161 to 1,041 ms on Linux, 33 to 48 ms on Mac and 259 to
459 ms on Windows.
