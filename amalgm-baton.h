#ifndef AMALGM_BATON_H
#define AMALGM_BATON_H

/*
 * The Amalgm baton: one computer's runtime and its Gits take turns on a
 * covered repository. AMALGM.md is the contract; this is our Git's side.
 */

/*
 * Take the baton of the repository whose common directory is `commondir`
 * before reading anything in it, and keep it until this process exits.
 * Waits while the runtime holds it. Returns 0 when `commondir` has no
 * baton at all, else 1 (held, a copy, or a warning was printed).
 */
int amalgm_baton_take(const char *commondir);

/*
 * After the config is read: a repository marked `extensions.amalgm` that
 * has no baton at all gets one warning. `has_baton` is what take returned.
 */
void amalgm_baton_check_mark(const char *commondir, int marked, int has_baton);

/* Let go of every baton this process holds (a watcher must not hold one). */
void amalgm_baton_release(void);

#endif
