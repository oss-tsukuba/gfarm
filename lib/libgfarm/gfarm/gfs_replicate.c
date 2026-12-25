/*
 * $Id$
 */

#include <stdlib.h>
#include <sys/types.h>
#include <sys/socket.h>

#define GFARM_INTERNAL_USE
#include <gfarm/gfarm.h>

#include "config.h"
#include "host.h"
#include "gfm_client.h"
#include "gfs_client.h"
#include "lookup.h"
#include "schedule.h"
#include "gfs_misc.h"
#include "gfs_failover.h"

/*#define V2_4 1*/

struct gfm_replicate_file_from_to_closure {
	const char *srchost;
	const char *dsthost;
	int flags;
};

static gfarm_error_t
gfm_replicate_file_from_to_request(struct gfm_connection *gfm_server,
	void *closure)
{
	struct gfm_replicate_file_from_to_closure *c = closure;
	gfarm_error_t e = gfm_client_replicate_file_from_to_request(
	    gfm_server, c->srchost, c->dsthost, c->flags);

	if (e != GFARM_ERR_NO_ERROR)
		gflog_warning(GFARM_MSG_1001386,
		    "replicate_file_from_to request: %s",
		    gfarm_error_string(e));
	return (e);
}

static gfarm_error_t
gfm_replicate_file_from_to_result(struct gfm_connection *gfm_server,
	void *closure)
{
	gfarm_error_t e = gfm_client_replicate_file_from_to_result(gfm_server);

#if 0 /* DEBUG */
	if (e != GFARM_ERR_NO_ERROR)
		gflog_debug(GFARM_MSG_1001387,
		    "replicate_file_from_to result; %s",
		    gfarm_error_string(e));
#endif
	return (e);
}

gfarm_error_t
gfs_replicate_file_from_to_request(
	const char *file, const char *srchost, const char *dsthost, int flags)
{
	gfarm_error_t e;
	struct gfm_replicate_file_from_to_closure closure;

	if ((flags & GFS_REPLICATE_FILE_WAIT) != 0)
		return (GFARM_ERR_FUNCTION_NOT_IMPLEMENTED);

	closure.srchost = srchost;
	closure.dsthost = dsthost;
	closure.flags = (flags & ~GFS_REPLICATE_FILE_MIGRATE);
	e = gfm_inode_op_modifiable(file, GFARM_FILE_LOOKUP,
	    gfm_replicate_file_from_to_request,
	    gfm_replicate_file_from_to_result,
	    gfm_inode_success_op_connection_free,
	    NULL, NULL,
	    &closure);

	/*
	 * XXX GFS_REPLICATE_FILE_MIGRATE is not implemented by gfmd for now.
	 * So, we do it by client side.
	 */
	if (e == GFARM_ERR_NO_ERROR &&
	    (flags & GFS_REPLICATE_FILE_MIGRATE) != 0)
		e = gfs_replica_remove_by_file(file, srchost);
	return (e);
}

gfarm_error_t
gfs_replicate_file_to_request(
	const char *file, const char *dsthost, int flags)
{
	char *srchost;
	int srcport;
	gfarm_error_t e, e2;
	GFS_File gf;

	e = gfs_pio_open(file, GFARM_FILE_RDONLY, &gf);
	if (e != GFARM_ERR_NO_ERROR)
		return (e);

	e = gfarm_schedule_file(gf, &srchost, &srcport);
	e2 = gfs_pio_close(gf);
	if (e == GFARM_ERR_NO_ERROR) {
		e = gfs_replicate_file_from_to_request(file, srchost,
		    dsthost, flags);
		free(srchost);
	}

	return (e != GFARM_ERR_NO_ERROR ? e : e2);
}

gfarm_error_t
gfs_replicate_file_from_to(
	const char *file, const char *srchost, const char *dsthost, int flags)
{
	return (gfs_replicate_file_from_to_request(file, srchost, dsthost,
	   flags /* | GFS_REPLICATE_FILE_WAIT */));
}

gfarm_error_t
gfs_replicate_file_to(const char *file, const char *dsthost, int flags)
{
	return (gfs_replicate_file_to_request(file, dsthost,
	   flags /* | GFS_REPLICATE_FILE_WAIT */));
}


/*
 * try a replication of gf once.
 * *replacedp is set, if a failover by another thread replaced gf->fd
 * before or during the request.  the result is not reliable then, see
 * below.
 * *requestedp is set, if the request is sent to gfsd.
 */
