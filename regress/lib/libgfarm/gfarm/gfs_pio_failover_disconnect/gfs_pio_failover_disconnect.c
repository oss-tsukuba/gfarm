/*
 * A thread breaks the connection to gfmd by shutdown(2) repeatedly,
 * while other threads use files, a directory and paths.  The threads
 * detect the error at the same time, and fail over.  Unlike
 * gfs_pio_failover(), this is what happens when gfmd fails over.
 * It works even when gfmd is not failed over.
 *
 * The threads must not get any error, since the operations are retried
 * after the failover.  The connection is broken again after the
 * failover ends and every thread completes an operation, since an
 * operation is retried only once.
 *
 * Then the connection is broken also while a failover is in progress.
 * The threads may get errors then, e.g. a file whose reopen fails keeps
 * failing (#1444), but the process must not crash or hang, and a new
 * operation must succeed after that.
 *
 * An alarm limits the time, so that a hang fails the test.
 */

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#include <gfarm/gfarm.h>

#include "gfm_client.h"
#include "gfs_failover.h"
#include "lookup.h"
#include "filesystem.h"

#define	NREADERS	2	/* read their own file */
#define	NSHARERS	2	/* read a shared file */
#define	NWORKERS	(NREADERS + NSHARERS + 3) /* + opener, dir, stat */
#define	BUFSIZE		1024	/* larger than the files */
#define	NFLAPS		6	/* breaks during a failover */
#define	FLAP_INTERVAL	2000	/* microseconds, * 1..NFLAPS */
#define	FAILOVER_WAIT	10	/* seconds to wait for a failover */
#define	POLL_INTERVAL	10000	/* microseconds */
#define	TIME_LIMIT	60	/* seconds */

static const char *program_name = "gfs_pio_failover_disconnect";

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static int done, allow_errors;
static GFS_File shared_gf;

struct worker {
	void *(*run)(void *);
	const char *path;
	int id;
	int failed;
	int count;		/* the operations, under the mutex */
	int nallowed;		/* the errors allowed, it stops then */
	char data[BUFSIZE];
	int size;
};
static struct worker workers[NWORKERS];

static void
error(struct worker *w, const char *diag, int i, gfarm_error_t e)
{
	int allowed;

	pthread_mutex_lock(&mutex);
	allowed = allow_errors;
	if (allowed)
		w->nallowed++;	/* a file may keep failing, see #1444 */
	else
		w->failed = 1;
	pthread_mutex_unlock(&mutex);
	if (!allowed)
		fprintf(stderr, "%s: [%d] %s %d: %s\n", program_name, w->id,
		    diag, i, gfarm_error_string(e));
}

static int
has_failed(struct worker *w)
{
	int b;

	pthread_mutex_lock(&mutex);
	b = w->failed;
	pthread_mutex_unlock(&mutex);
	return (b);
}

/* whether the worker should stop */
static int
has_stopped(struct worker *w)
{
	int b;

	pthread_mutex_lock(&mutex);
	b = w->failed || w->nallowed > 0 || done;
	pthread_mutex_unlock(&mutex);
	return (b);
}

static void
progress(struct worker *w)
{
	pthread_mutex_lock(&mutex);
	w->count++;
	pthread_mutex_unlock(&mutex);
}

static int
count_of(struct worker *w)
{
	int n;

	pthread_mutex_lock(&mutex);
	n = w->count;
	pthread_mutex_unlock(&mutex);
	return (n);
}

/* read the whole file, and compare it with the first read */
static void
check_file(struct worker *w, GFS_File gf, int i)
{
	gfarm_error_t e;
	char buf[BUFSIZE];
	int n;

	if ((e = gfs_pio_pread(gf, buf, sizeof(buf), 0, &n))
	    != GFARM_ERR_NO_ERROR)
		error(w, "pread", i, e);
	else if (n != w->size || memcmp(buf, w->data, n) != 0)
		error(w, "pread data mismatch", i, GFARM_ERR_UNKNOWN);
}

static gfarm_error_t
first_read(struct worker *w, GFS_File gf)
{
	gfarm_error_t e = gfs_pio_pread(gf, w->data, sizeof(w->data), 0,
	    &w->size);

	if (e != GFARM_ERR_NO_ERROR)
		error(w, "the first read", 0, e);
	return (e);
}

static void *
reader_run(void *arg)
{
	struct worker *w = arg;
	gfarm_error_t e;
	GFS_File gf;
	int i;

	if ((e = gfs_pio_open(w->path, GFARM_FILE_RDONLY, &gf))
	    != GFARM_ERR_NO_ERROR) {
		error(w, "open", 0, e);
		return (NULL);
	}
	if (first_read(w, gf) == GFARM_ERR_NO_ERROR) {
		for (i = 0; !has_stopped(w); i++, progress(w))
			check_file(w, gf, i);
	}
	if ((e = gfs_pio_close(gf)) != GFARM_ERR_NO_ERROR)
		error(w, "close", 0, e);
	return (NULL);
}

