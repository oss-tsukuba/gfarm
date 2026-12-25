/*
 * $Id$
 */

#include <string.h>
#include <stdlib.h>	/* for free */

#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <fcntl.h>
#include <errno.h>
#include <assert.h>

#include <openssl/evp.h>

#include <gfarm/gfarm.h>

#include "queue.h"	/* gfs_pio_impl.h */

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
#include "gfs_file_list.h"
#include "gfs_misc.h"

static struct gfs_connection *
get_storage_context(struct gfs_file_section_context *vc)
{
	if (vc == NULL)
		return (NULL);
	return (vc->storage_context);
}

int
gfm_client_connection_should_failover(struct gfm_connection *gfm_server,
	gfarm_error_t e)
{
#ifndef __KERNEL__	/* failover */
	struct gfarm_filesystem *fs;

	if (gfm_server == NULL || !gfm_client_is_connection_error(e))
		return (0);
	fs = gfarm_filesystem_get_by_connection(gfm_server);
	return (!gfarm_filesystem_in_failover_process(fs));
#else /* __KERNEL__ */
	return (0);
#endif /* __KERNEL__ */
}

int
gfs_pio_should_failover(GFS_File gf, gfarm_error_t e)
{
#ifndef __KERNEL__	/* failover */
	struct gfarm_filesystem *fs;

	if (gf == NULL)
		return (0);
	fs = gfarm_filesystem_get_by_connection(gfs_pio_metadb(gf));
	if (gfarm_filesystem_in_failover_process(fs))
		return (0);
	return (gfarm_filesystem_failover_detected(fs) ||
	    e == GFARM_ERR_GFMD_FAILED_OVER);
#else /* __KERNEL__ */
	return (0);
#endif /* __KERNEL__ */
}

