#ifndef AMALGM_BATON_H
#define AMALGM_BATON_H

/*
 * The Amalgm baton: one computer's runtime and its Gits take turns on a
 * covered repository. AMALGM.md is the contract; this is our Git's side.
 */

/* The name of the Git command this process runs, sent when it asks. */
void amalgm_baton_command(const char *name);

/*
 * Take the baton of the covered repository whose common directory is
 * `commondir` and whose tag `extensions.amalgm` is `id`, and keep it until
 * this process exits. Asks the runtime, then waits while the runtime
 * holds the repository. Returns 1 when this process waited or took
 * something, so the caller reads the repository's format again; else 0.
 */
int amalgm_baton_take(const char *commondir, const char *id);

/* Let go of every baton this process holds, for good (pager, fsmonitor). */
void amalgm_baton_release(void);

#endif
