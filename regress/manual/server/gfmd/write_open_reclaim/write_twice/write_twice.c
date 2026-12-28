/*
 * opens a file for writing twice on a host, i.e. by one gfsd process,
 * writes "1111\n" by the first descriptor and "2222\n" after it by the
 * second one, and keeps both open until the end of the standard input.
 *
 * exit status: 0 if both closes succeed, 1 for a usage error,
 * 2 if an open or a write fails, 3 if a close fails.
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <gfarm/gfarm.h>

#include "queue.h"	/* for "gfs_pio.h" */
#include "gfs_pio.h"	/* for gfs_pio_internal_set_view_section() */

static int
open_write(const char *path, const char *host, gfarm_off_t off,
	const char *data, GFS_File *gfp)
{
	gfarm_error_t e;
	gfarm_off_t result;
	int n;

	if ((e = gfs_pio_open(path, GFARM_FILE_WRONLY, gfp))
	    != GFARM_ERR_NO_ERROR)
		fprintf(stderr, "gfs_pio_open: %s\n", gfarm_error_string(e));
	else if ((e = gfs_pio_internal_set_view_section(*gfp,
	    (char *)host))
	    != GFARM_ERR_NO_ERROR)
		fprintf(stderr, "set_view_section(%s): %s\n",
		    host, gfarm_error_string(e));
	else if ((e = gfs_pio_seek(*gfp, off, GFARM_SEEK_SET, &result))
	    != GFARM_ERR_NO_ERROR)
		fprintf(stderr, "gfs_pio_seek: %s\n", gfarm_error_string(e));
	else if ((e = gfs_pio_write(*gfp, data, 5, &n))
	    != GFARM_ERR_NO_ERROR)
		fprintf(stderr, "gfs_pio_write: %s\n", gfarm_error_string(e));
	else if ((e = gfs_pio_flush(*gfp)) != GFARM_ERR_NO_ERROR)
		fprintf(stderr, "gfs_pio_flush: %s\n", gfarm_error_string(e));
	return (e == GFARM_ERR_NO_ERROR);
}

int
main(int argc, char **argv)
{
	gfarm_error_t e;
	GFS_File gf1, gf2;
	int status = 0;
	char c;

	e = gfarm_initialize(&argc, &argv);
	if (e != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "gfarm_initialize: %s\n",
		    gfarm_error_string(e));
		return (2);
	}
	if (argc != 3) {
		fprintf(stderr, "usage: write_twice <host> <file>\n");
		return (1);
	}
	if (!open_write(argv[2], argv[1], 0, "1111\n", &gf1) ||
	    !open_write(argv[2], argv[1], 5, "2222\n", &gf2))
		return (2);

	while (read(0, &c, 1) > 0)
		;

	if ((e = gfs_pio_close(gf1)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "gfs_pio_close (1): %s\n",
		    gfarm_error_string(e));
		status = 3;
	}
	if ((e = gfs_pio_close(gf2)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "gfs_pio_close (2): %s\n",
		    gfarm_error_string(e));
		status = 3;
	}
	(void)gfarm_terminate();
	return (status);
}
