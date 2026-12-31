/*
 * $Id$
 */

#include <string.h>
#include <stdlib.h>	/* for free */

#include <unistd.h>
#include <sys/time.h>
#include <assert.h>
#include <pthread.h>

#include <openssl/evp.h>

#include <gfarm/gfarm.h>

#include "thrsubr.h"

#include "context.h"

#include "config.h"
#include "gfm_proto.h"	/* for GFARM_USE_GFS_PIO_INTERNAL_CKSUM_INFO */
#include "gfm_client.h"
#include "gfs_client.h"
#define GFARM_USE_GFS_PIO_INTERNAL_CKSUM_INFO
#include "gfs_io.h"
#include "gfs_pio.h"
#include "gfs_pio_impl.h"
#include "filesystem.h"
#include "gfs_failover.h"
#include "gfs_dir.h"
#include "gfs_misc.h"

static struct gfs_connection *
get_storage_context(struct gfs_file_section_context *vc)
{
	if (vc == NULL)
		return (NULL);
	return (vc->storage_context);
}

/*
 * failover of the connection to gfmd.  one at a time.
 * it does not touch any opened file, see file_failover().
 */
static pthread_mutex_t failover_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t failover_state_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct {
	int active;
	pthread_t thread;
	unsigned int nended;
	/* the last failover which was tried, see failover_begin() */
	struct gfarm_filesystem *last_fs;
	gfarm_error_t last_error;
	unsigned int last_nended;
} failover_state;
static const char failover_what[] = "gfmd failover";

/*
 * whether the calling thread is in failover0(), i.e. the failover thread.
 * it must not start another failover, which would wait for itself.
 */
int
gfs_pio_failover_by_self(void)
{
	static const char diag[] = "gfs_pio_failover_by_self";
	int b;

	gfarm_mutex_lock(&failover_state_mutex, diag, failover_what);
	b = failover_state.active &&
	    pthread_equal(failover_state.thread, pthread_self());
	gfarm_mutex_unlock(&failover_state_mutex, diag, failover_what);
	return (b);
}

int
gfm_client_connection_should_failover(struct gfm_connection *gfm_server,
	gfarm_error_t e)
{
#ifndef __KERNEL__	/* failover */
	if (gfm_server == NULL || !gfm_client_is_connection_error(e))
		return (0);
	return (!gfs_pio_failover_by_self());
#else /* __KERNEL__ */
	return (0);
#endif /* __KERNEL__ */
}

int
gfs_pio_should_failover(GFS_File gf, gfarm_error_t e)
{
#ifndef __KERNEL__	/* failover */
	if (gf == NULL || gfs_pio_failover_by_self())
		return (0);
	return (e == GFARM_ERR_GFMD_FAILED_OVER || gfs_pio_file_is_stale(gf));
#else /* __KERNEL__ */
	return (0);
#endif /* __KERNEL__ */
}

int
gfs_pio_should_failover_at_gfs_open(GFS_File gf, gfarm_error_t e)
{
#ifndef __KERNEL__	/* failover */
	if (gf == NULL || gfs_pio_failover_by_self())
		return (0);
	if (e == GFARM_ERR_GFMD_FAILED_OVER || gfs_pio_file_is_stale(gf))
		return (1);
	if (e == GFARM_ERR_BAD_FILE_DESCRIPTOR) {
		gflog_warning(GFARM_MSG_1005740,
		    "file %s, inode: %llu:%llu, fd %d: %s",
		    gf->url, (long long)gf->ino, (long long)gf->gen, gf->fd,
		    gfarm_error_string(e));
		return (1);
	}
	return (0);
#else /* __KERNEL__ */
	return (0);
#endif /* __KERNEL__ */
}

/*
 * the URL to open a file or a directory again, which was opened by
 * `path' through `gfm_server'.  the path which is kept at an open does
 * not have gfarm://host:port, and leads to the default filesystem.
 * the host and the port of the connection lead to its filesystem, and
 * to its cached connection.
 */
gfarm_error_t
gfs_failover_reopen_url(struct gfm_connection *gfm_server, const char *path,
	char **urlp)
{
	char *url;
	size_t size;

	if (gfarm_filesystem_get_by_connection(gfm_server) ==
	    gfarm_filesystem_get_default() || gfarm_is_url(path))
		url = strdup(path);
	else {
		size = strlen(GFARM_URL_PREFIX) + 2 +
		    strlen(gfm_client_hostname(gfm_server)) + 1 + 10 +
		    strlen(path) + 1;
		GFARM_MALLOC_ARRAY(url, size);
		if (url != NULL)
			snprintf(url, size, "%s//%s:%d%s", GFARM_URL_PREFIX,
			    gfm_client_hostname(gfm_server),
			    gfm_client_port(gfm_server), path);
	}
	if (url == NULL)
		return (GFARM_ERR_NO_MEMORY);
	*urlp = url;
	return (GFARM_ERR_NO_ERROR);
}

