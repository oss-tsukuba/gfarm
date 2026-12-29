#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include <gfarm/gfarm.h>

#include "hash.h"
#include "thrsubr.h"

#include "context.h"
#include "filesystem.h"
#include "metadb_server.h"
#include "gfm_client.h"

struct gfarm_metadb_server;

struct gfarm_filesystem {
	struct gfarm_filesystem *next;
	struct gfarm_metadb_server **servers;
	int nservers, flags;

	/*
	 * detected failover but not yet recovered.
	 *
	 * gfm_connection MUST NOT be acquired without failing over
	 * (gfm_client_connection_failover_pre_connect()), when
	 * failover_detected is true.
	 *
	 * threads read and write it without a lock, as a hint.
	 * a thread which misses it detects the failover by an error.
	 */
	int failover_detected;

	/*
	 * the number of the failovers of gfm_connection.
	 * the failover thread writes it, and other threads read it without
	 * a lock to see whether their connection is stale.  a thread which
	 * reads an old value detects the failover later by an error.
	 */
	int failover_count;

	/*
	 * whether the failover processing of gfm_connection of this
	 * filesystem is in progress, and the failover thread doing it.
	 * gfarm_filesystem_in_failover_process() is true only in the
	 * failover thread.
	 */
	int in_failover_process;
	pthread_t failover_thread;

	/*
	 * the error of the last failover processing, and the number of
	 * the ended failovers in the process at its end, see
	 * failover_nended() in gfs_pio_failover.c.  written and read only
	 * by the failover thread.
	 */
	gfarm_error_t failover_error;
	unsigned int failover_error_nended;

	pthread_mutex_t mutex;
};

struct gfarm_filesystem_hash_id {
	const char *hostname;
	int port;
};

#define staticp	(gfarm_ctxp->filesystem_static)

struct gfarm_filesystem_static {
	struct gfarm_filesystem filesystems;
	struct gfarm_hash_table *ms2fs_hashtab;
	/* the failovers of all the filesystems, see failover_count */
	int failover_total;
};

#define MS2FS_HASHTAB_SIZE 17

static const char mutex_what[] = "struct gfarm_filesystem:mutex";

static void gfarm_filesystem_free(struct gfarm_filesystem *);

gfarm_error_t
gfarm_filesystem_static_init(struct gfarm_context *ctxp)
{
	struct gfarm_filesystem_static *s;

	GFARM_MALLOC(s);
	if (s == NULL)
		return (GFARM_ERR_NO_MEMORY);

	memset(&s->filesystems, 0, sizeof(s->filesystems));
	s->filesystems.next = &s->filesystems;
	s->ms2fs_hashtab = NULL;
	s->failover_total = 0;

	ctxp->filesystem_static = s;
	return (GFARM_ERR_NO_ERROR);
}

static void
gfarm_filesystem_ms2fs_hashtab_free(void)
{
	if (staticp->ms2fs_hashtab != NULL) {
		gfarm_hash_table_free(staticp->ms2fs_hashtab);
		staticp->ms2fs_hashtab = NULL;
	}
}

void
gfarm_filesystem_static_term(struct gfarm_context *ctxp)
{
	struct gfarm_filesystem_static *s = ctxp->filesystem_static;
	struct gfarm_filesystem *fs;

	if (s == NULL)
		return;

	gfarm_filesystem_ms2fs_hashtab_free();
	for (;;) {
		fs = staticp->filesystems.next;
		if (fs == &staticp->filesystems)
			break;
		gfarm_filesystem_free(fs);
		free(fs);
	}
	free(s);
}

#define GFARM_FILESYSTEM_FLAG_IS_DEFAULT	0x00000001

static int
gfarm_filesystem_hash_index(const void *key, int keylen)
{
	const struct gfarm_filesystem_hash_id *id = key;
	const char *hostname = id->hostname;

	return (gfarm_hash_casefold(hostname, strlen(hostname)) + id->port * 3);
}