static void *
sharer_run(void *arg)
{
	struct worker *w = arg;
	int i;

	if (first_read(w, shared_gf) != GFARM_ERR_NO_ERROR)
		return (NULL);
	for (i = 0; !has_stopped(w); i++, progress(w))
		check_file(w, shared_gf, i);
	return (NULL);
}

static void *
opener_run(void *arg)
{
	struct worker *w = arg;
	gfarm_error_t e;
	GFS_File gf;
	int i;

	for (i = 0; !has_stopped(w); i++, progress(w)) {
		if ((e = gfs_pio_open(w->path, GFARM_FILE_RDONLY, &gf))
		    != GFARM_ERR_NO_ERROR) {
			error(w, "open", i, e);
			break;
		}
		if (i == 0)
			(void)first_read(w, gf);
		else
			check_file(w, gf, i);
		if ((e = gfs_pio_close(gf)) != GFARM_ERR_NO_ERROR)
			error(w, "close", i, e);
	}
	return (NULL);
}

/*
 * read the opened directory again and again.
 * the number of the entries is not checked, since a GFS_Dir reopened
 * by a failover reads the entries from the beginning again (#1445).
 */
static void *
dir_run(void *arg)
{
	struct worker *w = arg;
	gfarm_error_t e;
	GFS_Dir dir;
	struct gfs_dirent *ent;
	int i;

	if ((e = gfs_opendir(w->path, &dir)) != GFARM_ERR_NO_ERROR) {
		error(w, "opendir", 0, e);
		return (NULL);
	}
	for (i = 0; !has_stopped(w); i++, progress(w)) {
		if ((e = gfs_seekdir(dir, 0)) != GFARM_ERR_NO_ERROR) {
			error(w, "seekdir", i, e);
			break;
		}
		while ((e = gfs_readdir(dir, &ent)) == GFARM_ERR_NO_ERROR &&
		    ent != NULL)
			;
		if (e != GFARM_ERR_NO_ERROR)
			error(w, "readdir", i, e);
	}
	if ((e = gfs_closedir(dir)) != GFARM_ERR_NO_ERROR)
		error(w, "closedir", 0, e);
	return (NULL);
}

static void *
stat_run(void *arg)
{
	struct worker *w = arg;
	gfarm_error_t e;
	struct gfs_stat st;
	int i;

	for (i = 0; !has_stopped(w); i++, progress(w)) {
		if ((e = gfs_stat(w->path, &st)) != GFARM_ERR_NO_ERROR)
			error(w, "stat", i, e);
		else
			gfs_stat_free(&st);
	}
	return (NULL);
}

/*
 * wait until a failover by a thread starts and ends.
 * if fs is NULL, only until a failover in progress ends.
 */
static int
wait_for_failover(struct gfarm_filesystem *fs, int fc)
{
	int i;

	for (i = 0; (fs != NULL && gfarm_filesystem_failover_count(fs) == fc)
	    || gfs_pio_failover_in_progress(); i++) {
		if (i >= FAILOVER_WAIT * 1000000 / POLL_INTERVAL)
			return (0);
		usleep(POLL_INTERVAL);
	}
	return (1);
}

/* wait until every thread completes an operation, i.e. retries */
static int
wait_for_progress(void)
{
	int i, j, counts[NWORKERS];

	for (j = 0; j < NWORKERS; j++)
		counts[j] = count_of(&workers[j]);
	for (j = 0; j < NWORKERS; j++) {
		for (i = 0; count_of(&workers[j]) <= counts[j] + 1; i++) {
			if (has_failed(&workers[j]))
				return (0);
			if (i >= FAILOVER_WAIT * 1000000 / POLL_INTERVAL) {
				fprintf(stderr, "%s: [%d] no progress\n",
				    program_name, j);
				return (0);
			}
			usleep(POLL_INTERVAL);
		}
	}
	return (1);
}

/* break the connection to gfmd */
static int
break_connection(const char *path, struct gfarm_filesystem **fsp, int *fcp)
{
	gfarm_error_t e;
	struct gfm_connection *gfm_server;

	if ((e = gfm_client_connection_and_process_acquire_by_path(
	    path, &gfm_server)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: break: acquire: %s\n",
		    program_name, gfarm_error_string(e));
		return (0);
	}
	*fsp = gfarm_filesystem_get_by_connection(gfm_server);
	*fcp = gfarm_filesystem_failover_count(*fsp);
	shutdown(gfm_client_connection_fd(gfm_server), SHUT_RDWR);
	gfm_client_connection_free(gfm_server);
	return (1);
}