/*
 * the error to be reported for a file which has not been reopened by
 * a failover.  gf->error is set to the reason by file_failover(), if
 * it failed.
 */
gfarm_error_t
gfs_pio_not_reopened_error(GFS_File gf)
{
	gfarm_error_t e = gfs_pio_error_unlocked(gf);

	if (e == GFARM_ERR_NO_ERROR || e == GFARM_ERR_GFMD_FAILED_OVER ||
	    e == GFARM_ERR_BAD_FILE_DESCRIPTOR)
		e = GFARM_ERR_STALE_FILE_HANDLE;
	return (e);
}

/*
 * callers should retry their operation, if this function returns true.
 */
int
gfs_pio_failover_check_retry(GFS_File gf, gfarm_error_t *ep)
{
	gfarm_error_t e;

	if (gfs_pio_should_failover(gf, *ep)) {
		if ((e = gfs_pio_failover(gf)) != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1003962,
			    "gfs_pio_failover: %s", gfarm_error_string(e));
			*ep = e;
			return (0);
		}
		return (1); /* caller should retry */
	}
	if (gf->fd == -1 && *ep == GFARM_ERR_BAD_FILE_DESCRIPTOR) {
		/*
		 * this file has not been reopened by the previous failover.
		 * report the reason instead of the bad file descriptor.
		 */
		*ep = gfs_pio_not_reopened_error(gf);
		gflog_debug(GFARM_MSG_1005882,
		    "%s is not reopened: %s",
		    gf->url != NULL ? gf->url : "(fhopen)",
		    gfarm_error_string(*ep));
	}
	return (0); /* DO NOT touch *ep, unless the file is not reopened */
}

/*
 * for an operation which must not be done twice, e.g. a transfer to
 * a pipe or an append.  the retry in gfs_pio_failover_check_retry()
 * is done after any error while `gf' has not been reopened since
 * a failover, but the operation may have been done partly then.
 * GFARM_ERR_GFMD_FAILED_OVER means that the operation was refused
 * before anything was done, and nothing is done without a descriptor.
 */
int
gfs_pio_failover_check_retry_if_undone(GFS_File gf, gfarm_error_t *ep)
{
	if (*ep != GFARM_ERR_GFMD_FAILED_OVER && gf->fd != -1)
		return (0);
	return (gfs_pio_failover_check_retry(gf, ep));
}

/*
 * reopen `gf' in gfmd with the current connection, and follow it.
 *
 * gfmd refuses to open a file for writing with
 * GFARM_ERR_NO_FILESYSTEM_NODE, if no host which has a replica is up,
 * and that is usual right after a failover, until the gfsd reconnect
 * to the new master gfmd.  wait for them as the scheduling does.
 */
static gfarm_error_t
gfs_pio_reopen_gfm(struct gfarm_filesystem *fs, GFS_File gf)
{
	gfarm_error_t e;
	struct gfm_connection *gfm_server;
	int type, fd = -1;
	gfarm_ino_t ino;
	gfarm_uint64_t gen;
	char *real_url = NULL;
	struct timeval now, expiration_time;
	int sleep_interval = 1, sleep_max_interval = 512;

	gettimeofday(&expiration_time, NULL);
	expiration_time.tv_sec += gfarm_ctxp->no_file_system_node_timeout;
	/* gfm_server is acquired by a success */
	while ((e = gfs_pio_reopen_fd(gf, &gfm_server, &fd, &type, &real_url,
	    &ino, &gen)) == GFARM_ERR_NO_FILESYSTEM_NODE) {
		gettimeofday(&now, NULL);
		if (now.tv_sec >= expiration_time.tv_sec)
			break;
		if (sleep_interval > expiration_time.tv_sec - now.tv_sec)
			sleep_interval = expiration_time.tv_sec - now.tv_sec;
		gflog_info(GFARM_MSG_UNFIXED,
		    "%s: sleep %d sec before the reopen at a gfmd failover: "
		    "%s", gfs_pio_url(gf), sleep_interval,
		    gfarm_error_string(e));
		sleep(sleep_interval);
		if (sleep_interval < sleep_max_interval)
			sleep_interval *= 2;
	}
	if (e != GFARM_ERR_NO_ERROR) {
		free(real_url);
		/*
		 * a connection error means that the connection to gfmd
		 * is lost again.  do not give up this file, but ask
		 * the caller to retry.
		 */
		if (gfm_client_is_connection_error(e) ||
		    e == GFARM_ERR_GFMD_FAILED_OVER) {
			gflog_debug(GFARM_MSG_UNFIXED,
			    "%s: reopen on gfmd at a gfmd failover: %s",
			    gfs_pio_url(gf), gfarm_error_string(e));
			return (GFARM_ERR_GFMD_FAILED_OVER);
		}
		gflog_warning(GFARM_MSG_1003380,
		    "%s: reopen on gfmd at a gfmd failover failed: %s",
		    gfs_pio_url(gf),
		    gfarm_error_string(e));
		gf->error = e;
		return (e);
	}
	if (gfarm_filesystem_get_by_connection(gfm_server) != fs ||
	    type != GFS_DT_REG || ino != gf->ino) {
		/* the path of the file leads to another file now */
		e = GFARM_ERR_STALE_FILE_HANDLE;
		(void)gfm_close_fd(gfm_server, fd, NULL, NULL);
		gfm_client_connection_free(gfm_server);
		free(real_url);
		gf->error = e;
		gflog_warning(GFARM_MSG_1003381,
		    "%s: not reopened at a gfmd failover, "
		    "since the path leads to another file: %s",
		    gfs_pio_url(gf), gfarm_error_string(e));
		return (e);
	}
	gfm_client_connection_free(gf->gfm_server);
	gf->gfm_server = gfm_server; /* the reference is passed */
	gf->fd = fd;
	if (real_url != NULL) {
		free(gf->url);
		gf->url = real_url;
	}
	/*
	 * do not report the checksum of what this process wrote
	 * at the close.  another client may have modified the file
	 * while this process was disconnected from gfmd, and gfmd
	 * does not remember that the checksum of this descriptor
	 * is invalidated by that.
	 */
	if ((gf->mode & GFS_FILE_MODE_WRITE) != 0)
		gf->mode &= ~GFS_FILE_MODE_DIGEST_CALC;
	return (GFARM_ERR_NO_ERROR);
}

