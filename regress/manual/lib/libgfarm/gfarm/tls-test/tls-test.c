#include <netdb.h>
#include <getopt.h>
#include <poll.h>
#include <gfarm/gfarm_config.h>

#define IN_TLS_CORE

#include "tls_headers.h"

/* Copied from logutil.c */
#define LOG_VERBOSE_COMPACT	0
#define LOG_VERBOSE_LINENO	(1<<0)
#define LOG_VERBOSE_FUNC	(1<<1)
#define LOG_VERBOSE_LINENO_FUNC	(LOG_VERBOSE_LINENO|LOG_VERBOSE_FUNC)

/*
 * the configuration of tls-test, which is specified by the options.
 * tls-test does not use the context of libgfarm (context.h).
 */
struct tls_test_ctx_struct {
	char *tls_cipher_suite;
	char *tls_ca_certificate_path;
	char *tls_ca_revocation_path;
	char *tls_ca_peer_verify_chain_path;
	char *tls_certificate_file;
	char *tls_certificate_chain_file;
	char *tls_key_file;
	int tls_key_update;		/* gfarm: bool, test: int */
	int tls_build_chain_local;	/* bool */
	int tls_allow_no_crl;		/* bool */
	int tls_security_level;
	int network_receive_timeout;
	int network_send_timeout;
	int tls_proxy_certificate;	/* bool */
	int log_tls_verbose;		/* bool */
	int tls_verify_self_certificate; /* bool */
};

static struct tls_test_ctx_struct ttcs = {
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	-INT_MAX,
	0,	/* No domain check. Mandatory to initialize properly 0 or 1 */
	0,	/* No domain check. Mandatory to initialize properly 0 or 1 */
	0,	/* security level 0, because tls_test generates 1024bit cert */
	60,
	60,
	0,	/* tls_proxy_certificate */
	0,	/* log_tls_verbose */
	0	/* tls_verify_self_certificate: --verify_self_certificate */
};
static struct tls_test_ctx_struct *tls_test_ctxp = &ttcs;

/*
 * the TLS functions in tls_headers.h and tls_funcs.h, which are compiled
 * as a part of this file, access the configuration as gfarm_ctxp.
 * make them use that of tls-test.
 */
#define gfarm_ctxp	tls_test_ctxp

/* allow this value to be changed in tls-test */
#undef TLS_KEY_UPDATE_THRESH
#define TLS_KEY_UPDATE_THRESH	(tls_test_ctxp->tls_key_update)

/*
 * allow tls-test to skip the verification of its own certificate,
 * since many of its tests use a certificate which cannot be verified
 * with the CA path of the side itself, to test the verification of
 * the peer.
 */
#undef TLS_VERIFY_SELF_CERTIFICATE
#define TLS_VERIFY_SELF_CERTIFICATE \
	(tls_test_ctxp->tls_verify_self_certificate)

#include "tls_instances.h"
#include "tls_funcs.h"
#include "io_fd.h"

#define tls_session_clear(ctx) \
	tls_session_clear_ctx_for_reestablish(ctx)

#define MAX_PORT_NUMBER 65535
#define MIN_PORT_NUMBER 1024
#define LISTEN_BACKLOG 64
#define DECIMAL_NUMBER 10
#define MAX_BUF_SIZE 536870912

static int debug_level = 0;
static int buf_size = 65536;
static bool is_server = false;
static bool is_proxy = false;
static bool is_mutual_authentication = false;
static bool is_verify_only = false;
static bool is_once = false;
static bool is_interactive = false;
static char *portnum = "12345";
static char *ipaddr = "127.0.0.1";