/*
 * break the connection, and wait until a thread fails over, and every
 * thread completes an operation after it.
 */
static int
break_connections(const char *path, int nbreaks)
{
	struct gfarm_filesystem *fs;
	int i, fc;

	for (i = 0; i < nbreaks; i++) {
		if (!break_connection(path, &fs, &fc))
			return (1);
		if (!wait_for_failover(fs, fc)) {
			fprintf(stderr, "%s: break %d: no failover\n",
			    program_name, i);
			return (1);
		}
		if (!wait_for_progress())
			return (1);
	}
	return (0);
}

/*
 * break the connection also while a failover is in progress.  errors
 * are allowed, but a new operation must succeed after that.
 */
static int
break_connections_during_failover(const char *path)
{
	gfarm_error_t e;
	struct gfarm_filesystem *fs;
	struct gfs_stat st;
	int i, fc;

	pthread_mutex_lock(&mutex);
	allow_errors = 1;
	pthread_mutex_unlock(&mutex);
	for (i = 1; i <= NFLAPS; i++) {
		if (!break_connection(path, &fs, &fc))
			return (1);
		usleep(FLAP_INTERVAL * i);
	}
	/* the last break may be of a connection which is not used */
	if (!wait_for_failover(NULL, 0)) {
		fprintf(stderr, "%s: the failover after the breaks during "
		    "a failover does not end\n", program_name);
		return (1);
	}
	/* an operation which detects the last break fails over again */
	for (i = 0; (e = gfs_stat(path, &st)) != GFARM_ERR_NO_ERROR; i++) {
		if (i >= FAILOVER_WAIT * 1000000 / POLL_INTERVAL) {
			fprintf(stderr, "%s: stat after the breaks during "
			    "a failover: %s\n", program_name,
			    gfarm_error_string(e));
			return (1);
		}
		usleep(POLL_INTERVAL);
	}
	gfs_stat_free(&st);
	return (0);
}

int
main(int argc, char **argv)
{
	gfarm_error_t e;
	struct worker *w = workers;
	pthread_t threads[NWORKERS];
	int i, failed = 0, nbreaks, nallowed = 0;
	const char *file1, *file2, *dir;

	if (argc != 5) {
		fprintf(stderr, "usage: %s file1 file2 dir nbreaks\n",
		    program_name);
		return (2);
	}
	alarm(TIME_LIMIT); /* a hang is a failure */
	signal(SIGPIPE, SIG_IGN); /* write to a broken connection */

	if ((e = gfarm_initialize(&argc, &argv)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: gfarm_initialize: %s\n",
		    program_name, gfarm_error_string(e));
		return (2);
	}
	file1 = argv[1];
	file2 = argv[2];
	dir = argv[3];
	nbreaks = atoi(argv[4]);
	if ((e = gfs_pio_open(file2, GFARM_FILE_RDONLY, &shared_gf))
	    != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: open %s: %s\n", program_name,
		    file2, gfarm_error_string(e));
		return (2);
	}
	for (i = 0; i < NWORKERS; i++) {
		w[i].id = i;
		if (i < NREADERS) {
			w[i].run = reader_run;
			w[i].path = i == 0 ? file1 : file2;
		} else if (i < NREADERS + NSHARERS) {
			w[i].run = sharer_run;
		} else if (i == NREADERS + NSHARERS) {
			w[i].run = opener_run;
			w[i].path = file1;
		} else if (i == NREADERS + NSHARERS + 1) {
			w[i].run = dir_run;
			w[i].path = dir;
		} else {
			w[i].run = stat_run;
			w[i].path = file1;
		}
		if (pthread_create(&threads[i], NULL, w[i].run, &w[i]) != 0) {
			fprintf(stderr, "%s: pthread_create failed\n",
			    program_name);
			return (2);
		}
	}

	failed = break_connections(dir, nbreaks);
	if (!failed)
		failed = break_connections_during_failover(dir);

	pthread_mutex_lock(&mutex);
	done = 1;
	pthread_mutex_unlock(&mutex);
	for (i = 0; i < NWORKERS; i++) {
		pthread_join(threads[i], NULL);
		failed |= w[i].failed;
		nallowed += w[i].nallowed;
	}
	/* the shared file may fail after the breaks during a failover */
	(void)gfs_pio_close(shared_gf);
	printf("errors allowed after the breaks during a failover: %d\n",
	    nallowed);
	if (!failed) {
		for (i = 0; i < NWORKERS; i++) {
			if (w[i].count == 0) {
				fprintf(stderr, "%s: [%d] did nothing\n",
				    program_name, i);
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