static gfarm_error_t
replicate_from_to_once(GFS_File gf, char *srchost, int srcport,
	char *dsthost, int dstport, int *replacedp, int *requestedp)
{
	gfarm_error_t e;
	struct gfm_connection *gfm_server, *gfm_server0;
	struct gfs_connection *gfs_server;
	int fd;

	*replacedp = *requestedp = 0;
	/*
	 * the failover thread may replace gf->gfm_server and gf->fd, and
	 * free the connection.  read them under gf->mutex, but do not hold
	 * it during the replication, which would make the failover wait.
	 */
	gfs_pio_file_lock(gf, __func__);
	gfm_server = gfs_pio_metadb(gf);
	gfm_client_connection_addref(gfm_server);
	gfs_pio_file_unlock(gf, __func__);

	/* this may fail over, and replace gfm_server */
	e = gfs_client_connection_and_process_acquire(
	    &gfm_server, dsthost, dstport, &gfs_server, NULL);
	if (e != GFARM_ERR_NO_ERROR) {
		gfm_client_connection_delref(gfm_server);
		gflog_debug(GFARM_MSG_1001388,
			"acquirement of client connection failed: %s",
			gfarm_error_string(e));
		return (e);
	}
	/*
	 * read gf->fd after that, since a failover in the acquirement
	 * replaces it.  the gfs_connection is set to the process of
	 * gfm_server.  gf->fd is usable with it, only if it is
	 * a descriptor of gfm_server.  gfm_server0 identifies
	 * the connection which fd belongs to.
	 */
	gfs_pio_file_lock(gf, __func__);
	gfm_server0 = gfs_pio_metadb(gf);
	gfm_client_connection_addref(gfm_server0);
	fd = gfs_pio_fileno(gf);
	e = gfs_pio_not_reopened_reason(gf);
	gfs_pio_file_unlock(gf, __func__);
	if (gfm_server0 != gfm_server) {
		/* a failover by another thread replaced it just now */
		*replacedp = 1;
		e = GFARM_ERR_GFMD_FAILED_OVER;
	} else if (fd == -1) {
		/* not reopened by a failover.  do not send it to gfsd */
		if (e == GFARM_ERR_NO_ERROR)
			e = GFARM_ERR_BAD_FILE_DESCRIPTOR;
	} else {
		*requestedp = 1;
		e = gfs_client_replica_add_from(gfs_server,
		    srchost, srcport, fd);
		/*
		 * if a failover replaced gf->fd during the replication,
		 * gfsd may have used the old fd, which may belong to
		 * another file after the failover.
		 */
		gfs_pio_file_lock(gf, __func__);
		*replacedp = gfs_pio_metadb(gf) != gfm_server0 ||
		    gfs_pio_fileno(gf) != fd;
		gfs_pio_file_unlock(gf, __func__);
	}
	gfs_client_connection_free(gfs_server);
	gfm_client_connection_delref(gfm_server);
	gfm_client_connection_delref(gfm_server0);
	return (e);
}

/* XXX FIXME */
static gfarm_error_t
gfs_replicate_from_to_internal(GFS_File gf, char *srchost, int srcport,
	char *dsthost, int dstport)
{
	gfarm_error_t e;
	int replaced, requested, should_failover, succeeded = 0;
	int gfsd_retried = 0, failover_retried = 0;
	int gfsd_nretries = GFS_CONN_RETRY_COUNT;
	int failover_nretries = GFS_FAILOVER_RETRY_COUNT;

	for (;;) {
		e = replicate_from_to_once(gf, srchost, srcport,
		    dsthost, dstport, &replaced, &requested);
		if (replaced) {
			/*
			 * retry with the new gf->fd, even if it succeeded.
			 * GFARM_ERR_ALREADY_EXISTS by the retry means that
			 * this replication has made the replica.
			 * if the retries fail with another error, that
			 * error is returned, since the success may be
			 * of another file.
			 */
			gflog_debug(GFARM_MSG_UNFIXED,
			    "gf->fd is replaced by a failover: %s",
			    gfarm_error_string(e));
			if (e == GFARM_ERR_NO_ERROR)
				succeeded = 1;
			if (requested)
				failover_retried = 1;
			if (--failover_nretries >= 0)
				continue;
			e = GFARM_ERR_GFMD_FAILED_OVER;
			break;
		}
		if (e == GFARM_ERR_NO_ERROR || !requested)
			break;
		gflog_debug(GFARM_MSG_1003982,
		    "gfs_client_replica_add_from: %s",
		    gfarm_error_string(e));
		if (gfs_client_is_connection_error(e) &&
		    --gfsd_nretries >= 0) {
			gfsd_retried = 1;
			continue;
		}
		/* gfs_pio_should_failover() reads gf->gfm_server */
		gfs_pio_file_lock(gf, __func__);
		should_failover = gfs_pio_should_failover(gf, e);
		gfs_pio_file_unlock(gf, __func__);
		if (!should_failover || --failover_nretries < 0)
			break;
		if ((e = gfs_pio_failover(gf)) != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1003983,
			    "gfs_pio_failover: %s",
			    gfarm_error_string(e));
			break;
		}
		failover_retried = 1;
	}
	if (e == GFARM_ERR_ALREADY_EXISTS && succeeded)
		return (GFARM_ERR_NO_ERROR);
	/*
	 * only if a request was sent before the retry.  a retry because
	 * a failover replaced gf->fd before the request does not count.
	 */
	if ((e == GFARM_ERR_ALREADY_EXISTS || e == GFARM_ERR_FILE_BUSY) &&
	    (gfsd_retried || failover_retried)) {
		gflog_notice(GFARM_MSG_1003453,
		    "error ocurred at retry for the operation after "
		    "connection to %s, "
		    "so the operation possibly succeeded in the server."
		    " error='%s'",
		    (gfsd_retried && failover_retried) ?
		    "gfsd was disconnected and connection to "
		    "gfmd was failed over" :
		    gfsd_retried ?
		    "gfsd was disconnected" :
		    "gfmd was failed over" ,
		    gfarm_error_string(e));
	}
	return (e);
}