/*
 * acquire a connection to gfsd which is set to the process of
 * gf->gfm_server.  GFARM_ERR_GFMD_FAILED_OVER means that gf->gfm_server
 * is not the current connection to gfmd any more.  gf->fd is a descriptor
 * of its process, so `gf' must be reopened before the next try.
 */
gfarm_error_t
gfs_pio_gfs_connection_acquire(GFS_File gf, const char *hostname, int port,
	struct gfs_connection **gfs_serverp)
{
	gfarm_error_t e;
	struct gfm_connection *gfm_server = gf->gfm_server;

	gfm_client_connection_addref(gfm_server);
	e = gfs_client_connection_and_process_acquire(&gfm_server,
	    hostname, port, gfs_serverp, NULL);
	if (gfm_server == gf->gfm_server) {
		gfm_client_connection_delref(gfm_server);
		return (e);
	}
	/* replaced by gfs_client_gfmd_failover_at_connect() */
	gfm_client_connection_free(gfm_server);
	if (e == GFARM_ERR_NO_ERROR)
		gfs_client_connection_free(*gfs_serverp);
	return (GFARM_ERR_GFMD_FAILED_OVER);
}

/*
 * a file is stale, if it has not followed the latest connection to gfmd
 * of its filesystem: a failover made another connection, or its
 * connection was purged from the cache by an error.
 * a stale file keeps its gfm_connection and its gfs_connection, which
 * is set to the process of that gfm_connection, so that gf->fd is never
 * sent to a gfmd or a gfsd process where it means another file.
 * it is reopened by file_failover() when it is used next.
 */
int
gfs_pio_file_is_stale(GFS_File gf)
{
	struct gfm_connection *gfm_server = gf->gfm_server;

	return (gfm_client_connection_failover_count(gfm_server) <
	    gfarm_filesystem_failover_count(
	    gfarm_filesystem_get_by_connection(gfm_server)) ||
	    !gfm_client_is_connection_valid(gfm_server));
}

/* whether a failover of any filesystem is in progress.  for regress */
int
gfs_pio_failover_in_progress(void)
{
	static const char diag[] = "gfs_pio_failover_in_progress";
	int b;

	gfarm_mutex_lock(&failover_state_mutex, diag, failover_what);
	b = failover_state.active;
	gfarm_mutex_unlock(&failover_state_mutex, diag, failover_what);
	return (b);
}

/*
 * wait for the failover by another thread, and begin one.
 *
 * if a failover of `fs' failed while this thread waited for it, return
 * its error, instead of trying again at once.  otherwise the threads
 * which wait for a failover would try one after another, and the last
 * one would report the error after all of them gave up.  a thread which
 * detects the error after the failover failed tries again.
 *
 * failover_end() must be called also in the case of the error.
 */