int
gfs_pio_should_failover_at_gfs_open(GFS_File gf, gfarm_error_t e)
{
#ifndef __KERNEL__	/* failover */
	struct gfarm_filesystem *fs;

	fs = gfarm_filesystem_get_by_connection(gfs_pio_metadb(gf));
	if (gfarm_filesystem_in_failover_process(fs))
		return (0);
	if (gfarm_filesystem_failover_detected(fs) ||
	    e == GFARM_ERR_GFMD_FAILED_OVER)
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
 * the error to be reported for a file which has not been reopened by
 * a failover.  gf->error is set to the reason by gfs_pio_reopen(), if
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

static gfarm_error_t
gfs_pio_reopen(struct gfarm_filesystem *fs, GFS_File gf)
{
	gfarm_error_t e;
	struct gfm_connection *gfm_server;
	int type, fd = -1;
	gfarm_ino_t ino;
	gfarm_uint64_t gen;
	char *real_url = NULL;

	/* avoid failover in gfm_open_fd() */
	gfarm_filesystem_set_failover_detected(fs, 0);

	/* increment ref count of gfm_server */
	if ((e = gfs_pio_reopen_fd(gf, &gfm_server, &fd, &type, &real_url,
	    &ino, &gen)) != GFARM_ERR_NO_ERROR) {
		gflog_warning(GFARM_MSG_1003380,
		    "WARNING: reopen operation on file descriptor for URL (%s)"
		    " failed: %s",
		    gfs_pio_url(gf),
		    gfarm_error_string(e));
		free(real_url);
		/*
		 * keep the reason to report it instead of the bad file
		 * descriptor, see gfs_pio_not_reopened_error().
		 * GFARM_ERR_GFMD_FAILED_OVER is not kept, since the file
		 * will be reopened by the retry.
		 *
		 * a connection error means that the connection to gfmd
		 * which this failover made is lost again.  do not give up
		 * this file, but ask the caller to retry the failover.
		 */
		if (gfm_client_is_connection_error(e))
			e = GFARM_ERR_GFMD_FAILED_OVER;
		if (e != GFARM_ERR_GFMD_FAILED_OVER)
			gf->error = e;
		return (e);
	} else if (gfm_server != gf->gfm_server &&
	    gfarm_filesystem_get_by_connection(gfm_server) == fs &&
	    !gfm_client_is_connection_valid(gf->gfm_server)) {
		/*
		 * the connection to gfmd which this failover made is lost
		 * again, e.g. by another thread which uses a path, and
		 * gfm_open_fd() made another connection.  the file is not
		 * stale.  retry the failover with the new connection.
		 *
		 * if the connection of this failover is still valid, or
		 * the new one is of another filesystem, the path of
		 * the file leads to another gfmd now, e.g. by a symbolic
		 * link.  the file is stale then, see below.  a retry
		 * would get the same connection again, and the failover
		 * would fail for all the files.
		 */
		gflog_debug(GFARM_MSG_UNFIXED,
		    "gfs_pio_reopen(%s): reconnected to gfmd during the "
		    "failover", gfs_pio_url(gf));
		(void)gfm_close_fd(gfm_server, fd, NULL, NULL);
		e = GFARM_ERR_GFMD_FAILED_OVER;
	} else if (gfm_server != gf->gfm_server ||
	    type != GFS_DT_REG || ino != gf->ino) {
		e = GFARM_ERR_STALE_FILE_HANDLE;
	} else {
		gf->fd = fd;
		/* storage_context is null in scheduling */
		if (get_storage_context(gf->view_context) != NULL) {
			e = (*gf->ops->view_reopen)(gf);
			if (e != GFARM_ERR_NO_ERROR)
				gflog_debug(GFARM_MSG_1005820,
				    "gfs_pio_reopen(fd=%d): view_reopen: %s",
				    gf->fd, gfarm_error_string(e));
		}
	}

	if (e == GFARM_ERR_NO_ERROR) {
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
	} else if (e == GFARM_ERR_GFMD_FAILED_OVER) {
		/* i.e. (*gf->ops->view_reopen)(gf) returned this error */
		if (real_url != NULL) {
			free(gf->url);
			gf->url = real_url;
		}
	} else {
		if (real_url != NULL) {
			free(real_url);
		}
		if (fd != -1)
			(void)gfm_close_fd(gfm_server, fd, NULL, NULL);
		gf->fd = -1;
		gf->error = e;
		gflog_warning(GFARM_MSG_1003381,
		    "WARNING: reopen operation on pio for URL (%s) failed: %s",
		    gf->url,
		    gfarm_error_string(e));
	}
	/* decrement ref count of gfm_server. then we'll use gf->gfm_server */
	gfm_client_connection_free(gfm_server);

	return (e);
}

struct reset_and_reopen_info {
	struct gfm_connection *gfm_server;
	int must_retry;
};

static int
gfsd_must_be_reset(struct gfs_connection *sc,
	struct gfm_connection *gfm_server, int fc)
{
	/*
	 * the failover count is not enough to tell whether the reset is
	 * necessary.  if the connection to gfmd is replaced at a retry of
	 * this failover, the count is the same, but the gfsd is still set
	 * to the process of the previous connection, and it rejects
	 * the descriptors of the new process.
	 */
	return (fc > gfs_client_connection_failover_count(sc) ||
	    !gfarm_client_process_is_set(sc, gfm_server));
}

/*
 * decide whether `gf' must be reopened at this try of the failover,
 * before any gfsd is reset at this try.
 *
 * a file reopened by a previous try of this failover, i.e.
 * reset_and_reopen_all() is retried because reopening another file
 * failed, is not reopened again.  otherwise the descriptor which gfsd
 * opened at the previous try remains opened, because
 * gfarm_client_process_reset() is not called again for
 * the gfs_connection, and gfsd keeps the replica opened even after
 * this file is closed and removed.
 *
 * but if the gfsd is going to be reset at this try, e.g. because
 * reopening another file on the same gfsd failed, the file must be
 * reopened again, since the reset closes all the descriptors of
 * the gfsd.  this must be decided for all the files before the reset:
 * after the reset by the first file on the gfsd, the gfs_connection
 * looks fine for the other files on it.
 */
static int
mark_reopened(GFS_File gf, void *closure)
{
	struct reset_and_reopen_info *ri = closure;
	struct gfm_connection *gfm_server = ri->gfm_server;
	struct gfs_connection *sc = get_storage_context(gf->view_context);
	int fc = gfarm_filesystem_failover_count(
	    gfarm_filesystem_get_by_connection(gfm_server));

	gf->failover_reopened = gf->gfm_server == gfm_server &&
	    gf->fd != -1 &&
	    (sc == NULL || !gfsd_must_be_reset(sc, gfm_server, fc));
	return (1);
}

/*
 * invalidate the local fd of a file which is not reopened by this
 * failover, although the failover itself may succeed.
 * see gfs_pio_local_storage_revoke() for the reason.
 */
static void
revoke_if_not_reopened(GFS_File gf)
{
	if (gf->fd == -1 && get_storage_context(gf->view_context) != NULL)
		(*gf->ops->view_revoke)(gf);
}

static int
reset_and_reopen(GFS_File gf, void *closure)
{
	gfarm_error_t e = GFARM_ERR_NO_ERROR;
	struct reset_and_reopen_info *ri = closure;
	struct gfm_connection *gfm_server = ri->gfm_server;
	struct gfm_connection *gfm_server1;
	struct gfs_connection *sc;
	struct gfarm_filesystem *fs =
	    gfarm_filesystem_get_by_connection(gfm_server);
	int fc = gfarm_filesystem_failover_count(fs);

	if ((e = gfm_client_connection_acquire(gfm_client_hostname(gfm_server),
	    gfm_client_port(gfm_server), gfm_client_username(gfm_server),
	    &gfm_server1)) != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1003383,
		    "gfm_client_connection_acquire: %s",
		    gfarm_error_string(e));
		/*
		 * gf is not reopened, and gf->gfm_server and gf->fd are
		 * still stale.  do not regard this failover as succeeded.
		 * do not set gf->error here, because it remains even if
		 * gf is reopened by the retry, and makes reading gf fail.
		 */
		ri->must_retry = 1;
		return (0);
	}

	if (gfm_server != gfm_server1) {
		gfm_client_connection_free(gfm_server1);
		gflog_debug(GFARM_MSG_1003384,
		    "reconnected to other gfmd or gfmd restarted");
		ri->must_retry = 1;
		return (0);
	}

	if (gf->failover_reopened) {
		/* reopened by a previous try, see mark_reopened() */
		gfm_client_connection_free(gfm_server1);
		gflog_debug(GFARM_MSG_1005898,
		    "%s: fd %d is already reopened",
		    gf->url != NULL ? gf->url : "(fhopen)", gf->fd);
		return (1);
	}

	/* if old gfm_connection is alive, fd must be closed */
	if (gf->fd != -1)
		(void)gfm_close_fd(gf->gfm_server, gf->fd, NULL, NULL);
	gf->fd = -1;
	gfm_client_connection_free(gf->gfm_server);
	/* ref count of gfm_server is incremented above */
	gf->gfm_server = gfm_server;

	if ((sc = get_storage_context(gf->view_context)) != NULL) {
		/*
		 * pid will be 0 if gfarm_client_process_reset() resulted
		 * in failure at reset_and_reopen() previously called with
		 * the same gfs_connection.
		 */
		if (gfs_client_pid(sc) == 0) {
			gf->error = GFARM_ERR_CONNECTION_ABORTED;
			gflog_debug(GFARM_MSG_1003385,
			    "%s", gfarm_error_string(gf->error));
			revoke_if_not_reopened(gf);
			return (1);
		}

		/* reset pid */
		if (gfsd_must_be_reset(sc, gfm_server, fc)) {
			gfs_client_connection_set_failover_count(sc, fc);
			/*
			 * gfs_file just in scheduling is not related to
			 * gfs_server.
			 * In that case, gfarm_client_process_reset() is
			 * called in gfs_pio_open_section().
			 *
			 * all fd will be closed in gfsd by
			 * gfarm_client_process_reset().
			 */
			e = gfarm_client_process_reset(sc, gfm_server);
			if (e != GFARM_ERR_NO_ERROR) {
				gf->error = e;
				gflog_debug(GFARM_MSG_1003386,
				    "gfarm_client_process_reset: %s",
				    gfarm_error_string(e));
				revoke_if_not_reopened(gf);
				return (1);
			}
		}
	}

	/* reopen file */
	if (gfs_pio_error_unlocked(gf) != GFARM_ERR_STALE_FILE_HANDLE &&
	    (e = gfs_pio_reopen(fs, gf)) != GFARM_ERR_NO_ERROR) {
		if (e == GFARM_ERR_GFMD_FAILED_OVER) {
			gflog_debug(GFARM_MSG_1005821,
			    "gfs_pio_reopen(url=%s): %s",
			    gf->url, gfarm_error_string(e));
			/*
			 * gfsd reconnected to gfmd after
			 * gfarm_client_process_reset() above, and it
			 * rejects any fd until the process is reset again.
			 * make the failover_count of the gfs_connection
			 * stale, to call gfarm_client_process_reset()
			 * at the next retry.
			 */
			if (sc != NULL &&
			    gfs_client_connection_failover_count(sc) >= fc)
				gfs_client_connection_set_failover_count(
				    sc, fc - 1);
			/*
			 * gfmd may have opened the descriptor, but gfsd has
			 * not.  close it to tell the next retry that this
			 * file is not reopened yet.
			 */
			if (gf->fd != -1) {
				(void)gfm_close_fd(gf->gfm_server, gf->fd,
				    NULL, NULL);
				gf->fd = -1;
			}
			ri->must_retry = 1;
			return (0);
		}
		gflog_debug(GFARM_MSG_1003387,
		    "gfs_pio_reopen: %s", gfarm_error_string(e));
	}
	revoke_if_not_reopened(gf);

	return (1);
}

