/*
 * Send requests which are cut off in the middle of a string, and check
 * that gfmd is still alive.
 *
 * gfp_xdr_vrecv_free() frees the strings which were received before the
 * error, and a protocol handler which frees them again in its own error
 * handling made gfmd abort by a double free.
 *
 * The liveness is checked by an uncached connection which is kept open
 * while the requests are sent, because it is broken if gfmd dies, even
 * if gfmd is started again.
 */

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <gfarm/gfarm.h>

#include "gfp_xdr.h"
#include "gfm_proto.h"
#include "gfm_client.h"
#include "lookup.h"

/* where a request is cut off */
#define	CUT_IN_1ST_STRING	0 /* the length of the 1st string is sent */
#define	CUT_BEFORE_2ND_STRING	1 /* the 1st string is sent */
#define	CUT_IN_2ND_STRING	2 /* the length of the 2nd string is sent */

#define	BOGUS_LENGTH		100 /* a body which is never sent */

static const char *program_name = "truncated_request";

static gfarm_error_t
connect_to_gfmd(struct gfm_connection *base, struct gfm_connection **gfmp)
{
	return (gfm_client_connect(gfm_client_hostname(base),
	    gfm_client_port(base), gfm_client_username(base), gfmp, NULL));
}

static gfarm_error_t
send_truncated_request(struct gfm_connection *base, int command, int cut)
{
	gfarm_error_t e;
	struct gfm_connection *gfm;
	struct gfp_xdr *conn;

	if ((e = connect_to_gfmd(base, &gfm)) != GFARM_ERR_NO_ERROR)
		return (e);

	conn = gfm_client_connection_conn(gfm);
	switch (cut) {
	case CUT_IN_1ST_STRING:
		e = gfp_xdr_send(conn, "ii", (gfarm_int32_t)command,
		    (gfarm_int32_t)BOGUS_LENGTH);
		break;
	case CUT_BEFORE_2ND_STRING:
		e = gfp_xdr_send(conn, "is", (gfarm_int32_t)command, "a_host");
		break;
	case CUT_IN_2ND_STRING:
		e = gfp_xdr_send(conn, "isi", (gfarm_int32_t)command, "a_host",
		    (gfarm_int32_t)BOGUS_LENGTH);
		break;
	default:
		e = GFARM_ERR_INVALID_ARGUMENT;
		break;
	}
	if (e == GFARM_ERR_NO_ERROR)
		e = gfp_xdr_flush(conn);

	/* an uncached connection is closed here, thus gfmd sees the EOF */
	gfm_client_connection_free(gfm);

	return (e);
}

static gfarm_error_t
gfmd_is_alive(struct gfm_connection *gfm)
{
	gfarm_error_t e;
	int nhosts;
	struct gfarm_host_info *hosts;

	if ((e = gfm_client_host_info_get_all(gfm, &nhosts, &hosts))
	    != GFARM_ERR_NO_ERROR)
		return (e);
	gfarm_host_info_free_all(nhosts, hosts);
	return (GFARM_ERR_NO_ERROR);
}

int
main(int argc, char **argv)
{
	gfarm_error_t e;
	struct gfm_connection *base, *checker;
	int i, cut, commands[] = {
		GFM_PROTO_FSNGROUP_GET_BY_HOSTNAME,	/* "s" */
		GFM_PROTO_FSNGROUP_MODIFY		/* "ss" */
	};

	if ((e = gfarm_initialize(&argc, &argv)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: gfarm_initialize: %s\n",
		    program_name, gfarm_error_string(e));
		return (2);
	}

	/* to know where and as whom to connect */
	if ((e = gfm_client_connection_and_process_acquire_by_path("/", &base))
	    != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: connecting to gfmd: %s\n",
		    program_name, gfarm_error_string(e));
		return (2);
	}
	if ((e = connect_to_gfmd(base, &checker)) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: the connection to check: %s\n",
		    program_name, gfarm_error_string(e));
		return (2);
	}

	for (i = 0; i < GFARM_ARRAY_LENGTH(commands); i++) {
		for (cut = CUT_IN_1ST_STRING; cut <= CUT_IN_2ND_STRING; cut++) {
			gfarm_error_t e_sent =
			    send_truncated_request(base, commands[i], cut);

			/* let gfmd handle the EOF before the check below */
			sleep(1);

			if ((e = gfmd_is_alive(checker))
			    != GFARM_ERR_NO_ERROR) {
				fprintf(stderr, "%s: gfmd did not survive "
				    "request %d cut at %d: %s\n",
				    program_name, commands[i], cut,
				    gfarm_error_string(e));
				return (1);
			}
			if (e_sent != GFARM_ERR_NO_ERROR) {
				fprintf(stderr,
				    "%s: sending request %d cut at %d: %s\n",
				    program_name, commands[i], cut,
				    gfarm_error_string(e_sent));
				return (2);
			}
		}
	}

	gfm_client_connection_free(checker);
	if ((e = gfarm_terminate()) != GFARM_ERR_NO_ERROR) {
		fprintf(stderr, "%s: gfarm_terminate: %s\n",
		    program_name, gfarm_error_string(e));
		return (2);
	}
	return (0);
}