static inline void
usage()
{
	fprintf(stderr, "usage:\n"
		"\t-h, --help\t\t\t\tthis help.\n"
		"\t-s, --server\t\t\t\trun as server.\n"
		"\t-a, --adress <IP address>\t\tspecify the ip address.\n"
		"\t-p, --port <port number>\t\tspecify the port number.\n"
		"\t--tls_cipher_suite\n"
		"\t--tls_ca_certificate_path\n"
		"\t--tls_ca_revocation_path\n"
		"\t--tls_ca_peer_verify_chain_path\n"
		"\t--tls_certificate_file\n"
		"\t--tls_certificate_chain_file\n"
		"\t--tls_key_file\n"
		"\t--tls_key_update\n"
		"\t--network_receive_timeout\n"
		"\t--mutual_authentication\n"
		"\t--verify_only\n"
		"\t--once\n"
		"\t--build_chain\n"
		"\t--interactive\n"
		"\t--buf_size\n"
		"\t--allow_no_crl\n"
		"\t--proxy_cert\n"
		"\t--verify_self_certificate\n"
		"\t--debug_level\n");
	return;
}

static inline bool
safe_strtol(const char *str, long *result, int base)
{
	bool ret = false;
	long retval_strtol;
	char *endptr;
	size_t len;

	if (str == NULL) {
		return (ret);
	} else if (result != NULL) {
		*result = 0;
	}

	if ((len = strlen(str)) > 0) {
		errno = 0;
		retval_strtol = strtol(str, &endptr, base);
		if ((str + len) == endptr) {
			if (errno == 0) {
				if (result != NULL) {
					*result = retval_strtol;
				}
				ret = true;
			}
		}
	}

	return (ret);
}

static inline bool
string_to_int(const char *str, int *result, int base)
{
	bool ret = false;
	long retval_strtol;
	if (safe_strtol(str, &retval_strtol, base)) {
		if ((retval_strtol <= INT_MAX) && (retval_strtol >= INT_MIN)) {
			*result = (int)retval_strtol;
			ret = true;
		} else {
			fprintf(stderr, "out of int range.\n");
		}
	} else if (errno != 0) {
		perror("strtol");
	}

	return (ret);
}

static inline void
ctx_dump()
{
	fprintf(stderr, "tls_cipher_suite: '%s'\n",
			tls_test_ctxp->tls_cipher_suite);
	fprintf(stderr, "tls_ca_certificate_path: '%s'\n",
			tls_test_ctxp->tls_ca_certificate_path);
	fprintf(stderr, "tls_ca_revocation_path: '%s'\n",
			tls_test_ctxp->tls_ca_revocation_path);
	fprintf(stderr, "tls_ca_peer_verify_chain_path: '%s'\n",
			tls_test_ctxp->tls_ca_peer_verify_chain_path);
	fprintf(stderr, "tls_certificate_file: '%s'\n",
			tls_test_ctxp->tls_certificate_file);
	fprintf(stderr, "tls_certificate_chain_file: '%s'\n",
			tls_test_ctxp->tls_certificate_chain_file);
	fprintf(stderr, "tls_key_file: '%s'\n",
			tls_test_ctxp->tls_key_file);
	fprintf(stderr, "tls_key_update: %d\n",
			tls_test_ctxp->tls_key_update);
	fprintf(stderr, "tls_build_chain_local: %d\n",
			tls_test_ctxp->tls_build_chain_local);
	fprintf(stderr, "tls_allow_no_crl: %d\n",
			tls_test_ctxp->tls_allow_no_crl);
	fprintf(stderr, "network_receive_timeout: %d\n",
			tls_test_ctxp->network_receive_timeout);
	fprintf(stderr, "network_send_timeout: %d\n",
			tls_test_ctxp->network_send_timeout);

	return;
}