static int
reset_and_reopen_all(struct gfm_connection *gfm_server,
	struct gfs_file_list *gfl)
{
	struct reset_and_reopen_info ri;

	ri.gfm_server = gfm_server;
	ri.must_retry = 0;

	/*
	 * do not release the list between them.  a file opened meanwhile
	 * by another thread with the new connection would not be marked,
	 * and would be reopened although its descriptor is valid.
	 */
	gfs_pio_file_list_foreach2(gfl, mark_reopened, reset_and_reopen, &ri);

	return (ri.must_retry == 0);
}

static int
set_error(GFS_File gf, void *closure)
{
	gf->error = *(gfarm_error_t *)closure;
	return (1);
}

/*
 * a file is stale, if it has not been reopened by the latest failover.
 * its gf->fd is a descriptor for the previous gfm_connection,
 * thus it must not be used for the current gfmd and gfsd.
 */
static int
gfs_file_is_stale(GFS_File gf, int failover_count)
{
	return (gfm_client_connection_failover_count(gf->gfm_server) <
	    failover_count);
}

struct stale_file_info {
	int failover_count;
	int found;
};

static int
find_stale_file(GFS_File gf, void *closure)
{
	struct stale_file_info *si = closure;

	if (gfs_file_is_stale(gf, si->failover_count)) {
		si->found = 1;
		return (0);
	}
	return (1);
}

