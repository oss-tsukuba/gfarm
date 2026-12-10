/*
 * $Id$
 */

#include <pthread.h>
#include <assert.h>
#include <stdarg.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <time.h>

#include <gfarm/gfarm.h>

#include "gfutil.h"
#include "hash.h"
#include "thrsubr.h"

#include "context.h"
#include "auth.h"
#include "gfp_xdr.h"
#include "config.h"

#include "gfm_client.h"
#include "gfm_proto.h"
#include "filesystem.h"

#include "gfmd.h"
#include "subr.h"
#include "rpcsubr.h"
#include "host.h"
#include "user.h"
#include "peer.h"
#include "abstract_host.h"
#include "metadb_server.h"
#include "mdhost.h"
#include "mdcluster.h"
#include "journal_file.h"
#include "db_access.h"
#include "db_journal.h"
#include "gfmd_channel.h"

/* in-core gfarm_metadb_server */
struct mdhost {
	struct abstract_host ah; /* must be the first member of this struct */

	struct gfarm_metadb_server ms;
	pthread_mutex_t mutex;
	enum mdhost_seqnum_state {
		seqnum_state_unknown,
		seqnum_state_ok,
		seqnum_state_out_of_sync,
		seqnum_state_error,
		seqnum_state_behind
	} seqnum_state;
	struct mdcluster *cluster;
};
static const char MDHOST_MUTEX_DIAG[]		= "mdhost_mutex";

/* mdhost_table_rwlock is for mdhost_hashtab */
pthread_rwlock_t mdhost_table_rwlock = PTHREAD_RWLOCK_INITIALIZER;
static const char MDHOST_TABLE_RWLOCK_DIAG[]	= "mdhost_table_rwlock";
static struct gfarm_hash_table *mdhost_hashtab;

/* no need to protect since it is only updated in mdhost_init() */
static struct mdhost *mdhost_self;

pthread_mutex_t mdhost_master_mutex = PTHREAD_MUTEX_INITIALIZER;
static const char MDHOST_MASTER_MUTEX_DIAG[]	= "mdhost_master_mutex";
static struct mdhost *mdhost_master;

/* They will be called when replication type of an mdhost is changed. */
static mdhost_modify_hook_t mdhost_switch_to_sync_hook = NULL;
static mdhost_modify_hook_t mdhost_switch_to_async_hook = NULL;

#define MDHOST_HASHTAB_SIZE	31

#define FOREACH_MDHOST(it) \
	for (gfarm_hash_iterator_begin(mdhost_hashtab, &(it)); \
	     !gfarm_hash_iterator_is_end(&(it)); \
	     gfarm_hash_iterator_next(&(it)))

static gfarm_error_t mdhost_updated(void);

/*
 **********************************************************************
 * for gfmd_channel.c
 */

static void (*mdhost_update_hook_for_journal_send)(void);

void
mdhost_set_update_hook_for_journal_send(void (*hook)(void))
{
	mdhost_update_hook_for_journal_send = hook;
}

/*
 * the hooks registered by mdhost_set_switch_to_sync_hook() and
 * mdhost_set_switch_to_async_hook() are called from
 * mdhost_update_replication_type() with giant_lock held, but without
 * mdhost::mutex of the mdhost.
 *
 * NOTE: they used to be called with mdhost::mutex held, but no longer,
 * since mdhost_switch_to_sync_hook() may wait for a thread which locks
 * mdhost::mutex (see #1259).  a hook registered by a private extension
 * must not assume that mdhost::mutex is held, and may lock it if
 * necessary.
 */
void
mdhost_set_switch_to_sync_hook(mdhost_modify_hook_t hook)
{
	mdhost_switch_to_sync_hook = hook;
}

void
mdhost_set_switch_to_async_hook(mdhost_modify_hook_t hook)
{
	mdhost_switch_to_async_hook = hook;
}

/**********************************************************************/

/*
 * locking order: giant_lock -> table_rwlock -> mdhost (master)
 * -> mdhost (others) -> {abstract_host, mdcluster}
 */
static void
mdhost_mutex_lock(struct mdhost *m, const char *diag)
{
	gfarm_mutex_lock(&m->mutex, diag, MDHOST_MUTEX_DIAG);
}

static void
mdhost_mutex_unlock(struct mdhost *m, const char *diag)
{
	gfarm_mutex_unlock(&m->mutex, diag, MDHOST_MUTEX_DIAG);
}

static void
mdhost_table_rwlock_rdlock(const char *diag)
{
	gfarm_rwlock_rdlock(&mdhost_table_rwlock,
	    diag, MDHOST_TABLE_RWLOCK_DIAG);
}

static void
mdhost_table_rwlock_wrlock(const char *diag)
{
	gfarm_rwlock_wrlock(&mdhost_table_rwlock,
	    diag, MDHOST_TABLE_RWLOCK_DIAG);
}

static void
mdhost_table_rwlock_unlock(const char *diag)
{
	gfarm_rwlock_unlock(&mdhost_table_rwlock,
	    diag, MDHOST_TABLE_RWLOCK_DIAG);
}

static void
mdhost_master_mutex_lock(const char *diag)
{
	gfarm_mutex_lock(&mdhost_master_mutex, diag, MDHOST_MASTER_MUTEX_DIAG);
}

static void
mdhost_master_mutex_unlock(const char *diag)
{
	gfarm_mutex_unlock(&mdhost_master_mutex, diag,
		MDHOST_MASTER_MUTEX_DIAG);
}

