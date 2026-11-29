/*
 * The Amalgm baton, our Git's side. AMALGM.md is the contract.
 *
 * A covered repository's config carries `extensions.amalgm`. Before this
 * process reads such a repository it asks the runtime that keeps it, at
 * the endpoint that runtime wrote in `<commondir>/.amalgm/endpoint`, with
 * one line, and
 * waits for `g`; each `w` means "still waiting" and restarts the
 * deadline. It keeps that connection open until it exits, so the runtime
 * learns when the command ends however it ends.
 *
 * AMALGM_BATON lists "<dev:ino> <pid> <start>" for every common directory
 * a live ancestor holds the turn for: a child (a hook, an alias) does not
 * ask for those while that ancestor lives, so it never waits on its own
 * parent, and a program that outlives the holder asks for itself.
 * AMALGM_BATON_RUNTIME, set to anything, means this Git is the runtime's
 * own and asks nothing.
 */
#include "git-compat-util.h"
#include "amalgm-baton.h"
#include "abspath.h"
#include "config.h"
#include "environment.h"
#include "gettext.h"
#include "parse.h"
#include "string-list.h"
#include "strbuf.h"
#include "trace.h"
#include "wrapper.h"
#ifndef GIT_WINDOWS_NATIVE
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

#ifdef GIT_WINDOWS_NATIVE
typedef HANDLE amalgm_conn;
#define NO_CONN INVALID_HANDLE_VALUE
#else
typedef int amalgm_conn;
#define NO_CONN (-1)
#endif

struct amalgm_hold {
	amalgm_conn conn;	/* the open ask, or NO_CONN */
	char *dir, *id;		/* what to ask with */
	int by_parent;		/* skipped because a live ancestor holds it */
};

/* key "dev:ino" of a common directory, or "?path"; util = struct amalgm_hold */
static struct string_list amalgm_held = STRING_LIST_INIT_DUP;
static const char *amalgm_cmd = "?";	/* a program that never names its command writes */
static int amalgm_reads;	/* this command only reads the repository */
static int amalgm_decided;	/* a repository was decided: work may have begun */
static int amalgm_waiting_said;

enum amalgm_ask {
	ASK_GO,		/* `g`, or any byte but `w` */
	ASK_NOBODY,	/* no endpoint, or nobody listens there */
	ASK_DENIED,	/* a sandbox stands between Git and the runtime */
	ASK_CLOSED,	/* the runtime let this Git go without a turn */
	ASK_LATE,	/* the deadline passed */
	ASK_TOO_LONG,	/* `w` for longer than AMALGM_BATON_MAX_WAIT_MS */
	ASK_FAILED,	/* anything else */
};

/*
 * Commands that only read a repository. A command not named here, or named
 * with arguments that write, is a write: it stops when a sandbox keeps it
 * from asking (AMALGM.md section 5). "-" is a program Git runs for itself (a
 * remote helper), and "alias" a shell alias: the Gits they run ask for
 * themselves.
 */
static const char *const amalgm_read_commands[] = {
	"-", "alias", "annotate", "archive", "blame", "bugreport", "cat-file",
	"check-attr", "check-ignore", "check-mailmap", "check-ref-format",
	"cherry", "count-objects", "credential", "describe", "diagnose", "diff",
	"diff-files", "diff-index", "diff-pairs", "diff-tree", "difftool",
	"for-each-ref", "for-each-repo", "fsmonitor--daemon",
	"get-tar-commit-id", "grep", "help", "last-modified", "log", "ls-files",
	"ls-remote", "ls-tree", "merge-base", "name-rev", "patch-id", "range-diff",
	"repo", "rev-list", "rev-parse", "shortlog", "show", "show-branch",
	"show-index", "show-ref", "status", "upload-archive", "upload-pack", "var",
	"verify-commit", "verify-pack", "verify-tag", "version", "whatchanged",
	NULL
};

/*
 * A spec names one option that only reads: "--x" matches "--x" and
 * "--x=v"; "--x=" or "-x=" also takes the next argument as its value; "-x?"
 * takes only a value joined to it ("-n5"). An option that no spec names
 * exactly, an abbreviation included, writes.
 */
static size_t amalgm_spec_len(const char *spec)
{
	return strcspn(spec, "=?");
}

static const char *amalgm_long(const char *arg, const char *const *specs)
{
	size_t len = strcspn(arg, "=");

	for (; specs && *specs; specs++)
		if ((*specs)[1] == '-' && amalgm_spec_len(*specs) == len &&
		    !strncmp(arg, *specs, len))
			return *specs;
	return NULL;
}

static const char *amalgm_short(char c, const char *const *specs)
{
	for (; specs && *specs; specs++)
		if ((*specs)[1] == c && c != '-' && amalgm_spec_len(*specs) == 2)
			return *specs;
	return NULL;
}