static int
has_stale_file(struct gfs_file_list *gfl, int failover_count)
{
	struct stale_file_info si;

	si.failover_count = failover_count;
	si.found = 0;
	gfs_pio_file_list_foreach(gfl, find_stale_file, &si);
	return (si.found);
}

static int
invalidate_stale_fd(GFS_File gf, void *closure)
{
	struct stale_file_info *si = closure;

	if (!gfs_file_is_stale(gf, si->failover_count))
		return (1);
	if (gf->fd != -1) {
		gflog_debug(GFARM_MSG_1005872,
		    "%s: fd %d is invalidated, because it is not reopened",
		    gf->url != NULL ? gf->url : "(fhopen)", gf->fd);
		gf->fd = -1;
	}
	/*
	 * the storage may have its own descriptor, e.g. local storage.
	 * storage_context is null in scheduling, as gfs_pio_reopen().
	 */
	if (get_storage_context(gf->view_context) != NULL)
		(*gf->ops->view_revoke)(gf);
	return (1);
}

/*
 * the reason why a failover could not reopen `gf', which is kept by
 * gfs_pio_reopen(), or GFARM_ERR_NO_ERROR.
 *
 * this is for a thread which released `gf' for a while, see
 * gfs_pio_file_release().  GFARM_ERR_NO_ERROR is returned also when
 * gf->fd is invalid because the failover itself failed, see
 * invalidate_stale_fds().  the thread should not give up `gf' then,
 * since the next failover reopens it.
 *
 * NOTE: this is gf->error, so it may be an older error of `gf' which
 * is not related to the reopen, e.g. after the failover itself failed,
 * or one set by reset_and_reopen().  a caller must compare it with
 * the error before the release, as schedule_file_sleep() does.
 */