static int
gfarm_filesystem_hash_equal(const void *key1, int key1len,
	const void *key2, int key2len)
{
	const struct gfarm_filesystem_hash_id *id1 = key1;
	const struct gfarm_filesystem_hash_id *id2 = key2;

	return (strcasecmp(id1->hostname, id2->hostname) == 0 &&
	    id1->port == id2->port);
}

gfarm_error_t
gfarm_filesystem_new(struct gfarm_filesystem **fsp)
{
	gfarm_error_t e;
	struct gfarm_filesystem *fs;
	static const char diag[] = "gfarm_filesystem_new";

	GFARM_MALLOC(fs);
	if (fs == NULL) {
		e = GFARM_ERR_NO_MEMORY;
		gflog_debug(GFARM_MSG_1002567,
		    "%s", gfarm_error_string(e));
		return (e);
	}
	fs->next = staticp->filesystems.next;
	fs->servers = NULL;
	fs->nservers = 0;
	fs->flags = 0;
	fs->failover_detected = 0;
	fs->failover_count = 0;
	fs->in_failover_process = 0;
	fs->failover_error = GFARM_ERR_NO_ERROR;
	fs->failover_error_nended = 0;

	gfarm_mutex_init(&fs->mutex, diag, mutex_what);

	staticp->filesystems.next = fs;
	*fsp = fs;
	return (GFARM_ERR_NO_ERROR);
}

static void
gfarm_filesystem_free(struct gfarm_filesystem *fs)
{
	int i;
	struct gfarm_metadb_server *ms;
	struct gfarm_filesystem *p;
	static const char diag[] = "gfarm_filesystem_free";

	for (i = 0; i < fs->nservers; ++i) {
		ms = fs->servers[i];
		gfarm_metadb_server_free(ms);
		free(ms);
	}
	free(fs->servers);

	for (p = &staticp->filesystems; p->next != &staticp->filesystems;
	     p = p->next) {
		if (p->next == fs) {
			p->next = fs->next;
			break;
		}
	}

	gfarm_mutex_destroy(&fs->mutex, diag, mutex_what);
}

static gfarm_error_t
gfarm_filesystem_ms2fs_hash_alloc(void)
{
	if (staticp->ms2fs_hashtab != NULL)
		return (GFARM_ERR_NO_ERROR);

	staticp->ms2fs_hashtab = gfarm_hash_table_alloc(MS2FS_HASHTAB_SIZE,
	    gfarm_filesystem_hash_index, gfarm_filesystem_hash_equal);
	if (staticp->ms2fs_hashtab == NULL) {
		return (GFARM_ERR_NO_MEMORY);
	}
	return (GFARM_ERR_NO_ERROR);
}

static gfarm_error_t
gfarm_filesystem_hash_enter(struct gfarm_filesystem *fs,
	struct gfarm_metadb_server *ms)
{
	int created;
	struct gfarm_hash_entry *entry;
	struct gfarm_filesystem **fsp;
	struct gfarm_filesystem_hash_id id;
	static const char diag[] = "gfarm_filesystem_hash_enter";

	id.hostname = gfarm_metadb_server_get_name(ms);
	id.port = gfarm_metadb_server_get_port(ms);
	entry = gfarm_hash_enter(staticp->ms2fs_hashtab, &id, sizeof(id),
	    sizeof(fs), &created);
	if (entry == NULL) {
		gflog_debug(GFARM_MSG_1002569,
		    "%s", gfarm_error_string(GFARM_ERR_NO_MEMORY));
		return (GFARM_ERR_NO_MEMORY);
	}
	if (!created) {
		gflog_debug(GFARM_MSG_1004729,
		    "%s: duplicate host: %s", diag, id.hostname);
		return (GFARM_ERR_INVALID_ARGUMENT);
	}
	/* memory owner of hostname is gfarm_metadb_server */
	fsp = gfarm_hash_entry_data(entry);
	*fsp = fs;
	return (GFARM_ERR_NO_ERROR);
}

