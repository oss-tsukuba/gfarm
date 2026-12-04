#include <errno.h>
#include <assert.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <netdb.h>
#include <sys/types.h>
#include <sys/stat.h>

#include <gfarm/gfarm.h>

#include <sasl/sasl.h>

#include "gfutil.h"
#include "gfevent.h"

#include "context.h"
#include "gfp_xdr.h"
#include "io_tls.h"
#include "auth.h"

#define staticp	(gfarm_ctxp->auth_sasl_client_static)

#define SASL_CLIENT_CONF	"gfarm-client"

#define SASL_JWT_PATH_ENV	"JWT_USER_PATH"
#define SASL_JWT_DIRNAME	"/tmp/jwt_user_u%lu"
#define SASL_JWT_BASENAME	"token.jwt"
#define SASL_PASSWORD_LEN_MAX	16384	/* enough size to hold OAuth JWT */

struct gfarm_auth_sasl_client_static {
	gfarm_error_t sasl_client_initialized;

	/* use static storage instead of malloc() to avoid race condition */
	union {
		char sasl_secret_password_storage[SASL_PASSWORD_LEN_MAX];
		double d; /* for alignment */
	} u;
};

gfarm_error_t
gfarm_auth_request_sasl_common(struct gfp_xdr *conn,
	const char *service_tag, const char *hostname,
	enum gfarm_auth_id_role self_role, const char *user,
	struct passwd *pwd, const char *diag)
{
	gfarm_error_t e;
	int save_errno, eof, r;
	char self_hsbuf[NI_MAXHOST + NI_MAXSERV];
	char peer_hsbuf[NI_MAXHOST + NI_MAXSERV];
	char *self_hs = self_hsbuf;
	char *peer_hs = peer_hsbuf;
	sasl_conn_t *sasl_conn;
	char *mechanism_candidates = NULL;
	const char *chosen_mechanism = NULL; /* sasl_conn owns this data */
	gfarm_int32_t error, step_type;
	const char *data = NULL; /* sasl_conn owns this data */
	unsigned len;

	/* sanity check, shouldn't happen */
	if (staticp->sasl_client_initialized != GFARM_ERR_NO_ERROR) {
		gflog_error(GFARM_MSG_1005322, "sasl_client_initialized: %s",
		    gfarm_error_string(staticp->sasl_client_initialized));
		return (staticp->sasl_client_initialized);
	}

	save_errno = gfarm_sasl_addr_string(gfp_xdr_fd(conn),
	    self_hsbuf, sizeof(self_hsbuf),
	    peer_hsbuf, sizeof(peer_hsbuf), hostname);
	if (save_errno == EAFNOSUPPORT) {
		/* sasl_client_new() doesn't work with AF_UNIX */
		self_hs = NULL;
		peer_hs = NULL;
	} else if (save_errno != 0) {
		gflog_debug(GFARM_MSG_1005672,
		    "%s: %s: gfarm_sasl_addr_string: %s",
		    diag, hostname, strerror(save_errno));
		return (gfarm_errno_to_error(save_errno));
	}

	e = gfp_xdr_tls_alloc(conn, gfp_xdr_fd(conn), GFP_XDR_TLS_INITIATE);
	if (e != GFARM_ERR_NO_ERROR) {
		/* is this case graceful? */
		gflog_debug(GFARM_MSG_1005673, "%s: %s: gfp_xdr_tls_alloc: %s",
		    diag, hostname, gfarm_error_string(e));
		return (e);
	}

	/*
	 * negotiation protocol phase 1:
	 *
	 * client: i:server_authentication_result
	 */
	error = gfarm_tls_server_cert_is_ok(conn, service_tag, hostname);