gfarm_error_t
gfs_pio_not_reopened_reason(GFS_File gf)
{
	gfarm_error_t e = gfs_pio_error_unlocked(gf);

	if (gf->fd != -1 || e == GFARM_ERR_GFMD_FAILED_OVER)
		return (GFARM_ERR_NO_ERROR);
	return (e);
}

/*
 * prevent the stale gf->fd from being used for the current gfmd and gfsd,
 * since the same fd may be used by another file.
 * such file will be reopened by the next failover.
 */
static void
invalidate_stale_fds(struct gfs_file_list *gfl, int failover_count)
{
	struct stale_file_info si;

	si.failover_count = failover_count;
	si.found = 0;
	gfs_pio_file_list_foreach(gfl, invalidate_stale_fd, &si);
}

#define NUM_FAILOVER_RETRY 3

static gfarm_error_t
acquire_valid_connection(struct gfm_connection *gfm_server, const char *host,
	int port, const char *user, struct gfarm_filesystem *fs)
{
	gfarm_error_t e;
	int fc = gfarm_filesystem_failover_count(fs);
	int acquired = 0;

	while (fc > gfm_client_connection_failover_count(gfm_server)) {
		gfm_client_purge_from_cache(gfm_server);
		if (acquired)
			gfm_client_connection_free(gfm_server);

		if ((e = gfm_client_connection_and_process_acquire(
		    host, port, user, &gfm_server)) != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1003963,
			    "gfm_client_connection_and_process_acquire: %s",
			    gfarm_error_string(e));
			return (e);
		}
		acquired = 1;
	}
	if (acquired)
		gfm_client_connection_free(gfm_server);
	gfarm_filesystem_set_failover_detected(fs, 0);
	return (GFARM_ERR_NO_ERROR);
}

/*
 * if the failover of `fs' by another thread failed while this thread
 * waited for it, return its error, instead of trying again at once.
 * otherwise the threads which wait for a failover would try one after
 * another, and the last one would report the error after all of them
 * gave up.  a thread which detects the error after the failover failed
 * tries again.
 */
static gfarm_error_t
failover_failed_while_waiting(struct gfarm_filesystem *fs,
	unsigned int nended_at_arrival)
{
	unsigned int nended;
	gfarm_error_t e = gfarm_filesystem_failover_error(fs, &nended);

	/* the failover has ended after the arrival, even if it wraps around */
	if (e != GFARM_ERR_NO_ERROR && (int)(nended - nended_at_arrival) > 0) {
		gflog_debug(GFARM_MSG_UNFIXED,
		    "the failover which this thread waited for failed: %s",
		    gfarm_error_string(e));
		return (e);
	}
	return (GFARM_ERR_NO_ERROR);
}