static gfarm_error_t
failover_begin(struct gfarm_filesystem *fs)
{
	static const char diag[] = "failover_begin";
	gfarm_error_t e = GFARM_ERR_NO_ERROR;
	unsigned int nended_at_arrival;

	gfarm_mutex_lock(&failover_state_mutex, diag, failover_what);
	nended_at_arrival = failover_state.nended;
	gfarm_mutex_unlock(&failover_state_mutex, diag, failover_what);

	gfarm_mutex_lock(&failover_mutex, diag, failover_what);
	gfarm_mutex_lock(&failover_state_mutex, diag, failover_what);
	failover_state.active = 1;
	failover_state.thread = pthread_self();
	/* it has ended after the arrival, even if the count wraps around */
	if (failover_state.last_fs == fs &&
	    (int)(failover_state.last_nended - nended_at_arrival) > 0)
		e = failover_state.last_error;
	gfarm_mutex_unlock(&failover_state_mutex, diag, failover_what);
	if (e != GFARM_ERR_NO_ERROR)
		gflog_debug(GFARM_MSG_UNFIXED,
		    "the failover which this thread waited for failed: %s",
		    gfarm_error_string(e));
	return (e);
}

/* `e' is the result of the failover of `fs', if it was `tried' */
static void
failover_end(struct gfarm_filesystem *fs, gfarm_error_t e, int tried)
{
	static const char diag[] = "failover_end";

	gfarm_mutex_lock(&failover_state_mutex, diag, failover_what);
	failover_state.active = 0;
	failover_state.nended++;
	if (tried) {
		failover_state.last_fs = fs;
		failover_state.last_error = e;
		failover_state.last_nended = failover_state.nended;
	}
	gfarm_mutex_unlock(&failover_state_mutex, diag, failover_what);
	gfarm_mutex_unlock(&failover_mutex, diag, failover_what);
}

#define NUM_FAILOVER_RETRY 3

static gfarm_error_t
failover0(struct gfm_connection *gfm_server, const char *host0, int port,
	const char *user0)
{
	gfarm_error_t e;
	struct gfarm_filesystem *fs;
	struct gfm_connection *gfm_server0 = gfm_server;
	char *host = NULL, *user = NULL;
	int fc, i, ok = 0, replaced = 0, tried = 0;

	if (gfm_server != NULL)
		fs = gfarm_filesystem_get_by_connection(gfm_server);
	else {
		fs = gfarm_filesystem_get(host0, port);
		assert(fs != NULL);
	}
	if (gfs_pio_failover_by_self()) {
		e = GFARM_ERR_OPERATION_NOT_PERMITTED;
		gflog_debug(GFARM_MSG_1003964,
		    "gfmd connection failover process called "
		    "during the failover processing");
		if (gfm_server != NULL)
			gfm_client_connection_free(gfm_server);
		return (e);
	}
	if ((e = failover_begin(fs)) != GFARM_ERR_NO_ERROR)
		goto end;
	fc = gfarm_filesystem_failover_count(fs);
	if (gfm_server != NULL) {
		host0 = gfm_client_hostname(gfm_server);
		user0 = gfm_client_username(gfm_server);
		port = gfm_client_port(gfm_server);
		/*
		 * a connection is purged from the cache by an error before
		 * this function is called, by check_connection_or_purge()
		 * in gfm_client.c, which sets the detection.  a purged
		 * connection without the detection means that another
		 * thread has failed over since then.
		 */
		replaced =
		    fc > gfm_client_connection_failover_count(gfm_server) ||
		    (!gfm_client_is_connection_valid(gfm_server) &&
		    !gfarm_filesystem_failover_detected(fs));
	} else if (!gfarm_filesystem_failover_detected(fs)) {
		/* another thread has failed over while waiting */
		e = GFARM_ERR_NO_ERROR;
		goto end;
	}
	tried = 1; /* the threads which wait for this return its error */
	if ((host = strdup(host0)) == NULL || (user = strdup(user0)) == NULL) {
		e = GFARM_ERR_NO_MEMORY;
		gflog_debug(GFARM_MSG_1003388, "%s", gfarm_error_string(e));
		goto end;
	}
	/*
	 * if the connection has already been replaced by another thread,
	 * only acquire the current one.
	 */
	if (!replaced) {
		if (gfm_server != NULL)
			gfm_client_purge_from_cache(gfm_server);
		/*
		 * failover_count must be incremented before acquire
		 * connection because failover_count is set at creating new
		 * connection and we use failover_count to indicate whether
		 * or not the acquired connection is new connection.
		 */
		gfarm_filesystem_set_failover_count(fs, ++fc);
	}

	for (i = 0; i < NUM_FAILOVER_RETRY; ++i) {
		/* reconnect to gfmd */
		e = gfm_client_connection_and_process_acquire(
			host, port, user, &gfm_server);
		if (e == GFARM_ERR_EXPIRED ||
		    e == GFARM_ERR_INVALID_CREDENTIAL) {
			gflog_notice(GFARM_MSG_1004244, "%s:%d:%s: %s",
			    host, port, user, gfarm_error_string(e));
			break;
		} else if (e != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1003390,
			    "gfm_client_connection_acquire failed: %s",
			    gfarm_error_string(e));
			continue;
		}
		if (gfm_client_connection_failover_count(gfm_server) < fc) {
			/* a connection made before the failover */
			gfm_client_purge_from_cache(gfm_server);
			gfm_client_connection_free(gfm_server);
			--i;
			continue;
		}
		gfm_client_connection_free(gfm_server);
		ok = 1;
		break;
	}

	if (ok) {
		gfarm_filesystem_set_failover_detected(fs, 0);
		if (!replaced)
			gflog_notice(GFARM_MSG_1003391, "connection to "
			    "metadb server was failed over successfully");
	} else {
		gfarm_filesystem_set_failover_detected(fs, 1);
		gflog_debug(GFARM_MSG_1003392,
		    "failover failed: %s", gfarm_error_string(e));
	}
