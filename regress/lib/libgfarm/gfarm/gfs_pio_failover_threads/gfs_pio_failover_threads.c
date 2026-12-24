/*
 * Threads, each with its own file opened for reading, use their files
 * while some of them fail over the connection to gfmd at the same time.
 * The threads share the connection to gfmd, which libgfarm shares in
 * a process.  A failover reopens all the opened files of the process
 * with a new connection.  It works even when gfmd is not failed over.
 *
 * Without the serialization of the failovers, a failover replaced the
 * descriptor and freed the connection of a file while another thread
 * used them, and the process aborted or crashed.  An alarm limits the
 * time, so that a hang fails the test.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <gfarm/gfarm.h>

#include "gfs_failover.h"

#define	NTHREADS	4	/* the first half fail over */
#define	BUFSIZE		256
#define	TIME_LIMIT	60	/* seconds */

static const char *program_name = "gfs_pio_failover_threads";
static int loops;

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int nready, nfailover_started, nfailover_done;

struct worker {
	const char *path;
	int id;
	int failed;
	int count;
	int count_during_failovers;	/* of the reads by a reader */
	char data[BUFSIZE];
	int size;
};

/* pthread_barrier_t is not available on some OSes */
static void
wait_for_start(void)
{
	pthread_mutex_lock(&mutex);
	if (++nready == NTHREADS)
		pthread_cond_broadcast(&cond);
	else {
		while (nready < NTHREADS)
			pthread_cond_wait(&cond, &mutex);
	}
	pthread_mutex_unlock(&mutex);
}

static int
failover_done(void)
{
	int done;

	pthread_mutex_lock(&mutex);
	done = nfailover_done == NTHREADS / 2;
	pthread_mutex_unlock(&mutex);
	return (done);
}

static void
set_failover_done(void)
{
	pthread_mutex_lock(&mutex);
	nfailover_done++;
	pthread_mutex_unlock(&mutex);
}

static void
set_failover_started(void)
{
	pthread_mutex_lock(&mutex);
	nfailover_started++;
	pthread_mutex_unlock(&mutex);
}

/* a failover has started, and some threads have not finished them */
static int
failovers_in_progress(void)
{
	int b;

	pthread_mutex_lock(&mutex);
	b = nfailover_started > 0 && nfailover_done < NTHREADS / 2;
	pthread_mutex_unlock(&mutex);
	return (b);
}

static void
error(struct worker *w, const char *diag, int i, gfarm_error_t e)
{
	fprintf(stderr, "%s: [%d] %s %d: %s\n", program_name, w->id,
	    diag, i, gfarm_error_string(e));
	w->failed = 1;
}

/* read the whole file with gfs_pio_pread(), and gfs_fstat() it */
static void
check_file(struct worker *w, GFS_File gf, int i)
{
	gfarm_error_t e;
	struct gfs_stat st;
	char buf[BUFSIZE];
	int n;

	if ((e = gfs_pio_pread(gf, buf, sizeof(buf), 0, &n))
	    != GFARM_ERR_NO_ERROR)
		error(w, "pread", i, e);
	else if (n != w->size || memcmp(buf, w->data, n) != 0)
		error(w, "pread data mismatch", i, GFARM_ERR_UNKNOWN);
	else if ((e = gfs_fstat(gf, &st)) != GFARM_ERR_NO_ERROR)
		error(w, "fstat", i, e);
	else {
		if (st.st_size != w->size)
			error(w, "fstat size mismatch", i, GFARM_ERR_UNKNOWN);
		gfs_stat_free(&st);
	}
}

static void *
worker_run(void *arg)
{
	struct worker *w = arg;
	gfarm_error_t e;
	GFS_File gf;
	int i, does_failover = w->id < NTHREADS / 2;

	if ((e = gfs_pio_open(w->path, GFARM_FILE_RDONLY, &gf))
	    != GFARM_ERR_NO_ERROR) {
		error(w, "open", 0, e);
		gf = NULL;
	} else if ((e = gfs_pio_pread(gf, w->data, sizeof(w->data), 0,
	    &w->size)) != GFARM_ERR_NO_ERROR)
		error(w, "the first read", 0, e);

	wait_for_start();

	for (i = 0; !w->failed &&
	    (does_failover ? i < loops : !failover_done()); i++) {
		int during;

		if (does_failover) {
			set_failover_started();
			if ((e = gfs_pio_failover(gf)) != GFARM_ERR_NO_ERROR) {
				error(w, "failover", i, e);
				break;
			}
		}
		during = failovers_in_progress();
		check_file(w, gf, i);
		w->count++;
		/* the read started and ended while failovers went on */
		if (during && failovers_in_progress())
			w->count_during_failovers++;
	}
	if (does_failover)
		set_failover_done();
	if (gf != NULL && (e = gfs_pio_close(gf)) != GFARM_ERR_NO_ERROR)
		error(w, "close", 0, e);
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
		fprintf(stderr, "usage: %s file1 file2 file3 file4 loops\n",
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
	if (!failed) {
		/*
		 * the readers must have read during the failovers.
		 * w->count is not used: a reader which was blocked during
		 * all the failovers still counts the read after them.
		 */
		for (i = NTHREADS / 2; i < NTHREADS; i++) {
			if (w[i].count_during_failovers == 0) {
				fprintf(stderr, "%s: [%d] did not read "
				    "during the failovers (%d reads)\n",
				    program_name, i, w[i].count);
				failed = 1;
			}
		}
	}

	if ((e = gfarm_terminate()) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: gfarm_terminate: %s\n",
		    program_name, gfarm_error_string(e));
		return (2);
	}
	return (failed ? 1 : 0);
}