static gfarm_error_t
failover0(struct gfm_connection *gfm_server, const char *host0, int port,
	const char *user0)
{
	gfarm_error_t e;
	struct gfarm_filesystem *fs;
	struct gfs_file_list *gfl = NULL;
	struct gfm_connection *gfm_server0 = gfm_server;
	char *host = NULL, *user = NULL;
	int fc, i, ok = 0;
	unsigned int nended_at_arrival;

	if (gfm_server) {
		fs = gfarm_filesystem_get_by_connection(gfm_server);
		/*
		 * called by the failover processing of this thread, of
		 * this or another filesystem.  only one failover runs at
		 * a time, see gfs_pio_failover_begin().
		 */
		if (gfs_pio_failover_by_self()) {
			e = GFARM_ERR_OPERATION_NOT_PERMITTED;
			gflog_debug(GFARM_MSG_1003964,
			    "gfmd connection failover process called "
			    "during the failover processing");
			return (e);
		}
		/*
		 * the caller may not hold a reference to gfm_server,
		 * e.g. gf->gfm_server.  another failover thread may free it
		 * while this thread waits for it below.
		 */
		gfm_client_connection_addref(gfm_server0);
		nended_at_arrival = gfs_pio_failover_begin(
		    gfarm_filesystem_opened_file_list(fs));
		gfarm_filesystem_set_in_failover_process(fs, 1);
		if ((e = failover_failed_while_waiting(fs, nended_at_arrival))
		    != GFARM_ERR_NO_ERROR)
			goto end;
		fc = gfarm_filesystem_failover_count(fs);
		if ((host = strdup(gfm_client_hostname(gfm_server))) ==  NULL) {
			e = GFARM_ERR_NO_MEMORY;
			gflog_debug(GFARM_MSG_1003388,
			    "%s", gfarm_error_string(e));
			goto error_all;
		}
		if ((user = strdup(gfm_client_username(gfm_server)))
		    ==  NULL) {
			e = GFARM_ERR_NO_MEMORY;
			gflog_debug(GFARM_MSG_1003389,
			    "%s", gfarm_error_string(e));
			goto error_all;
		}
		port = gfm_client_port(gfm_server);

		if (fc > gfm_client_connection_failover_count(gfm_server)) {
			/* already failover occurred */
			gfl = gfarm_filesystem_opened_file_list(fs);
			if (!has_stale_file(gfl, fc)) {
				e = acquire_valid_connection(gfm_server,
				    host, port, user, fs);
				goto end;
			}
			/*
			 * some files have not been reopened by the previous
			 * failover, e.g. because it failed halfway.
			 * fail over again to reopen them.
			 */
			gflog_debug(GFARM_MSG_1005873,
			    "stale files remain after failover: "
			    "failover_count=%d/%d", fc,
			    gfm_client_connection_failover_count(gfm_server));
		}
	} else {
		fs = gfarm_filesystem_get(host0, port);
		assert(fs != NULL);
		/*
		 * called by the failover processing of this thread, of
		 * this or another filesystem.  only one failover runs at
		 * a time, see gfs_pio_failover_begin().
		 */
		if (gfs_pio_failover_by_self()) {
			e = GFARM_ERR_OPERATION_NOT_PERMITTED;
			gflog_debug(GFARM_MSG_1003965,
			    "gfmd connection failover process called "
			    "during the failover processing");
			return (e);
		}
		nended_at_arrival = gfs_pio_failover_begin(
		    gfarm_filesystem_opened_file_list(fs));
		gfarm_filesystem_set_in_failover_process(fs, 1);
		if ((e = failover_failed_while_waiting(fs, nended_at_arrival))
		    != GFARM_ERR_NO_ERROR)
			goto end;
		if (!gfarm_filesystem_failover_detected(fs)) {
			/* another thread has failed over while waiting */
			e = GFARM_ERR_NO_ERROR;
			goto end;
		}
		fc = gfarm_filesystem_failover_count(fs);
		if ((host = strdup(host0)) ==  NULL) {
			e = GFARM_ERR_NO_MEMORY;
			gflog_debug(GFARM_MSG_1003966,
			    "%s", gfarm_error_string(e));
			goto error_all;
		}
		if ((user = strdup(user0)) ==  NULL) {
			e = GFARM_ERR_NO_MEMORY;
			gflog_debug(GFARM_MSG_1003967,
			    "%s", gfarm_error_string(e));
			goto error_all;
		}
	}
	gfl = gfarm_filesystem_opened_file_list(fs);

	/*
	 * failover_count must be incremented before acquire connection
	 * because failover_count is set at creating new connection
	 * and we use failover_count to indicate whether or not the acquired
	 * connection is new connection.
	 */
	gfarm_filesystem_set_failover_count(fs, fc + 1);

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
		if (gfm_client_connection_failover_count(gfm_server)
		    != fc + 1) {
			/*
			 * When this function is called from
			 * gfm_client_connection_failover_pre_connect(),
			 * the acquired connection is possibly an old
			 * connection.
			 */
			gfm_client_purge_from_cache(gfm_server);
			gfm_client_connection_free(gfm_server);
			--i;
			continue;
		}

		/*
		 * close fd, release gfm_connection and set invalid fd,
		 * reset processes and reopen files
		*/
		ok = reset_and_reopen_all(gfm_server, gfl);
		gfm_client_connection_free(gfm_server);
		if (ok)
			break;
	}

	if (ok) {
		gfarm_filesystem_set_failover_detected(fs, 0);
		gfarm_filesystem_set_failover_error(fs, GFARM_ERR_NO_ERROR, 0);
		e = GFARM_ERR_NO_ERROR;
		gflog_notice(GFARM_MSG_1003391,
		    "connection to metadb server was failed over successfully");
	} else {
		gfarm_filesystem_set_failover_detected(fs, 1);
		invalidate_stale_fds(gfl, fc + 1);
		if (e == GFARM_ERR_NO_ERROR)
			e = GFARM_ERR_OPERATION_TIMED_OUT;
		/* the number of the ended failovers after this one ends */
		gfarm_filesystem_set_failover_error(fs, e,
		    gfs_pio_failover_nended() + 1);
		gflog_debug(GFARM_MSG_1003392,
		    "failover failed: %s", gfarm_error_string(e));
	}