	if (error != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1005674,
		    "%s: %s: TLS %s server verification failed: %s",
		    diag, hostname, service_tag, gfarm_error_string(error));
	} else {
		gfarm_privilege_lock("sasl_client_new");
		r = sasl_client_new(SASL_CLIENT_CONF,
		    hostname, self_hs, peer_hs,
		    NULL, 0, &sasl_conn);
		gfarm_privilege_unlock("sasl_client_new");
		if (r != SASL_OK) {
			gflog_auth_notice(GFARM_MSG_1005323,
			    "%s: sasl_client_new(): %s",
			    hostname, sasl_errstring(r, NULL, NULL));
			error = GFARM_ERR_PROTOCOL_NOT_AVAILABLE;
		}
	}

	e = gfp_xdr_send(conn, "i", error);
	if (e == GFARM_ERR_NO_ERROR)
		e = gfp_xdr_flush(conn);
	if (error != GFARM_ERR_NO_ERROR || e != GFARM_ERR_NO_ERROR) {
		if (e != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1005675,
			    "%s: %s: gfp_xdr_send: %s",
			    diag, hostname, gfarm_error_string(e));
		}
		sasl_dispose(&sasl_conn);
		gfp_xdr_tls_reset(conn); /* XXX this is NOT graceful for now */
		/* XXX change this to GFARM_ERR_AUTHENTICATION if graceful */
		return (error != GFARM_ERR_NO_ERROR ?
		    GFARM_ERR_PROTOCOL_NOT_AVAILABLE : e);
	}


	/*
	 * negotiation protocol phase 2:
	 *
	 * server: s:mechanisms
	 * client: s:chosen_mechanism
	 * client: i:does_client_initial_response_exist?
	 * client:(b:client_initial_response) ... optional
	 */
	e = gfp_xdr_recv(conn, 1, &eof, "s", &mechanism_candidates);
	if (e != GFARM_ERR_NO_ERROR || eof ||
	    (mechanism_candidates == NULL || *mechanism_candidates == '\0')) {
		if (e != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1005676,
			    "%s: %s: SASL negotiation aborted: %s",
			    diag, hostname, gfarm_error_string(e));
		} else if (eof) {
			e = GFARM_ERR_UNEXPECTED_EOF;
			gflog_debug(GFARM_MSG_1005677,
			    "%s: %s: SASL negotiation aborted",
			    diag, hostname);
		} else {
			/* mechanism_candidates == "" means error */
			e = GFARM_ERR_AUTHENTICATION;
			gflog_auth_info(GFARM_MSG_1005678,
			    "%s: no SASL mechanism candidate, "
			    "skip SASL authentication",
			    hostname);
		}
		free(mechanism_candidates);
		sasl_dispose(&sasl_conn);
		gfp_xdr_tls_reset(conn);
		return (e);
	}

	if (gfarm_ctxp->sasl_mechanisms != NULL &&
	    !gfarm_sasl_mechanism_list_match(mechanism_candidates,
	    gfarm_ctxp->sasl_mechanisms)) {

		/* chosen_mechanism == "" means error */
		e = gfp_xdr_send(conn, "s", "");
		if (e == GFARM_ERR_NO_ERROR)
			e = gfp_xdr_flush(conn);
		if (e != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1005679,
			    "%s: %s: gfp_xdr_send: %s",
			    diag, hostname, gfarm_error_string(e));
		}

		gflog_auth_error(GFARM_MSG_1005680,
		    "%s: SASL mechanism mismatch, server: \"%s\" vs "
		    "client: \"%s\", skip SASL authentication",
		    hostname, mechanism_candidates,
		    gfarm_ctxp->sasl_mechanisms);
		free(mechanism_candidates);
		sasl_dispose(&sasl_conn);
		gfp_xdr_tls_reset(conn);
		return (GFARM_ERR_AUTHENTICATION);
	}

	/* choose a mechanism from the ones both sides allow */
	gfarm_sasl_mechanism_list_filter(mechanism_candidates,
	    gfarm_ctxp->sasl_mechanisms);
	gfarm_privilege_lock("sasl_client_start");
	r = sasl_client_start(sasl_conn, mechanism_candidates,
	    NULL, &data, &len, &chosen_mechanism);
	gfarm_privilege_unlock("sasl_client_start");
	free(mechanism_candidates);
	if (r != SASL_OK && r != SASL_CONTINUE) {
		gflog_auth_error(GFARM_MSG_1005324,
		    "%s: sasl_client_start(): %s, skip SASL authentication",
		    hostname, sasl_errstring(r, NULL, NULL));
		/* chosen_mechanism == "" means error */
		e = gfp_xdr_send(conn, "s", "");
		if (e == GFARM_ERR_NO_ERROR)
			e = gfp_xdr_flush(conn);
		if (e != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1005681,
			    "%s: %s: gfp_xdr_send: %s",
			    diag, hostname, gfarm_error_string(e));
		}
		sasl_dispose(&sasl_conn);
		gfp_xdr_tls_reset(conn);
		return (GFARM_ERR_AUTHENTICATION);
	}

	gflog_auth_info(GFARM_MSG_1005325, "%s: SASL using mechanism %s",
	    hostname, chosen_mechanism);

	if (data != NULL) {
		e = gfp_xdr_send(conn, "sib",
		    chosen_mechanism, (gfarm_int32_t)1, (size_t)len, data);
	} else {
		e = gfp_xdr_send(conn, "si",
		    chosen_mechanism, (gfarm_int32_t)0);
	}
	if (e == GFARM_ERR_NO_ERROR)
		e = gfp_xdr_flush(conn);
	if (e != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1005682, "%s: %s: gfp_xdr_send: %s",
		    diag, hostname, gfarm_error_string(e));
		/*
		 * it's OK to ignore this error,
		 * because next gfp_xdr_recv() will fail anyway.
		 */
	}

	for (;;) {
		char *response = NULL;
		size_t rsz;

		e = gfp_xdr_recv(conn, 1, &eof, "i", &step_type);
		if (e != GFARM_ERR_NO_ERROR || eof) {
			if (e == GFARM_ERR_NO_ERROR) /* i.e. eof */
				e = GFARM_ERR_UNEXPECTED_EOF;
			gflog_debug(GFARM_MSG_1005683,
			    "%s: %s: gfp_xdr_recv: %s",
			    diag, hostname, gfarm_error_string(e));
			sasl_dispose(&sasl_conn);
			gfp_xdr_tls_reset(conn); /* is this case graceful? */
			return (e);
		}
		if (step_type != GFARM_AUTH_SASL_STEP_CONTINUE)
			break;
		e = gfp_xdr_recv(conn, 1, &eof, "B", &rsz, &response);
		if (e != GFARM_ERR_NO_ERROR || eof) {
			if (e == GFARM_ERR_NO_ERROR) /* i.e. eof */
				e = GFARM_ERR_UNEXPECTED_EOF;
			gflog_debug(GFARM_MSG_1005684,
			    "%s: %s: gfp_xdr_recv: %s",
			    diag, hostname, gfarm_error_string(e));
			sasl_dispose(&sasl_conn);
			gfp_xdr_tls_reset(conn); /* is this case graceful? */
			return (e);
		}
		gfarm_privilege_lock("sasl_client_step");
		r = sasl_client_step(sasl_conn, response, rsz, NULL,
		    &data, &len);
		gfarm_privilege_unlock("sasl_client_step");
		if (data == NULL)
			len = 0; /* defensive programming */
		free(response);
		if (r != SASL_OK && r != SASL_CONTINUE) {
			gflog_auth_error(GFARM_MSG_1005326,
			    "%s: sasl_client_step(): %s",
			    hostname, sasl_errstring(r, NULL, NULL));
			sasl_dispose(&sasl_conn);
			gfp_xdr_tls_reset(conn); /* is this case graceful? */
			/*
			 * XXX change this to GFARM_ERR_AUTHENTICATION
			 * if graceful
			 */
			return (GFARM_ERR_PROTOCOL_NOT_AVAILABLE);
		}
		e = gfp_xdr_send(conn, "b", (size_t)len, data);
		if (e == GFARM_ERR_NO_ERROR)
			e = gfp_xdr_flush(conn);
		if (e != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1005685,
			    "%s: %s: gfp_xdr_send: %s",
			    diag, hostname, gfarm_error_string(e));
			sasl_dispose(&sasl_conn);
			gfp_xdr_tls_reset(conn); /* is this case graceful? */
			return (e);
		}
	}

	sasl_dispose(&sasl_conn);
	if (step_type == GFARM_AUTH_SASL_STEP_DONE) {
		return (GFARM_ERR_NO_ERROR);
	} else {
		gflog_auth_notice(GFARM_MSG_1005663,
		    "%s: SASL authentication failed", hostname);
		gfp_xdr_tls_reset(conn);
		return (GFARM_ERR_AUTHENTICATION);
	}
}

