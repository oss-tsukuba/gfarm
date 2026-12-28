/*
 * The connection to gfmd is replaced by a new one without a failover,
 * and a file is opened with the new one on the gfsd which files opened
 * with the old one are using.
 *
 * This is what happens when the connection is broken while a failover
 * is in progress: an operation gets the error and purges the connection
 * which the failover has just made, and the failover ends and clears
 * the detection.  The next operation makes a new connection then,
 * although the files remain opened with the purged one.
 *
 * gfsd identifies a file by its descriptor number in the process of
 * the connection to gfmd.  If the connection to gfsd were set to
 * the process of the new one here, the files opened with the old one
 * would read the files of the new one which have the same number.
 * A read must not return the data of another file, and must succeed:
 * the file opened with the new one uses another connection to gfsd.
 *
 * Then the connection to gfmd is replaced again after the files are
 * closed.  Nothing uses the connection to gfsd, and a file must be
 * usable with the new process without a failover.
 *
 * The files must be on the same gfsd, and not on the host of the client.
 * Otherwise they are read without gfsd or with different connections,
 * and this does not test the problem.
 *
 * An alarm limits the time, so that a hang fails the test.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#include <gfarm/gfarm.h>

#include "gfm_client.h"
#include "lookup.h"
#include "filesystem.h"

#define	NFILES	3
#define	BUFSIZE	1024	/* larger than the files */
#define	TIME_LIMIT	60	/* seconds */

static const char *program_name = "gfs_pio_failover_replaced";
static int failed;

struct file {
	const char *path;
	GFS_File gf;
	char data[BUFSIZE];
	int size;
};
static struct file files[NFILES];

static void
check(const char *diag, gfarm_error_t e)
{
	if (e == GFARM_ERR_NO_ERROR)
		return;
	fprintf(stderr, "%s: %s: %s\n", program_name, diag,
	    gfarm_error_string(e));
	exit(1);
}

static void
read_file(struct file *f, const char *diag)
{
	gfarm_error_t e;
	char buf[BUFSIZE];
	int n;

	e = gfs_pio_pread(f->gf, buf, sizeof(buf), 0, &n);
	if (e != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: %s: pread %s: %s\n", program_name, diag,
		    f->path, gfarm_error_string(e));
		failed = 1;
	} else if (n != f->size || memcmp(buf, f->data, n) != 0) {
		fprintf(stderr, "%s: %s: pread %s: data mismatch\n",
		    program_name, diag, f->path);
		failed = 1;
	}
}

/*
 * emulate it: purge the connection, and clear the detection as a failover
 * in progress does at its end
 */
static struct gfarm_filesystem *
replace_connection(const char *path)
{
	struct gfm_connection *gfm_server;
	struct gfarm_filesystem *fs;

	check("gfm_client_connection_and_process_acquire_by_path",
	    gfm_client_connection_and_process_acquire_by_path(path,
	    &gfm_server));
	fs = gfarm_filesystem_get_by_connection(gfm_server);
	if (shutdown(gfm_client_connection_fd(gfm_server), SHUT_RDWR) == -1) {
		perror("shutdown");
		exit(1);
	}
	gfm_client_purge_from_cache(gfm_server);
	gfarm_filesystem_set_failover_detected(fs, 0);
	gfm_client_connection_free(gfm_server);
	return (fs);
}

int
main(int argc, char **argv)
{
	gfarm_error_t e;
	struct file *f;
	struct gfarm_filesystem *fs;
	int i, n, fc;

	alarm(TIME_LIMIT); /* a hang is a failure */
	check("gfarm_initialize", gfarm_initialize(&argc, &argv));
	if (argc != 1 + NFILES) {
		fprintf(stderr, "Usage: %s <file>...(%d files)\n",
		    program_name, NFILES);
		return (2);
	}
	for (i = 0; i < NFILES; i++)
		files[i].path = argv[1 + i];

	/*
	 * the last file is opened after the replacement.  its descriptor
	 * has the same number as that of the first file, which has
	 * different contents.  that of the second file is not valid in
	 * the new process.
	 */
	for (i = 0; i < NFILES; i++) {
		f = &files[i];
		if (i == NFILES - 1)
			replace_connection(f->path);
		e = gfs_pio_open(f->path, GFARM_FILE_RDONLY, &f->gf);
		check(f->path, e);
		if (i < NFILES - 1) { /* the expected data */
			e = gfs_pio_pread(f->gf, f->data, sizeof(f->data), 0,
			    &n);
			check(f->path, e);
			f->size = n;
		}
	}
	/*
	 * the expected data of the last file.  this is the first use of
	 * a connection to gfsd with the new connection to gfmd, which
	 * must not reset the connection to gfsd of the other files.
	 * the data is correct even if it does, since the connection to
	 * gfsd is set to its process then.
	 */
	f = &files[NFILES - 1];
	e = gfs_pio_pread(f->gf, f->data, sizeof(f->data), 0, &n);
	check(f->path, e);
	f->size = n;
	for (i = 0; i < NFILES; i++)
		if (files[i].size == 0) {
			fprintf(stderr, "%s: %s is empty\n", program_name,
			    files[i].path);
			return (1);
		}

	for (n = 0; n < 2; n++)
		for (i = 0; i < NFILES; i++)
			read_file(&files[i], n == 0 ? "first" : "second");

	for (i = 0; i < NFILES; i++) {
		e = gfs_pio_close(files[i].gf);
		if (e != GFARM_ERR_NO_ERROR) {
			fprintf(stderr, "%s: close %s: %s\n", program_name,
			    files[i].path, gfarm_error_string(e));
			failed = 1;
		}
	}

	/*
	 * nothing uses the connection to gfsd now.  when the connection
	 * to gfmd is replaced again, a connection to gfsd must be
	 * usable with the new process without a failover.
	 */
	f = &files[0];
	fs = replace_connection(f->path);
	fc = gfarm_filesystem_failover_count(fs);
	e = gfs_pio_open(f->path, GFARM_FILE_RDONLY, &f->gf);
	check(f->path, e);
	read_file(f, "unused");
	if (gfarm_filesystem_failover_count(fs) != fc) {
		fprintf(stderr, "%s: failed over although nothing used "
		    "the connection to gfsd\n", program_name);
		failed = 1;
	}
	e = gfs_pio_close(f->gf);
	if (e != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: close %s: %s\n", program_name,
		    f->path, gfarm_error_string(e));
		failed = 1;
	}
	check("gfarm_terminate", gfarm_terminate());
	return (failed);
}