end:
	free(host);
	free(user);
	failover_end(fs, e, tried);
	if (gfm_server0 != NULL)
		gfm_client_connection_free(gfm_server0);
	return (e);
}

static gfarm_error_t
failover(struct gfm_connection *gfm_server)
{
	/*
	 * the caller may not hold a reference to gfm_server.
	 * XXX it must not be freed until this point.
	 */
	gfm_client_connection_addref(gfm_server);
	return (failover0(gfm_server, NULL, 0, NULL));
}

gfarm_error_t
gfm_client_connection_failover_pre_connect(const char *host, int port,
	const char *user)
{
	return (failover0(NULL, host, port, user));
}

/* the caller may or may not hold a reference to gfm_server, see failover() */
gfarm_error_t
gfm_client_connection_failover(struct gfm_connection *gfm_server)
{
	return (failover(gfm_server));
}

/*
 * whether `gf' was given up by a previous file_failover().
 * gf->fd is -1 also when the reopen has to be tried again.
 */
static int
gfs_file_is_given_up(GFS_File gf)
{
	gfarm_error_t e = gfs_pio_error_unlocked(gf);

	if (e == GFARM_ERR_STALE_FILE_HANDLE)
		return (1);
	return (gf->fd == -1 && e != GFARM_ERR_NO_ERROR &&
	    e != GFARM_ERR_GFMD_FAILED_OVER &&
	    !gfm_client_is_connection_error(e));
}

/*
 * move `gf' to the current connection to gfmd of its filesystem:
 * close it in the gfsd of the previous process, reopen it in gfmd,
 * and open it in the gfsd again with a connection which is set to
 * the new process.  the process of a connection to gfsd is never
 * changed, so that the other files which use the previous connections
 * are not affected.  they do the same when they are used.
 *
 * the caller must hold gf->mutex.
 */