/*
 * multiplexed version of gfarm_auth_request_sasl()
 * for parallel authentication
 */

struct gfarm_auth_request_sasl_state {
	struct gfarm_eventqueue *q;
	struct gfarm_event *readable, *writable;
	struct gfp_xdr *conn;
	const char *service_tag, *hostname;
	int auth_timeout;
	void (*continuation)(void *);
	void *closure;
	const char *diag;

	sasl_conn_t *sasl_conn;
	const char *chosen_mechanism; /* sasl_conn owns this data */
	const char *data; /* sasl_conn owns this data */
	unsigned len;

	/* results */
	gfarm_error_t error;
};

static void
gfarm_auth_request_sasl_step(int events, int fd, void *closure,
	const struct timeval *t)
{
	gfarm_error_t e;
	struct gfarm_auth_request_sasl_state *state = closure;
	int rv, r, eof;
	gfarm_int32_t step_type;
	char *response;
	size_t rsz;

	if ((events & GFARM_EVENT_TIMEOUT) != 0) {
		assert(events == GFARM_EVENT_TIMEOUT);
		state->error = GFARM_ERR_OPERATION_TIMED_OUT;
		gflog_debug(GFARM_MSG_1005327,
		    "%s: receiving step_type: %s",
		    state->diag, gfarm_error_string(state->error));
		if (state->continuation != NULL)
			(*state->continuation)(state->closure);
		return;
	}

	assert(events == GFARM_EVENT_READ);
	e = gfp_xdr_recv(state->conn, 1, &eof, "i", &step_type);
	if (e == GFARM_ERR_NO_ERROR && eof)
		e = GFARM_ERR_UNEXPECTED_EOF;

	if (e != GFARM_ERR_NO_ERROR) {
		state->error = e;
		gflog_debug(GFARM_MSG_1005686, "%s: %s: gfp_xdr_recv: %s",
		    state->diag, state->hostname, gfarm_error_string(e));
	} else if (step_type == GFARM_AUTH_SASL_STEP_DONE) {
		/* leave state->error as is. i.e. GFARM_ERR_NO_ERROR */
	} else if (step_type != GFARM_AUTH_SASL_STEP_CONTINUE) {
		state->error = GFARM_ERR_AUTHENTICATION;
		gflog_auth_notice(GFARM_MSG_1005687,
		    "%s: SASL authentication failed", state->hostname);
	} else if ((e = gfp_xdr_recv(state->conn, 1, &eof, "B",
	    &rsz, &response)) != GFARM_ERR_NO_ERROR || eof) {
		if (e == GFARM_ERR_NO_ERROR) /* i.e. eof */
			e = GFARM_ERR_UNEXPECTED_EOF;
		state->error = e;
		gflog_debug(GFARM_MSG_1005688, "%s: %s: gfp_xdr_recv: %s",
		    state->diag, state->hostname, gfarm_error_string(e));
	} else {
		gfarm_privilege_lock("sasl_client_step");
		r = sasl_client_step(state->sasl_conn, response, rsz, NULL,
		    &state->data, &state->len);
		gfarm_privilege_unlock("sasl_client_step");
		if (state->data == NULL)
			state->len = 0; /* defensive programming */
		free(response);
		if (r != SASL_OK && r != SASL_CONTINUE) {
			gflog_auth_error(GFARM_MSG_1005328,
			    "%s: sasl_client_step(): %s",
			    state->hostname, sasl_errstring(r, NULL, NULL));
			/*
			 * XXX change this to GFARM_ERR_AUTHENTICATION
			 * if graceful
			 */
			state->error = GFARM_ERR_PROTOCOL_NOT_AVAILABLE;
		} else if ((e = gfp_xdr_send(state->conn, "b",
		    (size_t)state->len, state->data)) != GFARM_ERR_NO_ERROR ||
		    (e = gfp_xdr_flush(state->conn)) != GFARM_ERR_NO_ERROR) {
			state->error = e;
			gflog_debug(GFARM_MSG_1005689,
			    "%s: %s: gfp_xdr_send: %s",
			    state->diag, state->hostname,
			    gfarm_error_string(e));
		} else {
			struct timeval timeout;

			timeout.tv_sec = state->auth_timeout;
			timeout.tv_usec = 0;
			if ((rv = gfarm_eventqueue_add_event(state->q,
			    state->readable, &timeout)) == 0) {
				/*
				 * go to gfarm_auth_request_sasl_step()
				 */
				return;
			}
			state->error = gfarm_errno_to_error(rv);
			gflog_debug(GFARM_MSG_1005690,
			    "%s: %s: gfarm_eventqueue_add_event: %s",
			    state->diag, state->hostname, strerror(rv));
		}
	}

	if (state->continuation != NULL)
		(*state->continuation)(state->closure);
}