static void
gfarm_filesystem_hash_purge(struct gfarm_filesystem *fs,
	struct gfarm_metadb_server *ms)
{
	struct gfarm_filesystem_hash_id id;
	int r;

	id.hostname = gfarm_metadb_server_get_name(ms);
	id.port = gfarm_metadb_server_get_port(ms);
	r = gfarm_hash_purge(staticp->ms2fs_hashtab, &id, sizeof(id));
	assert(r);
	(void)r;
}

void
gfarm_filesystem_set_default(struct gfarm_filesystem *fs)
{
	fs->flags |= GFARM_FILESYSTEM_FLAG_IS_DEFAULT;
}

static int
gfarm_filesystem_is_default(struct gfarm_filesystem *fs)
{
	return ((fs->flags & GFARM_FILESYSTEM_FLAG_IS_DEFAULT) != 0);
}

struct gfarm_filesystem *
gfarm_filesystem_get_default(void)
{
	struct gfarm_filesystem *fs = staticp->filesystems.next;

	for (; fs != &staticp->filesystems; fs = fs->next) {
		if (gfarm_filesystem_is_default(fs))
			return (fs);
	}
	return (NULL);
}

struct gfarm_filesystem*
gfarm_filesystem_get(const char *hostname, int port)
{
	struct gfarm_filesystem_hash_id id;
	struct gfarm_hash_entry *entry;

	if (staticp->ms2fs_hashtab == NULL)
		return (NULL);
	id.hostname = (char *)hostname; /* UNCONST */
	id.port = port;
	entry = gfarm_hash_lookup(staticp->ms2fs_hashtab, &id, sizeof(id));
	return (entry ?
	    *(struct gfarm_filesystem **)gfarm_hash_entry_data(entry) : NULL);
}

struct gfarm_filesystem*
gfarm_filesystem_get_by_connection(struct gfm_connection *gfm_server)
{
	return (gfarm_filesystem_get(gfm_client_hostname(gfm_server),
	    gfm_client_port(gfm_server)));
}

void
gfarm_filesystem_lock(struct gfarm_filesystem *fs, const char *diag)
{
	gfarm_mutex_lock(&fs->mutex, diag, mutex_what);
}

void gfarm_filesystem_unlock(struct gfarm_filesystem *fs, const char *diag)
{
	gfarm_mutex_unlock(&fs->mutex, diag, mutex_what);
}

static gfarm_error_t
gfarm_filesystem_update_metadb_server_list(struct gfarm_filesystem *fs,
	struct gfarm_metadb_server **metadb_servers, int n,
	int do_purge)
{
	gfarm_error_t e;
	int i;
	struct gfarm_metadb_server *ms, **servers;
	static const char diag[] =
	    "gfarm_filesystem_update_metadb_server_list";

	GFARM_MALLOC_ARRAY(servers, sizeof(void *) * n);
	if (servers == NULL) {
		gflog_debug(GFARM_MSG_1002570,
		    "%s", gfarm_error_string(GFARM_ERR_NO_MEMORY));
		return (GFARM_ERR_NO_MEMORY);
	}
	if ((e = gfarm_filesystem_ms2fs_hash_alloc()) != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1002568, "%s", gfarm_error_string(e));
		free(servers);
		return (e);
	}

	gfarm_filesystem_lock(fs, diag);

	for (i = 0; i < fs->nservers; ++i) {
		gfarm_metadb_server_set_is_removed_unlocked(fs->servers[i], 1);
		if (do_purge)
			gfarm_filesystem_hash_purge(fs, fs->servers[i]);
	}
	for (i = 0; i < n; ++i)
		gfarm_metadb_server_set_is_removed_unlocked(
		    metadb_servers[i], 0);
	for (i = 0; i < fs->nservers; ++i) {
		ms = fs->servers[i];
		if (gfarm_metadb_server_is_removed_unlocked(ms)) {
			if (gfarm_metadb_server_is_memory_owned_by_fs_unlocked(
			    ms)) {
				gfarm_metadb_server_free(ms);
				free(ms);
			}
		}
	}
	free(fs->servers);
	fs->servers = NULL;
	fs->nservers = 0;

	memcpy(servers, metadb_servers, sizeof(void *) * n);
	fs->servers = servers;
	fs->nservers = n;

	for (i = 0; i < n; ++i) {
		if ((e = gfarm_filesystem_hash_enter(fs, servers[i])) !=
		    GFARM_ERR_NO_ERROR)
			break;
	}

	gfarm_filesystem_unlock(fs, diag);

	return (e);
}

