/*
 * a thread fails over the connection to gfmd repeatedly,
 * while other threads replicate files between two hosts.
 *
 * the files have replicas on both hosts, so the replications end
 * with GFARM_ERR_ALREADY_EXISTS quickly, and many of them run
 * during the failovers.
 *
 * a thread which acquired a gfsd connection with the gfm_connection
 * before a failover set the gfsd connection, which is shared by
 * the threads, to the process of that gfm_connection.  the failover
 * count of the gfsd connection was the same as the current one,
 * so the gfsd connection was not reset again, and gfsd rejected
 * the descriptors of the current process with
 * GFARM_ERR_BAD_FILE_DESCRIPTOR.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <gfarm/gfarm.h>

#include "gfs_failover.h"

#define NREPLICATORS	2
#define FAILOVER_INTERVAL	100000	/* microseconds */

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static int done;

static char *srchost, *dsthost;
static int srcport, dstport;

struct replicator {
	char *path;
	int count, failed;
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

static void *
replicator_run(void *arg)
{
	struct replicator *r = arg;
	gfarm_error_t e;

	while (!is_done()) {
		e = gfs_replicate_from_to(r->path, srchost, srcport,
		    dsthost, dstport);
		if (e != GFARM_ERR_NO_ERROR && e != GFARM_ERR_ALREADY_EXISTS) {
			fprintf(stderr, "%s: replication #%d: %s\n",
			    r->path, r->count, gfarm_error_string(e));
			r->failed = 1;
			break;
		}
		r->count++;
	}
	return (NULL);
}

int
main(int argc, char **argv)
{
	gfarm_error_t e;
	GFS_File gf;
	struct replicator r[NREPLICATORS];
	pthread_t threads[NREPLICATORS];
	int i, j, nfailovers, failed = 0;

	if (argc != 2 + NREPLICATORS + 5) {
		fprintf(stderr, "usage: %s <file to fail over>", argv[0]);
		for (i = 0; i < NREPLICATORS; i++)
			fprintf(stderr, " <file>");
		fprintf(stderr, " <srchost> <srcport> <dsthost> <dstport>"
		    " <number of failovers>\n");
		return (2);
	}
	if ((e = gfarm_initialize(NULL, NULL)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "gfarm_initialize: %s\n",
		    gfarm_error_string(e));
		return (2);
	}
	i = 2 + NREPLICATORS;
	srchost = argv[i++];
	srcport = atoi(argv[i++]);
	dsthost = argv[i++];
	dstport = atoi(argv[i++]);
	nfailovers = atoi(argv[i++]);

	if ((e = gfs_pio_open(argv[1], GFARM_FILE_RDONLY, &gf))
	    != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: %s\n", argv[1], gfarm_error_string(e));
		return (2);
	}
	for (i = 0; i < NREPLICATORS; i++) {
		r[i].path = argv[2 + i];
		r[i].count = r[i].failed = 0;
		if (pthread_create(&threads[i], NULL, replicator_run, &r[i])
		    != 0) {
			fprintf(stderr, "pthread_create failed\n");
			return (2);
		}
	}

	for (j = 0; j < nfailovers; j++) {
		usleep(FAILOVER_INTERVAL);
		if ((e = gfs_pio_failover(gf)) != GFARM_ERR_NO_ERROR) {
			fprintf(stderr, "failover #%d: %s\n",
			    j, gfarm_error_string(e));
			failed = 1;
			break;
		}
	}

	pthread_mutex_lock(&mutex);
	done = 1;
	pthread_mutex_unlock(&mutex);
	for (i = 0; i < NREPLICATORS; i++) {
		pthread_join(threads[i], NULL);
		if (r[i].failed)
			failed = 1;
		else if (r[i].count == 0) {
			fprintf(stderr, "%s: no replication\n", r[i].path);
			failed = 1;
		}
	}
	if ((e = gfs_pio_close(gf)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "close: %s\n", gfarm_error_string(e));
		failed = 1;
	}
	if ((e = gfarm_terminate()) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "gfarm_terminate: %s\n",
		    gfarm_error_string(e));
		failed = 1;
	}
	return (failed);
}