static void
gfarm_auth_request_sasl_send_chosen_mechanism(int events, int fd,
	void *closure, const struct timeval *t)
{
	gfarm_error_t e;
	struct gfarm_auth_request_sasl_state *state = closure;
	int rv;

	/*
	 * negotiation protocol phase 2:
	 *
	 * client: s:chosen_mechanism
	 * client: i:does_client_initial_response_exist?
	 * client:(b:client_initial_response) ... optional
	 */

	gflog_auth_info(GFARM_MSG_1005691, "%s: SASL using mechanism %s",
	    state->hostname, state->chosen_mechanism);

	if (state->data != NULL) {
		e = gfp_xdr_send(state->conn, "sib",
		    state->chosen_mechanism, (gfarm_int32_t)1,
		    (size_t)state->len, state->data);
	} else {
		e = gfp_xdr_send(state->conn, "si",
		    state->chosen_mechanism, (gfarm_int32_t)0);
	}
	if (e != GFARM_ERR_NO_ERROR ||
	    (e = gfp_xdr_flush(state->conn)) != GFARM_ERR_NO_ERROR) {
		state->error = e;
		gflog_debug(GFARM_MSG_1005692,
		    "%s: %s: gfp_xdr_send: %s",
		    state->diag, state->hostname, gfarm_error_string(e));
	} else {
		struct timeval timeout;

		gfarm_fd_event_set_callback(state->readable,
		    gfarm_auth_request_sasl_step, state);
		timeout.tv_sec = state->auth_timeout; timeout.tv_usec = 0;
		if ((rv = gfarm_eventqueue_add_event(state->q,
		    state->readable, &timeout)) == 0) {
			/*
			 * go to gfarm_auth_request_sasl_step()
			 */
			return;
		}
		state->error = gfarm_errno_to_error(rv);
		gflog_debug(GFARM_MSG_1005693,
		    "%s: %s: gfarm_eventqueue_add_event: %s",
		    state->diag, state->hostname, strerror(rv));
	}
	if (state->continuation != NULL)
		(*state->continuation)(state->closure);
}

static void
gfarm_auth_request_sasl_receive_mechanisms(int events, int fd, void *closure,
	const struct timeval *t)

{
	gfarm_error_t e;
	struct gfarm_auth_request_sasl_state *state = closure;
	int rv, r, eof;
	char *mechanism_candidates = NULL;

	if ((events & GFARM_EVENT_TIMEOUT) != 0) {
		assert(events == GFARM_EVENT_TIMEOUT);
		state->error = GFARM_ERR_OPERATION_TIMED_OUT;
		gflog_debug(GFARM_MSG_1005329,
		    "%s: receiving mechanisms: %s",
		    state->diag, gfarm_error_string(state->error));
		if (state->continuation != NULL)
			(*state->continuation)(state->closure);
		return;
	}

	/*
	 * negotiation protocol phase 2:
	 *
	 * server: s:mechanisms
	 */

	assert(events == GFARM_EVENT_READ);
	e = gfp_xdr_recv(state->conn, 1, &eof, "s", &mechanism_candidates);
	if (e == GFARM_ERR_NO_ERROR && eof)
		e = GFARM_ERR_UNEXPECTED_EOF;

	if (e != GFARM_ERR_NO_ERROR) {
		state->error = e;
		gflog_debug(GFARM_MSG_1005694,
		    "%s: %s: SASL negotiation aborted: %s",
		    state->diag, state->hostname, gfarm_error_string(e));
	} else if (mechanism_candidates == NULL ||
	    *mechanism_candidates == '\0') {
		state->error = GFARM_ERR_AUTHENTICATION;
		gflog_auth_info(GFARM_MSG_1005695,
		    "%s: no SASL mechanism candidate, "
		    "skip SASL authentication",
		    state->hostname);
		free(mechanism_candidates);
	} else if (gfarm_ctxp->sasl_mechanisms != NULL &&
	    !gfarm_sasl_mechanism_list_match(mechanism_candidates,
	    gfarm_ctxp->sasl_mechanisms)) {

		/* chosen_mechanism == "" means error */
		e = gfp_xdr_send(state->conn, "s", "");
		if (e == GFARM_ERR_NO_ERROR)
			e = gfp_xdr_flush(state->conn);
		if (e != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1005696,
			    "%s: %s: gfp_xdr_send: %s",
			    state->diag, state->hostname,
			    gfarm_error_string(e));
		}

		gflog_auth_error(GFARM_MSG_1005697,
		    "%s: SASL mechanism mismatch, server: \"%s\" vs "
		    "client: \"%s\", skip SASL authentication",
		    state->hostname, mechanism_candidates,
		    gfarm_ctxp->sasl_mechanisms);
		free(mechanism_candidates);
		state->error = GFARM_ERR_AUTHENTICATION;

	} else {
		gfarm_fd_event_set_callback(state->writable,
		    gfarm_auth_request_sasl_send_chosen_mechanism, state);

		/* choose a mechanism from the ones both sides allow */
		gfarm_sasl_mechanism_list_filter(mechanism_candidates,
		    gfarm_ctxp->sasl_mechanisms);
		gfarm_privilege_lock("sasl_client_start");
		r = sasl_client_start(state->sasl_conn, mechanism_candidates,
		    NULL, &state->data, &state->len,
		    &state->chosen_mechanism);
		gfarm_privilege_unlock("sasl_client_start");
		free(mechanism_candidates);
		if (r != SASL_OK && r != SASL_CONTINUE) {
			gflog_auth_error(GFARM_MSG_1005330,
			    "%s: sasl_client_start(): %s, "
			    "skip SASL authentication",
			    state->hostname, sasl_errstring(r, NULL, NULL));
			/* chosen_mechanism == "" means error */
			e = gfp_xdr_send(state->conn, "s", "");
			if (e == GFARM_ERR_NO_ERROR)
				e = gfp_xdr_flush(state->conn);
			if (e != GFARM_ERR_NO_ERROR) {
				gflog_debug(GFARM_MSG_1005698,
				    "%s: %s: gfp_xdr_send: %s",
				    state->diag, state->hostname,
				    gfarm_error_string(e));
			}
			state->error = GFARM_ERR_AUTHENTICATION;
		} else if ((rv = gfarm_eventqueue_add_event(state->q,
		    state->writable, NULL)) != 0) {
			state->error = gfarm_errno_to_error(rv);
			gflog_debug(GFARM_MSG_1005699,
			    "%s: %s: gfarm_eventqueue_add_event: %s",
			    state->diag, state->hostname, strerror(rv));
		} else {
			/*
			 * go to
			 * gfarm_auth_request_sasl_send_chosen_mechanism()
			 */
			return;
		}
	}

	if (state->continuation != NULL)
		(*state->continuation)(state->closure);
}

