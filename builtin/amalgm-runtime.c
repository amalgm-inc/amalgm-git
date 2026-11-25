/*
 * git amalgm-runtime <endpoint>: the Amalgm runtime's side of the baton.
 * AMALGM.md, section 4, is the contract.
 *
 * It listens where our Git asks (a Unix socket, or a named pipe on
 * Windows) and speaks lines with the runtime on standard input and output:
 *
 *   to the runtime:   ready | ask <n> <id> <command> <commondir> | exit <n>
 *                     | held <commondir> | released <commondir> | error <words>
 *   from the runtime: go <n> | hold <commondir> | release <commondir>
 *
 * It decides nothing: it relays asks, sends the byte it is told to send,
 * and takes a repository's `gate` and `lock` exclusive when told to hold.
 * When standard input closes it lets go of everything and exits.
 */
#include "builtin.h"
#include "gettext.h"
#include "strbuf.h"
#include "trace.h"
#include "wrapper.h"
#ifdef GIT_WINDOWS_NATIVE
#include <sddl.h>
#else
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#endif

#ifdef GIT_WINDOWS_NATIVE
#define UNUSED_ON_UNIX
#else
#define UNUSED_ON_UNIX UNUSED
#endif

#define BATON_DIR "/.amalgm/baton"
#define MAX_ASK 4400	/* "amalgm 1 " + id + command + a path */

struct hold {
	char *dir;
	int gate, lock;
	int gated, held, cancel;
	int nap;
	uint64_t next;	/* Unix: when to try again */
	struct hold *link;
};

static struct hold *holds;
static unsigned long asks;

#ifdef GIT_WINDOWS_NATIVE
static CRITICAL_SECTION mu;
#define LOCK() EnterCriticalSection(&mu)
#define UNLOCK() LeaveCriticalSection(&mu)
#else
#define LOCK() do { } while (0)
#define UNLOCK() do { } while (0)
#endif

/* one line to the runtime; called with LOCK() held */
__attribute__((format (printf, 1, 2)))
static void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	fflush(stdout);
}

/* exclusive, never blocking: 1 got, 0 busy, -1 error */
static int try_ex(int fd)
{
#ifdef GIT_WINDOWS_NATIVE
	OVERLAPPED o = { .OffsetHigh = 1 };

	if (LockFileEx((HANDLE)_get_osfhandle(fd),
		       LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &o))
		return 1;
	return GetLastError() == ERROR_LOCK_VIOLATION ||
		GetLastError() == ERROR_IO_PENDING ? 0 : -1;
#else
	if (!flock(fd, LOCK_EX | LOCK_NB))
		return 1;
	return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR ? 0 : -1;
#endif
}

static void unlock_close(int fd, int locked UNUSED_ON_UNIX)
{
	if (fd < 0)
		return;
#ifdef GIT_WINDOWS_NATIVE
	if (locked) {
		OVERLAPPED o = { .OffsetHigh = 1 };

		UnlockFileEx((HANDLE)_get_osfhandle(fd), 0, 1, 0, &o);
	}
#endif
	close(fd);
}

static void hold_free(struct hold *h)
{
	unlock_close(h->lock, h->held);
	unlock_close(h->gate, h->gated);
	free(h->dir);
	free(h);
}

static struct hold **hold_find(const char *dir)
{
	struct hold **p;

	for (p = &holds; *p; p = &(*p)->link)
		if (!strcmp((*p)->dir, dir))
			break;
	return p;
}

/* one try at `gate`, then `lock`; called with LOCK() held. 1 when done */
static int hold_step(struct hold *h)
{
	int t;

	if (!h->gated) {
		t = try_ex(h->gate);
		if (t < 0)
			goto fail;
		h->gated = t;
	}
	if (h->gated) {
		t = try_ex(h->lock);
		if (t < 0)
			goto fail;
		if (t) {
			h->held = 1;
			say("held %s", h->dir);
			return 1;
		}
	}
	if (h->nap < 8)
		h->nap = h->nap ? h->nap * 2 : 1;
	h->next = getnanotime() + 1000000ull * h->nap;
	return 0;
fail:
	say("error hold %s", h->dir);
	*hold_find(h->dir) = h->link;
	hold_free(h);
	return 1;
}