static int amalgm_marks(const char *spec, const char *const *marks)
{
	size_t len = amalgm_spec_len(spec);

	for (; marks && *marks; marks++)
		if (strlen(*marks) == len && !strncmp(spec, *marks, len))
			return 1;
	return 0;
}

/*
 * Reads `argv` as Git's option parser would. Returns 1 when every option is
 * one of `reads`. Counts the arguments that are not options into *n, *first
 * being the first of them given before "--", and sets *marked when an option
 * of `marks` was given. With `stop`, it reads only up to the first argument
 * that is not an option, and a "--" before it counts as unknown.
 */
static int amalgm_scan(int argc, const char **argv, const char *const *reads,
		       const char *const *marks, int stop, int *n,
		       const char **first, int *marked)
{
	int all = 1, dashdash = 0;

	*n = 0;
	*first = NULL;
	*marked = 0;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i], *s;

		if (dashdash || *a != '-' || !a[1]) {
			if (!dashdash && !*n)
				*first = a;
			(*n)++;
			if (stop)
				break;
			continue;
		}
		if (!strcmp(a, "--")) {
			dashdash = 1;
			if (stop)
				return 0;
			continue;
		}
		if (a[1] == '-') {
			if (!(s = amalgm_long(a, reads))) {
				all = 0;
				continue;
			}
			*marked |= amalgm_marks(s, marks);
			if (s[amalgm_spec_len(s)] == '=' && !strchr(a, '=') && i + 1 < argc)
				i++;
			continue;
		}
		for (const char *c = a + 1; *c; c++) {
			if (!(s = amalgm_short(*c, reads))) {
				all = 0;
				break;
			}
			*marked |= amalgm_marks(s, marks);
			if (s[2] == '?')
				break;
			if (s[2] == '=') {
				if (!c[1] && i + 1 < argc)
					i++;
				break;
			}
		}
	}
	return all;
}

static int amalgm_one_of(const char *s, const char *const *list)
{
	for (; s && *list; list++)
		if (!strcmp(s, *list))
			return 1;
	return 0;
}

#define LIST(...) ((const char *const[]){ __VA_ARGS__, NULL })

/* `git <name> <word>`, the word given first and nothing before it */
static int amalgm_first_word(int argc, const char **argv, const char *const *words)
{
	return argc > 1 && amalgm_one_of(argv[1], words);
}

/* the word that chooses, with only options of `pre` before it; 0 when something else comes first */
static int amalgm_word(int argc, const char **argv, const char *const *pre,
		       const char **sub)
{
	int n, marked;

	return amalgm_scan(argc, argv, pre, NULL, 1, &n, sub, &marked);
}

