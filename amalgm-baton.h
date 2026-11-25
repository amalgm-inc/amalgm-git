#ifndef AMALGM_BATON_H
#define AMALGM_BATON_H

/*
 * The Amalgm baton: one computer's runtime and its Gits take turns on a
 * covered repository. AMALGM.md is the contract; this is our Git's side.
 */

/*
 * The Git command this process runs: its name is sent when it asks, and its
 * arguments say whether it only reads, which decides what a sandbox that
 * keeps it from asking does (a write stops; a read runs). `argv[0]` is the
 * command; `argv` may be NULL.
 */
void amalgm_baton_command(const char *name, int argc, const char **argv);

/*
 * Ask the runtime for the turn on the covered repository whose common
 * directory is `commondir` and whose tag `extensions.amalgm` is `id`, wait
 * for its answer, and keep the connection open until this process exits.
 * Returns 1 when this process asked, so the caller reads the repository's
 * format again; else 0.
 *
 * `may_stop` says nothing has been touched yet: the repository this process
 * opens first, before any work. Only then may a write that cannot ask stop
 * (AMALGM.md section 5); every later ask, such as a submodule opened inside
 * the process or a daemon's ask after its fork, only warns.
 */
int amalgm_baton_take(const char *commondir, const char *id, int may_stop);

/*
 * Close every turn this process holds, for good (the fsmonitor daemon), and
 * stop telling its children that it holds them.
 */
void amalgm_baton_release(void);

/*
 * In the child of daemonize(): this process now holds the turns its
 * connections came with, and asks for the ones a parent held for it.
 */
void amalgm_baton_daemonized(void);

#endif
