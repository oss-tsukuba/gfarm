/*
 * A file opened for writing is reopened after a failover of
 * the connection to gfmd, and what is written before and after
 * the reopen must be kept.
 *
 * The failover is done with another file, and the previous connection
 * to gfmd is broken as if that gfmd were down.  The written file is not
 * reopened by the failover itself, but when it is used next:
 * - a file on the host of the client is reopened at the next write,
 *   although the write asks neither gfmd nor gfsd.
 * - a file on another host is written with the connection to gfsd of
 *   the previous process, and is reopened by gfs_fstat(), which asks
 *   gfmd and gets an error of the previous connection.
 * The file on the host of the client must be accessed directly
 * (direct_local_access is enabled, which is the default).
 *
 * Then the file is written, reopened, and closed without a write after
 * the reopen.  Its generation must be updated only once: the close for
 * the reopen reports the write, and the last close must not report
 * it again.
 *
 * The reopen must not truncate the file again, although it was opened
 * with GFARM_FILE_TRUNC.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#include <gfarm/gfarm.h>

#include "gfm_client.h"
#include "gfs_failover.h"
#include "gfs_misc.h"

#define	TIME_LIMIT	60	/* seconds */

static const char *program_name = "gfs_pio_failover_write";
static const char expected[] = "before,after,reopened";

static void
check(const char *diag, gfarm_error_t e)
{
	if (e == GFARM_ERR_NO_ERROR)
		return;
	fprintf(stderr, "%s: %s: %s\n", program_name, diag,
	    gfarm_error_string(e));
	exit(1);
}

static gfarm_uint64_t
generation(const char *path)
{
	struct gfs_stat st;
	gfarm_uint64_t gen;

	check(path, gfs_stat(path, &st));
	gen = st.st_gen;
	gfs_stat_free(&st);
	return (gen);
}

static void
write_and_flush(GFS_File gf, const char *s)
{
	int n, len = strlen(s);

	check("gfs_pio_write", gfs_pio_write(gf, s, len, &n));
	if (n != len) {
		fprintf(stderr, "%s: short write\n", program_name);
		exit(1);
	}
	check("gfs_pio_flush", gfs_pio_flush(gf));
}

int
main(int argc, char **argv)
{
	GFS_File gf, other;
	struct gfm_connection *gfm_server;
	struct gfs_stat st;
	char buf[sizeof(expected) + 1];
	gfarm_uint64_t gen;
	int n, local;

	alarm(TIME_LIMIT); /* a hang is a failure */
	check("gfarm_initialize", gfarm_initialize(&argc, &argv));
	if (argc != 4) {
		fprintf(stderr, "Usage: %s <file> <another file> "
		    "local|remote\n", program_name);
		return (2);
	}
	local = strcmp(argv[3], "local") == 0;
	check(argv[2], gfs_pio_open(argv[2], GFARM_FILE_RDONLY, &other));
	check(argv[1], gfs_pio_open(argv[1],
	    GFARM_FILE_WRONLY|GFARM_FILE_TRUNC, &gf));
	write_and_flush(gf, "before,");

	/* keep the reference, so that its address is not used again */
	gfm_server = gfs_pio_metadb(gf);
	gfm_client_connection_addref(gfm_server);
	check("gfs_pio_failover", gfs_pio_failover(other));
	if (gfs_pio_metadb(gf) != gfm_server) {
		fprintf(stderr, "%s: reopened by the failover of "
		    "another file\n", program_name);
		return (1);
	}
	if (shutdown(gfm_client_connection_fd(gfm_server), SHUT_RDWR) == -1) {
		perror("shutdown");
		return (1);
	}

	write_and_flush(gf, "after,");
	if (local && gfs_pio_metadb(gf) == gfm_server) {
		fprintf(stderr, "%s: the local file is not reopened "
		    "by the write\n", program_name);
		return (1);
	}
	check("gfs_fstat", gfs_fstat(gf, &st));
	gfs_stat_free(&st);
	if (gfs_pio_metadb(gf) == gfm_server) {
		fprintf(stderr, "%s: not reopened\n", program_name);
		return (1);
	}
	gfm_client_connection_free(gfm_server);

	write_and_flush(gf, "reopened");
	check("gfs_pio_close", gfs_pio_close(gf));
	check("gfs_pio_close", gfs_pio_close(other));

	check(argv[1], gfs_pio_open(argv[1], GFARM_FILE_RDONLY, &gf));
	check("gfs_pio_read", gfs_pio_read(gf, buf, sizeof(buf), &n));
	check("gfs_pio_close", gfs_pio_close(gf));
	if (n != sizeof(expected) - 1 || memcmp(buf, expected, n) != 0) {
		fprintf(stderr, "%s: %.*s: not what was written\n",
		    program_name, n, buf);
		return (1);
	}

	gen = generation(argv[1]);
	check(argv[1], gfs_pio_open(argv[1], GFARM_FILE_WRONLY, &gf));
	write_and_flush(gf, "once");
	check("gfs_pio_failover", gfs_pio_failover(gf));
	check("gfs_pio_close", gfs_pio_close(gf));
	if (generation(argv[1]) != gen + 1) {
		fprintf(stderr, "%s: the generation is updated %d times "
		    "by a write\n", program_name,
		    (int)(generation(argv[1]) - gen));
		return (1);
	}
	check("gfarm_terminate", gfarm_terminate());
	return (0);
}