#ifdef GIT_WINDOWS_NATIVE
static DWORD WINAPI hold_thread(void *data)
{
	struct hold *h = data;

	for (;;) {
		int done;

		LOCK();
		if (h->cancel) {
			hold_free(h);
			UNLOCK();
			return 0;
		}
		done = hold_step(h);
		UNLOCK();
		if (done)
			return 0;
		Sleep(h->nap);
	}
}
#endif

static int open_baton(const char *dir, const char *name)
{
	char *p = xstrfmt("%s" BATON_DIR "/%s", dir, name);
	int fd = open(p, O_RDONLY | O_CLOEXEC);

	free(p);
	return fd;
}

static void hold(const char *dir)
{
	struct hold *h;

	if (*hold_find(dir)) {
		say("error hold %s", dir);
		return;
	}
	CALLOC_ARRAY(h, 1);
	h->dir = xstrdup(dir);
	h->gate = open_baton(dir, "gate");
	h->lock = open_baton(dir, "lock");
	if (h->gate < 0 || h->lock < 0) {
		say("error hold %s", dir);
		hold_free(h);
		return;
	}
	h->link = holds;
	holds = h;
	if (hold_step(h))
		return;
#ifdef GIT_WINDOWS_NATIVE
	{
		HANDLE t = CreateThread(NULL, 64 * 1024, hold_thread, h, 0, NULL);

		if (!t) {
			say("error hold %s", dir);
			holds = h->link;
			hold_free(h);
			return;
		}
		CloseHandle(t);
	}
#endif
}

static void release(const char *dir)
{
	struct hold **p = hold_find(dir), *h = *p;

	if (h) {
		*p = h->link;
#ifdef GIT_WINDOWS_NATIVE
		if (!h->held) {
			h->cancel = 1;	/* its thread frees it */
			h = NULL;
		}
#endif
		if (h)
			hold_free(h);
	}
	say("released %s", dir);
}

/* "amalgm 1 <id> <command> <commondir>" -> the words of an ask line */
static int parse_ask(const char *line, struct strbuf *words)
{
	const char *id, *cmd, *dir;

	if (!skip_prefix(line, "amalgm 1 ", &id))
		return -1;
	cmd = strchr(id, ' ');
	if (!cmd || cmd == id)
		return -1;
	dir = strchr(++cmd, ' ');
	if (!dir || dir == cmd || !dir[1])
		return -1;
	strbuf_addstr(words, id);
	return 0;
}

static void send_go(unsigned long n);
/* one line from the runtime; a CRLF line ending is the same line (a Windows runtime may write one) */
static void runtime_line(char *line)
{
	const char *arg;
	char *end;
	size_t len = strlen(line);
	unsigned long n;

	if (len && line[len - 1] == '\r')
		line[len - 1] = '\0';
	if (skip_prefix(line, "go ", &arg)) {
		errno = 0;
		n = strtoul(arg, &end, 10);
		if (errno || end == arg || *end)
			say("error %s", line);
		else
			send_go(n);
	} else if (skip_prefix(line, "hold ", &arg) && *arg) {
		hold(arg);
	} else if (skip_prefix(line, "release ", &arg) && *arg) {
		release(arg);
	} else {
		say("error %s", line);
	}
}

#ifdef GIT_WINDOWS_NATIVE

struct conn {
	HANDLE h;
	unsigned long n;	/* 0 until it asked */
	struct conn *link;
};

static struct conn *conns;
static wchar_t pipe_name[MAX_PATH];