/* Whether `git <argv>` only reads; when unsure, it writes. */
static int amalgm_command_reads(const char *name, int argc, const char **argv)
{
	const char *sub;
	int n, marked;

	if (amalgm_one_of(name, amalgm_read_commands))
		return 1;
	/*
	 * Helpers a Git runs for itself, which asked or decided already, and
	 * servers, whose Gits ask for themselves; imap-send only reads.
	 */
	if (starts_with(name, "remote-") || starts_with(name, "credential-") ||
	    amalgm_one_of(name, LIST("difftool--helper", "gvfs-helper", "http-fetch",
				     "imap-send", "daemon", "http-backend")))
		return 1;
	if (!argv)
		argc = 0;
	if (!strcmp(name, "config")) {
		if (!amalgm_scan(argc, argv,
				 LIST("--global", "--system", "--local", "--worktree", "-f=",
				      "--file=", "--blob=", "--get", "--get-all", "--get-regexp",
				      "--get-urlmatch", "--get-color", "--get-colorbool", "-l",
				      "--list", "--type=", "--no-type", "--bool", "--int",
				      "--bool-or-int", "--path", "--expiry-date", "-z", "--null",
				      "--name-only", "--no-name-only", "--show-names",
				      "--no-show-names", "--show-origin", "--show-scope",
				      "--includes", "--no-includes", "--default=", "--fixed-value",
				      "--all", "--regexp", "--value=", "--url="),
				 LIST("--get", "--get-all", "--get-regexp", "--get-urlmatch",
				      "--get-color", "--get-colorbool", "-l", "--list"),
				 0, &n, &sub, &marked))
			return 0;
		if (amalgm_one_of(sub, LIST("get", "list")))
			return 1;
		if (amalgm_one_of(sub, LIST("set", "unset", "rename-section", "remove-section",
					    "edit")))
			return 0;
		return n == 1 || marked;
	}
	if (!strcmp(name, "branch"))
		/* `-v` does not list: `branch -v new` makes a branch */
		return amalgm_scan(argc, argv,
				   LIST("-l", "--list", "--show-current", "-a", "--all", "-r",
					"--remotes", "-v", "--verbose", "-q", "--quiet", "--color",
					"--no-color", "--column", "--no-column", "--abbrev",
					"--no-abbrev", "-i", "--ignore-case", "--omit-empty",
					"--sort=", "--format=", "--contains", "--no-contains",
					"--merged", "--no-merged", "--points-at="),
				   LIST("-l", "--list", "--show-current", "--contains",
					"--no-contains", "--merged", "--no-merged", "--points-at"),
				   0, &n, &sub, &marked) && (!n || marked);
	if (!strcmp(name, "tag"))
		return amalgm_scan(argc, argv,
				   LIST("-l", "--list", "-n?", "--sort=", "--format=", "--contains",
					"--no-contains", "--merged", "--no-merged", "--points-at=",
					"--column", "--no-column", "--color", "--no-color", "-i",
					"--ignore-case", "--omit-empty", "-v", "--verify"),
				   LIST("-l", "--list", "-n", "--contains", "--no-contains",
					"--merged", "--no-merged", "--points-at", "-v", "--verify"),
				   0, &n, &sub, &marked) && (!n || marked);
	if (!strcmp(name, "hash-object"))
		return amalgm_scan(argc, argv,
				   LIST("-t=", "--stdin", "--stdin-paths", "--path=",
					"--no-filters", "--literally"),
				   NULL, 0, &n, &sub, &marked);
	if (!strcmp(name, "symbolic-ref"))
		return amalgm_scan(argc, argv,
				   LIST("-q", "--quiet", "--short", "--no-short", "--recurse",
					"--no-recurse"),
				   NULL, 0, &n, &sub, &marked) && n == 1;
	if (!strcmp(name, "fsck"))
		return amalgm_scan(argc, argv,
				   LIST("--unreachable", "--dangling", "--no-dangling", "--root",
					"--tags", "--cache", "--no-reflogs", "--full", "--no-full",
					"--connectivity-only", "--no-connectivity-only", "--strict",
					"-v", "--verbose", "--name-objects", "--no-name-objects",
					"--progress", "--no-progress", "--references",
					"--no-references"),
				   NULL, 0, &n, &sub, &marked);
	if (!strcmp(name, "pack-objects")) {
		for (int i = 1; i < argc && strcmp(argv[i], "--"); i++)
			if (!strcmp(argv[i], "--stdout"))
				return 1;
		return 0;
	}

	/* commands whose first word chooses */
	if (!strcmp(name, "stash"))
		return amalgm_first_word(argc, argv, LIST("list", "show"));
	if (!strcmp(name, "worktree") || !strcmp(name, "sparse-checkout"))
		return amalgm_first_word(argc, argv, LIST("list"));
	if (!strcmp(name, "bundle"))
		return amalgm_first_word(argc, argv, LIST("verify", "list-heads"));
	if (!strcmp(name, "refs"))
		return amalgm_first_word(argc, argv, LIST("list", "exists", "verify"));
	if (!strcmp(name, "reflog")) {
		/* a word that is no subcommand, or an option first, shows */
		for (int i = 1; i < argc && strcmp(argv[i], "--"); i++)
			if (amalgm_one_of(argv[i], LIST("write", "delete", "drop", "expire")))
				return 0;
		return 1;
	}
	if (!strcmp(name, "remote"))
		return amalgm_word(argc, argv, LIST("-v", "--verbose"), &sub) &&
			(!sub || amalgm_one_of(sub, LIST("show", "get-url")));
	if (!strcmp(name, "notes"))
		return amalgm_word(argc, argv, LIST("--ref="), &sub) &&
			(!sub || amalgm_one_of(sub, LIST("list", "show")));
	if (!strcmp(name, "submodule") || !strcmp(name, "submodule--helper"))
		return amalgm_word(argc, argv, LIST("-q", "--quiet"), &sub) &&
			(!sub || amalgm_one_of(sub, LIST("status", "summary")));
	return 0;
}

void amalgm_baton_command(const char *name, int argc, const char **argv)
{
	amalgm_cmd = name && *name ? name : "-";
	amalgm_reads = amalgm_command_reads(amalgm_cmd, argc, argv);
}

/*
 * The endpoint of the runtime that keeps the repository at `commondir`: the
 * first line of `<commondir>/.amalgm/endpoint`, which that runtime writes
 * beside the tag. `.amalgm` is local-only, so the file never travels with
 * the repository. NULL when there is none: no runtime keeps it here.
 */
static char *amalgm_read_endpoint(const char *commondir)
{
	struct strbuf path = STRBUF_INIT, buf = STRBUF_INIT;
	size_t len;

	strbuf_addf(&path, "%s/.amalgm/endpoint", commondir);
	if (strbuf_read_file(&buf, path.buf, 256) < 0)
		strbuf_reset(&buf);
	strbuf_release(&path);
	len = strcspn(buf.buf, "\r\n");
	strbuf_setlen(&buf, len);
	if (!buf.len) {
		strbuf_release(&buf);
		return NULL;
	}
	return strbuf_detach(&buf, NULL);
}