static void
gfarm_auth_request_sasl_send_server_auth_result(int events, int fd,
	void *closure, const struct timeval *t)
{
	gfarm_error_t e;
	struct gfarm_auth_request_sasl_state *state = closure;
	int rv;
	gfarm_int32_t error;

	/*
	 * negotiation protocol phase 1:
	 *
	 * client: i:server_authentication_result
	 */
	error = gfarm_tls_server_cert_is_ok(
	    state->conn, state->service_tag, state->hostname);

	if (error != GFARM_ERR_NO_ERROR) {
		gflog_debug(GFARM_MSG_1005700,
		    "%s: %s: TLS %s server verification failed: %s",
		    state->diag, state->hostname, state->service_tag,
		    gfarm_error_string(error));
	} else {
		int save_errno, r;
		char self_hsbuf[NI_MAXHOST + NI_MAXSERV];
		char peer_hsbuf[NI_MAXHOST + NI_MAXSERV];
		char *self_hs = self_hs;
		char *peer_hs = peer_hs;

		save_errno = gfarm_sasl_addr_string(gfp_xdr_fd(state->conn),
		    self_hsbuf, sizeof(self_hsbuf),
		    peer_hsbuf, sizeof(peer_hsbuf), state->hostname);
		if (save_errno != 0 && save_errno != EAFNOSUPPORT) {
			error = gfarm_errno_to_error(save_errno);
			gflog_debug(GFARM_MSG_1005701,
			    "%s: %s: gfarm_sasl_addr_string: %s",
			    state->diag, state->hostname,
			    strerror(save_errno));
		} else {
			if (save_errno == EAFNOSUPPORT) {
				/* sasl_client_new() doesn't work w/ AF_UNIX */
				self_hs = NULL;
				peer_hs = NULL;
			}
			gfarm_privilege_lock("sasl_client_new");
			r = sasl_client_new(SASL_CLIENT_CONF,
			    state->hostname,
			    self_hs, peer_hs, NULL, 0, &state->sasl_conn);
			gfarm_privilege_unlock("sasl_client_new");
			if (r != SASL_OK) {
				gflog_auth_notice(GFARM_MSG_1005331,
				    "%s: sasl_client_new(): %s",
				    state->hostname,
				    sasl_errstring(r, NULL, NULL));
				/*
				 * XXX change this to GFARM_ERR_AUTHENTICATION
				 * if graceful
				 */
				error = GFARM_ERR_PROTOCOL_NOT_AVAILABLE;
			}
		}
	}

	e = gfp_xdr_send(state->conn, "i", error);
	if (e != GFARM_ERR_NO_ERROR ||
	    (e = gfp_xdr_flush(state->conn)) != GFARM_ERR_NO_ERROR) {
		state->error = e;
		gflog_debug(GFARM_MSG_1005702, "%s: %s: gfp_xdr_send: %s",
		    state->diag, state->hostname, gfarm_error_string(e));
	} else if (error != GFARM_ERR_NO_ERROR) {
		/* XXX change this to GFARM_ERR_AUTHENTICATION if graceful */
		state->error = GFARM_ERR_PROTOCOL_NOT_AVAILABLE;
	} else {
		struct timeval timeout;

		timeout.tv_sec = state->auth_timeout; timeout.tv_usec = 0;
		if ((rv = gfarm_eventqueue_add_event(state->q,
		    state->readable, &timeout)) == 0) {
			/*
			 * go to gfarm_auth_request_sasl_receive_mechanisms()
			 */
			return;
		}
		state->error = gfarm_errno_to_error(rv);
		gflog_debug(GFARM_MSG_1005703,
		    "%s: %s: gfarm_eventqueue_add_event: %s",
		    state->diag, state->hostname, strerror(rv));
	}
	if (state->continuation != NULL)
		(*state->continuation)(state->closure);
}

gfarm_error_t
gfarm_auth_request_sasl_common_multiplexed(struct gfarm_eventqueue *q,
	struct gfp_xdr *conn,
	const char *service_tag, const char *hostname,
	enum gfarm_auth_id_role self_role, const char *user,
	struct passwd *pwd, int auth_timeout,
	void (*continuation)(void *), void *closure,
	void **statepp, const char *diag)
{
	gfarm_error_t e;
	struct gfarm_auth_request_sasl_state *state;
	int rv;

	/* sanity check, shouldn't happen */
	if (staticp->sasl_client_initialized != GFARM_ERR_NO_ERROR) {
		gflog_error(GFARM_MSG_1005332, "sasl_client_initialized: %s",
		    gfarm_error_string(staticp->sasl_client_initialized));
		return (staticp->sasl_client_initialized);
	}

	e = gfp_xdr_tls_alloc(conn, gfp_xdr_fd(conn), GFP_XDR_TLS_INITIATE);
	if (e != GFARM_ERR_NO_ERROR) {
		/* is this case graceful? */
		gflog_debug(GFARM_MSG_1005704, "%s: %s: gfp_xdr_tls_alloc: %s",
		    diag, hostname, gfarm_error_string(e));
		return (e);
	}

	GFARM_MALLOC(state);
	if (state == NULL) {
		gflog_error(GFARM_MSG_1005333,
		    "%s: auth state allocation: %s",
		    diag, gfarm_error_string(GFARM_ERR_NO_MEMORY));
		return (GFARM_ERR_NO_MEMORY);
	}

	state->writable = gfarm_fd_event_alloc(
	    GFARM_EVENT_WRITE, gfp_xdr_fd(conn), NULL, NULL,
	    gfarm_auth_request_sasl_send_server_auth_result, state);
	if (state->writable == NULL) {
		gflog_error(GFARM_MSG_1005334,
		    "%s: writable event allocation: %s",
		    diag, gfarm_error_string(GFARM_ERR_NO_MEMORY));
		free(state);
		return (GFARM_ERR_NO_MEMORY);
	}
	/*
	 * We cannt use two independent events (i.e. a fd_event with
	 * GFARM_EVENT_READ flag and a timer_event) here, because
	 * it's possible that both event handlers are called at once.
	 */
	state->readable = gfarm_fd_event_alloc(
	    GFARM_EVENT_READ|GFARM_EVENT_TIMEOUT, gfp_xdr_fd(conn),
	    gfp_xdr_recv_is_ready_call, conn,
	    gfarm_auth_request_sasl_receive_mechanisms, state);
	if (state->readable == NULL) {
		gflog_error(GFARM_MSG_1005335,
		    "%s: readable event allocation: %s",
		    diag, gfarm_error_string(GFARM_ERR_NO_MEMORY));
		free(state);
		return (GFARM_ERR_NO_MEMORY);
	}
	/* go to gfarm_auth_request_sasl_send_server_auth_result() */
	rv = gfarm_eventqueue_add_event(q, state->writable, NULL);
	if (rv != 0) {
		e = gfarm_errno_to_error(rv);
		gflog_debug(GFARM_MSG_1005336,
		    "%s: gfarm_eventqueue_add_event: %s",
		    diag, gfarm_error_string(e));
		free(state);
		return (GFARM_ERR_NO_MEMORY);
	}

	state->q = q;
	state->conn = conn;
	state->service_tag = service_tag;
	state->hostname = hostname;
	state->auth_timeout = auth_timeout;
	state->continuation = continuation;
	state->closure = closure;
	state->diag = diag;
	state->sasl_conn = NULL;
	state->error = GFARM_ERR_NO_ERROR;
	*statepp = state;
	return (GFARM_ERR_NO_ERROR);
}