end:
	free(host);
	free(user);
	gfarm_filesystem_set_in_failover_process(fs, 0);
	gfs_pio_failover_end(gfarm_filesystem_opened_file_list(fs));
	if (gfm_server0 != NULL)
		gfm_client_connection_free(gfm_server0);

	return (e);

error_all:

	free(host);
	free(user);

	if (gfl != NULL)
		gfs_pio_file_list_foreach(gfl, set_error, &e);
	/* the threads which waited for this failover return the error */
	gfarm_filesystem_set_failover_error(fs, e,
	    gfs_pio_failover_nended() + 1);
	gfarm_filesystem_set_in_failover_process(fs, 0);
	gfs_pio_failover_end(gfarm_filesystem_opened_file_list(fs));
	if (gfm_server0 != NULL)
		gfm_client_connection_free(gfm_server0);

	return (e);
}

static gfarm_error_t
failover(struct gfm_connection *gfm_server)
{
	return (failover0(gfm_server, NULL, 0, NULL));
}

gfarm_error_t
gfm_client_connection_failover_pre_connect(const char *host, int port,
	const char *user)
{
	return (failover0(NULL, host, port, user));
}

/*
 * Callers of this function should
 * either
 * - acquire (or addref) gfm_server before calling this,
 *   and free (or delref) after calling this.
 * or
 * - should not access gfm_server after calling this,
 *   because it may be abandoned in this function,
 *   if it's pointed by gf->gfm_server (gf is a GFS_File).
 */