static int amalgm_valid_id(const char *id)
{
	size_t n = strlen(id);

	if (!n || n > 64)
		return 0;
	for (; *id; id++)
		if (*id <= ' ' || *id > '~')
			return 0;
	return 1;
}

static uint64_t amalgm_left_ms(uint64_t end)
{
	uint64_t now = getnanotime();

	return now >= end ? 0 : (end - now) / 1000000 + 1;
}

struct amalgm_clock {
	uint64_t end;		/* the deadline */
	uint64_t cap;		/* no deadline restarts past this */
	uint64_t wait_ns;
	int capped;		/* the deadline stands at the cap */
};

static void amalgm_clock_start(struct amalgm_clock *c)
{
	uint64_t now = getnanotime();

	c->wait_ns = 1000000ull * git_env_ulong("AMALGM_BATON_WAIT_MS", 60000);
	c->cap = now + 1000000ull * git_env_ulong("AMALGM_BATON_MAX_WAIT_MS", 600000);
	c->end = now + c->wait_ns;
	c->capped = 0;
	if (c->end >= c->cap) {
		c->end = c->cap;
		c->capped = 1;
	}
}

/* the runtime's answer byte: 1 when it means "still waiting" (and restarts the deadline) */
static int amalgm_still_waiting(char b, struct amalgm_clock *c)
{
	if (b != 'w')
		return 0;
	if (!amalgm_waiting_said) {
		amalgm_waiting_said = 1;
		fprintf_ln(stderr, _("amalgm: waiting for this project's turn"));
	}
	c->end = getnanotime() + c->wait_ns;
	if (c->end >= c->cap) {
		c->end = c->cap;
		c->capped = 1;
	}
	return 1;
}

static enum amalgm_ask amalgm_late(const struct amalgm_clock *c)
{
	return c->capped ? ASK_TOO_LONG : ASK_LATE;
}

/* "dev:ino" of the common directory (volume serial and file index on Windows) */
static int amalgm_dir_key(const char *dir, struct strbuf *key)
{
#ifdef GIT_WINDOWS_NATIVE
	wchar_t wdir[MAX_LONG_PATH];
	BY_HANDLE_FILE_INFORMATION i;
	HANDLE h;
	int ok;

	if (xutftowcs_long_path(wdir, dir) < 0)
		return -1;
	h = CreateFileW(wdir, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		errno = err_win_to_posix(GetLastError());
		return -1;
	}
	ok = GetFileInformationByHandle(h, &i);
	if (!ok)
		errno = err_win_to_posix(GetLastError());
	CloseHandle(h);
	if (!ok)
		return -1;
	strbuf_addf(key, "%"PRIuMAX":%"PRIuMAX, (uintmax_t)i.dwVolumeSerialNumber,
		    ((uintmax_t)i.nFileIndexHigh << 32) | i.nFileIndexLow);
#else
	struct stat st;

	if (stat(dir, &st))
		return -1;
	strbuf_addf(key, "%"PRIuMAX":%"PRIuMAX, (uintmax_t)st.st_dev,
		    (uintmax_t)st.st_ino);
#endif
	return 0;
}

#ifdef GIT_WINDOWS_NATIVE
static enum amalgm_ask amalgm_ask_end(DWORD err, struct strbuf *why)
{
	switch (err) {
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND:
	case ERROR_BAD_PATHNAME:
		return ASK_NOBODY;
	case ERROR_ACCESS_DENIED:
		strbuf_addstr(why, "ERROR_ACCESS_DENIED");
		return ASK_DENIED;
	case ERROR_BROKEN_PIPE:
	case ERROR_PIPE_NOT_CONNECTED:
	case ERROR_NO_DATA:
		return ASK_CLOSED;
	default:
		strbuf_addf(why, "Windows error %lu", (unsigned long)err);
		return ASK_FAILED;
	}
}

/* one overlapped transfer on `h`, waited for until `end` */
static int amalgm_io(HANDLE h, int writing, void *buf, DWORD len, uint64_t end,
		     DWORD *err)
{
	OVERLAPPED o = { 0 };
	DWORD n = 0, w;
	BOOL ok;

	o.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (!o.hEvent) {
		*err = GetLastError();
		return -1;
	}
	ok = writing ? WriteFile(h, buf, len, NULL, &o) : ReadFile(h, buf, len, NULL, &o);
	if (!ok && GetLastError() != ERROR_IO_PENDING) {
		*err = GetLastError();
		CloseHandle(o.hEvent);
		return -1;
	}
	w = WaitForSingleObject(o.hEvent, (DWORD)amalgm_left_ms(end));
	if (w != WAIT_OBJECT_0)
		CancelIo(h);
	ok = GetOverlappedResult(h, &o, &n, TRUE);
	*err = ok ? 0 : GetLastError();
	CloseHandle(o.hEvent);
	if (w != WAIT_OBJECT_0 && (!ok || n < len))
		return -2;	/* late */
	return ok ? (int)n : -1;
}