gfarm_error_t
gfarm_auth_result_sasl_common_multiplexed(void *sp)
{
	struct gfarm_auth_request_sasl_state *state = sp;
	gfarm_error_t e = state->error;

	if (state->sasl_conn != NULL)
		sasl_dispose(&state->sasl_conn);
	if (e != GFARM_ERR_NO_ERROR) {
		/* is this case graceful? */
		gfp_xdr_tls_reset(state->conn);
	}
	gfarm_event_free(state->readable);
	gfarm_event_free(state->writable);
	free(state);
	return (e);
}

/*
 * "sasl" method
 */

gfarm_error_t
gfarm_auth_request_sasl(struct gfp_xdr *conn,
	const char *service_tag, const char *hostname,
	enum gfarm_auth_id_role self_role, const char *user,
	struct passwd *pwd)
{
	return (gfarm_auth_request_sasl_common(conn,
	    service_tag, hostname, self_role, user, pwd,
	    "gfarm_auth_request_sasl"));
}

gfarm_error_t
gfarm_auth_request_sasl_multiplexed(struct gfarm_eventqueue *q,
	struct gfp_xdr *conn,
	const char *service_tag, const char *hostname,
	enum gfarm_auth_id_role self_role, const char *user,
	struct passwd *pwd, int auth_timeout,
	void (*continuation)(void *), void *closure,
	void **statepp)
{
	return (gfarm_auth_request_sasl_common_multiplexed(q, conn,
	    service_tag, hostname, self_role, user, pwd, auth_timeout,
	    continuation, closure, statepp,
	    "gfarm_auth_request_sasl_multiplexed"));
}

gfarm_error_t
gfarm_auth_result_sasl_multiplexed(void *sp)
{
	return (gfarm_auth_result_sasl_common_multiplexed(sp));
}

/*
 * "sasl_auth" method
 */

gfarm_error_t
gfarm_auth_request_sasl_auth(struct gfp_xdr *conn,
	const char *service_tag, const char *hostname,
	enum gfarm_auth_id_role self_role, const char *user,
	struct passwd *pwd)
{
	gfarm_error_t e = gfarm_auth_request_sasl_common(conn,
	    service_tag, hostname, self_role, user, pwd,
	    "gfarm_auth_request_sasl_auth");

	if (e == GFARM_ERR_NO_ERROR)
		gfp_xdr_downgrade_from_tls_to_fd(conn);
	return (e);
}

gfarm_error_t
gfarm_auth_request_sasl_auth_multiplexed(struct gfarm_eventqueue *q,
	struct gfp_xdr *conn,
	const char *service_tag, const char *hostname,
	enum gfarm_auth_id_role self_role, const char *user,
	struct passwd *pwd, int auth_timeout,
	void (*continuation)(void *), void *closure,
	void **statepp)
{
	return (gfarm_auth_request_sasl_common_multiplexed(q, conn,
	    service_tag, hostname, self_role, user, pwd, auth_timeout,
	    continuation, closure, statepp,
	    "gfarm_auth_request_sasl_auth_multiplexed"));
}

gfarm_error_t
gfarm_auth_result_sasl_auth_multiplexed(void *sp)
{
	struct gfarm_auth_request_sasl_state *state = sp;
	/* sp will be free'ed in gfarm_auth_result_sasl_multiplexed().
	 * state->conn should be saved before calling it. */
	struct gfp_xdr *conn = state->conn;
	gfarm_error_t e = gfarm_auth_result_sasl_common_multiplexed(sp);

	if (e == GFARM_ERR_NO_ERROR)
		gfp_xdr_downgrade_from_tls_to_fd(conn);
	return (e);
}

static int
sasl_getrealm(void *context, int id, const char **availrealms,
	const char **resultp)
{
	const char *r;

	/* sanity check */
	if (resultp == NULL)
		return (SASL_BADPARAM);

	switch (id) {
	case SASL_CB_GETREALM:
		if (gflog_auth_get_verbose()) {
			gflog_info(GFARM_MSG_1005337,
			    "SASL: available realms:");
			while (*availrealms) {
				gflog_info(GFARM_MSG_1005338,
				    "SASL: available realm \"%s\"",
				    *availrealms);
				availrealms++;
			}
		}
		r = gfarm_ctxp->sasl_realm;
		if (r == NULL) {
			gflog_auth_error(GFARM_MSG_1005339,
			    "sasl_realm: not set");
			return (SASL_FAIL);
		}
		break;
	default:
		return (SASL_BADPARAM);
	}

	*resultp = r;

	return (SASL_OK);
}