static gfarm_error_t
file_failover(GFS_File gf)
{
	gfarm_error_t e, e_leave;
	struct gfarm_filesystem *fs =
	    gfarm_filesystem_get_by_connection(gf->gfm_server);
	struct gfs_file_section_context *vc;
	struct gfs_connection *sc, *new_sc;
	int i;

	if (gfs_file_is_given_up(gf))
		return (gfs_pio_not_reopened_error(gf));
	if (gf->fd != -1 && !gfs_pio_file_is_stale(gf))
		return (GFARM_ERR_NO_ERROR); /* already follows it */

	for (i = 0; i < NUM_FAILOVER_RETRY; i++) {
		vc = gf->view_context;
		sc = get_storage_context(vc); /* null in scheduling */
		if (gf->fd != -1) {
			/*
			 * gfsd reports what was written to gfmd by itself,
			 * even after it reconnected to gfmd.
			 */
			e_leave = sc == NULL ? GFARM_ERR_NO_ERROR :
			    (*gf->ops->view_leave)(gf);
			/* if old gfm_connection is alive, fd must be closed */
			(void)gfm_close_fd(gf->gfm_server, gf->fd, NULL, NULL);
			gf->fd = -1;
			if (e_leave != GFARM_ERR_NO_ERROR &&
			    e_leave != GFARM_ERR_GFMD_FAILED_OVER) {
				/*
				 * if the close is delayed, gfmd is
				 * read-only, and the gfsd completes
				 * the close later, see
				 * gfs_pio_view_section_close().
				 * otherwise what was written may be lost.
				 * give up the file in both cases.
				 */
				int delayed = e_leave ==
				    GFARM_ERR_CLOSE_DELAYED_BY_READ_ONLY;
				int writable =
				    (gf->mode & GFS_FILE_MODE_WRITE) != 0;

				if (writable && !delayed)
					gflog_warning(GFARM_MSG_UNFIXED,
					    "%s: close on %s before "
					    "the reopen at a gfmd failover "
					    "failed, data written to it, "
					    "if any, may be lost: %s",
					    gfs_pio_url(gf),
					    gfs_client_hostname(sc),
					    gfarm_error_string(e_leave));
				else
					gflog_debug(GFARM_MSG_UNFIXED,
					    "%s: close on %s before "
					    "the reopen at a gfmd failover: "
					    "%s", gfs_pio_url(gf),
					    gfs_client_hostname(sc),
					    gfarm_error_string(e_leave));
				if (writable || delayed) {
					gf->error = e_leave;
					return (e_leave);
				}
			}
		}
		e = gfs_pio_reopen_gfm(fs, gf);
		if (e == GFARM_ERR_NO_ERROR && sc == NULL)
			return (e);
		if (e == GFARM_ERR_NO_ERROR) {
			e = gfs_pio_gfs_connection_acquire(gf,
			    gfs_client_hostname(sc), gfs_client_port(sc),
			    &new_sc);
			if (e == GFARM_ERR_NO_ERROR) {
				vc->storage_context = new_sc;
				gfs_client_connection_free(sc);
				e = (*gf->ops->view_reopen)(gf);
				if (e == GFARM_ERR_NO_ERROR)
					return (e);
			}
			if (e != GFARM_ERR_GFMD_FAILED_OVER) {
				gflog_warning(GFARM_MSG_UNFIXED,
				    "%s: reopen on %s at a gfmd failover "
				    "failed: %s", gfs_pio_url(gf),
				    gfs_client_hostname(vc->storage_context),
				    gfarm_error_string(e));
				gf->error = e;
			}
			(void)gfm_close_fd(gf->gfm_server, gf->fd, NULL, NULL);
			gf->fd = -1;
		}
		if (e != GFARM_ERR_GFMD_FAILED_OVER)
			return (e);
		/*
		 * the connection to gfmd is lost or replaced again, or
		 * the gfsd reconnected to gfmd and refuses the process.
		 * in the last case, replace the connection to gfmd, i.e.
		 * the process, to make another connection to gfsd.
		 */
		if (!gfs_pio_file_is_stale(gf) &&
		    (e = failover(gf->gfm_server)) != GFARM_ERR_NO_ERROR)
			return (e);
		e = GFARM_ERR_GFMD_FAILED_OVER;
	}
	return (e);
}

gfarm_error_t
gfs_pio_failover(GFS_File gf)
{
	gfarm_error_t e;

	/* the caller may not hold gf->mutex.  gf->mutex is recursive. */
	gfs_pio_file_lock(gf, __func__);
	if ((e = failover(gf->gfm_server)) == GFARM_ERR_NO_ERROR)
		e = file_failover(gf);
	if (e != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1005883,
		    "gfs_pio_failover: %s (fd=%d) is not reopened: %s",
		    gf->url != NULL ? gf->url : "(fhopen)", gf->fd,
		    gfarm_error_string(e));
		gf->error = e;
	}
	gfs_pio_file_unlock(gf, __func__);
	return (e);
}

gfarm_error_t
gfm_client_rpc_with_failover(
	gfarm_error_t (*rpc_op)(struct gfm_connection **, void *),
	gfarm_error_t (*post_failover_op)(struct gfm_connection *, void *),
	void (*exit_op)(struct gfm_connection *, gfarm_error_t, void *),
	int (*must_be_warned_op)(gfarm_error_t, void *),
	void *closure)
{
	gfarm_error_t e;
	struct gfm_connection *gfm_server;
	int nretry = 1, post_nretry = 1;

retry:
	gfm_server = NULL;
	e = rpc_op(&gfm_server, closure);
	if (nretry > 0 && gfm_client_connection_should_failover(
	    gfm_server, e)) {
		if ((e = failover(gfm_server)) != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1003968,
			    "failover: %s", gfarm_error_string(e));
		} else if (post_failover_op &&
		    (e = post_failover_op(gfm_server, closure))
		    != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1003969,
			    "post_failover_op: %s", gfarm_error_string(e));
			if (gfm_client_is_connection_error(e) &&
			    post_nretry > 0) {
				/*
				 * following cases:
				 * - acquired conneciton in failover() is
				 *   created before failover().
				 * - connection error occurred after failover().
				 */
				post_nretry--;
				goto retry;
			}
		} else {
			nretry--;
			goto retry;
		}
	} else if (e != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1003970,
		    "gfm_client_rpc_with_failover: rpc_op %s",
		    gfarm_error_string(e));
		if (nretry == 0 && must_be_warned_op &&
		    must_be_warned_op(e, closure))
			gflog_warning(GFARM_MSG_1003971,
			    "error ocurred at retry for the operation after "
			    "connection to metadb server was failed over, "
			    "so the operation possibly succeeded in the server."
			    " error='%s'",
			    gfarm_error_string(e));
	}
	if (exit_op)
		exit_op(gfm_server, e, closure);

	return (e);
}