gfarm_error_t
gfarm_filesystem_set_metadb_server_list(struct gfarm_filesystem *fs,
	struct gfarm_metadb_server **metadb_servers, int n)
{
	return (gfarm_filesystem_update_metadb_server_list(
	    fs, metadb_servers, n, 1));
}

gfarm_error_t
gfarm_filesystem_replace_metadb_server_list(struct gfarm_filesystem *fs,
	struct gfarm_metadb_server **metadb_servers, int n)
{
	/*
	 * we cannot call gfarm_filesystem_hash_purge() by each fs->servers[i],
	 * because gfarm_metadb_server_get_port(fs->servers[i]) may be
	 * already broken by "gfmdhost -m -p <port>",
	 * when this is called from mdhost_updated() in gfmd.
	 */
	gfarm_filesystem_ms2fs_hashtab_free();

	/* do_purge == false due to the reason above */
	return (gfarm_filesystem_update_metadb_server_list(
	    fs, metadb_servers, n, 0));
}

gfarm_error_t
gfarm_filesystem_add(const char *hostname, int port,
	struct gfarm_filesystem **fsp)
{
	gfarm_error_t e;
	char *host = NULL;
	struct gfarm_metadb_server *ms = NULL, *mss[1];
	struct gfarm_filesystem *fs = gfarm_filesystem_get(hostname, port);

	if (fs != NULL)
		return (GFARM_ERR_NO_ERROR);

	host = strdup(hostname);
	if (host == NULL) {
		e = GFARM_ERR_NO_MEMORY;
		gflog_debug(GFARM_MSG_1003873,
		    "%s", gfarm_error_string(e));
		return (e);
	}
	if ((e = gfarm_metadb_server_new(&ms, host, port))
	    != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1003874,
		    "%s", gfarm_error_string(e));
		goto error;
	}
	if ((e = gfarm_filesystem_new(&fs)) != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1003875,
		    "%s", gfarm_error_string(e));
		goto error;
	}

	mss[0] = ms;
	if ((e = gfarm_filesystem_set_metadb_server_list(fs, mss, 1))
	    != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1003876,
		    "%s", gfarm_error_string(e));
		goto error;
	}

	*fsp = fs;
	return (GFARM_ERR_NO_ERROR);

error:
	if (fs != NULL) {
		gfarm_filesystem_free(fs);
		free(fs);
	} else if (ms != NULL) {
		gfarm_metadb_server_free(ms);
		free(ms);
	} else if (host != NULL)
		free(host);
	return (e);
}

struct gfarm_metadb_server**
gfarm_filesystem_get_metadb_server_list(struct gfarm_filesystem *fs, int *np)
{
	*np = fs->nservers;
	return (fs->servers);
}

struct gfarm_metadb_server*
gfarm_filesystem_get_metadb_server_first(struct gfarm_filesystem *fs)
{
	assert(fs->nservers > 0);
	return (fs->servers[0]);
}

/*
 * the fields read without a lock, see their comments above.
 *
 * without the atomic builtins, they are read and written as plain ints.
 * it is a data race in the C standard then, but an aligned int is not
 * torn by the CPUs, and the callers in other files read them by
 * a function call, so a compiler cannot keep them in a register.
 * a mutex would not change the behavior: a value read under a mutex
 * may become old right after the unlock as well, and a thread which
 * uses an old value detects the failover by an error, as with
 * the atomic builtins.
 * the exception is failover_total: the order which LOAD_ORDERED and
 * STORE_ORDERED promise is not guaranteed without the atomic builtins.
 */