/* one overlapped transfer, waited for without end; bytes moved or -1 */
static int pipe_io(HANDLE h, int writing, void *buf, DWORD len)
{
	OVERLAPPED o = { 0 };
	DWORD n = 0;
	BOOL ok;

	o.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (!o.hEvent)
		return -1;
	ok = writing ? WriteFile(h, buf, len, NULL, &o) : ReadFile(h, buf, len, NULL, &o);
	if (ok || GetLastError() == ERROR_IO_PENDING)
		ok = GetOverlappedResult(h, &o, &n, TRUE);
	CloseHandle(o.hEvent);
	return ok ? (int)n : -1;
}

static void send_go(unsigned long n)
{
	for (struct conn *c = conns; c; c = c->link)
		if (c->n == n) {
			pipe_io(c->h, 1, "g", 1);
			return;
		}
}

static DWORD WINAPI conn_thread(void *data)
{
	struct conn *c = data;
	struct strbuf line = STRBUF_INIT, words = STRBUF_INIT;
	char buf[512];
	char *nl = NULL;
	int n;

	while (!nl && line.len < MAX_ASK) {
		n = pipe_io(c->h, 0, buf, sizeof(buf));
		if (n <= 0)
			break;
		strbuf_add(&line, buf, n);
		nl = memchr(line.buf, '\n', line.len);
	}
	if (nl) {
		*nl = '\0';
		LOCK();
		if (!parse_ask(line.buf, &words)) {
			c->n = ++asks;
			c->link = conns;
			conns = c;
			say("ask %lu %s", c->n, line.buf + strlen("amalgm 1 "));
		} else {
			say("error ask");
		}
		UNLOCK();
	}
	/* our Git writes nothing more: wait for it to close */
	if (c->n)
		while (pipe_io(c->h, 0, buf, sizeof(buf)) > 0)
			;
	LOCK();
	if (c->n) {
		struct conn **p;

		for (p = &conns; *p != c; p = &(*p)->link)
			;
		*p = c->link;
		say("exit %lu", c->n);
	}
	CloseHandle(c->h);
	UNLOCK();
	free(c);
	strbuf_release(&line);
	strbuf_release(&words);
	return 0;
}

/* the user, the user's sandboxed processes (logon session) and app containers */
static int pipe_security(SECURITY_ATTRIBUTES *sa)
{
	HANDLE tok;
	char user_buf[256], *user = NULL, *logon = NULL, *sddl;
	TOKEN_GROUPS *groups = NULL;
	DWORD len = 0;
	PSECURITY_DESCRIPTOR sd;
	int ret = -1;

	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
		return -1;
	if (!GetTokenInformation(tok, TokenUser, user_buf, sizeof(user_buf), &len) ||
	    !ConvertSidToStringSidA(((TOKEN_USER *)user_buf)->User.Sid, &user))
		goto out;
	GetTokenInformation(tok, TokenGroups, NULL, 0, &len);
	groups = xmalloc(len);
	if (GetTokenInformation(tok, TokenGroups, groups, len, &len))
		for (DWORD i = 0; i < groups->GroupCount; i++)
			if ((groups->Groups[i].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID) {
				ConvertSidToStringSidA(groups->Groups[i].Sid, &logon);
				break;
			}
	sddl = xstrfmt("D:P(A;;GA;;;%s)%s%s%s(A;;GRGW;;;AC)", user,
		       logon ? "(A;;GRGW;;;" : "", logon ? logon : "", logon ? ")" : "");
	if (ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd, NULL)) {
		sa->nLength = sizeof(*sa);
		sa->lpSecurityDescriptor = sd;
		sa->bInheritHandle = FALSE;
		ret = 0;
	}
	free(sddl);
out:
	free(groups);
	if (user)
		LocalFree(user);
	if (logon)
		LocalFree(logon);
	CloseHandle(tok);
	return ret;
}