struct compound_fd_op_info {
	struct gfs_failover_file *file;
	struct gfs_failover_file_ops *ops;
	gfarm_error_t (*request_op)(struct gfm_connection *, void *);
	gfarm_error_t (*result_op)(struct gfm_connection *, void *);
	void (*cleanup_op)(struct gfm_connection *, void *);
	int (*must_be_warned_op)(gfarm_error_t, void *);
	void *closure;
};

static gfarm_error_t
compound_fd_op_rpc(struct gfm_connection **gfm_serverp, void *closure)
{
	struct compound_fd_op_info *ci = closure;

	*gfm_serverp = ci->ops->get_connection(ci->file);
	return (gfm_client_compound_fd_op(*gfm_serverp,
	    ci->ops->get_fileno(ci->file), ci->request_op, ci->result_op,
	    ci->cleanup_op, ci->closure));
}

static gfarm_error_t
compound_fd_op_post_failover(struct gfm_connection *gfm_server, void *closure)
{
	gfarm_error_t e;
	int fd, type;
	char *url;
	gfarm_ino_t ino;
	gfarm_uint64_t gen;
	struct compound_fd_op_info *ci = closure;
	void *file = ci->file;
	struct gfs_failover_file_ops *ops = ci->ops;
	const char *url0 = ops->get_url(file);
	struct gfm_seekdir_closure seek = { 0, 0 };
	struct gfarm_filesystem *fs =
	    gfarm_filesystem_get_by_connection(ops->get_connection(file));
	char *reopen_url;

	if (url0 == NULL) /* XXX - try fhopen()? */
		return (GFARM_ERR_STALE_FILE_HANDLE); /* XXX */
	if ((e = gfs_failover_reopen_url(ops->get_connection(file), url0,
	    &reopen_url)) != GFARM_ERR_NO_ERROR)
		return (e);
	/* reopen */
	e = gfm_open_fd(reopen_url, GFARM_FILE_RDONLY,
	    &gfm_server, &fd, &type, &url, &ino, &gen, NULL);
	free(reopen_url);
	if (e != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1003972,
		    "gfm_open_fd(%s) failed: %s",
		    url0, gfarm_error_string(e));
		/*
		 * any error except connection error means that the file
		 * cannot be accessed.
		 */
		return (gfm_client_is_connection_error(e) ? e :
			GFARM_ERR_STALE_FILE_HANDLE);
	}
	free(url);

	if (gfarm_filesystem_get_by_connection(gfm_server) != fs ||
	    type != ops->type || ino != ops->get_ino(file))
		e = GFARM_ERR_STALE_FILE_HANDLE;
	else if (ops->get_pos != NULL &&
	    (seek.offset = ops->get_pos(file)) != 0 &&
	    (e = gfm_client_compound_fd_op(gfm_server, fd,
	    gfm_seekdir_request, gfm_seekdir_result, NULL, &seek))
	    != GFARM_ERR_NO_ERROR) {
		/* the new descriptor is at the beginning, do not use it */
		gflog_debug(GFARM_MSG_UNFIXED,
		    "%s: seek to %lld after the reopen: %s", url0,
		    (long long)ops->get_pos(file), gfarm_error_string(e));
	} else {
		struct gfm_connection *gfm_server0 =
		    ops->get_connection(file);

		/* set new fd and connection */
		ops->set_fileno(file, fd);
		ops->set_connection(file, gfm_server);
		/* release the connection before failover */
		gfm_client_connection_free(gfm_server0);
	}

	if (e != GFARM_ERR_NO_ERROR) {
		(void)gfm_close_fd(gfm_server, fd, NULL, NULL);
		gfm_client_connection_free(gfm_server);
	}

	return (e);
}

static int
compound_fd_op_must_be_warned(gfarm_error_t e, void *closure)
{
	struct compound_fd_op_info *ci = closure;

	return (ci->must_be_warned_op ? ci->must_be_warned_op(e, ci->closure) :
	    0);
}

static gfarm_error_t
compound_fd_op(struct gfs_failover_file *file,
	struct gfs_failover_file_ops *ops,
	gfarm_error_t (*request_op)(struct gfm_connection *, void *),
	gfarm_error_t (*result_op)(struct gfm_connection *, void *),
	void (*cleanup_op)(struct gfm_connection *, void *),
	int (*must_be_warned_op)(gfarm_error_t, void *),
	void *closure)
{
	gfarm_error_t e;
	struct compound_fd_op_info ci = {
		file, ops,
		request_op, result_op, cleanup_op, must_be_warned_op,
		closure
	};

	e = gfm_client_rpc_with_failover(compound_fd_op_rpc,
	    compound_fd_op_post_failover, NULL,
	    compound_fd_op_must_be_warned, &ci);

	return (e);
}