static enum amalgm_ask amalgm_ask(const char *endpoint, const char *line,
				  amalgm_conn *conn, struct strbuf *why)
{
	struct amalgm_clock c;
	wchar_t wep[MAX_PATH];
	HANDLE h;
	DWORD err;
	char b;
	int n;

	if (xutftowcs(wep, endpoint, MAX_PATH) < 0) {
		strbuf_addstr(why, "the endpoint is too long");
		return ASK_FAILED;
	}
	amalgm_clock_start(&c);
	for (;;) {
		/* never inherited: no SECURITY_ATTRIBUTES */
		h = CreateFileW(wep, GENERIC_READ | GENERIC_WRITE, 0, NULL,
				OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
		if (h != INVALID_HANDLE_VALUE)
			break;
		err = GetLastError();
		if (err != ERROR_PIPE_BUSY)
			return amalgm_ask_end(err, why);
		if (!amalgm_left_ms(c.end))
			return amalgm_late(&c);
		WaitNamedPipeW(wep, (DWORD)amalgm_left_ms(c.end));
	}
	n = amalgm_io(h, 1, (void *)line, (DWORD)strlen(line), c.end, &err);
	if (n >= 0)
		do {
			n = amalgm_io(h, 0, &b, 1, c.end, &err);
		} while (n == 1 && amalgm_still_waiting(b, &c));
	if (n == 1) {
		*conn = h;
		return ASK_GO;
	}
	CloseHandle(h);
	if (n == -2)
		return amalgm_late(&c);
	if (!n)
		return ASK_CLOSED;
	return amalgm_ask_end(err, why);
}

static void amalgm_conn_close(amalgm_conn c)
{
	if (c != NO_CONN)
		CloseHandle(c);
}
#else
static enum amalgm_ask amalgm_ask_errno(int e, struct strbuf *why)
{
	switch (e) {
	case ENOENT:
	case ECONNREFUSED:
	case ENOTDIR:
		return ASK_NOBODY;
	case EPERM:
	case EACCES:
		strbuf_addstr(why, strerror(e));
		return ASK_DENIED;
	case EPIPE:
	case ECONNRESET:
		return ASK_CLOSED;
	default:
		strbuf_addstr(why, strerror(e));
		return ASK_FAILED;
	}
}

/*
 * macOS refuses a connection while the listener's queue is full, the same
 * way it refuses one when nobody listens; try again for a moment.
 */
static int amalgm_refused_again(int e, uint64_t until)
{
#ifdef __APPLE__
	return e == ECONNREFUSED && getnanotime() < until;
#else
	return 0;
#endif
}

static enum amalgm_ask amalgm_ask(const char *endpoint, const char *line,
				  amalgm_conn *conn, struct strbuf *why)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	struct amalgm_clock c;
	uint64_t refused_until;
	struct pollfd p;
	enum amalgm_ask ret;
	int fd, flags, e;
	ssize_t n;
	char b;

	if (strlen(endpoint) >= sizeof(sa.sun_path)) {
		strbuf_addstr(why, "the endpoint is too long");
		return ASK_FAILED;
	}
	memcpy(sa.sun_path, endpoint, strlen(endpoint) + 1);
	amalgm_clock_start(&c);
	refused_until = getnanotime() + 50000000ull;
again:
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		e = errno;
		strbuf_addf(why, "socket: %s", strerror(e));
		return e == EPERM || e == EACCES ? ASK_DENIED : ASK_FAILED;
	}
	/* never inherited, never blocking, never killed by SIGPIPE */
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	flags = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
	{
		int one = 1;

		setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	}
#endif
	while (connect(fd, (struct sockaddr *)&sa, sizeof(sa))) {
		e = errno;
		if (e == EINTR)
			continue;
		if (e == EAGAIN) {	/* the listener's queue is full */
			if (!amalgm_left_ms(c.end)) {
				ret = amalgm_late(&c);
				goto fail;
			}
			sleep_millisec(1);
			continue;
		}
		if (e == EINPROGRESS) {
			socklen_t len = sizeof(e);

			p.fd = fd;
			p.events = POLLOUT;
			if (poll(&p, 1, (int)amalgm_left_ms(c.end)) <= 0) {
				ret = amalgm_late(&c);
				goto fail;
			}
			if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &len) || !e)
				break;
		}
		if (amalgm_refused_again(e, refused_until)) {
			close(fd);
			sleep_millisec(1);
			goto again;
		}
		ret = amalgm_ask_errno(e, why);
		goto fail;
	}