static inline void
getopt_arg_dump()
{
	fprintf(stderr, "is_server: %d\n", is_server);
	fprintf(stderr, "is_proxy: %d\n", is_proxy);
	fprintf(stderr, "verify_self_certificate: %d\n",
		tls_test_ctxp->tls_verify_self_certificate);
	fprintf(stderr, "address: '%s'\n", ipaddr);
	fprintf(stderr, "portnum: '%s'\n", portnum);
	fprintf(stderr, "tls_cipher_suite: '%s'\n",
			tls_test_ctxp->tls_cipher_suite);
	fprintf(stderr, "tls_ca_certificate_path: '%s'\n",
			tls_test_ctxp->tls_ca_certificate_path);
	fprintf(stderr, "tls_ca_revocation_path: '%s'\n",
			tls_test_ctxp->tls_ca_revocation_path);
	fprintf(stderr, "tls_ca_peer_verify_chain_path: '%s'\n",
			tls_test_ctxp->tls_ca_peer_verify_chain_path);
	fprintf(stderr, "tls_certificate_file: '%s'\n",
			tls_test_ctxp->tls_certificate_file);
	fprintf(stderr, "tls_certificate_chain_file: '%s'\n",
			tls_test_ctxp->tls_certificate_chain_file);
	fprintf(stderr, "tls_key_file: '%s'\n",
			tls_test_ctxp->tls_key_file);
	fprintf(stderr, "tls_key_update: %d\n",
			tls_test_ctxp->tls_key_update);
	fprintf(stderr, "tls_build_chain_local: %d\n",
			tls_test_ctxp->tls_build_chain_local);
	fprintf(stderr, "tls_allow_no_crl: %d\n",
			tls_test_ctxp->tls_allow_no_crl);
	fprintf(stderr, "network_receive_timeout: %d\n",
			tls_test_ctxp->network_receive_timeout);
	fprintf(stderr, "network_send_timeout: %d\n",
			tls_test_ctxp->network_send_timeout);
	fprintf(stderr, "mutual_authentication: %d\n",
			is_mutual_authentication);
	fprintf(stderr, "verify_only: %d\n", is_verify_only);
	fprintf(stderr, "once: %d\n", is_once);
	fprintf(stderr, "build_chain: %d\n",
		tls_test_ctxp->tls_build_chain_local);
	fprintf(stderr, "interactive: %d\n", is_interactive);
	fprintf(stderr, "buf_size: %d\n", buf_size);
	fprintf(stderr, "debug_level: %d\n", debug_level);

	return;
}