gfarm_error_t
gfm_client_compound_fd_op_readonly(struct gfs_failover_file *file,
	struct gfs_failover_file_ops *ops,
	gfarm_error_t (*request_op)(struct gfm_connection *, void *),
	gfarm_error_t (*result_op)(struct gfm_connection *, void *),
	void (*cleanup_op)(struct gfm_connection *, void *),
	void *closure)
{
	gfarm_error_t e = compound_fd_op(file, ops, request_op, result_op,
	    cleanup_op, NULL, closure);

	if (e != GFARM_ERR_NO_ERROR)
		gflog_debug(GFARM_MSG_1003973,
		    "compound_fd_op: %s", gfarm_error_string(e));
	return (e);
}

struct compound_file_op_info {
	GFS_File gf;
	gfarm_error_t (*request_op)(struct gfm_connection *, void *);
	gfarm_error_t (*result_op)(struct gfm_connection *, void *);
	void (*cleanup_op)(struct gfm_connection *, void *);
	int (*must_be_warned_op)(gfarm_error_t, void *);
	void *closure;
};

static gfarm_error_t
compound_file_op_rpc(struct gfm_connection **gfm_serverp, void *closure)
{
	struct compound_file_op_info *ci = closure;

	*gfm_serverp = ci->gf->gfm_server;
	return (gfm_client_compound_fd_op(*gfm_serverp,
	    ci->gf->fd, ci->request_op, ci->result_op, ci->cleanup_op,
	    ci->closure));
}

static gfarm_error_t
compound_file_op_post_failover(struct gfm_connection *gfm_server,
	void *closure)
{
	struct compound_file_op_info *ci = closure;

	return (file_failover(ci->gf));
}

static int
compound_file_op_must_be_warned_op(gfarm_error_t e, void *closure)
{
	struct compound_file_op_info *ci = closure;

	return (ci->must_be_warned_op ? ci->must_be_warned_op(e, ci->closure) :
	    0);
}

static gfarm_error_t
compound_file_op(GFS_File gf,
	gfarm_error_t (*request_op)(struct gfm_connection *, void *),
	gfarm_error_t (*result_op)(struct gfm_connection *, void *),
	void (*cleanup_op)(struct gfm_connection *, void *),
	int (*must_be_warned_op)(gfarm_error_t, void *),
	void *closure)
{
	gfarm_error_t e;
	struct compound_file_op_info ci = {
		gf,
		request_op, result_op, cleanup_op, must_be_warned_op,
		closure
	};

	/*
	 * the caller may not hold gf->mutex, e.g. gfs_fstat().
	 * hold it, otherwise another thread which uses `gf' may reopen it
	 * after a failover, which replaces gf->fd and frees gf->gfm_server
	 * while this thread uses them.
	 */
	gfs_pio_file_lock(gf, __func__);
	e = gfm_client_rpc_with_failover(compound_file_op_rpc,
	    compound_file_op_post_failover,
	    NULL, compound_file_op_must_be_warned_op, &ci);
	gfs_pio_file_unlock(gf, __func__);
	return (e);
}

gfarm_error_t
gfm_client_compound_file_op_readonly(GFS_File gf,
	gfarm_error_t (*request_op)(struct gfm_connection *, void *),
	gfarm_error_t (*result_op)(struct gfm_connection *, void *),
	void (*cleanup_op)(struct gfm_connection *, void *),
	void *closure)
{
	gfarm_error_t e = compound_file_op(gf, request_op, result_op,
	    cleanup_op, NULL, closure);

	if (e != GFARM_ERR_NO_ERROR)
		gflog_debug(GFARM_MSG_1003974,
		    "compound_file_op: %s", gfarm_error_string(e));
	return (e);
}

gfarm_error_t
gfm_client_compound_file_op_modifiable(GFS_File gf,
	gfarm_error_t (*request_op)(struct gfm_connection *, void *),
	gfarm_error_t (*result_op)(struct gfm_connection *, void *),
	void (*cleanup_op)(struct gfm_connection *, void *),
	int (*must_be_warned_op)(gfarm_error_t, void *),
	void *closure)
{
	gfarm_error_t e = compound_file_op(gf, request_op, result_op,
	    cleanup_op, must_be_warned_op, closure);

	if (e != GFARM_ERR_NO_ERROR)
		gflog_debug(GFARM_MSG_1003975,
		    "compound_file_op: %s", gfarm_error_string(e));
	return (e);
}