#ifdef MSG_NOSIGNAL
	n = send(fd, line, strlen(line), MSG_NOSIGNAL);
#else
	n = send(fd, line, strlen(line), 0);
#endif
	if (n != (ssize_t)strlen(line)) {
		ret = n < 0 ? amalgm_ask_errno(errno, why) : ASK_FAILED;
		goto fail;
	}
	for (;;) {
		p.fd = fd;
		p.events = POLLIN;
		n = poll(&p, 1, (int)amalgm_left_ms(c.end));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			ret = amalgm_late(&c);
			goto fail;
		}
		n = read(fd, &b, 1);
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n == 1 && amalgm_still_waiting(b, &c))
			continue;
		break;
	}
	if (n == 1) {
		*conn = fd;
		return ASK_GO;
	}
	ret = n ? amalgm_ask_errno(errno, why) : ASK_CLOSED;
fail:
	close(fd);
	return ret;
}

static void amalgm_conn_close(amalgm_conn c)
{
	if (c != NO_CONN)
		close(c);
}
#endif

static uintmax_t amalgm_self(void)
{
#ifdef GIT_WINDOWS_NATIVE
	return GetCurrentProcessId();
#else
	return getpid();
#endif
}

/*
 * When process `pid` started, as text: 0 with `start` filled, -1 when no
 * such process runs, 1 when this cannot be told (then it may run).
 */
static int amalgm_started(uintmax_t pid, struct strbuf *start)
{
#ifdef GIT_WINDOWS_NATIVE
	FILETIME made, gone, k, u;
	DWORD code;
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
	int ret = 1;

	if (!h)
		return GetLastError() == ERROR_INVALID_PARAMETER ? -1 : 1;
	if (GetExitCodeProcess(h, &code) && code != STILL_ACTIVE)
		ret = -1;
	else if (GetProcessTimes(h, &made, &gone, &k, &u)) {
		strbuf_addf(start, "%"PRIuMAX,
			    ((uintmax_t)made.dwHighDateTime << 32) | made.dwLowDateTime);
		ret = 0;
	}
	CloseHandle(h);
	return ret;
#else
	if (kill((pid_t)pid, 0) && errno == ESRCH)
		return -1;
#if defined(__linux__)
	{
		struct strbuf stat = STRBUF_INIT;
		char path[64], *p;
		int ret = 1;

		xsnprintf(path, sizeof(path), "/proc/%"PRIuMAX"/stat", pid);
		if (strbuf_read_file(&stat, path, 1024) > 0 &&
		    (p = strrchr(stat.buf, ')'))) {
			/* after "pid (comm)": state is field 3, starttime field 22 */
			int field = 2;

			for (p++; *p && field < 22; p++)
				if (*p == ' ')
					field++;
			if (field == 22) {
				strbuf_add(start, p, strspn(p, "0123456789"));
				ret = start->len ? 0 : 1;
			}
		}
		strbuf_release(&stat);
		return ret;
	}
#elif defined(__APPLE__)
	{
		int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
		struct kinfo_proc kp;
		size_t len = sizeof(kp);

		if (sysctl(mib, 4, &kp, &len, NULL, 0))
			return 1;
		if (!len)
			return -1;
		strbuf_addf(start, "%ld.%06ld", (long)kp.kp_proc.p_starttime.tv_sec,
			    (long)kp.kp_proc.p_starttime.tv_usec);
		return 0;
	}
#else
	return 1;
#endif
#endif
}

/* one line of AMALGM_BATON: "<key> <pid> <start>"; 0 when it parses */
static int amalgm_line(char *line, char **key, uintmax_t *pid, char **start)
{
	char *sp = strchr(line, ' '), *end;

	if (!sp)
		return -1;
	*sp++ = '\0';
	*key = line;
	*pid = strtoumax(sp, &end, 10);
	if (end == sp || *end != ' ' || !end[1])
		return -1;
	*start = end + 1;
	return 0;
}

/* whether a line of AMALGM_BATON names `key` held by a live process */
static int amalgm_listed(const char *key)
{
	struct string_list l = STRING_LIST_INIT_DUP;
	const char *v = getenv("AMALGM_BATON");
	int found = 0;

	string_list_split(&l, v ? v : "", "\n", -1);
	for (size_t i = 0; i < l.nr && !found; i++) {
		struct strbuf now = STRBUF_INIT;
		char *k, *start;
		uintmax_t pid;
		int alive;

		if (amalgm_line(l.items[i].string, &k, &pid, &start) || strcmp(k, key))
			continue;
		alive = amalgm_started(pid, &now);
		/* a pid used again by another process is not the holder */
		found = !alive ? !strcmp(now.buf, start) || !strcmp(start, "-") : alive > 0;
		strbuf_release(&now);
	}
	string_list_clear(&l, 0);
	return found;
}