static inline int
prologue(int argc, char **argv, struct addrinfo **a_info)
{
	int opt, longindex = 0, err, ret = 1;
	uint16_t result;
	struct addrinfo hints;
	struct sockaddr_in *saddrin;

	struct option longopts[] = {
		{"help", 0, NULL, 'h'},
		{"server", 0, NULL, 's'},
		{"adress", 1, NULL, 'a'},
		{"port", 1, NULL, 'p'},
		{"tls_cipher_suite", 1, NULL, 0},
		{"tls_ca_certificate_path", 1, NULL, 1},
		{"tls_ca_revocation_path", 1, NULL, 2},
		{"tls_ca_peer_verify_chain_path", 1, NULL, 3},
		{"tls_certificate_file", 1, NULL, 4},
		{"tls_certificate_chain_file", 1, NULL, 5},
		{"tls_key_file", 1, NULL, 6},
		{"tls_key_update", 1, NULL, 7},
		{"network_receive_timeout", 1, NULL, 8},
		{"mutual_authentication", 0, NULL, 9},
		{"debug_level", 1, NULL, 10},
		{"verify_only", 0, NULL, 11},
		{"once", 0, NULL, 12},
		{"build_chain", 0, NULL, 13},
		{"interactive", 0, NULL, 14},
		{"buf_size", 1, NULL, 15},
		{"allow_no_crl", 0, NULL, 16},
		{"proxy_cert", 0, NULL, 17},
		{"verify_self_certificate", 0, NULL, 18},
		{NULL, 0, NULL, 0}
	};

	while ((opt = getopt_long(argc, argv, "sa:p:h", longopts,
					&longindex)) != -1) {
		switch (opt) {
		case 0:
			tls_test_ctxp->tls_cipher_suite = optarg;
			break;
		case 1:
			tls_test_ctxp->tls_ca_certificate_path = optarg;
			break;
		case 2:
			tls_test_ctxp->tls_ca_revocation_path = optarg;
			break;
		case 3:
			tls_test_ctxp->tls_ca_peer_verify_chain_path = optarg;
			break;
		case 4:
			tls_test_ctxp->tls_certificate_file = optarg;
			break;
		case 5:
			tls_test_ctxp->tls_certificate_chain_file = optarg;
			break;
		case 6:
			tls_test_ctxp->tls_key_file = optarg;
			break;
		case 7:
			if (!(string_to_int(optarg,
					&tls_test_ctxp->tls_key_update,
					DECIMAL_NUMBER))) {
				fprintf(stderr,
				"fail to set tls_key_update.\n");
			}
			break;
		case 8:
			if (!(string_to_int(optarg,
					&tls_test_ctxp->network_receive_timeout,
					DECIMAL_NUMBER))) {
				fprintf(stderr,
				"fail to set network_receive_timeout.\n");
			} else {
				tls_test_ctxp->network_send_timeout =
					tls_test_ctxp->network_receive_timeout;
			}
			break;
		case 9:
			is_mutual_authentication = true;
			break;
		case 10:
			if (!(string_to_int(optarg,
					&debug_level,
					DECIMAL_NUMBER))) {
				fprintf(stderr,
				"fail to set debug_level.\n");
			}
			break;
		case 11:
			is_verify_only = true;
			is_once = true;
			break;
		case 12:
			is_once = true;
			break;
		case 13:
			tls_test_ctxp->tls_build_chain_local = 1;
			break;
		case 14:
			is_interactive = true;
			break;
		case 15:
			if ((string_to_int(optarg,
					&buf_size,
					DECIMAL_NUMBER))) {
				if (buf_size <= 0 || buf_size > MAX_BUF_SIZE) {
					fprintf(stderr,
						"out of buf size.\n");
					buf_size = 65536;
				}
			} else {
				fprintf(stderr,
				"fail to set buf_size.\n");
			}
			break;
		case 16:
			tls_test_ctxp->tls_allow_no_crl = 1;
			break;
		case 17:
			is_proxy = true;
			tls_test_ctxp->tls_proxy_certificate = 1;
			break;
		case 18:
			tls_test_ctxp->tls_verify_self_certificate = 1;
			break;
		case 's':
			is_server = true;
			break;
		case 'a':
			ipaddr = optarg;
			break;
		case 'p':
			portnum = optarg;
			break;
		case 'h':
		default:
			usage();
			return (ret);
		}
	}

	if (debug_level == 10000) {
		ctx_dump();
	} else if (debug_level == 10001) {
		getopt_arg_dump();
	}

	if (is_valid_string(tls_test_ctxp->tls_ca_revocation_path) == false) {
		tls_test_ctxp->tls_ca_revocation_path =
			tls_test_ctxp->tls_ca_certificate_path;
	}
	memset(&hints, 0, sizeof(hints));
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_family = AF_INET;
	errno = 0;
	if ((err = getaddrinfo(ipaddr, portnum, &hints, a_info)) == 0) {
		if (is_server) {
			saddrin = (struct sockaddr_in *)(*a_info)->ai_addr;
			result = ntohs(saddrin->sin_port);
			if (result >= MIN_PORT_NUMBER &&
				result <= MAX_PORT_NUMBER) {
				ret = 0;
			} else {
				fprintf(stderr, "out of port number range.\n");
			}
		} else {
			ret = 0;
		}
	} else {
		perror("getaddrinfo");
		fprintf(stderr, "getaddrinfo err: %s\n", gai_strerror(err));
	}

	gflog_initialize();
	if (debug_level > 0) {
		gflog_set_priority_level(LOG_DEBUG);
		(void)gflog_auth_set_verbose(100);
		tls_test_ctxp->log_tls_verbose = 1;
		if (debug_level > 1) {
			(void)gflog_set_message_verbose(
				LOG_VERBOSE_LINENO_FUNC);
		} else {
			(void)gflog_set_message_verbose(
				LOG_VERBOSE_LINENO);
		}
	}

	return (ret);
}

static inline void
epilogue(struct tls_session_ctx_struct *tls_ctx, struct addrinfo *a_info)
{
	(void)tls_session_destroy_ctx(tls_ctx);
	freeaddrinfo(a_info);

	return;
}

