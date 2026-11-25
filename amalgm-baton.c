/*
 * The Amalgm baton, our Git's side. AMALGM.md is the contract.
 *
 * A covered repository's config carries `extensions.amalgm = <id>`.
 * Before this process reads such a repository it asks the runtime, at the
 * endpoint named by the system config's `amalgm.endpoint`, with one line,
 * and waits for one byte. It keeps that connection open until it exits,
 * so the runtime learns when the command ends however it ends.
 *
 * It also takes `<commondir>/.amalgm/baton/lock` shared (after `gate`,
 * unless the runtime said go or a parent holds the baton), so a Git that
 * cannot reach the runtime never runs while the runtime writes.
 *
 * AMALGM_BATON lists the "dev:ino" of every common directory whose baton
 * a parent holds: a child (a hook, an alias) takes `lock` only, so it
 * never waits on its own parent. AMALGM_BATON_RUNTIME, set to anything,
 * means this Git is the runtime's own and takes nothing.
 */
#include "git-compat-util.h"
#include "amalgm-baton.h"
#include "abspath.h"
#include "config.h"
#include "gettext.h"
#include "parse.h"
#include "string-list.h"
#include "strbuf.h"
#include "trace.h"
#include "wrapper.h"
#ifndef GIT_WINDOWS_NATIVE
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#endif

#define BATON_DIR "/.amalgm/baton"

#ifdef GIT_WINDOWS_NATIVE
typedef HANDLE amalgm_conn;
#define NO_CONN INVALID_HANDLE_VALUE
#else
typedef int amalgm_conn;
#define NO_CONN (-1)
#endif

struct amalgm_hold {
	int lock;		/* `lock`, held shared, or -1 */
	amalgm_conn conn;	/* the open ask, or NO_CONN */
};

/* key "dev:ino" of a common directory, or "?path"; util = struct amalgm_hold */
static struct string_list amalgm_held = STRING_LIST_INIT_DUP;
static const char *amalgm_cmd = "-";
static char *amalgm_endpoint;
static int amalgm_endpoint_read;

enum amalgm_try {
	AMALGM_GOT = 0,
	AMALGM_BUSY = 1,
	AMALGM_UNSUPPORTED = -1,
};

enum amalgm_ask {
	ASK_GO,		/* a byte came */
	ASK_NOBODY,	/* no endpoint, or nobody listens there */
	ASK_DENIED,	/* a sandbox stands between Git and the runtime */
	ASK_CLOSED,	/* the runtime let this Git go without a turn */
	ASK_LATE,	/* the deadline passed */
	ASK_FAILED,	/* anything else */
};

void amalgm_baton_command(const char *name)
{
	amalgm_cmd = name && *name ? name : "-";
}

static int amalgm_endpoint_cb(const char *var, const char *value,
			      const struct config_context *ctx UNUSED,
			      void *data UNUSED)
{
	if (!strcmp(var, "amalgm.endpoint")) {
		free(amalgm_endpoint);
		amalgm_endpoint = xstrdup(value ? value : "");
	}
	return 0;
}

/* `amalgm.endpoint` from the system config only */
static const char *amalgm_get_endpoint(void)
{
	if (!amalgm_endpoint_read) {
		amalgm_endpoint_read = 1;
		if (git_config_system()) {
			char *path = git_system_config();

			if (path && !access(path, R_OK))
				git_config_from_file(amalgm_endpoint_cb, path, NULL);
			free(path);
		}
	}
	return amalgm_endpoint && *amalgm_endpoint ? amalgm_endpoint : NULL;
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

/* "dev:ino" of the common directory (volume serial and file index on Windows) */
static int amalgm_dir_key(const char *dir, struct strbuf *key)
{
#ifdef GIT_WINDOWS_NATIVE
	wchar_t wdir[MAX_PATH];
	BY_HANDLE_FILE_INFORMATION i;
	HANDLE h;
	int ok;

	if (xutftowcs_path(wdir, dir) < 0)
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
				  uint64_t end, amalgm_conn *conn, struct strbuf *why)
{
	wchar_t wep[MAX_PATH];
	HANDLE h;
	DWORD err;
	char b;
	int n;

	if (xutftowcs(wep, endpoint, MAX_PATH) < 0) {
		strbuf_addstr(why, "the endpoint is too long");
		return ASK_FAILED;
	}
	for (;;) {
		/* never inherited: no SECURITY_ATTRIBUTES */
		h = CreateFileW(wep, GENERIC_READ | GENERIC_WRITE, 0, NULL,
				OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
		if (h != INVALID_HANDLE_VALUE)
			break;
		err = GetLastError();
		if (err != ERROR_PIPE_BUSY)
			return amalgm_ask_end(err, why);
		if (!amalgm_left_ms(end))
			return ASK_LATE;
		WaitNamedPipeW(wep, (DWORD)amalgm_left_ms(end));
	}
	n = amalgm_io(h, 1, (void *)line, (DWORD)strlen(line), end, &err);
	if (n >= 0)
		n = amalgm_io(h, 0, &b, 1, end, &err);
	if (n == 1) {
		*conn = h;
		return ASK_GO;
	}
	CloseHandle(h);
	if (n == -2)
		return ASK_LATE;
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

static enum amalgm_ask amalgm_ask(const char *endpoint, const char *line,
				  uint64_t end, amalgm_conn *conn, struct strbuf *why)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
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
			if (!amalgm_left_ms(end)) {
				ret = ASK_LATE;
				goto fail;
			}
			sleep_millisec(1);
			continue;
		}
		if (e == EINPROGRESS) {
			socklen_t len = sizeof(e);

			p.fd = fd;
			p.events = POLLOUT;
			if (poll(&p, 1, (int)amalgm_left_ms(end)) <= 0) {
				ret = ASK_LATE;
				goto fail;
			}
			if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &len) || !e)
				break;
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
		n = poll(&p, 1, (int)amalgm_left_ms(end));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			ret = ASK_LATE;
			goto fail;
		}
		n = read(fd, &b, 1);
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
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