static int
sasl_getsimple(void *context, int id, const char **resultp, unsigned *lenp)
{
	const char *r;

	/* sanity check */
	if (resultp == NULL) {
		gflog_debug(GFARM_MSG_1005705,
		    "sasl_getsimple: unexpected NULL");
		return (SASL_BADPARAM);
	}

	/* use same user name as authcid and authzid for now */
	switch (id) {
	case SASL_CB_AUTHNAME: /* authcid: authentication id */
		r = gfarm_ctxp->sasl_user;
		if (r == NULL) {
			gflog_debug(GFARM_MSG_1005340,
			    "sasl_authname: not set");
			return (SASL_FAIL);
		}
		break;
	case SASL_CB_USER: /* authzid: authorization id */
		r = gfarm_ctxp->sasl_user;
		if (r == NULL) {
			gflog_auth_error(GFARM_MSG_1005341,
			    "sasl_user: not set");
			return (SASL_FAIL);
		}
		break;
	default:
		gflog_debug(GFARM_MSG_1005706,
		    "sasl_getsimple: unexpected id:%d", id);
		return (SASL_BADPARAM);
	}

	*resultp = r;
	if (lenp != NULL)
		*lenp = strlen(r);

	return (SASL_OK);
}

static gfarm_error_t
gfarm_sasl_secret_password_set_by_string(char *s)
{
	size_t len = strlen(s);
	sasl_secret_t *r;

	if (sizeof(staticp->u.sasl_secret_password_storage)
	    <= offsetof(sasl_secret_t, data) + len) {
		gflog_error(GFARM_MSG_1005342,
		    "%zd bytes 'sasl_password' is too long, "
		    "please increase SASL_PASSWORD_LEN_MAX (%zu)",
		    len, sizeof(staticp->u.sasl_secret_password_storage));
		return (GFARM_ERR_VALUE_TOO_LARGE_TO_BE_STORED_IN_DATA_TYPE);
	}
	r = (sasl_secret_t *)staticp->u.sasl_secret_password_storage;
	r->len = len;
	strcpy((char *)r->data, s);

	return (GFARM_ERR_NO_ERROR);
}

/*
 * The default directory of the JWT file is in /tmp, which is shared by
 * the users.  If the directory is created by another user, or is writable
 * by other users, they can make this user use their JWT, and for example,
 * this user stores files as them without noticing it.
 * jwt-agent and jwt-logon check the same condition before storing a JWT.
 *
 * The directory owned by root is accepted, since root can do anything.
 */
static gfarm_error_t
gfarm_sasl_jwt_dir_check(const char *dir, uid_t uid)
{
	gfarm_error_t e;
	struct stat st;

	if (lstat(dir, &st) == -1) {
		e = gfarm_errno_to_error(errno);
		if (e != GFARM_ERR_NO_SUCH_FILE_OR_DIRECTORY)
			gflog_warning(GFARM_MSG_UNFIXED, "directory %s: %s",
			    dir, gfarm_error_string(e));
		return (e);
	}
	if (!S_ISDIR(st.st_mode)) { /* including a symbolic link */
		gflog_warning(GFARM_MSG_UNFIXED,
		    "%s: not a directory, JWT in it is ignored", dir);
		return (GFARM_ERR_NOT_A_DIRECTORY);
	}
	if (st.st_uid != uid && st.st_uid != 0) {
		gflog_warning(GFARM_MSG_UNFIXED,
		    "directory %s: not owned by you, JWT in it is ignored",
		    dir);
		return (GFARM_ERR_OPERATION_NOT_PERMITTED);
	}
	if ((st.st_mode & (S_IWGRP|S_IWOTH)) != 0) {
		gflog_warning(GFARM_MSG_UNFIXED,
		    "directory %s: writable by group or others, "
		    "JWT in it is ignored", dir);
		return (GFARM_ERR_OPERATION_NOT_PERMITTED);
	}
	return (GFARM_ERR_NO_ERROR);
}

/*
 * PREREQUISITE: gfarm_privilege_lock
 */