static inline int
do_write_read(struct tls_session_ctx_struct *tls_ctx)
{
	int urandom_fd;
	int ret = 4;
	int r_size = -1;
	int w_size = -1;
	int r_size_from_urandom = 0;
	int total_r_size = 0;
	int total_w_size = 0;
	const int max_w_size = 16384;
	char buf[buf_size], another_buf[buf_size];
	gfarm_error_t gerr = GFARM_ERR_UNKNOWN;

	errno = 0;
	if ((urandom_fd = open("/dev/urandom", O_RDONLY)) > -1) {
		while (r_size_from_urandom < sizeof(buf)) {
			errno = 0;
			r_size = read(urandom_fd, buf + r_size_from_urandom,
					sizeof(buf) - r_size_from_urandom);
			if (errno > -1) {
				r_size_from_urandom += r_size;
			} else {
				perror("read");
				goto done;
			}
		}

		int debug_buf_in = 0;
		if (debug_level > 10000) {
			fprintf(stderr, "buf:%c, r_size_from_urandom:%d, "
					"sizeof(buf):%ld\n",
					buf[debug_buf_in], r_size_from_urandom,
					sizeof(buf));
		}

		while (total_w_size < r_size_from_urandom ||
				total_r_size < r_size_from_urandom) {
			if (r_size_from_urandom - total_w_size > max_w_size) {
				gerr = tls_session_write(tls_ctx,
					buf + total_w_size,
					max_w_size,
					&w_size);
			} else {
				gerr = tls_session_write(tls_ctx,
					buf + total_w_size,
					r_size_from_urandom - total_w_size,
					&w_size);
			}

			if (gerr == GFARM_ERR_NO_ERROR) {
				total_w_size += w_size;
			} else {
				gflog_tls_error(GFARM_MSG_1005973,
					"SSL write failure: %s",
						gfarm_error_string(gerr));
				goto teardown;
			}

			gerr = tls_session_read(tls_ctx,
					another_buf + total_r_size,
					sizeof(another_buf) - total_r_size,
					&r_size);
			if (gerr == GFARM_ERR_NO_ERROR && w_size == r_size) {
				total_r_size += r_size;
			} else {
				gflog_tls_error(GFARM_MSG_1005974,
					"SSL read failure: %s",
						gfarm_error_string(gerr));
				goto teardown;
			}
			if (debug_level > 10000) {
				fprintf(stderr, "w_size:%d, r_size:%d, "
					"total_w_size:%d, total_r_size:%d\n",
					w_size, r_size,
					total_w_size, total_r_size);
			}
		}

		if (debug_level > 10000) {
			fprintf(stderr, "first write-read. buf:%c\n",
					buf[debug_buf_in]);
		}

		total_w_size = 0;
		total_r_size = 0;
		while (total_w_size < r_size_from_urandom ||
				total_r_size < r_size_from_urandom) {
			if (r_size_from_urandom - total_w_size > max_w_size) {
				gerr = tls_session_write(tls_ctx,
						another_buf + total_w_size,
						max_w_size,
						&w_size);
			} else {
				gerr = tls_session_write(tls_ctx,
					another_buf + total_w_size,
					r_size_from_urandom - total_w_size,
					&w_size);
			}

			if (gerr == GFARM_ERR_NO_ERROR) {
				total_w_size += w_size;
			} else {
				gflog_tls_error(GFARM_MSG_1005975,
					"SSL write failure: %s",
						gfarm_error_string(gerr));
				goto teardown;
			}

			gerr = tls_session_read(tls_ctx,
					another_buf + total_r_size,
					sizeof(another_buf) - total_r_size,
					&r_size);
			if (gerr == GFARM_ERR_NO_ERROR && w_size == r_size) {
				total_r_size += r_size;
				if (total_r_size == r_size_from_urandom &&
					total_w_size == r_size_from_urandom) {
					if (memcmp(buf, another_buf,
							sizeof(buf)) == 0) {
						ret = 0;
						if (debug_level >= 10000) {
							fprintf(stderr,
								"memcmp ok\n");
						}
					}
				}
			} else {
				gflog_tls_error(GFARM_MSG_1005976,
					"SSL read failure: %s",
						gfarm_error_string(gerr));
				goto teardown;
			}
			if (debug_level > 10000) {
				fprintf(stderr, "w_size:%d, r_size:%d, "
						"total_w_size:%d, "
						"total_r_size:%d\n",
						w_size, r_size,
						total_w_size, total_r_size);
			}
		}

		if (debug_level > 10000) {
			fprintf(stderr, "second write-read. buf:%c\n",
					buf[debug_buf_in]);
		}

teardown:
		gerr = tls_session_clear(tls_ctx);
		if (gerr != GFARM_ERR_NO_ERROR) {
			gflog_tls_error(GFARM_MSG_1005977,
				"SSL reset failure: %s",
				gfarm_error_string(gerr));
		}
done:
		close(urandom_fd);
	} else {
		perror("open");
	}

	return (ret);
}