const char *
mdhost_get_name_unlocked(struct mdhost *m)
{
	return (gfarm_metadb_server_get_name(&m->ms));
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
const char *
mdhost_get_name(struct mdhost *m)
{
	const char *name;
	static const char diag[] = "mdhost_get_name";

	mdhost_mutex_lock(m, diag);
	name = mdhost_get_name_unlocked(m);
	mdhost_mutex_unlock(m, diag);
	return (name);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
int
mdhost_is_master(struct mdhost *m)
{
	int is_master;
	struct gfarm_filesystem *fs = gfarm_filesystem_get_default();
	static const char diag[] = "mdhost_is_master";

	mdhost_mutex_lock(m, diag);
	is_master = gfarm_metadb_server_is_master(fs, &m->ms);
	mdhost_mutex_unlock(m, diag);
	if (gfarm_get_metadb_server_force_slave() && m == mdhost_lookup_self())
		is_master = 0;
	return (is_master);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex, mdhost_master_mutex
 * SLEEPS: no
 */
void
mdhost_set_is_master(struct mdhost *m, int enable)
{
	struct gfarm_filesystem *fs = gfarm_filesystem_get_default();
	static const char diag[] = "mdhost_set_is_master";

	mdhost_mutex_lock(m, diag);
	gfarm_metadb_server_set_is_master(fs, &m->ms, enable);
	mdhost_mutex_unlock(m, diag);
	if (enable) {
		mdhost_master_mutex_lock(diag);
		mdhost_master = m;
		mdhost_master_mutex_unlock(diag);
	}
}

int
mdhost_is_self(struct mdhost *m)
{
	struct gfarm_filesystem *fs = gfarm_filesystem_get_default();

	return (gfarm_metadb_server_is_self(fs, &m->ms));
}

struct abstract_host *
mdhost_to_abstract_host(struct mdhost *m)
{
	return (&m->ah);
}

static struct host *
mdhost_downcast_to_host(struct abstract_host *h)
{
	gflog_error(GFARM_MSG_1002925, "downcasting mdhost %p to host", h);
	abort();
	return (NULL);
}

static struct mdhost *
mdhost_downcast_to_mdhost(struct abstract_host *h)
{
	return ((struct mdhost *)h);
}

static const char *
mdhost_name0(struct abstract_host *h)
{
	return (mdhost_get_name_unlocked(abstract_host_to_mdhost(h)));
}

static int
mdhost_get_port_unlocked(struct mdhost *m)
{
	return (gfarm_metadb_server_get_port(&m->ms));
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
int
mdhost_get_port(struct mdhost *m)
{
	int port;
	static const char diag[] = "mdhost_get_port";

	mdhost_mutex_lock(m, diag);
	port = mdhost_get_port_unlocked(m);
	mdhost_mutex_unlock(m, diag);
	return (port);
}

static int
mdhost_port0(struct abstract_host *h)
{
	return (mdhost_get_port_unlocked(abstract_host_to_mdhost(h)));
}

/*
 * PREREQUISITE: nothing
 * LOCKS: abstract_host::mutex
 * SLEEPS: no
 */
int
mdhost_is_up(struct mdhost *m)
{
	return (abstract_host_is_up(mdhost_to_abstract_host(m)));
}

/*
 * The use of this function is only allowed against self node.
 * Because using this against remote node breaks the following invariant:
 * 	if (m->ah.is_active) assert(m->ah.peer != NULL);
 * The "is_active" flag for remote nodes can be set
 * via abstract_host_set_peer() via mdhost_set_peer().
 *
 * PREREQUISITE: nothing
 * LOCKS: abstract_host::mutex
 * SLEEPS: no
 */
void
mdhost_activate(struct mdhost *m)
{
	abstract_host_activate(mdhost_to_abstract_host(m), MDHOST_MUTEX_DIAG);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: abstract_host::mutex
 * SLEEPS: no
 */
static int
mdhost_is_valid(struct mdhost *m)
{
	return (abstract_host_is_valid(mdhost_to_abstract_host(m),
	    MDHOST_MUTEX_DIAG));
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: abstract_host::mutex -> peer_closing_queue.mutex,
 *	and after abstract_host::mutex is unlocked,
 *	mdhost::mutex in mdhost_set_peer_unlocked()
 * SLEEPS: no
 */
void
mdhost_set_peer(struct mdhost *m, struct peer *peer, int version)
{
	abstract_host_set_peer(mdhost_to_abstract_host(m), peer, version);
}

static struct mdhost *
mdhost_iterator_access(struct gfarm_hash_iterator *it)
{
	return (*(struct mdhost **)gfarm_hash_entry_data(
	    gfarm_hash_iterator_access(it)));
}

static int mdhost_get_count_unlocked(void);

/*
 * func is called without locking table_rwlock, since it may lock
 * the journal file, and the journal apply thread locks table_rwlock
 * while locking the journal file.
 * the mdhosts collected here are never freed.
 *
 * PREREQUISITE: nothing
 * LOCKS: mdhost_table_rwlock -> abstract_host::mutex,
 *	and after mdhost_table_rwlock is unlocked,
 *	abstract_host::mutex and locks taken by func
 *	(func is called with mdhost_table_rwlock held, if out of memory)
 * SLEEPS: maybe (if func sleeps)
 */
void
mdhost_foreach(int (*func)(struct mdhost *, void *), void *closure)
{
	struct gfarm_hash_iterator it;
	struct mdhost *m, **ms;
	struct mdhost *self = mdhost_lookup_self();
	int i, n;
	static const char diag[] = "mdhost_foreach";

	mdhost_table_rwlock_rdlock(diag);
	n = mdhost_get_count_unlocked();
	if (n == 0) {
		mdhost_table_rwlock_unlock(diag);
		return;
	}
	GFARM_MALLOC_ARRAY(ms, n);
	if (ms == NULL) {
		gflog_warning(GFARM_MSG_1005879,
		    "%s: no memory for %d mdhosts, call func with lock",
		    diag, n);
		FOREACH_MDHOST(it) {
			m = mdhost_iterator_access(&it);
			if (mdhost_is_valid(m) && m != self &&
			    func(m, closure) == 0)
				break;
		}
		mdhost_table_rwlock_unlock(diag);
		return;
	}
	n = 0;
	FOREACH_MDHOST(it) {
		m = mdhost_iterator_access(&it);
		if (mdhost_is_valid(m) && m != self)
			ms[n++] = m;
	}
	mdhost_table_rwlock_unlock(diag);

	for (i = 0; i < n; i++) {
		if (mdhost_is_valid(ms[i]) && func(ms[i], closure) == 0)
			break;
	}
	free(ms);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
static int
mdhost_is_default_master(struct mdhost *m)
{
	int is_default_master;
	static const char diag[] = "mdhost_is_default_master";

	mdhost_mutex_lock(m, diag);
	is_default_master = gfarm_metadb_server_is_default_master(&m->ms);
	mdhost_mutex_unlock(m, diag);
	return (is_default_master);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
static void
mdhost_set_is_default_master(struct mdhost *m, int enable)
{
	static const char diag[] = "mdhost_set_is_default_master";

	mdhost_mutex_lock(m, diag);
	gfarm_metadb_server_set_is_default_master(&m->ms, enable);
	mdhost_mutex_unlock(m, diag);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
static void
mdhost_set_is_self(struct mdhost *m, int enable)
{
	struct gfarm_filesystem *fs = gfarm_filesystem_get_default();
	static const char diag[] = "mdhost_set_is_self";

	mdhost_mutex_lock(m, diag);
	gfarm_metadb_server_set_is_self(fs, &m->ms, enable);
	mdhost_mutex_unlock(m, diag);
}

/*
 * PREREQUISITE: mdhost::mutex, unless the mdhost is not registered yet
 * LOCKS: nothing
 * SLEEPS: no
 */
struct mdcluster *
mdhost_get_cluster_unlocked(struct mdhost *m)
{
	return (m->cluster);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
static struct mdcluster *
mdhost_get_cluster(struct mdhost *m)
{
	struct mdcluster *c;
	static const char diag[] = "mdhost_get_cluster";

	mdhost_mutex_lock(m, diag);
	c = mdhost_get_cluster_unlocked(m);
	mdhost_mutex_unlock(m, diag);
	return (c);
}

/*
 * PREREQUISITE: mdhost::mutex, unless the mdhost is not registered yet
 * LOCKS: nothing
 * SLEEPS: no
 */
void
mdhost_set_cluster_unlocked(struct mdhost *m, struct mdcluster *c)
{
	m->cluster = c;
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex (m1), mdhost::mutex (m2)
 * SLEEPS: no
 */
static int
mdhost_eq_cluster(struct mdhost *m1, struct mdhost *m2)
{
	struct mdcluster *c1, *c2;

	c1 = mdhost_get_cluster(m1);
	c2 = mdhost_get_cluster(m2);
	return (c1 == c2);
}

/*
 * PREREQUISITE: mdhost::mutex, unless the mdhost is not registered yet
 * LOCKS: nothing
 * SLEEPS: no
 */
const char *
mdhost_get_cluster_name_unlocked(struct mdhost *m)
{
	return (m->ms.clustername);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
const char *
mdhost_get_cluster_name(struct mdhost *m)
{
	const char *n;
	static const char diag[] = "mdhost_get_cluster_name";

	mdhost_mutex_lock(m, diag);
	n = mdhost_get_cluster_name_unlocked(m);
	mdhost_mutex_unlock(m, diag);
	return (n);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
static enum mdhost_seqnum_state
mdhost_get_seqnum_state(struct mdhost *m)
{
	enum mdhost_seqnum_state s;
	static const char diag[] = "mdhost_get_seqnum_state";

	if (mdhost_is_master(m))
		return (seqnum_state_ok);

	mdhost_mutex_lock(m, diag);
	s = m->seqnum_state;
	mdhost_mutex_unlock(m, diag);
	return (s);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
static void
mdhost_set_seqnum_state(struct mdhost *m, enum mdhost_seqnum_state s)
{
	static const char diag[] = "mdhost_set_seqnum_state";

	mdhost_mutex_lock(m, diag);
	m->seqnum_state = s;
	mdhost_mutex_unlock(m, diag);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
void
mdhost_set_seqnum_unknown(struct mdhost *m)
{
	mdhost_set_seqnum_state(m, seqnum_state_unknown);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
void
mdhost_set_seqnum_ok(struct mdhost *m)
{
	mdhost_set_seqnum_state(m, seqnum_state_ok);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
void
mdhost_set_seqnum_out_of_sync(struct mdhost *m)
{
	mdhost_set_seqnum_state(m, seqnum_state_out_of_sync);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
void
mdhost_set_seqnum_error(struct mdhost *m)
{
	mdhost_set_seqnum_state(m, seqnum_state_error);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
void
mdhost_set_seqnum_behind(struct mdhost *m)
{
	mdhost_set_seqnum_state(m, seqnum_state_behind);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
void
mdhost_set_seqnum_state_by_error(struct mdhost *m, gfarm_error_t e)
{
	switch (e) {
	case GFARM_ERR_EXPIRED:
		mdhost_set_seqnum_out_of_sync(m);
		break;
	default:
		mdhost_set_seqnum_error(m);
		break;
	}
}

/*
 * PREREQUISITE: nothing
 * LOCKS: abstract_host::mutex, mdhost::mutex
 * SLEEPS: no
 */
int
mdhost_may_transfer_journal(struct mdhost *m)
{
	enum mdhost_seqnum_state s;

	if (!mdhost_is_up(m))
		return (0);

	s = mdhost_get_seqnum_state(m);
	if (s == seqnum_state_out_of_sync ||
	    s == seqnum_state_error)
		return (0);
	return (1);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: abstract_host::mutex
 * SLEEPS: no
 */
static void
mdhost_invalidate(struct mdhost *m)
{
	abstract_host_invalidate(mdhost_to_abstract_host(m));
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
int
mdhost_self_is_master_candidate(void)
{
	struct mdhost *m = mdhost_lookup_self();
	int c;
	static const char diag[] = "mdhost_self_is_master_candidate";

	mdhost_mutex_lock(m, diag);
	c = gfarm_metadb_server_is_master_candidate(&m->ms);
	mdhost_mutex_unlock(m, diag);
	return (c);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: abstract_host::mutex
 * SLEEPS: no
 */
static void
mdhost_validate(struct mdhost *m)
{
	abstract_host_validate(mdhost_to_abstract_host(m));
}

static void
mdhost_set_peer_locked(struct abstract_host *h, struct peer *peer)
{
}

/*
 * this function assumed to be called without abstract_host lock
 *
 * PREREQUISITE: nothing (must not hold abstract_host::mutex)
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
static void
mdhost_set_peer_unlocked(struct abstract_host *h, struct peer *peer)
{
	mdhost_set_seqnum_unknown(abstract_host_to_mdhost(h));
}

static void
mdhost_unset_peer(struct abstract_host *h, struct peer *peer)
{
}

/*
 * if mdhost_get_peer() is called,
 * same number of mdhost_put_peer() calls should be made.
 *
 * PREREQUISITE: nothing
 * LOCKS: abstract_host::mutex -> peer_closing_queue.mutex
 * SLEEPS: no
 */
struct peer *
#ifdef PEER_REFCOUNT_DEBUG
mdhost_get_peer_impl(struct mdhost *mh,
	const char *file, int line, const char *func)
#else
mdhost_get_peer(struct mdhost *mh)
#endif
{
	static const char diag[] = "mdhost_get_peer";

#ifdef PEER_REFCOUNT_DEBUG
	struct peer *peer = abstract_host_get_peer(&mh->ah, diag);

	gflog_info(GFARM_MSG_1003650, "%s(%d):%s(): mdhost_get_peer():%p",
	    file, line, func, peer);
	return (peer);
#else
	return (abstract_host_get_peer(&mh->ah, diag));
#endif
}

/*
 * PREREQUISITE: nothing
 * LOCKS: peer_closing_queue.mutex
 * SLEEPS: no
 */
void
#ifdef PEER_REFCOUNT_DEBUG
mdhost_put_peer_impl(struct mdhost *mh, struct peer *peer,
	const char *file, int line, const char *func)
#else
mdhost_put_peer(struct mdhost *mh, struct peer *peer)
#endif
{
	abstract_host_put_peer(&mh->ah, peer);
#ifdef PEER_REFCOUNT_DEBUG
	gflog_info(GFARM_MSG_1003651, "%s(%d):%s(): mdhost_put_peer(%p)",
	    file, line, func, peer);
#endif
}

static void
mdhost_disable(struct abstract_host *h)
{
}

static void
mdhost_disabled(struct abstract_host *h, struct peer *peer)
{
}

/* do not lock mdhost_mutex */
struct abstract_host_ops mdhost_ops = {
	mdhost_downcast_to_host,
	mdhost_downcast_to_mdhost,
	mdhost_name0,
	mdhost_port0,
	mdhost_set_peer_locked,
	mdhost_set_peer_unlocked,
	mdhost_unset_peer,
	mdhost_disable,
	mdhost_disabled,
};

/*
 * PREREQUISITE: nothing
 * LOCKS: abstract_host::mutex, mdhost::mutex (of the new mdhost)
 * SLEEPS: no
 */
static struct mdhost *
mdhost_new(struct gfarm_metadb_server *ms)
{
	struct mdhost *m;
	static const char diag[] = "mdhost_new";

	if ((m = malloc(sizeof(struct mdhost))) == NULL)
		return (NULL);

	abstract_host_init(&m->ah, &mdhost_ops, diag);

	m->ms = *ms;
	gfarm_mutex_init(&m->mutex, diag, MDHOST_MUTEX_DIAG);
	mdhost_validate(m);
	mdhost_set_seqnum_unknown(m);
	m->cluster = NULL;

	return (m);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost_table_rwlock
 * SLEEPS: no
 */
static struct mdhost *
mdhost_lookup_internal(const char *hostname)
{
	struct gfarm_hash_entry *entry;
	static const char diag[] = "mdhost_lookup_internal";

	mdhost_table_rwlock_rdlock(diag);
	entry = gfarm_hash_lookup(mdhost_hashtab, &hostname,
		sizeof(hostname));
	mdhost_table_rwlock_unlock(diag);
	if (entry == NULL)
		return (NULL);
	return (*(struct mdhost **)gfarm_hash_entry_data(entry));
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost_table_rwlock, abstract_host::mutex
 * SLEEPS: no
 */
struct mdhost *
mdhost_lookup(const char *hostname)
{
	struct mdhost *m = mdhost_lookup_internal(hostname);

	return (m && mdhost_is_valid(m) ? m : NULL);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost_table_rwlock -> mdhost::mutex -> abstract_host::mutex
 * SLEEPS: no
 */
struct mdhost *
mdhost_lookup_metadb_server(struct gfarm_metadb_server *ms)
{
	struct gfarm_hash_iterator it;
	struct mdhost *m, *mm = NULL;
	static const char diag[] = "mdhost_lookup_metadb_server";

	mdhost_table_rwlock_rdlock(diag);
	FOREACH_MDHOST(it) {
		m = mdhost_iterator_access(&it);
		mdhost_mutex_lock(m, diag);
		if (mdhost_is_valid(m) && &m->ms == ms) {
			mm = m;
			mdhost_mutex_unlock(m, diag);
			break;
		}
		mdhost_mutex_unlock(m, diag);
	}
	mdhost_table_rwlock_unlock(diag);
	return (mm);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost_master_mutex
 * SLEEPS: no
 */
struct mdhost *
mdhost_lookup_master(void)
{
	struct mdhost *m;
	static const char diag[] = "mdhost_lookup_master";

	mdhost_master_mutex_lock(diag);
	m = mdhost_master;
	mdhost_master_mutex_unlock(diag);
	if (m == NULL)
		gflog_notice(GFARM_MSG_1004732, "%s: no master", diag);
	return (m);
}


struct mdhost *
mdhost_lookup_self(void)
{
	return (mdhost_self);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
int
mdhost_self_is_master(void)
{
	struct mdhost *m = mdhost_lookup_self();

	if (m == NULL) {
		gflog_notice(GFARM_MSG_1004733, "self is not initialized");
		return (0);
	}
	return (mdhost_is_master(m));
}

/*
 * PREREQUISITE: nothing
 * LOCKS:
 *  - abstract_host::mutex
 *    in abstract_host_disconnect_request()
 *  - abstract_host::mutex -> peer::protocol_error_mutex
 *    in peer_record_protocol_error()
 *    which is called from abstract_host_disconnect_request()
 *  - abstract_host::mutex -> peer_closing_queue.mutex
 *    in peer_free_request()
 *    which is called from abstract_host_disconnect_request()
 *  - nothing
 *    in mdhost_unset_peer()
 *    which is called from abstract_host_peer_unset()
 *    which is called from abstract_host_disconnect_request()
 *  - nothing
 *    in abstract_host::ops::disable() == mdhost_disable()
 *    which is called from abstract_host_disconnect_request()
 *  - nothing
 *    in abstract_host::ops::disabled() == mdhost_disabled()
 *    which is called from abstract_host_disconnect_request()
 *  - peer_closing_queue.mutex
 *    in peer_del_ref()
 *    which is called from abstract_host_disconnect_request()
 *
 * NOTE: peer may be NULL.
 */
void
mdhost_disconnect_request(struct mdhost *m, struct peer *peer)
{
	static const char diag[] = "mdhost_disconnect_request";

	return (abstract_host_disconnect_request(&m->ah, peer, diag));
}

/*
 * PREREQUISITE: nothing
 * LOCKS:
 *  - mdhost_master_mutex
 *    in mdhost_lookup_master()
 *  - see LOCKS in mdhost_disconnect_request()
 *
 * NOTE: peer may be NULL.
 */
void
mdhost_master_disconnect_request(struct peer *peer)
{
	struct mdhost *m = mdhost_lookup_master();
	static const char diag[] = "mdhost_master_disconnect_request";

	if (m == NULL) {
		gflog_notice(GFARM_MSG_1004749, "%s: no master", diag);
		return;
	}
	mdhost_disconnect_request(m, peer);
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: mdhost_master_mutex, see mdhost_disconnect_request(),
 *	mdhost::mutex, mdhost_master_mutex
 * SLEEPS: no
 */
void
mdhost_set_self_as_master(void)
{
	struct mdhost *m, *s = mdhost_lookup_self();

	/* stop "force_slave" mode at first */
	gfarm_set_metadb_server_force_slave(0);

	m = mdhost_lookup_master();
	if (m == NULL) {
		gflog_error(GFARM_MSG_1003325,
		    "mdhost_set_self_as_master: no master");
		return;
	}
	mdhost_disconnect_request(m, NULL);
	mdhost_set_is_master(m, 0);
	mdhost_set_is_master(s, 1);
}

/*
 * PREREQUISITE: giant_lock, or called during initialization
 * LOCKS: mdhost_table_rwlock, mdhost::mutex -> abstract_host::mutex,
 *	abstract_host::mutex and mdhost::mutex in mdhost_new(),
 *	mdcluster_hash_mutex, mdcluster::mutex
 * SLEEPS: no
 */
gfarm_error_t
mdhost_enter_internal(struct gfarm_metadb_server *ms, struct mdhost **mpp)
{
	struct gfarm_hash_entry *entry;
	int created;
	struct mdhost *mh;
	gfarm_error_t e;
	struct gfarm_filesystem *fs = gfarm_filesystem_get_default();
	static const char diag[] = "mdhost_enter_internal";

	mh = mdhost_lookup_internal(ms->name);
	if (mh) {
		mdhost_mutex_lock(mh, diag);
		if (mdhost_is_valid(mh)) {
			mdhost_mutex_unlock(mh, diag);
			return (GFARM_ERR_ALREADY_EXISTS);
		}
		/* copy ms to mh except name */
		free(ms->name);
		ms->name = mh->ms.name;
		if (gfarm_get_metadb_replication_enabled())
			free(mh->ms.clustername);
		mdhost_validate(mh);
		mh->ms = *ms;
		gfarm_metadb_server_set_is_memory_owned_by_fs(fs, &mh->ms, 0);
		mdhost_mutex_unlock(mh, diag);
		if (mpp)
			*mpp = mh;
		return (GFARM_ERR_NO_ERROR);
	}

	mh = mdhost_new(ms);
	if (mh == NULL) {
		e = GFARM_ERR_NO_MEMORY;
		gflog_error(GFARM_MSG_1002928,
		    "mdhost_enter: mdhost_new: %s", gfarm_error_string(e));
		return (e);
	}
	if (gfarm_get_metadb_replication_enabled() &&
	    (e = mdcluster_get_or_create_by_mdhost(mh)) != GFARM_ERR_NO_ERROR) {
		gflog_error(GFARM_MSG_UNFIXED,
		    "mdhost_enter(%s): cluster %s: %s", mh->ms.name,
		    mh->ms.clustername, gfarm_error_string(e));
		free(mh);
		return (e);
	}
	mdhost_table_rwlock_wrlock(diag);
	entry = gfarm_hash_enter(mdhost_hashtab,
	    &mh->ms.name, sizeof(mh->ms.name),
	    sizeof(struct mdhost *), &created);
	if (entry == NULL) {
		mdhost_table_rwlock_unlock(diag);
		e = GFARM_ERR_NO_MEMORY;
		gflog_error(GFARM_MSG_1002930,
		    "mdhost_enter: hash entry: %s", gfarm_error_string(e));
		free(mh);
		return (e);
	}
	if (!created) {
		mdhost_table_rwlock_unlock(diag);
		gflog_debug(GFARM_MSG_1002931,
		    "Entry %s already exists", ms->name);
		free(mh);
		return (GFARM_ERR_ALREADY_EXISTS);
	}
	*(struct mdhost **)gfarm_hash_entry_data(entry) = mh;
	mdhost_table_rwlock_unlock(diag);

	if (mpp)
		*mpp = mh;
	return (GFARM_ERR_NO_ERROR);
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: see mdhost_enter_internal() and mdhost_updated()
 * SLEEPS: no
 */
gfarm_error_t
mdhost_enter(struct gfarm_metadb_server *ms, struct mdhost **mpp)
{
	gfarm_error_t e = mdhost_enter_internal(ms, mpp);

	if (e != GFARM_ERR_NO_ERROR)
		return (e);

	if ((e = mdhost_updated()) != GFARM_ERR_NO_ERROR)
		gflog_error(GFARM_MSG_UNFIXED,
		    "mdhost_enter(%s): mdhost_updated: %s",
		    ms->name, gfarm_error_string(e));
	return (e);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost_master_mutex, mdhost::mutex
 * SLEEPS: no
 */
int
mdhost_is_sync_replication(struct mdhost *mh)
{
	struct mdhost *mmh = mdhost_lookup_master();

	if (mmh == NULL)
		gflog_fatal(GFARM_MSG_1004734, "no master, abort");
	assert(mh != mmh);
	return (mdhost_eq_cluster(mh, mmh));
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost::mutex
 * SLEEPS: no
 */
int
mdhost_get_flags(struct mdhost *mh)
{
	int flags;
	static const char diag[] = "mdhost_get_flags";

	mdhost_mutex_lock(mh, diag);
	flags = mh->ms.flags;
	mdhost_mutex_unlock(mh, diag);
	return (flags);
}

/*
 * PREREQUISITE: mdhost_table_rwlock
 * LOCKS: abstract_host::mutex
 * SLEEPS: no
 */
static int
mdhost_get_count_unlocked(void)
{
	struct gfarm_hash_iterator it;
	int n = 0;

	FOREACH_MDHOST(it) {
		if (mdhost_is_valid(mdhost_iterator_access(&it)))
			++n;
	}
	return (n);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: mdhost_master_mutex,
 *	mdhost_table_rwlock -> abstract_host::mutex,
 *	mdhost_table_rwlock -> mdhost::mutex -> abstract_host::mutex
 * SLEEPS: no
 */
int
mdhost_has_async_replication_target(void)
{
	struct gfarm_hash_iterator it;
	struct mdhost *mh;
	struct mdhost *mmh = mdhost_lookup_master();
	struct mdcluster *mcluster;
	static const char diag[] = "mdhost_has_async_replication_target";
	int ret = 0;

	if (mmh == NULL)
		return (ret);
	mdhost_table_rwlock_rdlock(diag);
	if (mdhost_get_count_unlocked() == 1) {
		mdhost_table_rwlock_unlock(diag);
		return (ret);
	}
	/*
	 * do not lock other mdhosts while locking the master, since the
	 * locking order is reversed when the master changes by failover.
	 * only the pointer of the cluster is compared, as mdhost_eq_cluster()
	 */
	mcluster = mdhost_get_cluster(mmh);
	FOREACH_MDHOST(it) {
		mh = mdhost_iterator_access(&it);
		if (mh == mmh)
			continue;
		mdhost_mutex_lock(mh, diag);
		if (mdhost_is_valid(mh) && mh->cluster != mcluster) {
			mdhost_mutex_unlock(mh, diag);
			ret = 1;
			break;
		}
		mdhost_mutex_unlock(mh, diag);
	}
	mdhost_table_rwlock_unlock(diag);
	return (ret);
}

/*
 * PREREQUISITE: nothing (called from mdhost_init() during initialization)
 * LOCKS: see mdhost_enter_internal()
 * SLEEPS: no
 */
static void
mdhost_add_one(void *closure, struct gfarm_metadb_server *ms)
{
	gfarm_error_t e = mdhost_enter_internal(ms, NULL);

	if (e != GFARM_ERR_NO_ERROR)
		gflog_warning(GFARM_MSG_1002932,
		    "mdhost_add_one: %s", gfarm_error_string(e));

	/* mdhost_updated() will be called by mdhost_init() */
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: mdhost::mutex,
 *	mdhost_table_rwlock -> abstract_host::mutex,
 *	mdhost_table_rwlock -> mdhost::mutex -> abstract_host::mutex,
 *	mdhost_master_mutex, mdhost::mutex, abstract_host::mutex,
 *	and locks in mdhost_switch_to_sync_hook() ==
 *	gfmdc_peer_switch_to_sync():
 *	abstract_host::mutex -> peer_closing_queue.mutex,
 *	thread_pool::mutex, thread_jobq::mutex
 * SLEEPS: maybe (thrpool_add_job() in mdhost_switch_to_sync_hook()
 *	waits for thread_jobq::nonfull)
 *
 * the hooks must be called without mdhost::mutex, because
 * mdhost_switch_to_sync_hook() may wait for a thread of
 * journal_sync_thread_pool, which locks mdhost::mutex.  see #1259
 */
static gfarm_error_t
mdhost_update_replication_type(struct mdhost *mh,
    const char *old_clustername, const char *new_clustername)
{
	gfarm_error_t e = GFARM_ERR_NO_ERROR, e2;
	struct mdhost **to_sync_array = NULL;
	struct mdhost **to_async_array = NULL;
	int array_len, to_sync_len = 0, to_async_len = 0;
	struct gfarm_hash_iterator it;
	struct mdhost *m;
	int was_sync, is_sync, i;
	static const char diag[] = "mdhost_update_replication_type";

	if (mdhost_switch_to_sync_hook == NULL &&
	    mdhost_switch_to_async_hook == NULL)
		return (e);

	if (mdhost_is_master(mh)) {
		/*
		 * The cluster name of the master has been changed.
		 * It may cause changes of the replication types of slaves.
		 */
		mdhost_table_rwlock_rdlock(diag);
		array_len = mdhost_get_count_unlocked();
		GFARM_MALLOC_ARRAY(to_sync_array, array_len);
		if (to_sync_array == NULL) {
			mdhost_table_rwlock_unlock(diag);
			e = GFARM_ERR_NO_MEMORY;
			gflog_error(GFARM_MSG_1004225,
			    "mdhost_update_replication_type: %s",
			    gfarm_error_string(e));
			return (e);
		}
		GFARM_MALLOC_ARRAY(to_async_array, array_len);
		if (to_async_array == NULL) {
			mdhost_table_rwlock_unlock(diag);
			e = GFARM_ERR_NO_MEMORY;
			gflog_error(GFARM_MSG_1004226,
			    "mdhost_update_replication_type: %s",
			    gfarm_error_string(e));
			free(to_sync_array);
			return (e);
		}

		FOREACH_MDHOST(it) {
			m = mdhost_iterator_access(&it);
			if (m == mh)
				continue;
			mdhost_mutex_lock(m, diag);
			if (!mdhost_is_valid(m)) {
				mdhost_mutex_unlock(m, diag);
				continue;
			}
			was_sync = (strcmp(m->ms.clustername, old_clustername)
					== 0);
			is_sync = (strcmp(m->ms.clustername, new_clustername)
					== 0);
			mdhost_mutex_unlock(m, diag);
			if (!was_sync && is_sync)
				to_sync_array[to_sync_len++] = m;
			else if (was_sync && !is_sync)
				to_async_array[to_async_len++] = m;
		}
		mdhost_table_rwlock_unlock(diag);

		if (mdhost_switch_to_sync_hook != NULL) {
			for (i = 0; i < to_sync_len; i++) {
				m = to_sync_array[i];
				if (mdhost_is_valid(m)) {
					e2 = mdhost_switch_to_sync_hook(m);
					if (e == GFARM_ERR_NO_ERROR &&
					    e2 != GFARM_ERR_NO_ERROR)
						e = e2;
				}
			}
		}
		if (mdhost_switch_to_async_hook != NULL) {
			for (i = 0; i < to_async_len; i++) {
				m = to_async_array[i];
				if (mdhost_is_valid(m)) {
					e2 = mdhost_switch_to_async_hook(m);
					if (e == GFARM_ERR_NO_ERROR &&
					    e2 != GFARM_ERR_NO_ERROR)
						e = e2;
				}
			}
		}

		free(to_sync_array);
		free(to_async_array);
	} else {
		/*
		 * The cluster name of a slave is changed.
		 * Also the replication type of the slave may be changed.
		 */
		m = mdhost_lookup_master();
		if (m == NULL)
			gflog_fatal(GFARM_MSG_1004735, "no master, abort");
		mdhost_mutex_lock(m, diag);
		was_sync = (strcmp(m->ms.clustername, old_clustername) == 0);
		is_sync  = (strcmp(m->ms.clustername, new_clustername) == 0);
		mdhost_mutex_unlock(m, diag);

		if (!was_sync && is_sync &&
		    mdhost_switch_to_sync_hook != NULL) {
			if (mdhost_is_valid(mh))
				e = mdhost_switch_to_sync_hook(mh);
		} else if (was_sync && !is_sync &&
		    mdhost_switch_to_async_hook != NULL) {
			if (mdhost_is_valid(mh))
				e = mdhost_switch_to_async_hook(mh);
		}
	}

	return (e);
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: mdhost::mutex -> mdcluster::mutex,
 *	mdhost::mutex -> mdcluster_hash_mutex,
 *	and after mdhost::mutex is unlocked,
 *	mdhost::mutex (self) in mdhost_self_is_master(),
 *	see mdhost_update_replication_type()
 * SLEEPS: maybe (see mdhost_update_replication_type())
 */
static gfarm_error_t
mdhost_modify_in_cache_internal(
	struct mdhost *mh, struct gfarm_metadb_server *ms)
{
	int cluster_changed;
	gfarm_error_t e = GFARM_ERR_NO_ERROR;
	char *old_clustername = NULL;
	char *new_clustername;
	static const char diag[] = "mdhost_modify_in_cache_internal";

	mdhost_mutex_lock(mh, diag);
	cluster_changed = strcmp(mh->ms.clustername, ms->clustername) != 0;
	if (cluster_changed)
		mdcluster_remove_mdhost(mh);
	new_clustername = strdup(ms->clustername);
	if (new_clustername == NULL) {
		mdhost_mutex_unlock(mh, diag);
		e = GFARM_ERR_NO_MEMORY;
		gflog_error(GFARM_MSG_1003682,
		    "mdhost_modify_in_cache: clustername: %s",
		    gfarm_error_string(e));
		goto end;
	}
	old_clustername = mh->ms.clustername;
	mh->ms.clustername = new_clustername;
	mh->ms.port = ms->port;
	mh->ms.flags = ms->flags;

	if (cluster_changed) {
		e = mdcluster_get_or_create_by_mdhost(mh);
		mdhost_mutex_unlock(mh, diag);
		if (e != GFARM_ERR_NO_ERROR)
			goto end;
		if (mdhost_self_is_master()) {
			e = mdhost_update_replication_type(mh, old_clustername,
			    new_clustername);
		}
	} else
		mdhost_mutex_unlock(mh, diag);
end:
	free(old_clustername);
	return (e);
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: see mdhost_modify_in_cache_internal() and mdhost_updated()
 * SLEEPS: maybe (see mdhost_update_replication_type())
 */
gfarm_error_t
mdhost_modify_in_cache(struct mdhost *mh, struct gfarm_metadb_server *ms)
{
	gfarm_error_t e = mdhost_modify_in_cache_internal(mh, ms);

	if (e != GFARM_ERR_NO_ERROR)
		return (e);

	if ((e = mdhost_updated()) != GFARM_ERR_NO_ERROR)
		gflog_error(GFARM_MSG_UNFIXED,
		    "mdhost_modify_in_cache(%s): mdhost_updated: %s",
		    mdhost_get_name(mh), gfarm_error_string(e));
	return (e);
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: mdhost_table_rwlock, abstract_host::mutex in mdhost_lookup(),
 *	mdhost::mutex -> abstract_host::mutex -> peer_closing_queue.mutex,
 *	mdhost::mutex -> (see mdhost_disconnect_request()),
 *	mdhost::mutex -> peer_closing_queue.mutex,
 *	mdhost::mutex -> mdcluster::mutex,
 *	mdhost::mutex -> abstract_host::mutex,
 *	and after mdhost::mutex is unlocked, see mdhost_updated()
 * SLEEPS: no
 */
gfarm_error_t
mdhost_remove_in_cache(const char *name)
{
	struct mdhost *m;
	struct peer *peer;
	gfarm_error_t e;
	static const char diag[] = "mdhost_remove_in_cache";

	m = mdhost_lookup(name);
	if (m == NULL) {
		e = GFARM_ERR_NO_SUCH_OBJECT;
		gflog_debug(GFARM_MSG_1002933,
		    "%s: %s", gfarm_error_string(e), name);
		return (e);
	}
	mdhost_mutex_lock(m, diag);
	if ((peer = mdhost_get_peer(m)) != NULL) { /* increment refcount */
		mdhost_disconnect_request(m, peer);
		mdhost_put_peer(m, peer); /* decrement refcount */
	}
	mdcluster_remove_mdhost(m);
	mdhost_invalidate(m);
	mdhost_mutex_unlock(m, diag);

	if ((e = mdhost_updated()) != GFARM_ERR_NO_ERROR)
		gflog_error(GFARM_MSG_UNFIXED,
		    "mdhost_remove_in_cache(%s): mdhost_updated: %s",
		    name, gfarm_error_string(e));
	return (e);
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: mdhost::mutex, mdhost_master_mutex, abstract_host::mutex
 * SLEEPS: maybe (network I/O in gfp_xdr_send())
 */
static gfarm_error_t
metadb_server_reply(struct peer *peer, struct mdhost *m)
{
	struct gfarm_metadb_server tms;
	struct gfp_xdr *xdr = peer_get_conn(peer);
	struct gfarm_filesystem *fs = gfarm_filesystem_get_default();
	gfarm_error_t e;
	static const char diag[] = "metadb_server_reply";

	mdhost_mutex_lock(m, diag);
	tms = m->ms;
	tms.name = strdup(m->ms.name);
	if (m->ms.clustername)
		tms.clustername = strdup(m->ms.clustername);
	mdhost_mutex_unlock(m, diag);
	/* XXX - if tms.name == NULL, return GFARM_ERR_NO_MEMORY */
	if (!mdhost_is_master(m) && mdhost_is_sync_replication(m))
		gfarm_metadb_server_set_is_sync_replication(fs, &tms, 1);
	if (mdhost_is_up(m))
		gfarm_metadb_server_set_is_active(fs, &tms, 1);

	switch (mdhost_get_seqnum_state(m)) {
	case seqnum_state_unknown:
		gfarm_metadb_server_set_seqnum_is_unknown(fs, &tms);
		break;
	case seqnum_state_ok:
		gfarm_metadb_server_set_seqnum_is_ok(fs, &tms);
		break;
	case seqnum_state_out_of_sync:
		gfarm_metadb_server_set_seqnum_is_out_of_sync(fs, &tms);
		break;
	case seqnum_state_error:
		gfarm_metadb_server_set_seqnum_is_error(fs, &tms);
		break;
	case seqnum_state_behind:
		gfarm_metadb_server_set_seqnum_is_behind(fs, &tms);
		break;
	}

	e = gfp_xdr_send(xdr, "sisii", tms.name, tms.port,
		tms.clustername ? tms.clustername : "", tms.flags, tms.tflags);
	free(tms.name);
	free(tms.clustername);
	return (e);
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: mdhost_table_rwlock -> mdhost::mutex -> abstract_host::mutex,
 *	and after mdhost_table_rwlock is unlocked,
 *	see metadb_server_reply()
 * SLEEPS: yes (network I/O in gfm_server_put_reply() and
 *	metadb_server_reply())
 */
static gfarm_error_t
metadb_server_get0(struct peer *peer, int (*match_op)(
	struct mdhost *, void *), void *closure, const char *diag)
{
	gfarm_error_t e, e2;
	gfarm_int32_t nhosts, nmatch, i;
	struct gfarm_hash_iterator it;
	struct mdhost *mh, **match;

	mdhost_table_rwlock_rdlock(diag);
	nhosts = mdhost_get_count_unlocked();
	assert(nhosts > 0); /* self host must be exist */

	GFARM_MALLOC_ARRAY(match, nhosts);
	nmatch = 0;

	if (match == NULL) {
		e = GFARM_ERR_NO_MEMORY;
		gflog_error(GFARM_MSG_1002934,
		    "metadb_server_get: %s", gfarm_error_string(e));
	} else {
		i = 0;
		FOREACH_MDHOST(it) {
			if (i >= nhosts) /* always false due to giant_lock */
				break;
			mh = mdhost_iterator_access(&it);
			mdhost_mutex_lock(mh, diag);
			if (mdhost_is_valid(mh) && match_op(mh, closure))
				match[i++] = mh;
			mdhost_mutex_unlock(mh, diag);
		}
		nmatch = i;
		e = GFARM_ERR_NO_ERROR;
	}
	mdhost_table_rwlock_unlock(diag);
	e2 = gfm_server_put_reply(peer, diag, e, "i", nmatch);
	/* if network error doesn't happen, e2 == e here */
	if (e2 == GFARM_ERR_NO_ERROR) {
		i = 0;
		for (i = 0; i < nmatch; ++i) {
			mh = match[i];
			if ((e2 = metadb_server_reply(peer, mh))
			    != GFARM_ERR_NO_ERROR) {
				gflog_debug(GFARM_MSG_1002936,
				    "%s: metadb_server_reply: %s",
				    diag, gfarm_error_string(e));
				break;
			}
		}
	}
	free(match);

	return (e2);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: giant_lock -> see metadb_server_get0()
 * SLEEPS: yes (giant_lock, network I/O)
 */
static gfarm_error_t
metadb_server_get(struct peer *peer, int (*match_op)(
	struct mdhost *, void *), void *closure, const char *diag)
{
	gfarm_error_t e;

	if (!gfarm_get_metadb_replication_enabled()) {
		e = gfm_server_put_reply(peer, diag,
		    GFARM_ERR_OPERATION_NOT_PERMITTED, "");
		/*
		 * if network error doesn't happen,
		 * e == GFARM_ERR_OPERATION_NOT_PERMITTED here
		 */
		gflog_debug(GFARM_MSG_1002937,
		    "%s: gfm_server_put_reply: %s",
		    diag, gfarm_error_string(e));
		return (e);
	}

	giant_lock();
	e = metadb_server_get0(peer, match_op, closure, diag);
	giant_unlock();

	return (e);
}

static int
match_all(struct mdhost *mh, void *closure)
{
	return (1);
}

/*
 * PREREQUISITE: mdhost::mutex
 * LOCKS: nothing
 * SLEEPS: no
 */
static int
match_hostname(struct mdhost *mh, void *closure)
{
	return (strcmp(mdhost_get_name_unlocked(mh), (char *)closure) == 0);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: see metadb_server_get()
 * SLEEPS: yes (giant_lock, network I/O)
 */
gfarm_error_t
gfm_server_metadb_server_get(struct peer *peer, int from_client, int skip)
{
	gfarm_error_t e;
	char *name;
	static const char diag[] = "GFM_PROTO_METADB_SERVER_GET";

	if ((e = gfm_server_get_request(peer, diag, "s", &name))
	    != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1002938,
		    "%s: get_request failure: %s",
		    diag, gfarm_error_string(e));
		return (e);
	}
	if (skip) {
		e = GFARM_ERR_NO_ERROR;
		goto end;
	}
	e = metadb_server_get(peer, match_hostname, name, diag);
end:
	free(name);
	return (e);
}

#ifdef DEBUG_MDCLUSTER
static int
mdcluster_dump(struct mdcluster *c, void *closure)
{
	gflog_debug(0, "cluster=%s", mdcluster_get_name(c));
	return (1);
}
#endif

/*
 * PREREQUISITE: nothing
 * LOCKS: see metadb_server_get()
 * SLEEPS: yes (giant_lock, network I/O)
 */
gfarm_error_t
gfm_server_metadb_server_get_all(struct peer *peer, int from_client, int skip)
{
	static const char diag[] = "GFM_PROTO_METADB_SERVER_GET_ALL";

	if (skip)
		return (GFARM_ERR_NO_ERROR);
	return (metadb_server_get(peer, match_all, NULL, diag));
}

static gfarm_error_t
metadb_server_recv(struct peer *peer, struct gfarm_metadb_server *ms)
{
	gfarm_error_t e;
	static const char diag[] = "metadb_server_recv";

	if ((e = gfm_server_get_request(peer, diag, "sisi",
	    &ms->name, &ms->port, &ms->clustername, &ms->flags))
	    != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1002939,
		    "get_request failure: %s",
		    gfarm_error_string(e));
	}
	return (e);
}

static gfarm_error_t
metadb_server_verify(struct gfarm_metadb_server *ms, const char *diag)
{
	if (ms->name == NULL || strlen(ms->name) == 0) {
		gflog_debug(GFARM_MSG_1002940, "%s: name is empty",
		    diag);
		return (GFARM_ERR_INVALID_ARGUMENT);
	}
	if (strlen(ms->name) > GFARM_HOST_NAME_MAX) {
		gflog_debug(GFARM_MSG_1002941, "%s: too long hostname: %s",
		    diag, ms->name);
		return (GFARM_ERR_INVALID_ARGUMENT);
	}
	if (ms->clustername &&
	    strlen(ms->clustername) > GFARM_CLUSTER_NAME_MAX) {
		gflog_debug(GFARM_MSG_1002942,
		    "%s: %s: too long clustername: %s",
		    diag, ms->name, ms->clustername);
		return (GFARM_ERR_INVALID_ARGUMENT);
	}
	if (ms->port <= 0 || ms->port >= 65536) {
		gflog_debug(GFARM_MSG_1002943,
		    "%s: %s: invalid port number: %d",
		    diag, ms->name, ms->port);
		return (GFARM_ERR_INVALID_ARGUMENT);
	}
	return (GFARM_ERR_NO_ERROR);
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: mdhost_table_rwlock -> abstract_host::mutex,
 *	mdhost_table_rwlock -> mdhost::mutex,
 *	and after mdhost_table_rwlock is unlocked,
 *	mdhost::mutex, dbq.mutex or journal_file::mutex in db_mdhost_modify()
 * SLEEPS: yes (dbq.mutex or journal_file::mutex)
 */
static gfarm_error_t
mdhost_fix_default_master(struct mdhost *new_mmh, const char *diag)
{
	gfarm_error_t e = GFARM_ERR_NO_ERROR;
	struct gfarm_hash_iterator it;
	struct mdhost *mh, **mhs;
	int i, n;

	/*
	 * do not call db_mdhost_modify() while locking table_rwlock,
	 * since it locks the journal file, and the journal apply thread
	 * locks table_rwlock while locking the journal file.
	 * the mdhosts collected here are never freed, and giant_lock is held.
	 */
	mdhost_table_rwlock_rdlock(diag);
	n = mdhost_get_count_unlocked();
	if (n == 0) {
		mdhost_table_rwlock_unlock(diag);
		return (e);
	}
	GFARM_MALLOC_ARRAY(mhs, n);
	if (mhs == NULL) {
		mdhost_table_rwlock_unlock(diag);
		e = GFARM_ERR_NO_MEMORY;
		gflog_error(GFARM_MSG_1005880,
		    "%s: %s", diag, gfarm_error_string(e));
		return (e);
	}
	n = 0;
	FOREACH_MDHOST(it) {
		mh = mdhost_iterator_access(&it);
		if (!mdhost_is_valid(mh))
			continue;
		if (mh == new_mmh || !mdhost_is_default_master(mh))
			continue;
		mhs[n++] = mh;
	}
	mdhost_table_rwlock_unlock(diag);

	for (i = 0; i < n; i++) {
		/*
		 * clear the flag just before writing it, to keep the flag
		 * of the remaining mdhosts consistent with the database,
		 * if db_mdhost_modify() fails.
		 */
		mdhost_set_is_default_master(mhs[i], 0);
		if ((e = db_mdhost_modify(&mhs[i]->ms, 0))
		    != GFARM_ERR_NO_ERROR) {
			gflog_error(GFARM_MSG_1002944,
			    "%s: db_mdhost_modify failed: %s", diag,
			    gfarm_error_string(e));
			break;
		}
	}
	free(mhs);
	return (e);
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: mdhost_table_rwlock -> mdhost::mutex -> abstract_host::mutex,
 *	and after mdhost_table_rwlock is unlocked,
 *	locks in mdhost_update_hook_for_journal_send() ==
 *	gfmdc_journal_asyncsend_thread_wakeup():
 *	see mdhost_has_async_replication_target(),
 *	journal_sync_info.async_mutex
 * SLEEPS: no
 */
static gfarm_error_t
mdhost_updated(void)
{
	gfarm_error_t e;
	int i, n;
	struct mdhost *mh;
	struct gfarm_metadb_server **mss;
	struct gfarm_filesystem *fs;
	struct gfarm_hash_iterator it;
	static const char diag[] = "mdhost_updated";

	mdhost_table_rwlock_rdlock(diag);
	n = mdhost_get_count_unlocked();
	GFARM_MALLOC_ARRAY(mss, n);
	if (mss == NULL) {
		mdhost_table_rwlock_unlock(diag);
		e = GFARM_ERR_NO_MEMORY;
		gflog_error(GFARM_MSG_1002945,
		    "%s: %s", diag, gfarm_error_string(e));
		return (e);
	}
	i = 0;
	FOREACH_MDHOST(it) {
		mh = mdhost_iterator_access(&it);
		mdhost_mutex_lock(mh, diag);
		if (mdhost_is_valid(mh) && i < n)
			mss[i++] = &mh->ms;
		mdhost_mutex_unlock(mh, diag);
	}
	mdhost_table_rwlock_unlock(diag);
	fs = gfarm_filesystem_get_default();
	e = gfarm_filesystem_replace_metadb_server_list(fs, mss, i);
	if (e != GFARM_ERR_NO_ERROR)
		gflog_error(GFARM_MSG_1004730,
		    "%s: gfarm_filesystem_replace_metadb_server_list: %s",
		    diag, gfarm_error_string(e));
	free(mss);
	if (mdhost_update_hook_for_journal_send != NULL)
		(*mdhost_update_hook_for_journal_send)();

	return (e);
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: dbq.mutex or journal_file::mutex in db_begin(),
 *	db_mdhost_modify() and db_end(),
 *	see mdhost_fix_default_master()
 * SLEEPS: yes (dbq.mutex or journal_file::mutex)
 */
static gfarm_error_t
mdhost_db_modify_default_master(struct mdhost *mh,
	struct gfarm_metadb_server *ms, const char *diag)
{
	gfarm_error_t e;

	if ((e = db_begin(diag)) != GFARM_ERR_NO_ERROR) {
		gflog_error(GFARM_MSG_1002946, "db_begin failed: %s",
		    gfarm_error_string(e));
	} else if ((e = db_mdhost_modify(ms, 0)) != GFARM_ERR_NO_ERROR) {
		gflog_error(GFARM_MSG_1002947, "db_mdhost_modify failed: %s",
		    gfarm_error_string(e));
	} else if ((e = mdhost_fix_default_master(mh, diag))
	    != GFARM_ERR_NO_ERROR) {
		gflog_error(GFARM_MSG_1002948,
		    "mdhost_fix_default_master failed: %s",
		    gfarm_error_string(e));
	} else if ((e = db_end(diag)) != GFARM_ERR_NO_ERROR) {
		gflog_error(GFARM_MSG_1002949, "db_end failed: %s",
		    gfarm_error_string(e));
	}
	return (e);
}

/* needs giant_lock */
static int master_transformation_has_to_be_propagated = 0;

/*
 * PREREQUISITE: giant_lock
 * LOCKS: mdhost::mutex, see mdhost_db_modify_default_master()
 *	and mdhost_updated()
 * SLEEPS: yes (dbq.mutex or journal_file::mutex)
 */
void
mdhost_set_self_as_default_master(void)
{
	gfarm_error_t e;
	struct mdhost *self = mdhost_lookup_self();
	static const char diag[] = "mdhost_set_self_as_default_master";

	mdhost_set_is_default_master(self, 1);

	if (gfarm_read_only_mode()) {
		master_transformation_has_to_be_propagated = 1;
		gflog_notice(GFARM_MSG_1005149,
		    "propagating master transformation is postponed "
		    "due to read_only");
		return;
	}

	if ((e = mdhost_db_modify_default_master(self, &self->ms, diag)) !=
	    GFARM_ERR_NO_ERROR)
		;
	else if ((e = mdhost_updated()) != GFARM_ERR_NO_ERROR)
		gflog_error(GFARM_MSG_1002950, "%s: mdhost_updated: %s",
		    diag, gfarm_error_string(e));
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: see mdhost_set_self_as_default_master()
 * SLEEPS: yes (see mdhost_set_self_as_default_master())
 */
void
mdhost_read_only_disabled(void)
{
	if (master_transformation_has_to_be_propagated) {
		master_transformation_has_to_be_propagated = 0;
		mdhost_set_self_as_default_master();
		gflog_notice(GFARM_MSG_1005150,
		    "master transformation is propagated");
	}
}

/*
 * PREREQUISITE: giant_lock
 * LOCKS: nothing
 * SLEEPS: no
 */
static gfarm_error_t
metadb_server_check_write_access(struct peer *peer, int from_client,
	const char *diag)
{
	gfarm_error_t e = GFARM_ERR_NO_ERROR;
	struct user *user = peer_get_user(peer);

	if (!from_client || user == NULL || !user_is_super_admin(user)) {
		e = GFARM_ERR_OPERATION_NOT_PERMITTED;
		gflog_debug(GFARM_MSG_1002951,
		    "%s: %s", diag, gfarm_error_string(e));
	}
	return (e);
}

/*
 * PREREQUISITE: nothing
 * LOCKS: giant_lock -> see mdhost_lookup(), mdhost_enter_internal(),
 *	mdhost_fix_default_master(), mdhost_remove_in_cache() and
 *	mdhost_updated(), and dbq.mutex or journal_file::mutex
 * SLEEPS: yes (giant_lock, dbq.mutex or journal_file::mutex,
 *	network I/O)
 */
gfarm_error_t
gfm_server_metadb_server_set(struct peer *peer, int from_client, int skip)
{
	gfarm_error_t e;
	struct gfarm_metadb_server ms;
	struct mdhost *mh;
	static const char diag[] = "GFM_PROTO_METADB_SERVER_SET";

	memset(&ms, 0, sizeof(ms));
	if ((e = metadb_server_recv(peer, &ms)) != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1002952,
		    "metadb_server_recv failure: %s",
		    gfarm_error_string(e));
		return (e);
	}
	if (skip) {
		gfarm_metadb_server_free(&ms);
		return (GFARM_ERR_NO_ERROR);
	}
	if (!gfarm_get_metadb_replication_enabled()) {
		gfarm_metadb_server_free(&ms);
		return (GFARM_ERR_OPERATION_NOT_PERMITTED);
	}

	giant_lock();
	if ((e = metadb_server_check_write_access(peer, from_client, diag))
	    != GFARM_ERR_NO_ERROR) {
		/* nothing to do */
	} else if (mdhost_lookup(ms.name)) {
		gflog_debug(GFARM_MSG_1002953,
		    "mdhost already exists");
		e = GFARM_ERR_ALREADY_EXISTS;
	} else if ((e = metadb_server_verify(&ms, diag))
	    != GFARM_ERR_NO_ERROR) {
		/* nothing to do */
	} else if (gfarm_read_only_mode()) {
		gflog_debug(GFARM_MSG_1005151, "%s (%s@%s) for "
		    "name %s port %d flags 0x%x during read_only",
		    diag, peer_get_username(peer), peer_get_hostname(peer),
		    ms.name, (int)ms.port, (int)ms.flags);
		e = GFARM_ERR_READ_ONLY_FILE_SYSTEM;
	} else if ((e = mdhost_enter_internal(&ms, &mh))
	    != GFARM_ERR_NO_ERROR) {
		/* nothing to do */
	} else if (gfarm_metadb_server_is_default_master(&ms)) {
		if ((e = db_begin(diag)) != GFARM_ERR_NO_ERROR) {
			gflog_error(GFARM_MSG_1002954,
			    "db_begin failed: %s",
			    gfarm_error_string(e));
		} else if ((e = db_mdhost_add(&ms)) != GFARM_ERR_NO_ERROR) {
			gflog_error(GFARM_MSG_1002955,
			    "db_mdhost_add failed: %s",
			    gfarm_error_string(e));
		} else if ((e = mdhost_fix_default_master(mh, diag))
		    != GFARM_ERR_NO_ERROR) {
			gflog_error(GFARM_MSG_1002956,
			    "mdhost_fix_default_master failed: %s",
			    gfarm_error_string(e));
		} else if ((e = db_end(diag)) != GFARM_ERR_NO_ERROR) {
			gflog_error(GFARM_MSG_1002957,
			    "db_end failed: %s",
			    gfarm_error_string(e));
		}
		if (e != GFARM_ERR_NO_ERROR) {
			mdhost_remove_in_cache(ms.name);
			/* do not free after enter */
			ms.name = ms.clustername = NULL;
		}
	} else if ((e = db_mdhost_add(&ms)) != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1002958,
		    "db_mdhost_add failed: %s",
		    gfarm_error_string(e));
		mdhost_remove_in_cache(ms.name);
		/* do not free after enter */
		ms.name = ms.clustername = NULL;
	}

	if (e == GFARM_ERR_NO_ERROR) {
		e = mdhost_updated();
	} else {
		gflog_debug(GFARM_MSG_1002959,
		    "error occurred during process: %s",
		    gfarm_error_string(e));
		gfarm_metadb_server_free(&ms);
	}
	giant_unlock();
	return (gfm_server_put_reply(peer, diag, e, ""));
}

/*
 * PREREQUISITE: nothing
 * LOCKS: giant_lock -> see mdhost_lookup(), mdhost_is_default_master(),
 *	mdhost_modify_in_cache_internal(),
 *	mdhost_db_modify_default_master() and mdhost_updated(),
 *	and dbq.mutex or journal_file::mutex
 * SLEEPS: yes (giant_lock, dbq.mutex or journal_file::mutex,
 *	network I/O)
 */
gfarm_error_t
gfm_server_metadb_server_modify(struct peer *peer, int from_client, int skip)
{
	gfarm_error_t e;
	struct gfarm_metadb_server ms;
	struct mdhost *mh;
	int isdm;
	static const char diag[] = "GFM_PROTO_METADB_SERVER_MODIFY";

	memset(&ms, 0, sizeof(ms));
	if ((e = metadb_server_recv(peer, &ms)) != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1002960,
		    "metadb_server_recv failure: %s",
		    gfarm_error_string(e));
		return (e);
	}
	if (skip) {
		gfarm_metadb_server_free(&ms);
		return (GFARM_ERR_NO_ERROR);
	}
	if (!gfarm_get_metadb_replication_enabled()) {
		gfarm_metadb_server_free(&ms);
		return (GFARM_ERR_OPERATION_NOT_PERMITTED);
	}
	isdm = gfarm_metadb_server_is_default_master(&ms);

	giant_lock();
	if ((e = metadb_server_check_write_access(peer, from_client, diag))
	    != GFARM_ERR_NO_ERROR) {
		/* nothing to do */
	} else if ((mh = mdhost_lookup(ms.name)) == NULL) {
		gflog_debug(GFARM_MSG_1002961,
		    "mdhost not found: %s", ms.name);
		e = GFARM_ERR_NO_SUCH_OBJECT;
	} else if (mdhost_is_default_master(mh) &&
	    !gfarm_metadb_server_is_default_master(&ms)) {
		e = GFARM_ERR_OPERATION_NOT_PERMITTED;
		gflog_debug(GFARM_MSG_1002962,
		    "cannot toggle off default master flag directly: %s",
		    ms.name);
	} else if ((e = metadb_server_verify(&ms, diag))
		   != GFARM_ERR_NO_ERROR) {
		/* nothing to do */
	} else if (gfarm_read_only_mode()) {
		gflog_debug(GFARM_MSG_1005152, "%s (%s@%s) for "
		    "name %s port %d flags 0x%x during read_only",
		    diag, peer_get_username(peer), peer_get_hostname(peer),
		    ms.name, (int)ms.port, (int)ms.flags);
		e = GFARM_ERR_READ_ONLY_FILE_SYSTEM;
	} else {
		mdhost_modify_in_cache_internal(mh, &ms);
		if (isdm) {
			e = mdhost_db_modify_default_master(mh, &ms, diag);
			if (e != GFARM_ERR_NO_ERROR)
				gflog_error(GFARM_MSG_1003681,
				    "mdhost_db_modify_default_master: %s",
				    gfarm_error_string(e));
		} else {
			e = db_mdhost_modify(&ms, 0);
			if (e != GFARM_ERR_NO_ERROR)
				gflog_error(GFARM_MSG_1002963,
				    "db_mdhost_modify failed: %s",
				    gfarm_error_string(e));
		}
		if (e == GFARM_ERR_NO_ERROR)
			e = mdhost_updated();
	}
	giant_unlock();
	gfarm_metadb_server_free(&ms);
	return (gfm_server_put_reply(peer, diag, e, ""));
}

/*
 * PREREQUISITE: nothing
 * LOCKS: giant_lock -> see mdhost_lookup() and mdhost_remove_in_cache(),
 *	and dbq.mutex or journal_file::mutex
 * SLEEPS: yes (giant_lock, dbq.mutex or journal_file::mutex,
 *	network I/O)
 */
gfarm_error_t
gfm_server_metadb_server_remove(struct peer *peer, int from_client, int skip)
{
	gfarm_error_t e;
	char *name;
	struct mdhost *mh;
	static const char diag[] = "GFM_PROTO_METADB_SERVER_REMOVE";

	if ((e = gfm_server_get_request(peer, diag, "s", &name))
	    != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1002965,
		    "get_request failure: %s",
		    gfarm_error_string(e));
		return (e);
	}
	if (skip) {
		free(name);
		return (GFARM_ERR_NO_ERROR);
	}
	if (!gfarm_get_metadb_replication_enabled()) {
		free(name);
		return (GFARM_ERR_OPERATION_NOT_PERMITTED);
	}

	giant_lock();
	if ((e = metadb_server_check_write_access(peer, from_client, diag))
	    != GFARM_ERR_NO_ERROR) {
		/* nothing to do */
	} else if ((mh = mdhost_lookup(name)) == NULL) {
		e = GFARM_ERR_NO_SUCH_OBJECT;
		gflog_debug(GFARM_MSG_1002966,
		    "%s: %s: %s", diag, gfarm_error_string(e), name);
	} else if (mh == mdhost_lookup_self()) {
		e = GFARM_ERR_OPERATION_NOT_PERMITTED;
		gflog_debug(GFARM_MSG_1002967,
		    "%s: cannot remove self host", diag);
	} else if (gfarm_read_only_mode()) {
		gflog_debug(GFARM_MSG_1005153, "%s (%s@%s) for "
		    "name %s during read_only",
		    diag, peer_get_username(peer), peer_get_hostname(peer),
		    name);
		e = GFARM_ERR_READ_ONLY_FILE_SYSTEM;
	} else if ((e = mdhost_remove_in_cache(name)) != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1002968,
		    "%s: mdhost_remove_in_cache(%s) failed: %s",
		    diag, name, gfarm_error_string(e));
	} else if ((e = db_mdhost_remove(name)) != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1002969,
		    "%s: db_mdhost_remove(%s) failed: %s",
		    diag, name, gfarm_error_string(e));
	}
	giant_unlock();

	free(name);
	return (gfm_server_put_reply(peer, diag, e, ""));
}

/* no need to lock here */
void
mdhost_init(void)
{
	gfarm_error_t e;

	if (gfarm_get_metadb_replication_enabled())
		mdcluster_init();

	mdhost_hashtab =
	    gfarm_hash_table_alloc(MDHOST_HASHTAB_SIZE,
		gfarm_hash_strptr, gfarm_hash_key_equal_strptr);
	if (mdhost_hashtab == NULL)
		gflog_fatal(GFARM_MSG_1002970,
		    "mdhost_init: mdhost_hashtab: %s",
		    gfarm_error_string(GFARM_ERR_NO_MEMORY));

	if (gfarm_get_metadb_replication_enabled()) {
		e = db_mdhost_load(NULL, mdhost_add_one);
		if (e != GFARM_ERR_NO_ERROR && e != GFARM_ERR_NO_SUCH_OBJECT)
			gflog_fatal(GFARM_MSG_1002971,
			    "db_mdhost_load: %s", gfarm_error_string(e));
	}
}

void
mdhost_initial_entry(void)
{
	struct mdhost *self;
	struct gfarm_metadb_server ms;
	gfarm_error_t e;
	struct mdhost *mh;
	struct gfarm_hash_iterator it;
	struct gfarm_filesystem *fs = gfarm_filesystem_get_default();
	static const char diag[] = "mdhost_initial_entry";
	char *metadb_server_name = gfarm_ctxp->metadb_server_name;

	if ((self = mdhost_lookup(metadb_server_name)) == NULL) {
		ms.name = strdup_ck(metadb_server_name, diag);
		ms.port = gfmd_port;
		ms.clustername = strdup_ck("", diag);
		ms.flags = 0;
		ms.tflags = 0;
		gfarm_metadb_server_set_is_self(fs, &ms, 1);
		gfarm_metadb_server_set_is_master(fs, &ms, 1);
		gfarm_metadb_server_set_is_master_candidate(&ms, 1);
		gfarm_metadb_server_set_is_default_master(&ms, 1);
		if ((e = mdhost_enter_internal(&ms, &self))
		    != GFARM_ERR_NO_ERROR)
			gflog_fatal(GFARM_MSG_1002972,
			    "Failed to add self mdhost");
		else if (gfarm_get_metadb_replication_enabled()) {
			gflog_info(GFARM_MSG_1002973,
			    "mdhost '%s' not found, creating...",
			    metadb_server_name);
			if ((e = db_mdhost_add(&ms)) != GFARM_ERR_NO_ERROR)
				gflog_fatal(GFARM_MSG_1002974,
				    "Failed to add self mdhost");
		}
	}
	mdhost_self = self;
	mdhost_set_is_self(mdhost_self, 1);
	if (gfarm_get_metadb_replication_enabled()) {
		mdhost_table_rwlock_rdlock(diag);
		FOREACH_MDHOST(it) {
			mh = mdhost_iterator_access(&it);
			if (!mdhost_is_valid(mh))
				continue;
			if (mdhost_is_default_master(mh)) {
				mdhost_set_is_master(mh, 1);
				break;
			}
		}
		mdhost_table_rwlock_unlock(diag);
		if ((e = mdhost_updated()) != GFARM_ERR_NO_ERROR)
			gflog_fatal(GFARM_MSG_1002975,
			    "Failed to update mdhost: %s",
			    gfarm_error_string(e));
	}
	mdhost_activate(self);
}
