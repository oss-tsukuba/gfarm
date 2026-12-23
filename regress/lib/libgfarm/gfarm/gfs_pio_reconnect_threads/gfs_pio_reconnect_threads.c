/*
 * Two threads, each with its own file opened for reading, call
 * gfs_pio_reconnect() at the same time.  The two threads share the
 * connection to gfmd, which libgfarm shares in a process.
 *
 * gfs_pio_reconnect() is called after an error of the connection to gfsd,
 * which purges the connection from the cache.  This test purges it in the
 * same way, so that gfs_pio_reconnect() makes a new connection, even to the
 * same gfsd.
 *
 * Without the lock of the connection in gfs_pio_reconnect(), the requests
 * and the replies of the threads were mixed up: a request was sent twice,
 * a thread received a reply to the other, and the process hung or aborted.
 * An alarm limits the time, so that a hang fails the test.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>

#include <openssl/evp.h>

#include <gfarm/gfarm.h>

#include "queue.h"	/* gfs_pio_impl.h */

#include "gfm_proto.h"	/* GFM_PROTO_CKSUM_MAXLEN for gfs_io.h */
#include "gfs_client.h"
#define GFARM_USE_GFS_PIO_INTERNAL_CKSUM_INFO	/* for gfs_pio_impl.h */
#include "gfs_io.h"
#include "gfs_pio.h"
#include "gfs_pio_impl.h"

#define	NTHREADS	2
#define	TIME_LIMIT	60	/* seconds */

static const char *program_name = "gfs_pio_reconnect_threads";
static int loops;

/* pthread_barrier_t is not available on some OSes */
static pthread_mutex_t start_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t start_cond = PTHREAD_COND_INITIALIZER;
static int nready;

struct worker {
	const char *path;
	int id;
	int failed;
};

/* wait until all threads are ready, to call gfs_pio_reconnect() at once */
static void
wait_for_start(void)
{
	pthread_mutex_lock(&start_mutex);
	if (++nready == NTHREADS)
		pthread_cond_broadcast(&start_cond);
	else {
		while (nready < NTHREADS)
			pthread_cond_wait(&start_cond, &start_mutex);
	}
	pthread_mutex_unlock(&start_mutex);
}

static void *
worker_run(void *arg)
{
	struct worker *w = arg;
	gfarm_error_t e;
	GFS_File gf;
	struct gfs_file_section_context *vc;
	char c;
	int i, n;

	if ((e = gfs_pio_open(w->path, GFARM_FILE_RDONLY, &gf))
	    != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: [%d] open %s: %s\n", program_name,
		    w->id, w->path, gfarm_error_string(e));
		w->failed = 1;
		wait_for_start();
		return (NULL);
	}
	/* to connect to gfsd before gfs_pio_reconnect() */
	if ((e = gfs_pio_read(gf, &c, 1, &n)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: [%d] the first read: %s\n",
		    program_name, w->id, gfarm_error_string(e));
		w->failed = 1;
	}

	wait_for_start();

	for (i = 0; !w->failed && i < loops; i++) {
		vc = gf->view_context;
		gfs_client_purge_from_cache(vc->storage_context);
		e = gfs_pio_reconnect(gf);
		/* the same host is scheduled, if the file has one replica */
		if (e != GFARM_ERR_NO_ERROR &&
		    e != GFARM_ERR_INVALID_FILE_REPLICA) {
			fprintf(stderr, "%s: [%d] reconnect %d: %s\n",
			    program_name, w->id, i, gfarm_error_string(e));
			w->failed = 1;
		}
	}
	if (!w->failed &&
	    (e = gfs_pio_read(gf, &c, 1, &n)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: [%d] read after the reconnects: %s\n",
		    program_name, w->id, gfarm_error_string(e));
		w->failed = 1;
	}
	if ((e = gfs_pio_close(gf)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: [%d] close: %s\n",
		    program_name, w->id, gfarm_error_string(e));
		w->failed = 1;
	}
	return (NULL);
}

int
main(int argc, char **argv)
{
	gfarm_error_t e;
	struct worker w[NTHREADS];
	pthread_t threads[NTHREADS];
	int i, failed = 0;

	if (argc != NTHREADS + 2) {
		fprintf(stderr, "usage: %s file1 file2 loops\n",
		    program_name);
		return (2);
	}
	alarm(TIME_LIMIT); /* a hang is a failure */

	if ((e = gfarm_initialize(&argc, &argv)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: gfarm_initialize: %s\n",
		    program_name, gfarm_error_string(e));
		return (2);
	}
	loops = atoi(argv[NTHREADS + 1]);
	for (i = 0; i < NTHREADS; i++) {
		memset(&w[i], 0, sizeof(w[i]));
		w[i].id = i;
		w[i].path = argv[1 + i];
		if (pthread_create(&threads[i], NULL, worker_run, &w[i])
		    != 0) {
			fprintf(stderr, "%s: pthread_create failed\n",
			    program_name);
			return (2);
		}
	}
	for (i = 0; i < NTHREADS; i++) {
		pthread_join(threads[i], NULL);
		failed |= w[i].failed;
	}

	if ((e = gfarm_terminate()) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: gfarm_terminate: %s\n",
		    program_name, gfarm_error_string(e));
		return (2);
	}
	return (failed ? 1 : 0);
}