/*
 * tls_session_establish() exchanges the result before the TLS handshake
 * over a gfp_xdr connection.
 *
 * The connection is not made by gfp_xdr_new_socket(), since its
 * operations take the timeout from the context of libgfarm, which
 * tls-test does not use, and close the socket at gfp_xdr_free().
 * The following waits for the peer with network_receive_timeout of
 * tls-test (--network_receive_timeout), and leaves the socket opened.
 */
static int
negotiation_read_timeout_op(struct gfarm_iobuffer *b,
	void *cookie, int fd, void *data, int length)
{
	struct pollfd fds[1];
	int rv, timeout = tls_test_ctxp->network_receive_timeout;

	while (timeout > 0) {
		fds[0].fd = fd;
		fds[0].events = POLLIN;
		rv = poll(fds, 1, timeout * 1000);
		if (rv > 0)
			break;
		if (rv == 0) {
			gfarm_iobuffer_set_error(b,
			    GFARM_ERR_OPERATION_TIMED_OUT);
			return (-1);
		}
		if (errno != EINTR && errno != EAGAIN) {
			gfarm_iobuffer_set_error(b,
			    gfarm_errno_to_error(errno));
			return (-1);
		}
	}
	return (gfarm_iobuffer_blocking_read_notimeout_fd_op(
	    b, cookie, fd, data, length));
}

static gfarm_error_t
negotiation_nop_op(void *cookie, int fd)
{
	return (GFARM_ERR_NO_ERROR);
}

static int
negotiation_recv_is_ready_op(void *cookie)
{
	return (0);
}

static struct gfp_iobuffer_ops negotiation_iobuffer_ops = {
	negotiation_nop_op,	/* close: the socket is used after this */
	negotiation_nop_op,	/* shutdown */
	negotiation_recv_is_ready_op,
	negotiation_read_timeout_op,
	gfarm_iobuffer_blocking_read_notimeout_fd_op,
	gfarm_iobuffer_blocking_write_notimeout_socket_op,
	gfarm_iobuffer_blocking_write_notimeout_socket_op
};

static gfarm_error_t
establish_session(struct tls_session_ctx_struct *tls_ctx, int fd)
{
	gfarm_error_t e;
	struct gfp_xdr *conn;

	if ((e = gfp_xdr_new(&negotiation_iobuffer_ops, NULL, fd,
	    GFP_XDR_NEW_RECV|GFP_XDR_NEW_SEND, &conn)) != GFARM_ERR_NO_ERROR)
		return (e);
	e = tls_session_establish(tls_ctx, fd, conn, GFARM_ERR_NO_ERROR);
	(void)gfp_xdr_free(conn);
	return (e);
}

