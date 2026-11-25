/*
 * The Amalgm baton, our Git's side. AMALGM.md is the contract.
 *
 * A covered repository has <commondir>/.amalgm/baton/ with three files:
 * `lock`, `gate` and `ask`. Before this process reads the repository it
 * takes `gate` then `lock` shared, lets go of `gate`, and keeps `lock`
 * until it exits. The runtime takes them exclusive to apply a change.
 * While the baton is away this Git holds `ask` shared, so the runtime
 * knows someone waits, and tries again every few milliseconds.
 *
 * `lock` says which file it is: "amalgm-baton 1\nid <uuid>\nfile <n>\n",
 * where <n> is its own file number. A copy of the directory gets a new
 * `lock` with a new number but the old text, so a copy is not covered.
 * The number moves with a rename, so a moved checkout stays covered.
 *
 * AMALGM_BATON lists the "dev:ino" of every `lock` held by a parent: a
 * child (a hook, an alias) skips `gate`, so it never waits on its own
 * parent. AMALGM_BATON_RUNTIME, set to anything, means this Git is the
 * runtime's own and takes nothing.
 */
#include "git-compat-util.h"
#include "amalgm-baton.h"
#include "gettext.h"
#include "parse.h"
#include "path.h"
#include "string-list.h"
#include "strbuf.h"
#include "trace.h"
#include "wrapper.h"
#ifndef GIT_WINDOWS_NATIVE
#include <sys/file.h>
#endif

#define BATON_DIR "/.amalgm/baton"
#define BATON_MAGIC "amalgm-baton 1\n"

/* key "dev:ino" (or "?path" before a lock was opened); util = fd or -1 */
static struct string_list amalgm_held = STRING_LIST_INIT_DUP;

struct amalgm_id {
	uintmax_t dev, ino;
};

enum amalgm_try {
	AMALGM_GOT = 0,
	AMALGM_BUSY = 1,
	AMALGM_UNSUPPORTED = -1,
};

static int amalgm_fd_id(int fd, struct amalgm_id *id)
{
#ifdef GIT_WINDOWS_NATIVE
	/* mingw's fstat gives st_ino 0; ask Windows for the file index */
	BY_HANDLE_FILE_INFORMATION i;

	if (!GetFileInformationByHandle((HANDLE)_get_osfhandle(fd), &i))
		return -1;
	id->dev = i.dwVolumeSerialNumber;
	id->ino = ((uintmax_t)i.nFileIndexHigh << 32) | i.nFileIndexLow;
#else
	struct stat st;

	if (fstat(fd, &st))
		return -1;
	id->dev = st.st_dev;
	id->ino = st.st_ino;
#endif
	return 0;
}

static int amalgm_path_id(const char *path, struct amalgm_id *id)
{
#ifdef GIT_WINDOWS_NATIVE
	int fd = open(path, O_RDONLY | O_CLOEXEC), ret;

	if (fd < 0)
		return -1;
	ret = amalgm_fd_id(fd, id);
	close(fd);
	return ret;
#else
	struct stat st;

	if (stat(path, &st))
		return -1;
	id->dev = st.st_dev;
	id->ino = st.st_ino;
	return 0;
#endif
}