static HANDLE pipe_instance(SECURITY_ATTRIBUTES *sa, int first)
{
	return CreateNamedPipeW(pipe_name,
				PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
				(first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
				PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
				PIPE_REJECT_REMOTE_CLIENTS,
				PIPE_UNLIMITED_INSTANCES, 512, 512, 0, sa);
}

static SECURITY_ATTRIBUTES pipe_sa;

static DWORD WINAPI accept_thread(void *data)
{
	HANDLE inst = data;
	OVERLAPPED o = { 0 };
	DWORD n;

	o.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	for (;;) {
		struct conn *c;
		HANDLE t;
		BOOL ok;

		ResetEvent(o.hEvent);
		ok = ConnectNamedPipe(inst, &o);
		if (!ok && GetLastError() == ERROR_IO_PENDING)
			ok = GetOverlappedResult(inst, &o, &n, TRUE);
		else if (!ok && GetLastError() == ERROR_PIPE_CONNECTED)
			ok = TRUE;
		if (!ok) {
			DisconnectNamedPipe(inst);
			continue;
		}
		CALLOC_ARRAY(c, 1);
		c->h = inst;
		t = CreateThread(NULL, 64 * 1024, conn_thread, c, 0, NULL);
		if (t) {
			CloseHandle(t);
		} else {
			CloseHandle(inst);
			free(c);
		}
		inst = pipe_instance(&pipe_sa, 0);
		if (inst == INVALID_HANDLE_VALUE) {
			LOCK();
			say("error listen");
			UNLOCK();
			exit(1);
		}
	}
}

static int serve(const char *endpoint)
{
	struct strbuf line = STRBUF_INIT;
	HANDLE inst, t;

	InitializeCriticalSection(&mu);
	if (xutftowcs(pipe_name, endpoint, MAX_PATH) < 0 || pipe_security(&pipe_sa)) {
		say("error listen");
		return 1;
	}
	inst = pipe_instance(&pipe_sa, 1);
	if (inst == INVALID_HANDLE_VALUE) {
		say(GetLastError() == ERROR_ACCESS_DENIED ? "error endpoint in use" : "error listen");
		return 1;
	}
	t = CreateThread(NULL, 64 * 1024, accept_thread, inst, 0, NULL);
	if (!t) {
		say("error listen");
		return 1;
	}
	CloseHandle(t);
	LOCK();
	say("ready");
	UNLOCK();
	while (strbuf_getline_lf(&line, stdin) != EOF) {
		LOCK();
		runtime_line(line.buf);
		UNLOCK();
	}
	exit(0);	/* lets go of every lock and closes every pipe */
}

#else

struct conn {
	int fd;
	unsigned long n;	/* 0 until it asked */
	struct strbuf buf;
};

static struct conn **conns;
static size_t conns_nr, conns_alloc;

static void send_go(unsigned long n)
{
	for (size_t i = 0; i < conns_nr; i++)
		if (conns[i]->n == n) {
#ifdef MSG_NOSIGNAL
			send(conns[i]->fd, "g", 1, MSG_NOSIGNAL);
#else
			send(conns[i]->fd, "g", 1, 0);
#endif
			return;
		}
}

static void conn_drop(size_t i)
{
	struct conn *c = conns[i];

	if (c->n)
		say("exit %lu", c->n);
	close(c->fd);
	strbuf_release(&c->buf);
	free(c);
	conns[i] = conns[--conns_nr];
}

/* 1 when the connection is done */
static int conn_read(struct conn *c)
{
	char buf[512], *nl;
	ssize_t n = read(c->fd, buf, sizeof(buf));

	if (n < 0)
		return errno != EINTR && errno != EAGAIN;
	if (!n)
		return 1;
	if (c->n)
		return 0;	/* our Git writes nothing more */
	strbuf_add(&c->buf, buf, n);
	nl = memchr(c->buf.buf, '\n', c->buf.len);
	if (!nl)
		return c->buf.len >= MAX_ASK;
	*nl = '\0';
	{
		struct strbuf words = STRBUF_INIT;
		int bad = parse_ask(c->buf.buf, &words);

		strbuf_release(&words);
		if (bad) {
			say("error ask");
			return 1;
		}
	}
	c->n = ++asks;
	say("ask %lu %s", c->n, c->buf.buf + strlen("amalgm 1 "));
	strbuf_release(&c->buf);
	return 0;
}

static int listen_on(const char *endpoint)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	mode_t mask;
	int fd, probe;

	if (strlen(endpoint) >= sizeof(sa.sun_path))
		return -1;
	memcpy(sa.sun_path, endpoint, strlen(endpoint) + 1);
	/* a live listener keeps its endpoint */
	probe = socket(AF_UNIX, SOCK_STREAM, 0);
	if (probe >= 0 && !connect(probe, (struct sockaddr *)&sa, sizeof(sa))) {
		close(probe);
		say("error endpoint in use");
		return -2;
	}
	if (probe >= 0)
		close(probe);
	unlink(endpoint);
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	mask = umask(077);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) || listen(fd, 128)) {
		umask(mask);
		close(fd);
		return -1;
	}
	umask(mask);
	chmod(endpoint, 0600);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	return fd;
}