/* drop this process's lines for `key` (all keys when NULL) */
static void amalgm_unlist(const char *key)
{
	struct string_list l = STRING_LIST_INIT_DUP;
	struct strbuf nv = STRBUF_INIT;
	const char *v = getenv("AMALGM_BATON");
	uintmax_t self = amalgm_self();

	if (!v)
		return;
	string_list_split(&l, v, "\n", -1);
	for (size_t i = 0; i < l.nr; i++) {
		char *copy = xstrdup(l.items[i].string), *k, *start;
		uintmax_t pid;
		int mine = !amalgm_line(copy, &k, &pid, &start) && pid == self &&
			   (!key || !strcmp(k, key));

		free(copy);
		if (mine || !*l.items[i].string)
			continue;
		strbuf_addf(&nv, "%s%s", nv.len ? "\n" : "", l.items[i].string);
	}
	if (nv.len)
		setenv("AMALGM_BATON", nv.buf, 1);
	else
		unsetenv("AMALGM_BATON");
	strbuf_release(&nv);
	string_list_clear(&l, 0);
}

/* tell this process's children that it holds `key` */
static void amalgm_list(const char *key)
{
	struct strbuf line = STRBUF_INIT, start = STRBUF_INIT;
	const char *v;

	amalgm_unlist(key);
	v = getenv("AMALGM_BATON");
	if (amalgm_started(amalgm_self(), &start))
		strbuf_addch(&start, '-');
	strbuf_addf(&line, "%s%s%s %"PRIuMAX" %s", v && *v ? v : "", v && *v ? "\n" : "",
		    key, amalgm_self(), start.buf);
	setenv("AMALGM_BATON", line.buf, 1);
	strbuf_release(&line);
	strbuf_release(&start);
}

static struct amalgm_hold *amalgm_remember(const char *key, const char *dir,
					   const char *id)
{
	struct amalgm_hold *h = xcalloc(1, sizeof(*h));

	h->conn = NO_CONN;
	h->dir = xstrdup(dir);
	h->id = xstrdup(id);
	string_list_append(&amalgm_held, key)->util = h;
	return h;
}

/* which agent's sandbox this is, by what each agent sets for its commands; NULL when unsure */
static const char *amalgm_agent(void)
{
	int codex = !!getenv("CODEX_SANDBOX") || !!getenv("CODEX_SANDBOX_NETWORK_DISABLED");
	int claude = git_env_bool("CLAUDECODE", 0);

	if (codex == claude)
		return NULL;	/* neither, or both: say what holds for any agent */
	return codex ? "codex" : "claude";
}

/*
 * A write whose ask the sandbox refused stops, before it touches anything,
 * and tells the agent the clean fix; the words are stable, each line starts
 * "amalgm:".
 */
static NORETURN void amalgm_stop(const struct amalgm_hold *h, const char *reach)
{
	struct strbuf at = STRBUF_INIT, msg = STRBUF_INIT;
	const char *agent = amalgm_agent();

	strbuf_add_absolute_path(&at, h->dir);
	strbuf_strip_suffix(&at, "/.git");
	strbuf_addf(&msg, _("amalgm: 'git %s' changes '%s', a repository Amalgm keeps in sync, so Git must first ask the Amalgm runtime for its turn. %s. Nothing was changed.\n"),
		    amalgm_cmd, at.buf, reach);
	if (agent && !strcmp(agent, "codex"))
		strbuf_addstr(&msg, _("amalgm: to go on, run this same command again with escalated permissions; the person approves it. Run again inside the sandbox, it fails the same way.\n"));
	else
		strbuf_addstr(&msg, _("amalgm: to go on, run this same command again outside the sandbox; the person approves it. Run again inside the sandbox, it fails the same way.\n"));
#ifdef __APPLE__
	if (agent && !strcmp(agent, "claude"))
		strbuf_addstr(&msg, _("amalgm: to stop this for good, ask the person to run 'amalgm setup', which lets Git ask from inside the sandbox.\n"));
	else
#endif
		strbuf_addstr(&msg, _("amalgm: until then the person approves it each time.\n"));
	strbuf_addstr(&msg, _("amalgm: do not use another Git, edit .git/config or its extensions, set variables to skip the turn, or change sandbox settings yourself.\n"));
	strbuf_addstr(&msg, _("amalgm: how to fix this for good: the amalgm-files skill, references/git.md, \"Git refused in a sandbox\""));
	strbuf_release(&at);
	die("%s", msg.buf);
}

/*
 * The sandbox refused the ask. A write stops when `may_stop`; a read runs,
 * silently, with optional locks off, so nothing it was not asked to change
 * changes (a status that refreshes the index would).
 */