/* shared, never blocking */
static enum amalgm_try amalgm_try(int fd)
{
#ifdef GIT_WINDOWS_NATIVE
	/* one byte at 4 GiB, past anything a file holds */
	OVERLAPPED o = { .OffsetHigh = 1 };

	if (LockFileEx((HANDLE)_get_osfhandle(fd), LOCKFILE_FAIL_IMMEDIATELY,
		       0, 1, 0, &o))
		return AMALGM_GOT;
	switch (GetLastError()) {
	case ERROR_LOCK_VIOLATION:
	case ERROR_IO_PENDING:
		return AMALGM_BUSY;
	default:
		errno = err_win_to_posix(GetLastError());
		return AMALGM_UNSUPPORTED;
	}
#else
	if (!flock(fd, LOCK_SH | LOCK_NB))
		return AMALGM_GOT;
	return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR ?
		AMALGM_BUSY : AMALGM_UNSUPPORTED;
#endif
}

static int amalgm_open(const char *dir, const char *name)
{
	char *p = xstrfmt("%s" BATON_DIR "/%s", dir, name);
	int fd = open(p, O_RDONLY | O_CLOEXEC);

	free(p);
	return fd;
}

static int amalgm_listed(const char *key)
{
	struct string_list l = STRING_LIST_INIT_DUP;
	const char *v = getenv("AMALGM_BATON");
	int found = 0;

	string_list_split(&l, v ? v : "", "\n", -1);
	for (size_t i = 0; i < l.nr; i++)
		found |= !strcmp(l.items[i].string, key);
	string_list_clear(&l, 0);
	return found;
}

static void amalgm_list(const char *key)
{
	const char *v = getenv("AMALGM_BATON");
	char *nv = xstrfmt("%s%s%s", v ? v : "", v && *v ? "\n" : "", key);

	setenv("AMALGM_BATON", nv, 1);
	free(nv);
}

static struct amalgm_hold *amalgm_remember(const char *key)
{
	struct amalgm_hold *h = xmalloc(sizeof(*h));

	h->lock = -1;
	h->conn = NO_CONN;
	string_list_append(&amalgm_held, key)->util = h;
	return h;
}

/*
 * Take `gate` (unless `gated`) and `lock` shared, until `end`. Returns the
 * held `lock`, -1 when there is no baton directory, -2 when it warned.
 */
