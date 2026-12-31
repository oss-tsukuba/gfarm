/*
 * $Id$
 */

/*
 * how many times an operation is retried with a gfmd connection failover.
 * once is not enough, because the retried operation may fail again
 * for the same reason, e.g. gfsd is told the failover (again) or
 * the connection to gfmd is lost again, just after the failover.
 */
#define GFS_FAILOVER_RETRY_COUNT	2

struct gfs_failover_file;

struct gfs_failover_file_ops {
	int type;

	struct gfm_connection *(*get_connection)(struct gfs_failover_file *);
	void (*set_connection)(struct gfs_failover_file *,
		struct gfm_connection *);
	gfarm_int32_t (*get_fileno)(struct gfs_failover_file *);
	void (*set_fileno)(struct gfs_failover_file *, gfarm_int32_t);
	const char *(*get_url)(struct gfs_failover_file *);
	gfarm_ino_t (*get_ino)(struct gfs_failover_file *);
	/* optional: the position in gfmd, which a reopen has to restore */
	gfarm_off_t (*get_pos)(struct gfs_failover_file *);
};

/* gfs_pio.c */
void gfs_pio_file_lock(GFS_File, const char *);
void gfs_pio_file_unlock(GFS_File, const char *);

/* gfs_pio_failover.c */
int gfm_client_connection_should_failover(struct gfm_connection *,
	gfarm_error_t);
int gfs_pio_should_failover(GFS_File gf, gfarm_error_t);
int gfs_pio_should_failover_at_gfs_open(GFS_File gf, gfarm_error_t);
gfarm_error_t gfs_pio_not_reopened_error(GFS_File);
gfarm_error_t gfs_failover_reopen_url(struct gfm_connection *, const char *,
	char **);
int gfs_pio_file_is_stale(GFS_File);
int gfs_pio_failover_in_progress(void);
int gfs_pio_failover_by_self(void);
int gfs_pio_failover_check_retry(GFS_File gf, gfarm_error_t *);
int gfs_pio_failover_check_retry_if_undone(GFS_File gf, gfarm_error_t *);
gfarm_error_t gfm_client_connection_failover(struct gfm_connection *);
gfarm_error_t gfm_client_connection_failover_pre_connect(
	const char *, int, const char *);
gfarm_error_t gfs_pio_failover(GFS_File);
struct gfs_connection;
gfarm_error_t gfs_pio_gfs_connection_acquire(GFS_File, const char *, int,
	struct gfs_connection **);

gfarm_error_t gfm_client_rpc_with_failover(
	gfarm_error_t (*)(struct gfm_connection **, void *),
	gfarm_error_t (*)(struct gfm_connection *, void *),
	void (*)(struct gfm_connection *, gfarm_error_t, void *),
	int (*)(gfarm_error_t, void *),
	void *);
gfarm_error_t gfm_client_compound_file_op_readonly(GFS_File,
	gfarm_error_t (*)(struct gfm_connection *, void *),
	gfarm_error_t (*)(struct gfm_connection *, void *),
	void (*)(struct gfm_connection *, void *),
	void *);
gfarm_error_t gfm_client_compound_file_op_modifiable(GFS_File,
	gfarm_error_t (*)(struct gfm_connection *, void *),
	gfarm_error_t (*)(struct gfm_connection *, void *),
	void (*)(struct gfm_connection *, void *),
	int (*)(gfarm_error_t, void *),
	void *);
gfarm_error_t gfm_client_compound_fd_op_readonly(struct gfs_failover_file *,
	struct gfs_failover_file_ops *,
	gfarm_error_t (*)(struct gfm_connection *, void *),
	gfarm_error_t (*)(struct gfm_connection *, void *),
	void (*)(struct gfm_connection *, void *),
	void *);