static void amalgm_fenced(const struct amalgm_hold *h, int may_stop,
			  const char *reach)
{
	if (amalgm_reads) {
		setenv(GIT_OPTIONAL_LOCKS_ENVIRONMENT, "0", 1);
		return;
	}
	if (may_stop)
		amalgm_stop(h, reach);
	warning(_("amalgm: %s; running without a turn"), reach);
}

/* ask for `h`'s turn; 1 when this process asked */
static int amalgm_ask_for(const char *key, struct amalgm_hold *h, int may_stop)
{
	struct strbuf why = STRBUF_INIT;
	enum amalgm_ask asked;
	char *endpoint, *abs, *line;

	endpoint = amalgm_read_endpoint(h->dir);
	if (!endpoint)
		return 0;	/* no runtime keeps this repository here */
	if (!amalgm_valid_id(h->id)) {
		if (may_stop && !amalgm_reads)
			die(_("amalgm: '%s' has an extensions.amalgm that is not a valid tag, so Git cannot ask for its turn. Nothing was changed."),
			    h->dir);
		warning(_("amalgm: '%s' has an extensions.amalgm that is not a valid tag; running without a turn"),
			h->dir);
		free(endpoint);
		return 0;
	}
	abs = absolute_pathdup(h->dir);
	if (strchr(abs, '\n')) {
		warning(_("amalgm: cannot name '%s' to the runtime; running without a turn"), h->dir);
		free(abs);
		free(endpoint);
		return 0;
	}
	line = xstrfmt("amalgm 2 %s %s %s %s\n", h->id, amalgm_reads ? "read" : "write",
		       amalgm_cmd, abs);
	free(abs);
	asked = amalgm_ask(endpoint, line, &h->conn, &why);
	free(line);
	switch (asked) {
	case ASK_GO:
		amalgm_list(key);
		break;
	case ASK_NOBODY:
		break;
	case ASK_CLOSED:
		warning(_("amalgm: the runtime closed without answering for '%s'; running without a turn"),
			h->dir);
		break;
	case ASK_DENIED: {
		char *what = xstrfmt(_("This sandbox does not let it reach '%s' (%s)"),
				     endpoint, why.buf);

		amalgm_fenced(h, may_stop, what);
		free(what);
		break;
	}
	case ASK_FAILED:
		warning(_("amalgm: cannot ask the runtime at '%s' (%s); running without a turn"),
			endpoint, why.buf);
		break;
	case ASK_LATE:
		warning(_("amalgm: no answer from the runtime for '%s'; running without a turn"), h->dir);
		break;
	case ASK_TOO_LONG:
		warning(_("amalgm: waited too long for the turn on '%s'; running without a turn"), h->dir);
		break;
	}
	strbuf_release(&why);
	free(endpoint);
	return 1;
}

int amalgm_baton_take(const char *commondir, const char *id, int may_stop)
{
	struct strbuf key = STRBUF_INIT;
	const char *runtime = getenv("AMALGM_BATON_RUNTIME");
	const char *dir = *commondir ? commondir : ".";
	struct amalgm_hold *h;
	int ret = 0;

	if (runtime && *runtime)
		return 0;	/* the runtime's own Git */

	if (amalgm_dir_key(dir, &key)) {
		strbuf_addf(&key, "?%s", dir);
		if (!unsorted_string_list_lookup(&amalgm_held, key.buf)) {
			warning_errno(_("amalgm: cannot identify '%s'; running without a turn"), dir);
			amalgm_remember(key.buf, dir, id);
		}
		goto out;
	}
	if (unsorted_string_list_lookup(&amalgm_held, key.buf))
		goto out;	/* asked, or decided, already */
	h = amalgm_remember(key.buf, dir, id);
	if (amalgm_listed(key.buf)) {
		h->by_parent = 1;	/* a live ancestor holds this project's turn */
		goto out;
	}
	ret = amalgm_ask_for(key.buf, h, may_stop && !amalgm_decided);
out:
	amalgm_decided = 1;
	strbuf_release(&key);
	return ret;
}

void amalgm_baton_daemonized(void)
{
	for (size_t i = 0; i < amalgm_held.nr; i++) {
		const char *key = amalgm_held.items[i].string;
		struct amalgm_hold *h = amalgm_held.items[i].util;

		if (h->conn != NO_CONN)
			amalgm_list(key);	/* the connection came along; the holder is now this process */
		else if (h->by_parent) {
			h->by_parent = 0;	/* the ancestor may end before this daemon: ask */
			amalgm_ask_for(key, h, 0);	/* work may have begun: only warn */
		}
	}
}

void amalgm_baton_release(void)
{
	/* the keys stay, so this process never asks again */
	for (size_t i = 0; i < amalgm_held.nr; i++) {
		struct amalgm_hold *h = amalgm_held.items[i].util;

		amalgm_conn_close(h->conn);
		h->conn = NO_CONN;
	}
	amalgm_unlist(NULL);	/* what this process starts from now asks for itself */
}