static gfarm_error_t
gfarm_sasl_secret_password_set_by_jwt_file(void)
{
	gfarm_error_t e;
	static const char jwt_dir_template[] = SASL_JWT_DIRNAME;
	char path[sizeof(jwt_dir_template) + GFARM_INT64STRLEN +
	    sizeof(SASL_JWT_BASENAME)];
	const char *filename;
	sasl_secret_t *r;
	char *password;
	size_t len;
	FILE *fp;
	int popened = 0;

	if ((filename = getenv(SASL_JWT_PATH_ENV)) == NULL) {
		/* check the directory before appending the file name */
		snprintf(path, sizeof path, jwt_dir_template,
		    (unsigned long)getuid());
		e = gfarm_sasl_jwt_dir_check(path, getuid());
		if (e != GFARM_ERR_NO_ERROR)
			return (e);
		strcat(path, "/" SASL_JWT_BASENAME);
		filename = path;
	}

	if (filename[0] == '!') {
		popened = 1;
		errno = 0;
		if ((fp = popen(filename + 1, "r")) == NULL) {
			if (errno == 0) /* this may happen, see popen(3) */
				e = GFARM_ERR_UNKNOWN;
			else
				e = gfarm_errno_to_error(errno);

			if (e != GFARM_ERR_NO_SUCH_FILE_OR_DIRECTORY)
				gflog_warning(GFARM_MSG_1005343, "file %s: %s",
				    filename, gfarm_error_string(e));
			else
				gflog_debug(GFARM_MSG_1005707, "file %s: %s",
				    filename, gfarm_error_string(e));

			return (e);
		}
	} else if ((fp = fopen(filename, "r")) == NULL) {
		e = gfarm_errno_to_error(errno);

		if (e != GFARM_ERR_NO_SUCH_FILE_OR_DIRECTORY)
			gflog_warning(GFARM_MSG_1005344, "file %s: %s",
			    filename, gfarm_error_string(e));

		return (e);
	}

	r = (sasl_secret_t *)staticp->u.sasl_secret_password_storage;
	r->len = 0;
	password = (char *)r->data;

	if (fgets(password,
	    sizeof(staticp->u.sasl_secret_password_storage) -
	    offsetof(sasl_secret_t, data), fp) == NULL) {
		gflog_warning(GFARM_MSG_1005345,
		    "Contents of \"%s\" is empty", filename);
		if (popened)
			pclose(fp);
		else
			fclose(fp);
		return (GFARM_ERR_INVALID_CREDENTIAL);
	}
	len = strlen(password);
	assert(len > 0);
	if (password[len - 1] == '\n') {
		password[len - 1] = '\0';
		r->len = len - 1;
		if (getc(fp) != EOF) {
			gflog_warning(GFARM_MSG_1005346,
			    "file %s: second line is ignored", filename);
		}
		e = GFARM_ERR_NO_ERROR;
	} else if (getc(fp) == EOF) {
		r->len = len;
		e = GFARM_ERR_NO_ERROR;
	} else if (len >= sizeof(staticp->u.sasl_secret_password_storage) -
	    offsetof(sasl_secret_t, data) - 1) {
		gflog_error(GFARM_MSG_1005347,
		    "file %s is too large, "
		    "please increase SASL_PASSWORD_LEN_MAX (%zu)",
		    filename,
		    sizeof(staticp->u.sasl_secret_password_storage));
		e = GFARM_ERR_VALUE_TOO_LARGE_TO_BE_STORED_IN_DATA_TYPE;
	} else {
		/* shouldn't happen */
		gflog_warning(GFARM_MSG_1005348,
		    "file %s: partial read happens", filename);
		r->len = len;
		e = GFARM_ERR_NO_ERROR;
	}
	if (popened)
		pclose(fp);
	else
		fclose(fp);
	return (e);
}

/*
 * PREREQUISITE: gfarm_privilege_lock
 *
 * this function is called from sasl_client_step(), and
 * gfarm_privilege_lock was held by the caller of sasl_client_step().
 */
static int
sasl_getsecret(
	sasl_conn_t *conn, void *context, int id, sasl_secret_t **resultp)
{
	gfarm_error_t e;

	/* sanity check */
	if (conn == NULL || resultp == NULL) {
		gflog_debug(GFARM_MSG_1005708,
		    "sasl_getsecret: unexpected NULL");
		return (SASL_BADPARAM);
	}

	switch (id) {
	case SASL_CB_PASS:
		if (gfarm_ctxp->sasl_password != NULL) {
			e = gfarm_sasl_secret_password_set_by_string(
			    gfarm_ctxp->sasl_password);
		} else {
			/* this needs gfarm_privilege_lock */
			e = gfarm_sasl_secret_password_set_by_jwt_file();
			if (e == GFARM_ERR_NO_SUCH_FILE_OR_DIRECTORY) {
				gflog_auth_error(GFARM_MSG_1005349,
				    "sasl_password: not set");
			}
		}
		if (e != GFARM_ERR_NO_ERROR) {
			gflog_debug(GFARM_MSG_1005709,
			    "sasl_getsecret: failed: %s",
			    gfarm_error_string(e));
				return (SASL_FAIL);
		}
		*resultp =
		    (sasl_secret_t *)staticp->u.sasl_secret_password_storage;
		break;
	default:
		gflog_notice(GFARM_MSG_1005350,
		    "sasl_getsecret(): unknown callback id 0x%x", id);
		return (SASL_BADPARAM);
	}

	return (SASL_OK);
}

gfarm_error_t
gfarm_auth_client_sasl_static_init(struct gfarm_context *ctxp)
{
	static sasl_callback_t callbacks[] = {
		{ SASL_CB_LOG, (int(*)(void))gfarm_sasl_log, NULL },
		{ SASL_CB_GETREALM, (int(*)(void))sasl_getrealm, NULL },
		{ SASL_CB_USER, (int(*)(void))sasl_getsimple, NULL },
		{ SASL_CB_AUTHNAME, (int(*)(void))sasl_getsimple, NULL },
		{ SASL_CB_PASS, (int(*)(void))sasl_getsecret, NULL },
		{ SASL_CB_LIST_END, NULL, NULL },
	};
	struct gfarm_auth_sasl_client_static *s;
	int r;

	GFARM_MALLOC(s);
	if (s == NULL) {
		gflog_error(GFARM_MSG_1005710,
		    "gfarm_auth_client_sasl_static_init: no memory");
		return (GFARM_ERR_NO_MEMORY);
	}

	ctxp->auth_sasl_client_static = s;
	r = sasl_client_init(callbacks);

	if (r != SASL_OK) {
		gflog_error(GFARM_MSG_1005351,
		    "sasl_client_init(): %s, "
		    "SASL client authentication is disabled",
		    sasl_errstring(r, NULL, NULL));
		s->sasl_client_initialized = GFARM_ERR_UNKNOWN;
		/* SASL won't work, but this is not a fatal error */
		return (GFARM_ERR_NO_ERROR);
	}

	s->sasl_client_initialized = GFARM_ERR_NO_ERROR;

	return (GFARM_ERR_NO_ERROR);
}

int
gfarm_auth_client_method_is_sasl_available(enum gfarm_auth_id_role self_role)
{
	return (staticp->sasl_client_initialized == GFARM_ERR_NO_ERROR &&
	    self_role == GFARM_AUTH_ID_ROLE_USER);
}

void
gfarm_auth_client_sasl_static_term(struct gfarm_context *ctxp)
{
	struct gfarm_auth_sasl_client_static *s =
	    ctxp->auth_sasl_client_static;

	free(s);
	ctxp->auth_sasl_client_static = NULL;
}