static gfarm_error_t
gfs_replicate_to_internal(char *file, char *dsthost, int dstport, int migrate)
{
	char *srchost;
	int srcport;
	gfarm_error_t e, e2;
	GFS_File gf;

	e = gfs_pio_open(file, GFARM_FILE_RDONLY, &gf);
	if (e != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1001389,
			"gfs_pio_open(%s) failed: %s",
			file,
			gfarm_error_string(e));
		return (e);
	}

	e = gfarm_schedule_file(gf, &srchost, &srcport);
	if (e == GFARM_ERR_NO_ERROR) {

#ifndef V2_4
		e = gfs_replicate_from_to_internal(gf, srchost, srcport,
			dsthost, dstport);
#else
		e = gfs_replicate_file_from_to(file, srchost, dsthost,
		    GFS_REPLICATE_FILE_FORCE
		    /* | GFS_REPLICATE_FILE_WAIT */ /* XXX NOTYET */);
#endif
		if (e == GFARM_ERR_NO_ERROR && migrate)
			e = gfs_replica_remove_by_file(file, srchost);
		free(srchost);
	}
	e2 = gfs_pio_close(gf);

	if (e != GFARM_ERR_NO_ERROR || e2 != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1001390,
			"error occurred in gfs_replicate_to_internal(): %s",
			gfarm_error_string(e != GFARM_ERR_NO_ERROR ? e : e2));
	}

	return (e != GFARM_ERR_NO_ERROR ? e : e2);
}

gfarm_error_t
gfs_replicate_to_local(GFS_File gf, char *srchost, int srcport)
{
	gfarm_error_t e;
	char *self;
	int port, nretries = GFS_FAILOVER_RETRY_COUNT;

	/*
	 * hold gf->mutex, since the caller may not hold it.  gf->gfm_server
	 * is read again after a failover, which replaces it.
	 */
	gfs_pio_file_lock(gf, __func__);
	for (;;) {
		e = gfm_host_get_canonical_self_name(gfs_pio_metadb(gf),
		    &self, &port);
		if (e == GFARM_ERR_NO_ERROR)
			break;
		if (!gfm_client_connection_should_failover(
		    gfs_pio_metadb(gf), e) || nretries-- <= 0)
			break;
		if ((e = gfs_pio_failover(gf)) != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1003984,
			    "gfs_pio_failover: %s", gfarm_error_string(e));
			break;
		}
	}
	gfs_pio_file_unlock(gf, __func__);
	if (e == GFARM_ERR_NO_ERROR) {
		e = gfs_replicate_from_to_internal(gf, srchost, srcport,
		    self, port);
	}

	if (e != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1001391,
			"error occurred in gfs_replicate_to_local(): %s",
			gfarm_error_string(e));
	}

	return (e);
}

gfarm_error_t
gfs_replicate_to(char *file, char *dsthost, int dstport)
{
	return (gfs_replicate_to_internal(file, dsthost, dstport, 0));
}

gfarm_error_t
gfs_migrate_to(char *file, char *dsthost, int dstport)
{
	return (gfs_replicate_to_internal(file, dsthost, dstport, 1));
}

gfarm_error_t
gfs_replicate_from_to(char *file, char *srchost, int srcport,
	char *dsthost, int dstport)
{
#ifndef V2_4
	gfarm_error_t e, e2;
	GFS_File gf;

	if (srchost == NULL)
		return (gfs_replicate_to(file, dsthost, dstport));

	e = gfs_pio_open(file, GFARM_FILE_RDONLY, &gf);
	if (e != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1001392,
			"gfs_pio_open(%s) failed: %s",
			file,
			gfarm_error_string(e));
		return (e);
	}

	e = gfs_replicate_from_to_internal(gf, srchost, srcport,
		dsthost, dstport);
	e2 = gfs_pio_close(gf);

	if (e != GFARM_ERR_NO_ERROR || e2 != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1001393,
			"replication failed (%s) from (%s:%d) to (%s:%d): %s",
			file, srchost, srcport, dsthost, dstport,
			gfarm_error_string(e != GFARM_ERR_NO_ERROR ? e : e2));
	}

	return (e != GFARM_ERR_NO_ERROR ? e : e2);
#else
	return (gfs_replicate_file_from_to(file, srchost, dsthost,
	    GFS_REPLICATE_FILE_FORCE
	    /* | GFS_REPLICATE_FILE_WAIT */ /* XXX NOTYET */));

#endif
}

gfarm_error_t
gfs_migrate_from_to(char *file, char *srchost, int srcport,
	char *dsthost, int dstport)
{
	gfarm_error_t e;

	e = gfs_replicate_from_to(file, srchost, srcport, dsthost, dstport);
	return (e != GFARM_ERR_NO_ERROR ? e :
		gfs_replica_remove_by_file(file, srchost));
}