/* shared, never blocking */
static enum amalgm_try amalgm_try(int fd)
{
#ifdef GIT_WINDOWS_NATIVE
	/* one byte far past the text, so reading and rewriting `lock` never meet it */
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

/*
 * Read `lock` through the held descriptor. Returns 1 when its `file` line
 * is this very file, 0 when it names another (a copy), -1 when unreadable.
 */
static int amalgm_names_itself(int fd, const struct amalgm_id *id)
{
	char buf[512];
	ssize_t n;
	const char *p;
	uintmax_t file;
	char *end;

	if (lseek(fd, 0, SEEK_SET) < 0)
		return -1;
	n = read_in_full(fd, buf, sizeof(buf) - 1);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	if (!starts_with(buf, BATON_MAGIC))
		return -1;
	p = strstr(buf, "\nfile ");
	if (!p)
		return -1;
	errno = 0;
	file = strtoumax(p + 6, &end, 10);
	if (errno || end == p + 6 || (*end != '\n' && *end != '\0'))
		return -1;
	return file == id->ino;
}

static void amalgm_remember(const char *key, int fd)
{
	string_list_append(&amalgm_held, key)->util = (void *)(intptr_t)fd;
}

int amalgm_baton_take(const char *commondir)
{
	struct strbuf key = STRBUF_INIT;
	struct amalgm_id id, now;
	const char *runtime = getenv("AMALGM_BATON_RUNTIME");
	const char *dir = *commondir ? commondir : ".";
	int lock = -1, gate = -1, ask = -1, child, gated, nap = 1, ret = 1;
	int asking = 0;
	uint64_t end = 0;
	enum amalgm_try t;

	if (runtime && *runtime)
		return 1;	/* the runtime's own Git */

	strbuf_addf(&key, "?%s", dir);
	if (unsorted_string_list_lookup(&amalgm_held, key.buf))
		goto out;

	lock = amalgm_open(dir, "lock");
	if (lock < 0) {
		struct stat st;
		char *bd = xstrfmt("%s" BATON_DIR, dir);

		if (errno == ENOENT && stat(bd, &st) && errno == ENOENT)
			ret = 0;	/* not covered */
		else
			warning_errno(_("amalgm: cannot open the baton of '%s'; running uncovered"),
				      dir);
		free(bd);
		amalgm_remember(key.buf, -1);
		goto out;
	}
	if (amalgm_fd_id(lock, &id)) {
		warning_errno(_("amalgm: cannot read the baton of '%s'; running uncovered"), dir);
		amalgm_remember(key.buf, -1);
		goto out;
	}
	strbuf_reset(&key);
	strbuf_addf(&key, "%"PRIuMAX":%"PRIuMAX, id.dev, id.ino);
	if (unsorted_string_list_lookup(&amalgm_held, key.buf))
		goto out;	/* the same repository, reached by another path */

	gated = child = amalgm_listed(key.buf);
	if (!child) {
		gate = amalgm_open(dir, "gate");
		if (gate < 0) {
			warning_errno(_("amalgm: cannot open the gate of '%s'; taking the baton without it"),
				      dir);
			gated = 1;
		}
	}

	for (;;) {
		if (!gated) {
			t = amalgm_try(gate);
			if (t == AMALGM_UNSUPPORTED) {
				warning_errno(_("amalgm: this disk cannot lock the gate of '%s'; running uncovered"),
					      dir);
				goto uncovered;
			}
			gated = t == AMALGM_GOT;
		}
		if (gated) {
			t = amalgm_try(lock);
			if (t == AMALGM_UNSUPPORTED) {
				warning_errno(_("amalgm: this disk cannot lock the baton of '%s'; running uncovered"),
					      dir);
				goto uncovered;
			}
			if (t == AMALGM_GOT) {
				/* the runtime rewrites `lock` in place; a replaced one is retried */
				if (amalgm_path_id(mkpath("%s" BATON_DIR "/lock", dir), &now) ||
				    now.dev != id.dev || now.ino != id.ino) {
					warning(_("amalgm: the baton of '%s' was replaced; running uncovered"),
						dir);
					goto uncovered;
				}
				break;
			}
		}
		if (!end) {
			end = getnanotime() + 1000000ull *
				git_env_ulong("AMALGM_BATON_WAIT_MS", 60000);
			ask = amalgm_open(dir, "ask");
			if (ask < 0)
				warning_errno(_("amalgm: cannot ring the runtime for '%s'; waiting anyway"),
					      dir);
		} else if (getnanotime() > end) {
			warning(_("amalgm: no answer for the baton of '%s'; running anyway"), dir);
			goto uncovered;
		}
		/* ring: hold `ask` shared while waiting, so the runtime sees a waiter */
		if (ask >= 0 && !asking)
			asking = amalgm_try(ask) == AMALGM_GOT;
		sleep_millisec(nap);
		if (nap < 4)
			nap *= 2;
	}

	switch (amalgm_names_itself(lock, &id)) {
	case 1:
		break;
	case 0:
		goto uncovered;	/* a copy: its text names the original; quietly */
	default:
		warning(_("amalgm: the baton of '%s' cannot be read; running uncovered"), dir);
		goto uncovered;
	}
	if (!child)
		amalgm_list(key.buf);
	amalgm_remember(key.buf, lock);
	lock = -1;
	goto out;

uncovered:
	/* never listed: a child must not believe its parent holds the baton */
	amalgm_remember(key.buf, -1);
out:
	if (lock >= 0)
		close(lock);
	if (gate >= 0)
		close(gate);
	if (ask >= 0)
		close(ask);
	strbuf_release(&key);
	return ret;
}

void amalgm_baton_check_mark(const char *commondir, int marked, int has_baton)
{
	const char *runtime = getenv("AMALGM_BATON_RUNTIME");
	char *key;

	if (!marked || has_baton || (runtime && *runtime))
		return;
	key = xstrfmt("!%s", commondir);
	if (!unsorted_string_list_lookup(&amalgm_held, key)) {
		warning(_("amalgm: '%s' is marked for Amalgm but has no baton; running uncovered"),
			*commondir ? commondir : ".");
		amalgm_remember(key, -1);
	}
	free(key);
}

void amalgm_baton_release(void)
{
	/* the keys stay, so this process never takes a baton again */
	for (size_t i = 0; i < amalgm_held.nr; i++) {
		if ((intptr_t)amalgm_held.items[i].util >= 0)
			close((int)(intptr_t)amalgm_held.items[i].util);
		amalgm_held.items[i].util = (void *)(intptr_t)-1;
	}
}
