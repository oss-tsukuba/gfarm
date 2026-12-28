/*
 * a thread fails over the connection to gfmd repeatedly,
 * while other threads replicate files between two hosts.
 *
 * the files have replicas on both hosts, so the replications end
 * with GFARM_ERR_ALREADY_EXISTS quickly, and many of them run
 * during the failovers.  another thread removes the replica of its file
 * on the destination host, and replicates it again, which must
 * succeed.  a failover which replaced the connection to gfmd is noticed
 * before the replication is requested, so it is not requested twice,
 * which would end with GFARM_ERR_ALREADY_EXISTS.
 *
 * a thread which acquired a gfsd connection with the gfm_connection
 * before a failover set the gfsd connection, which is shared by
 * the threads, to the process of that gfm_connection.  the gfsd
 * connection was not set to the current process again, and gfsd
 * rejected the descriptors of the current process with
 * GFARM_ERR_BAD_FILE_DESCRIPTOR.  now a gfsd connection belongs to
 * one process for life, and another connection is made for another
 * process.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <gfarm/gfarm.h>

#include "gfs_failover.h"

#define	NREPLICATORS	2	/* + 1 which makes a new replica */
#define	FAILOVER_INTERVAL	100000	/* microseconds, at least */
#define	POLL_INTERVAL		1000	/* microseconds */
#define	BUSY_RETRY_INTERVAL	10000	/* microseconds */
#define	BUSY_RETRY_MAX		1000	/* times, 10 seconds */
#define	TIME_LIMIT	60	/* seconds */

static const char *program_name = "gfs_replicate_failover_threads";

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static int done;

static char *srchost, *dsthost;
static int srcport, dstport;

struct replicator {
	char *path;
	int count, failed;
	int fresh;	/* remove the replica on dsthost before replicating */
};

static int
is_done(void)
{
	int d;

	pthread_mutex_lock(&mutex);
	d = done;
	pthread_mutex_unlock(&mutex);
	return (d);
}

static void
set_failed(struct replicator *r)
{
	pthread_mutex_lock(&mutex);
	r->failed = 1;
	pthread_mutex_unlock(&mutex);
}

static void *
replicator_run(void *arg)
{
	struct replicator *r = arg;
	gfarm_error_t e;
	int nbusy;

	while (!is_done()) {
		/* the removal is busy */
		for (nbusy = 0; (e = gfs_replicate_from_to(r->path,
		    srchost, srcport, dsthost, dstport)) ==
		    GFARM_ERR_DEVICE_BUSY && r->fresh &&
		    nbusy < BUSY_RETRY_MAX; nbusy++)
			usleep(BUSY_RETRY_INTERVAL);
		if (e != GFARM_ERR_NO_ERROR &&
		    (r->fresh || e != GFARM_ERR_ALREADY_EXISTS)) {
			fprintf(stderr, "%s: %s: replication #%d: %s\n",
			    program_name, r->path, r->count,
			    gfarm_error_string(e));
			set_failed(r);
			break;
		}
		pthread_mutex_lock(&mutex);
		r->count++;
		pthread_mutex_unlock(&mutex);
		if (r->fresh &&
		    (e = gfs_replica_remove_by_file(r->path, dsthost))
		    != GFARM_ERR_NO_ERROR) {
			fprintf(stderr, "%s: %s: remove replica #%d: %s\n",
			    program_name, r->path, r->count,
			    gfarm_error_string(e));
			set_failed(r);
			break;
		}
	}
	return (NULL);
}

/*
 * wait until every replicator completes a replication after `last',
 * and update `last'.  a replication which a failover interrupts is
 * retried by the library only a few times, and a slow host would use
 * them up, if the next failover did not wait.
 */
static int
wait_for_replications(struct replicator *r, int *last)
{
	int i, n, failed;

	for (;;) {
		n = failed = 0;
		pthread_mutex_lock(&mutex);
		for (i = 0; i < NREPLICATORS + 1; i++) {
			if (r[i].failed)
				failed = 1;
			else if (r[i].count > last[i])
				n++;
		}
		if (n == NREPLICATORS + 1) {
			for (i = 0; i < NREPLICATORS + 1; i++)
				last[i] = r[i].count;
		}
		pthread_mutex_unlock(&mutex);
		if (failed)
			return (0);
		if (n == NREPLICATORS + 1)
			return (1);
		usleep(POLL_INTERVAL);
	}
}

int
main(int argc, char **argv)
{
	gfarm_error_t e;
	GFS_File gf;
	struct replicator r[NREPLICATORS + 1];
	int last[NREPLICATORS + 1];
	pthread_t threads[NREPLICATORS + 1];
	int i, j, nfailovers, failed = 0;

	if (argc != 2 + NREPLICATORS + 1 + 5) {
		fprintf(stderr, "usage: %s <file to fail over>",
		    program_name);
		for (i = 0; i < NREPLICATORS; i++)
			fprintf(stderr, " <file>");
		fprintf(stderr, " <file to replicate again>"
		    " <srchost> <srcport> <dsthost> <dstport>"
		    " <number of failovers>\n");
		return (2);
	}
	alarm(TIME_LIMIT); /* a hang is a failure */
	if ((e = gfarm_initialize(&argc, &argv)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: gfarm_initialize: %s\n", program_name,
		    gfarm_error_string(e));
		return (2);
	}
	i = 2 + NREPLICATORS + 1;
	srchost = argv[i++];
	srcport = atoi(argv[i++]);
	dsthost = argv[i++];
	dstport = atoi(argv[i++]);
	nfailovers = atoi(argv[i++]);

	if ((e = gfs_pio_open(argv[1], GFARM_FILE_RDONLY, &gf))
	    != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: %s: %s\n", program_name, argv[1],
		    gfarm_error_string(e));
		return (2);
	}
	for (i = 0; i < NREPLICATORS + 1; i++) {
		r[i].path = argv[2 + i];
		r[i].count = r[i].failed = 0;
		r[i].fresh = i == NREPLICATORS;
		last[i] = 0;
		if (pthread_create(&threads[i], NULL, replicator_run, &r[i])
		    != 0) {
			fprintf(stderr, "%s: pthread_create failed\n",
			    program_name);
			return (2);
		}
	}

	for (j = 0; j < nfailovers; j++) {
		usleep(FAILOVER_INTERVAL);
		if (!wait_for_replications(r, last)) {
			failed = 1;
			break;
		}
		if ((e = gfs_pio_failover(gf)) != GFARM_ERR_NO_ERROR) {
			fprintf(stderr, "%s: failover #%d: %s\n",
			    program_name, j, gfarm_error_string(e));
			failed = 1;
			break;
		}
	}

	pthread_mutex_lock(&mutex);
	done = 1;
	pthread_mutex_unlock(&mutex);
	for (i = 0; i < NREPLICATORS + 1; i++) {
		pthread_join(threads[i], NULL);
		if (r[i].failed)
			failed = 1;
		else if (r[i].count == 0) {
			fprintf(stderr, "%s: %s: no replication\n",
			    program_name, r[i].path);
			failed = 1;
		}
	}
	if ((e = gfs_pio_close(gf)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: close: %s\n", program_name,
		    gfarm_error_string(e));
		failed = 1;
	}
	if ((e = gfarm_terminate()) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: gfarm_terminate: %s\n", program_name,
		    gfarm_error_string(e));
		failed = 1;
	}
	return (failed ? 1 : 0);
}