gfarm_error_t
gfm_client_connection_failover(struct gfm_connection *gfm_server)
{
	return (failover(gfm_server));
}

/*
 * called after `gf' is added to the opened file list.
 * a failover by another thread may have ended between the open of `gf'
 * and its addition to the list, without reopening `gf', since it was
 * not in the list yet.  gf->fd belongs to the connection before the
 * failover then, and the same fd may be used by another file now.
 * fail over again to reopen it.  if the failover fails, gf->fd is
 * invalidated, and the operations on `gf' report the error.
 */
void
gfs_pio_failover_if_missed(GFS_File gf)
{
#ifndef __KERNEL__	/* failover */
	struct gfarm_filesystem *fs;
	int stale;

	/* this waits until the failover processing in progress ends */
	gfs_pio_file_lock(gf, __func__);
	fs = gfarm_filesystem_get_by_connection(gf->gfm_server);
	stale = gfs_file_is_stale(gf, gfarm_filesystem_failover_count(fs));
	if (stale) {
		gflog_debug(GFARM_MSG_UNFIXED,
		    "%s is opened before a failover, and not reopened",
		    gf->url != NULL ? gf->url : "(fhopen)");
		(void)gfs_pio_failover(gf);
	}
	gfs_pio_file_unlock(gf, __func__);
#endif /* __KERNEL__ */
}

gfarm_error_t
gfs_pio_failover(GFS_File gf)
{
	gfarm_error_t e;
	int fc;

	/*
	 * the caller may not hold gf->mutex, e.g.
	 * gfs_replicate_from_to_internal().  hold it, otherwise another
	 * failover thread may replace gf->fd and gf->gfm_server while
	 * this thread checks them below.  gf->mutex is recursive.
	 */
	gfs_pio_file_lock(gf, __func__);
	e = failover(gf->gfm_server);
	if (e == GFARM_ERR_NO_ERROR) {
		fc = gfarm_filesystem_failover_count(
		    gfarm_filesystem_get_by_connection(gf->gfm_server));
		if (gf->fd == -1 || gfs_file_is_stale(gf, fc)) {
			/*
			 * the failover itself succeeded, but this file has not
			 * been reopened, e.g. because gfs_pio_reopen() failed.
			 * the caller must not retry its operation with
			 * the invalid descriptor.
			 */
			e = gfs_pio_not_reopened_error(gf);
			gflog_debug(GFARM_MSG_1005883,
			    "gfs_pio_failover: %s (fd=%d) is not reopened: %s",
			    gf->url != NULL ? gf->url : "(fhopen)", gf->fd,
			    gfarm_error_string(e));
		}
	}
	if (e != GFARM_ERR_NO_ERROR)
		gf->error = e;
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

	if (url0 == NULL) /* XXX - try fhopen()? */
		return (GFARM_ERR_STALE_FILE_HANDLE); /* XXX */
	/* reopen */
	if ((e = gfm_open_fd(url0, GFARM_FILE_RDONLY,
	    &gfm_server, &fd, &type, &url, &ino, &gen, NULL))
	    != GFARM_ERR_NO_ERROR) {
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

	if (type != ops->type || ino != ops->get_ino(file))
		e = GFARM_ERR_STALE_FILE_HANDLE;
	else {
		struct gfm_connection *gfm_server0 =
		    ops->get_connection(file);

		/* set new fd and connection */
		ops->set_fileno(file, fd);
		ops->set_connection(file, gfm_server);
		/* release the connection before failover */
		gfm_client_connection_free(gfm_server0);
	}

	if (e != GFARM_ERR_NO_ERROR)
		gfm_client_connection_free(gfm_server);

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
	 * hold it, otherwise the failover thread may replace
	 * gf->fd and free gf->gfm_server while this thread uses them.
	 */
	gfs_pio_file_lock(gf, __func__);
	e = gfm_client_rpc_with_failover(compound_file_op_rpc, NULL,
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
