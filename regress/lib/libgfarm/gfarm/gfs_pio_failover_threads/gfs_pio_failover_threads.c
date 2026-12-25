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
 *
 * Other threads share one GFS_File, and fail over with it and read it.
 * A thread which waits for a failover in the middle of an operation
 * releases the file.  Another thread sharing the file took it then,
 * used the file in the middle of the operation and crashed, or held it
 * while waiting for the failover, and the failover waited forever.
 *
 * Other threads open, read and close a file repeatedly.  A file opened
 * just before a failover by another thread ended was not reopened by it.
 * An opened file must use the connection of the latest failover.
 *
 * Every GFS_File is of a different file with different contents, so
 * that a read with a descriptor of another file is detected.  After
 * gfs_pio_failover(), the file must use a connection made by a failover
 * which ended after the call started.
 *
 * The first half of the threads decide when the failovers end.  They
 * go on until every other thread has completed an operation during
 * them, since such a thread may not get its turn between the failovers
 * on a slow host.  They give up after GIVE_UP_TIME, and the test fails
 * then, telling the threads which did not.
 *
 * While a thread holds a file, the failover count of the filesystem
 * does not change, since the failover thread takes all the files before
 * it changes the count.  The connection of the file is compared with
 * it then.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include <gfarm/gfarm.h>

#include "gfs_failover.h"
#include "gfs_misc.h"
#include "gfm_client.h"
#include "filesystem.h"

#define	NTHREADS	4	/* the first half fail over */
#define	NSHARERS	3	/* share a GFS_File, and fail over with it */
#define	NOPENERS	4	/* open and close a file repeatedly */
#define	NWORKERS	(NTHREADS + NSHARERS + NOPENERS)
#define	NFILES		(NTHREADS + 1 + NOPENERS) /* + 1: the shared file */
/* the threads which must work during the failovers, but the first half */
#define	NBYSTANDERS	(NTHREADS - NTHREADS / 2 + NSHARERS + NOPENERS)
#define	GIVE_UP_TIME	20	/* seconds, less than TIME_LIMIT */
#define	BUFSIZE		1024	/* larger than the files */
#define	TIME_LIMIT	60	/* seconds */

static const char *program_name = "gfs_pio_failover_threads";
static int loops;

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int nready, nfailover_started, nfailover_done;
static int nworked_during_failovers, nfailed;
static time_t start_time;
static GFS_File shared_gf;
static struct gfarm_filesystem *fs;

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
	if (++nready == NWORKERS)
		pthread_cond_broadcast(&cond);
	else {
		while (nready < NWORKERS)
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
set_failed(struct worker *w)
{
	w->failed = 1;
	pthread_mutex_lock(&mutex);
	nfailed++;
	pthread_mutex_unlock(&mutex);
}

static void
error(struct worker *w, const char *diag, int i, gfarm_error_t e)
{
	fprintf(stderr, "%s: [%d] %s %d: %s\n", program_name, w->id,
	    diag, i, gfarm_error_string(e));
	set_failed(w);
}

/* an operation of `w' started and ended while failovers went on */
static void
worked_during_failovers(struct worker *w)
{
	if (w->count_during_failovers++ == 0) {
		pthread_mutex_lock(&mutex);
		nworked_during_failovers++;
		pthread_mutex_unlock(&mutex);
	}
}

/* whether the failovers should go on after `loops' */
static int
more_failovers(int i)
{
	int more;

	if (i < loops)
		return (1);
	/* give up before the alarm, to tell which thread did not work */
	if (time(NULL) - start_time >= GIVE_UP_TIME)
		return (0);
	pthread_mutex_lock(&mutex);
	more = nworked_during_failovers < NBYSTANDERS && nfailed == 0;
	pthread_mutex_unlock(&mutex);
	return (more);
}

/* the failover count of the connection of `gf' */
static int
file_failover_count(GFS_File gf)
{
	int fc;

	gfs_pio_file_lock(gf, __func__);
	fc = gfm_client_connection_failover_count(gfs_pio_metadb(gf));
	gfs_pio_file_unlock(gf, __func__);
	return (fc);
}

/* `gf' must not be missed by the failovers which have ended */
static void
check_connection(struct worker *w, GFS_File gf, int i)
{
	int fc, ffc;

	gfs_pio_file_lock(gf, __func__);
	fc = gfarm_filesystem_failover_count(fs);
	ffc = gfm_client_connection_failover_count(gfs_pio_metadb(gf));
	gfs_pio_file_unlock(gf, __func__);
	if (ffc != fc) {
		fprintf(stderr, "%s: [%d] %d: failover count of the file %d, "
		    "of the filesystem %d\n", program_name, w->id, i, ffc, fc);
		set_failed(w);
	}
}

/* gfs_pio_failover(), which must reopen `gf' with a new connection */
static gfarm_error_t
failover(struct worker *w, GFS_File gf, int i)
{
	gfarm_error_t e;
	int fc = gfarm_filesystem_failover_count(fs);

	if ((e = gfs_pio_failover(gf)) != GFARM_ERR_NO_ERROR)
		error(w, "failover", i, e);
	else if (file_failover_count(gf) <= fc) {
		e = GFARM_ERR_UNKNOWN;
		error(w, "not reopened by the failover", i, e);
	}
	return (e);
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
	    (does_failover ? more_failovers(i) : !failover_done()); i++) {
		int during;

		if (does_failover) {
			set_failover_started();
			if (failover(w, gf, i) != GFARM_ERR_NO_ERROR)
				break;
		}
		during = failovers_in_progress();
		check_file(w, gf, i);
		w->count++;
		/*
		 * the read started and ended while failovers went on.
		 * the threads which fail over are not counted: they
		 * decide when the failovers end, see more_failovers().
		 */
		if (!does_failover && during && failovers_in_progress())
			worked_during_failovers(w);
	}
	if (does_failover)
		set_failover_done();
	if (gf != NULL && (e = gfs_pio_close(gf)) != GFARM_ERR_NO_ERROR)
		error(w, "close", 0, e);
	return (NULL);
}