static inline int
run_server_process(struct tls_session_ctx_struct *tls_ctx, int socketfd)
{
	int acceptfd, ret;
	struct addrinfo clientaddr;
	clientaddr.ai_addrlen = sizeof(clientaddr.ai_addr);
	clientaddr.ai_addr = malloc(sizeof(struct sockaddr));

	while (true) {
		ret = 4;
		errno = 0;
		if ((acceptfd = accept(socketfd,
					clientaddr.ai_addr,
					&clientaddr.ai_addrlen)) > -1) {
			gfarm_error_t gerr = GFARM_ERR_UNKNOWN;

			if ((gerr = establish_session(tls_ctx,
					acceptfd)) != GFARM_ERR_NO_ERROR) {
				close(acceptfd);
				gflog_tls_error(GFARM_MSG_1005978,
					"Can't establish an SSL "
					"connection: %s",
					gfarm_error_string(gerr));
				break;
			}
			if (debug_level > 0) {
				fprintf(stderr, "TLS session established.\n");
			}
			if (is_verify_only) {
				ret = 0;
				goto loopend;
			}

			if (!is_interactive) {
				ret = do_write_read(tls_ctx);
				if (ret != 0) {
					is_once = true;
				}
			} else {
				int r_size = -1;
				int w_size = -1;
				char buf[buf_size];

				gerr = tls_session_read(tls_ctx, buf,
							sizeof(buf), &r_size);
				if (gerr == GFARM_ERR_NO_ERROR) {
					if (r_size > 0) {
						buf[r_size] = '\0';
						if (debug_level > 0) {
							fprintf(stderr,
								"got: '%s'\n",
									buf);
						}
					} else if (r_size == 0) {
						if (debug_level > 0) {
							fprintf(stderr,
							"got 0 byte.\n");
						}
						goto teardown;
					}
				} else {
					gflog_tls_error(GFARM_MSG_1005979,
						"SSL read failure: %s",
						gfarm_error_string(gerr));
teardown:
					gerr = tls_session_clear(tls_ctx);
					if (gerr == GFARM_ERR_NO_ERROR ||
						r_size == 0) {
						goto loopend;
					} else {
						gflog_tls_error(
						GFARM_MSG_1005980,
						"SSL reset failure: %s",
						gfarm_error_string(gerr));
						break;
					}
				}

				buf[r_size] = '\0';
				gerr = tls_session_write(tls_ctx, buf, r_size,
						&w_size);
				if (gerr == GFARM_ERR_NO_ERROR
						&& w_size == r_size) {
					ret = 0;
					goto teardown2;
				} else {
					gflog_tls_error(GFARM_MSG_1005981,
						"SSL write failure: %s",
						gfarm_error_string(gerr));
teardown2:
					gerr = tls_session_clear(tls_ctx);
					if (gerr == GFARM_ERR_NO_ERROR) {
						goto loopend;
					} else {
						gflog_tls_error(
						GFARM_MSG_1005982,
						"SSL reset failure: %s",
						gfarm_error_string(gerr));
						break;
					}
				}
			}
		} else {
			perror("accept");
		}

loopend:
		if (is_once) {
			break;
		}
	}

	free(clientaddr.ai_addr);
	return (ret);
}

static inline int
run_server(struct tls_session_ctx_struct *tls_ctx, struct addrinfo *a_info)
{
	int socketfd;
	int optval = 1, ret = 3;
	struct sockaddr_in *saddrin;
	saddrin = (struct sockaddr_in *)a_info->ai_addr;

	if ((socketfd = socket(a_info->ai_family,
					a_info->ai_socktype, 0)) > -1) {
		if (setsockopt(socketfd, SOL_SOCKET, SO_REUSEADDR, &optval,
				sizeof(optval)) > -1) {
			saddrin->sin_addr.s_addr = INADDR_ANY;
			if (bind(socketfd, a_info->ai_addr,
					a_info->ai_addrlen) > -1) {
				if (listen(socketfd, LISTEN_BACKLOG) > -1) {
					ret = run_server_process(tls_ctx,
								socketfd);
				} else {
					perror("listen");
				}
			} else {
				perror("bind");
			}
		} else {
			perror("setsockopt");
		}
		(void)close(socketfd);
	} else {
		perror("socket");
	}
	return (ret);
}