#ifdef HAVE_ATOMIC_LOAD_STORE
#define LOAD_UNLOCKED(p)	GFARM_LOAD_RELAXED(p)
#define STORE_UNLOCKED(p, v)	GFARM_STORE_RELAXED(p, v)
/* what is stored before STORE_ORDERED is seen after LOAD_ORDERED */
#define LOAD_ORDERED(p)		__atomic_load_n((p), __ATOMIC_SEQ_CST)
#define STORE_ORDERED(p, v)	__atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#else
#define LOAD_UNLOCKED(p)	(*(p))
#define STORE_UNLOCKED(p, v)	(*(p) = (v))
#define LOAD_ORDERED(p)		(*(p))
#define STORE_ORDERED(p, v)	(*(p) = (v))
#endif

int
gfarm_filesystem_failover_detected(struct gfarm_filesystem *fs)
{
	return (fs != NULL ? LOAD_UNLOCKED(&fs->failover_detected) : 0);
}

void
gfarm_filesystem_set_failover_detected(struct gfarm_filesystem *fs,
	int detected)
{
	STORE_UNLOCKED(&fs->failover_detected, detected);
}

int
gfarm_filesystem_failover_count(struct gfarm_filesystem *fs)
{
	return (fs != NULL ? LOAD_UNLOCKED(&fs->failover_count) : 0);
}

void
gfarm_filesystem_set_failover_count(struct gfarm_filesystem *fs, int count)
{
	STORE_UNLOCKED(&fs->failover_count, count);
	gfarm_filesystem_failover_total_increment();
}

/*
 * changes whenever an opened file may have become stale, i.e. whenever
 * the failover count of any filesystem changes, or a connection to gfmd
 * is purged from the cache.
 * this is for a path which cannot afford to look up the filesystem.
 */
int
gfarm_filesystem_failover_total(void)
{
	return (LOAD_ORDERED(&staticp->failover_total));
}

/*
 * this must be called after the change which makes a file stale,
 * and in that order also for the threads which read them without
 * a lock: one which reads the new total must see the change.
 * any thread may call this, so the increment is done under a mutex,
 * not to lose one.
 */
void
gfarm_filesystem_failover_total_increment(void)
{
	static pthread_mutex_t mutex = GFARM_MUTEX_INITIALIZER(mutex);
	static const char diag[] = "gfarm_filesystem_failover_total_increment";
	static const char what[] = "failover_total";

	gfarm_mutex_lock(&mutex, diag, what);
	STORE_ORDERED(&staticp->failover_total,
	    LOAD_UNLOCKED(&staticp->failover_total) + 1);
	gfarm_mutex_unlock(&mutex, diag, what);
}

gfarm_error_t
gfarm_filesystem_failover_error(struct gfarm_filesystem *fs,
	unsigned int *nendedp)
{
	*nendedp = fs->failover_error_nended;
	return (fs->failover_error);
}

void
gfarm_filesystem_set_failover_error(struct gfarm_filesystem *fs,
	gfarm_error_t e, unsigned int nended)
{
	fs->failover_error = e;
	fs->failover_error_nended = nended;
}

/* whether the calling thread is the failover thread of this filesystem */
int
gfarm_filesystem_in_failover_process(struct gfarm_filesystem *fs)
{
	static const char diag[] = "gfarm_filesystem_in_failover_process";
	int b;

	if (fs == NULL)
		return (0);
	gfarm_filesystem_lock(fs, diag);
	b = fs->in_failover_process &&
	    pthread_equal(fs->failover_thread, pthread_self());
	gfarm_filesystem_unlock(fs, diag);
	return (b);
}

void
gfarm_filesystem_set_in_failover_process(struct gfarm_filesystem *fs, int b)
{
	static const char diag[] = "gfarm_filesystem_set_in_failover_process";

	gfarm_filesystem_lock(fs, diag);
	fs->in_failover_process = b;
	if (b)
		fs->failover_thread = pthread_self();
	gfarm_filesystem_unlock(fs, diag);
}
