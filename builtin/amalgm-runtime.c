/*
 * git amalgm-runtime <endpoint>: the Amalgm runtime's side of the baton.
 * AMALGM.md, section 4, is the contract.
 *
 * It listens where our Git asks (a Unix socket, or a named pipe on
 * Windows) and speaks lines with the runtime on standard input and output:
 *
 *   to the runtime:   ready | ask <n> <id> <command> <commondir> | exit <n>
 *                     | error <words>
 *   from the runtime: go <n> | wait <n>
 *
 * It decides nothing: it relays asks and sends the byte it is told to
 * send, `g` for go and `w` for still waiting. On Windows its pipe lets a
 * sandboxed Git of the same user ask, which a pipe with the default
 * security does not.
 *
 * When standard input closes, the runtime is gone. The helper then answers
 * `g` to every ask, waiting or new, keeps its endpoint so no new helper
 * takes it, and exits once no Git it let go still holds a turn: a runtime
 * that starts again finds the endpoint in use until then, and never
 * writes under a Git an earlier runtime let go.
 */
#include "builtin.h"
#include "gettext.h"
#include "strbuf.h"
#include "trace.h"
#include "wrapper.h"
#ifdef GIT_WINDOWS_NATIVE
#include <sddl.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#endif

#define MAX_ASK 65536	/* "amalgm 2 " + id + read|write + command + a path */

static unsigned long asks;
static int draining;		/* standard input closed: go to all, then exit */
static unsigned long holders;	/* connections answered `g` and still open */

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

	if (draining)
		return;	/* nobody reads */
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	fflush(stdout);
}

/* "amalgm 2 <id> <read|write> <command> <commondir>" -> the words of an ask line */
static int parse_ask(const char *line, struct strbuf *words)
{
	const char *id, *verdict, *cmd, *dir;

	if (!skip_prefix(line, "amalgm 2 ", &id))
		return -1;
	verdict = strchr(id, ' ');
	if (!verdict || verdict == id)
		return -1;
	verdict++;
	if (!skip_prefix(verdict, "read ", &cmd) && !skip_prefix(verdict, "write ", &cmd))
		return -1;
	dir = strchr(cmd, ' ');
	if (!dir || dir == cmd || !dir[1])
		return -1;
	strbuf_add(words, id, verdict - 1 - id);
	return 0;
}

static void send_byte(unsigned long n, char b);
/* one line from the runtime; a CRLF line ending is the same line (a Windows runtime may write one) */
static void runtime_line(char *line)
{
	const char *arg;
	char *end;
	size_t len = strlen(line);
	unsigned long n = 0;
	char b = 0;

	if (len && line[len - 1] == '\r')
		line[len - 1] = '\0';
	if (skip_prefix(line, "go ", &arg))
		b = 'g';
	else if (skip_prefix(line, "wait ", &arg))
		b = 'w';
	else
		arg = NULL;
	if (arg) {
		errno = 0;
		n = strtoul(arg, &end, 10);
		if (errno || end == arg || *end)
			arg = NULL;
	}
	if (arg)
		send_byte(n, b);
	else
		say("error %s", line);
}

#ifdef GIT_WINDOWS_NATIVE

struct conn {
	HANDLE h;
	unsigned long n;	/* 0 until it asked */
	int go;			/* answered `g` */
	struct conn *link;
};

static struct conn *conns;
static wchar_t pipe_name[MAX_PATH];
static HANDLE drained;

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

/* called with LOCK() held */
static void give(struct conn *c, char b)
{
	pipe_io(c->h, 1, &b, 1);
	if (b == 'g' && !c->go) {
		c->go = 1;
		holders++;
	}
}

static void send_byte(unsigned long n, char b)
{
	for (struct conn *c = conns; c; c = c->link)
		if (c->n == n) {
			give(c, b);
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
			say("ask %lu %s", c->n, line.buf + strlen("amalgm 2 "));
			if (draining)
				give(c, 'g');
		} else {
			say("error ask");
		}
		UNLOCK();
	} else if (line.len >= MAX_ASK) {
		LOCK();
		say("error ask");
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
		if (c->go && !--holders && draining)
			SetEvent(drained);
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
	drained = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (!drained || xutftowcs(pipe_name, endpoint, MAX_PATH) < 0 || pipe_security(&pipe_sa)) {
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
	LOCK();
	draining = 1;
	for (struct conn *c = conns; c; c = c->link)
		if (!c->go)
			give(c, 'g');
	if (holders) {
		UNLOCK();
		WaitForSingleObject(drained, INFINITE);
	}
	exit(0);	/* closes every pipe */
}

#else

struct conn {
	int fd;
	unsigned long n;	/* 0 until it asked */
	int go;			/* answered `g` */
	struct strbuf buf;
};

static struct conn **conns;
static size_t conns_nr, conns_alloc;

static void give(struct conn *c, char b)
{
#ifdef MSG_NOSIGNAL
	send(c->fd, &b, 1, MSG_NOSIGNAL);
#else
	send(c->fd, &b, 1, 0);
#endif
	if (b == 'g' && !c->go) {
		c->go = 1;
		holders++;
	}
}

static void send_byte(unsigned long n, char b)
{
	for (size_t i = 0; i < conns_nr; i++)
		if (conns[i]->n == n) {
			give(conns[i], b);
			return;
		}
}

static void conn_drop(size_t i)
{
	struct conn *c = conns[i];

	if (c->n)
		say("exit %lu", c->n);
	if (c->go)
		holders--;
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
	if (!nl) {
		if (c->buf.len < MAX_ASK)
			return 0;
		say("error ask");
		return 1;
	}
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
	say("ask %lu %s", c->n, c->buf.buf + strlen("amalgm 2 "));
	strbuf_release(&c->buf);
	if (draining)
		give(c, 'g');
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
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) || listen(fd, SOMAXCONN)) {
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
	int full = 0;	/* out of descriptors: accept again shortly */

	if (lfd < 0) {
		if (lfd == -1)
			say("error listen");
		return 1;
	}
	signal(SIGPIPE, SIG_IGN);
	say("ready");
	for (;;) {
		int n;

		if (draining && !holders) {
			unlink(endpoint);
			exit(0);
		}
		ALLOC_GROW(p, conns_nr + 2, p_alloc);
		p[0].fd = draining ? -1 : 0;
		p[0].events = POLLIN;
		p[1].fd = full ? -1 : lfd;
		p[1].events = POLLIN;
		for (size_t i = 0; i < conns_nr; i++) {
			p[i + 2].fd = conns[i]->fd;
			p[i + 2].events = POLLIN;
		}
		n = poll(p, conns_nr + 2, full ? 100 : -1);
		if (n < 0 && errno != EINTR)
			die_errno("poll");
		full = 0;
		if (n > 0) {
			/* connections first, back to front, as conn_drop moves the last */
			for (size_t i = conns_nr; i-- > 0;)
				if (p[i + 2].revents && conn_read(conns[i]))
					conn_drop(i);
			if (p[1].revents & POLLIN) {
				int fd;

				while ((fd = accept(lfd, NULL, NULL)) >= 0 ||
				       ((errno == EMFILE || errno == ENFILE) && !(full = 1))) {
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
					draining = 1;
					for (size_t i = 0; i < conns_nr; i++)
						if (conns[i]->n && !conns[i]->go)
							give(conns[i], 'g');
					continue;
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