static inline int
run_client_process(struct tls_session_ctx_struct *tls_ctx, int socketfd)
{
	int ret = 4;
	gfarm_error_t gerr = GFARM_ERR_UNKNOWN;

	if ((gerr = establish_session(tls_ctx, socketfd)) !=
		GFARM_ERR_NO_ERROR) {
		gflog_tls_error(GFARM_MSG_1005983,
				"Can't establish an SSL "
				"connection: %s",
				gfarm_error_string(gerr));
		goto done;
	}

	if (debug_level > 0) {
		fprintf(stderr, "TLS session established.\n");
	}

	if (is_verify_only) {
		ret = 0;
		sleep(1);
		goto done;
	}

	if (!is_interactive) {
		ret = do_write_read(tls_ctx);
	} else {
		char buf[buf_size];
		int r_size = -1;
		int w_size = -1;

		errno = 0;
		if (fgets(buf, sizeof(buf) - 1, stdin) != NULL) {
			r_size = strlen(buf);
			errno = 0;
			gerr = tls_session_write(tls_ctx, buf, r_size,
								&w_size);
			if (gerr != GFARM_ERR_NO_ERROR || w_size != r_size) {
				gflog_tls_error(GFARM_MSG_1005984,
					"SSL write failure: %s",
					gfarm_error_string(gerr));
				gerr = tls_session_clear(tls_ctx);
				if (gerr != GFARM_ERR_NO_ERROR) {
					gflog_tls_error(GFARM_MSG_1005985,
						"SSL reset failure: %s",
						gfarm_error_string(gerr));
				}
				goto done;
			}

			gerr = tls_session_read(tls_ctx, buf, sizeof(buf),
								&r_size);
			if (gerr == GFARM_ERR_NO_ERROR && r_size == w_size) {
				buf[r_size] = '\0';
				fprintf(stdout, "%s\n", buf);
				fflush(stdout);
				ret = 0;
				goto teardown;
			} else {
				gflog_tls_error(GFARM_MSG_1005986,
					"SSL read failure: %s",
						gfarm_error_string(gerr));
teardown:
				gerr = tls_session_clear(tls_ctx);
				if (gerr != GFARM_ERR_NO_ERROR) {
					gflog_tls_error(GFARM_MSG_1005987,
						"SSL reset failure: %s",
						gfarm_error_string(gerr));
				}
			}
		} else if (debug_level > 0) {
			fprintf(stderr, "fgets: Can't read string.\n");
		}
	}
done:
	return (ret);
}

static inline int
run_client(struct tls_session_ctx_struct *tls_ctx, struct addrinfo *a_info)
{
	int socketfd, ret = 3;
	if ((socketfd = socket(a_info->ai_family,
				a_info->ai_socktype, 0)) > -1) {
		if (connect(socketfd, a_info->ai_addr,
			a_info->ai_addrlen) > -1) {
			ret = run_client_process(tls_ctx, socketfd);
		} else {
			perror("connect");
		}
		(void)close(socketfd);
	} else {
		perror("socket");
	}
	return (ret);
}

int
main(int argc, char **argv)
{
	int ret = 1;
	struct addrinfo *a_info;
	struct tls_session_ctx_struct *tls_ctx = NULL;

	SSL_load_error_strings();
	SSL_library_init();

	if (prologue(argc, argv, &a_info) == 0) {
		gfarm_error_t gerr = GFARM_ERR_UNKNOWN;

		gerr = tls_session_create_ctx(&tls_ctx,
				(is_server == true) ?
				TLS_ROLE_SERVER : TLS_ROLE_CLIENT,
				is_mutual_authentication,
				is_proxy);
		if (gerr == GFARM_ERR_NO_ERROR) {
			ret = (is_server == true) ?
				run_server(tls_ctx, a_info)
				: run_client(tls_ctx, a_info);
		} else {
			gflog_error(GFARM_MSG_1005988,
				"Can't create a tls session context: %s",
				gfarm_error_string(gerr));
			ret = 2;
		}

		epilogue(tls_ctx, a_info);
	}

	return (ret);
}