/* fail over with the shared file, and read it, until the failovers end */
static void *
sharer_run(void *arg)
{
	struct worker *w = arg;
	gfarm_error_t e;
	int i;

	if ((e = gfs_pio_pread(shared_gf, w->data, sizeof(w->data), 0,
	    &w->size)) != GFARM_ERR_NO_ERROR)
		error(w, "the first read", 0, e);

	wait_for_start();

	for (i = 0; !w->failed && !failover_done(); i++) {
		int during = failovers_in_progress();

		if (failover(w, shared_gf, i) == GFARM_ERR_NO_ERROR)
			check_file(w, shared_gf, i);
		w->count++;
		/* failed over and read while the other failovers went on */
		if (during && failovers_in_progress())
			worked_during_failovers(w);
	}
	return (NULL);
}

/* open, read and close the file, until the failovers end */
static void *
opener_run(void *arg)
{
	struct worker *w = arg;
	gfarm_error_t e, e2;
	GFS_File gf;
	int i;

	if ((e = gfs_pio_open(w->path, GFARM_FILE_RDONLY, &gf))
	    != GFARM_ERR_NO_ERROR)
		error(w, "the first open", 0, e);
	else {
		if ((e = gfs_pio_pread(gf, w->data, sizeof(w->data), 0,
		    &w->size)) != GFARM_ERR_NO_ERROR)
			error(w, "the first read", 0, e);
		if ((e = gfs_pio_close(gf)) != GFARM_ERR_NO_ERROR)
			error(w, "the first close", 0, e);
	}

	wait_for_start();

	for (i = 0; !w->failed && !failover_done(); i++) {
		int during = failovers_in_progress();

		if ((e = gfs_pio_open(w->path, GFARM_FILE_RDONLY, &gf))
		    != GFARM_ERR_NO_ERROR) {
			error(w, "open", i, e);
			break;
		}
		check_connection(w, gf, i);
		check_file(w, gf, i);
		if ((e2 = gfs_pio_close(gf)) != GFARM_ERR_NO_ERROR)
			error(w, "close", i, e2);
		w->count++;
		/* the open started and ended while failovers went on */
		if (during && failovers_in_progress())
			worked_during_failovers(w);
	}
	return (NULL);
}

int
main(int argc, char **argv)
{
	gfarm_error_t e;
	struct worker w[NWORKERS];
	pthread_t threads[NWORKERS];
	int i, failed = 0;

	if (argc != NFILES + 2) {
		fprintf(stderr, "usage: %s <%d files> <loops>\n",
		    program_name, NFILES);
		return (2);
	}
	alarm(TIME_LIMIT); /* a hang is a failure */
	start_time = time(NULL);

	if ((e = gfarm_initialize(&argc, &argv)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: gfarm_initialize: %s\n",
		    program_name, gfarm_error_string(e));
		return (2);
	}
	loops = atoi(argv[NFILES + 1]);
	if ((e = gfs_pio_open(argv[NTHREADS + 1], GFARM_FILE_RDONLY,
	    &shared_gf)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: open %s: %s\n", program_name,
		    argv[NTHREADS + 1], gfarm_error_string(e));
		return (2);
	}
	/* no other thread uses it yet */
	fs = gfarm_filesystem_get_by_connection(gfs_pio_metadb(shared_gf));
	for (i = 0; i < NWORKERS; i++) {
		memset(&w[i], 0, sizeof(w[i]));
		w[i].id = i;
		/* the files of the readers, the shared one, of the openers */
		w[i].path = argv[i < NTHREADS ? 1 + i :
		    i < NTHREADS + NSHARERS ? NTHREADS + 1 :
		    NTHREADS + 2 + (i - NTHREADS - NSHARERS)];
		if (pthread_create(&threads[i], NULL,
		    i < NTHREADS ? worker_run :
		    i < NTHREADS + NSHARERS ? sharer_run : opener_run,
		    &w[i]) != 0) {
			fprintf(stderr, "%s: pthread_create failed\n",
			    program_name);
			return (2);
		}
	}
	for (i = 0; i < NWORKERS; i++) {
		pthread_join(threads[i], NULL);
		failed |= w[i].failed;
	}
	if ((e = gfs_pio_close(shared_gf)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: close the shared file: %s\n",
		    program_name, gfarm_error_string(e));
		failed = 1;
	}
	if (!failed) {
		/*
		 * the readers, the sharers and the openers must have
		 * read during the failovers.  w->count is not used:
		 * a reader which was blocked during all the failovers
		 * still counts the read after them.
		 */
		for (i = NTHREADS / 2; i < NWORKERS; i++) {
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