static int serve(const char *endpoint)
{
	struct strbuf in = STRBUF_INIT;
	struct pollfd *p = NULL;
	size_t p_alloc = 0;
	int lfd = listen_on(endpoint);

	if (lfd < 0) {
		if (lfd == -1)
			say("error listen");
		return 1;
	}
	signal(SIGPIPE, SIG_IGN);
	say("ready");
	for (;;) {
		int timeout = -1, n;
		uint64_t now = getnanotime();

		for (struct hold *h = holds; h; h = h->link)
			if (!h->held) {
				int ms = h->next > now ? (int)((h->next - now) / 1000000) + 1 : 0;

				if (timeout < 0 || ms < timeout)
					timeout = ms;
			}
		ALLOC_GROW(p, conns_nr + 2, p_alloc);
		p[0].fd = 0;
		p[0].events = POLLIN;
		p[1].fd = lfd;
		p[1].events = POLLIN;
		for (size_t i = 0; i < conns_nr; i++) {
			p[i + 2].fd = conns[i]->fd;
			p[i + 2].events = POLLIN;
		}
		n = poll(p, conns_nr + 2, timeout);
		if (n < 0 && errno != EINTR)
			die_errno("poll");
		if (n > 0) {
			/* connections first, back to front, as conn_drop moves the last */
			for (size_t i = conns_nr; i-- > 0;)
				if (p[i + 2].revents && conn_read(conns[i]))
					conn_drop(i);
			if (p[1].revents & POLLIN) {
				int fd;

				while ((fd = accept(lfd, NULL, NULL)) >= 0) {
					struct conn *c;

					fcntl(fd, F_SETFD, FD_CLOEXEC);
					fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
					CALLOC_ARRAY(c, 1);
					c->fd = fd;
					strbuf_init(&c->buf, 0);
					ALLOC_GROW(conns, conns_nr + 1, conns_alloc);
					conns[conns_nr++] = c;
				}
			}
			if (p[0].revents) {
				char buf[4096], *nl;
				ssize_t r = read(0, buf, sizeof(buf));

				if (!r || (r < 0 && errno != EINTR && errno != EAGAIN)) {
					unlink(endpoint);
					exit(0);	/* lets go of every lock */
				}
				if (r > 0)
					strbuf_add(&in, buf, r);
				while ((nl = memchr(in.buf, '\n', in.len))) {
					*nl = '\0';
					runtime_line(in.buf);
					strbuf_remove(&in, 0, nl - in.buf + 1);
				}
			}
		}
		now = getnanotime();
		for (struct hold *h = holds, *next; h; h = next) {
			next = h->link;
			if (!h->held && h->next <= now)
				hold_step(h);
		}
	}
}
#endif

int cmd_amalgm_runtime(int argc, const char **argv,
		       const char *prefix UNUSED, struct repository *repo UNUSED)
{
	if (argc != 2 || !*argv[1])
		usage("git amalgm-runtime <endpoint>");
	return serve(argv[1]);
}