static int amalgm_lock(const char *dir, int gated, uint64_t end)
{
	int lock, gate = -1, nap = 1, ret = -2;
	enum amalgm_try t;
	struct stat st;
	char *bd = xstrfmt("%s" BATON_DIR, dir);

	if (stat(bd, &st) && errno == ENOENT) {
		free(bd);
		return -1;
	}
	free(bd);
	lock = amalgm_open(dir, "lock");
	if (lock < 0) {
		warning_errno(_("amalgm: cannot lock the baton of '%s'; running uncovered"), dir);
		return -2;
	}
	if (!gated) {
		gate = amalgm_open(dir, "gate");
		if (gate < 0) {
			warning_errno(_("amalgm: cannot lock the baton of '%s'; running uncovered"), dir);
			goto out;
		}
	}
	for (;;) {
		if (!gated) {
			t = amalgm_try(gate);
			if (t == AMALGM_UNSUPPORTED) {
				warning_errno(_("amalgm: cannot lock the baton of '%s'; running uncovered"), dir);
				goto out;
			}
			gated = t == AMALGM_GOT;
		}
		if (gated) {
			t = amalgm_try(lock);
			if (t == AMALGM_UNSUPPORTED) {
				warning_errno(_("amalgm: cannot lock the baton of '%s'; running uncovered"), dir);
				goto out;
			}
			if (t == AMALGM_GOT) {
				ret = lock;
				lock = -1;
				goto out;
			}
		}
		if (!amalgm_left_ms(end)) {
			warning(_("amalgm: no answer for the baton of '%s'; running anyway"), dir);
			goto out;
		}
		sleep_millisec(nap);
		if (nap < 4)
			nap *= 2;
	}
out:
	if (lock >= 0)
		close(lock);
	if (gate >= 0)
		close(gate);	/* lets go of `gate` */
	return ret;
}

int amalgm_baton_take(const char *commondir, const char *id)
{
	struct strbuf key = STRBUF_INIT, why = STRBUF_INIT;
	const char *runtime = getenv("AMALGM_BATON_RUNTIME");
	const char *dir = *commondir ? commondir : ".";
	const char *endpoint;
	struct amalgm_hold *h;
	enum amalgm_ask asked = ASK_NOBODY;
	uint64_t end;
	int lock, ret = 0;

	if (runtime && *runtime)
		return 0;	/* the runtime's own Git */

	if (amalgm_dir_key(dir, &key)) {
		strbuf_addf(&key, "?%s", dir);
		if (!unsorted_string_list_lookup(&amalgm_held, key.buf)) {
			warning_errno(_("amalgm: cannot lock the baton of '%s'; running uncovered"), dir);
			amalgm_remember(key.buf);
		}
		goto out;
	}
	if (unsorted_string_list_lookup(&amalgm_held, key.buf))
		goto out;	/* held, or decided, already */
	h = amalgm_remember(key.buf);
	if (!amalgm_valid_id(id)) {
		warning(_("amalgm: '%s' has a bad extensions.amalgm; running uncovered"), dir);
		goto out;
	}
	end = getnanotime() + 1000000ull * git_env_ulong("AMALGM_BATON_WAIT_MS", 60000);

	if (amalgm_listed(key.buf)) {
		/* a parent holds the baton: `lock` only, so we never wait on it */
		lock = amalgm_lock(dir, 1, end);
		if (lock >= 0)
			h->lock = lock;
		ret = 1;
		goto out;
	}

	endpoint = amalgm_get_endpoint();
	if (endpoint) {
		char *abs = absolute_pathdup(dir);

		if (strchr(abs, '\n')) {
			warning(_("amalgm: cannot name '%s' to the runtime; taking the baton by its lock only"),
				dir);
		} else {
			char *line = xstrfmt("amalgm 1 %s %s %s\n", id, amalgm_cmd, abs);

			asked = amalgm_ask(endpoint, line, end, &h->conn, &why);
			free(line);
			ret = 1;
		}
		free(abs);
	}
	switch (asked) {
	case ASK_GO:
	case ASK_NOBODY:
	case ASK_CLOSED:
		break;
	case ASK_DENIED:
		warning(_("amalgm: not allowed to reach the runtime at '%s' (%s); taking the baton by its lock only"),
			endpoint, why.buf);
		break;
	case ASK_FAILED:
		warning(_("amalgm: cannot ask the runtime at '%s' (%s); taking the baton by its lock only"),
			endpoint, why.buf);
		break;
	case ASK_LATE:
		warning(_("amalgm: no answer for the baton of '%s'; running anyway"), dir);
		goto out;
	}

	lock = amalgm_lock(dir, asked == ASK_GO, end);
	if (lock == -2) {
		/* uncovered: let go, and never tell a child its parent holds it */
		amalgm_conn_close(h->conn);
		h->conn = NO_CONN;
		ret = 1;
		goto out;
	}
	if (lock >= 0) {
		h->lock = lock;
		ret = 1;
	}
	if (h->lock >= 0 || h->conn != NO_CONN)
		amalgm_list(key.buf);
out:
	strbuf_release(&key);
	strbuf_release(&why);
	return ret;
}

void amalgm_baton_release(void)
{
	/* the keys stay, so this process never takes a baton again */
	for (size_t i = 0; i < amalgm_held.nr; i++) {
		struct amalgm_hold *h = amalgm_held.items[i].util;

		if (h->lock >= 0)
			close(h->lock);
		h->lock = -1;
		amalgm_conn_close(h->conn);
		h->conn = NO_CONN;
	}
}
