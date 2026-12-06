struct process;

struct inode;
struct host;
struct file_replicating;
struct replication_info;

struct process *process_lookup(gfarm_pid_t);

enum inode_close_mode;

gfarm_error_t process_new_generation_wait(struct peer *, int,
	gfarm_error_t (*)(struct peer *, void *, int *), void *, const char *);
gfarm_error_t process_new_generation_done(struct process *, struct peer *,
	int, enum inode_close_mode, gfarm_int32_t, gfarm_off_t,
	struct gfarm_timespec *, struct gfarm_timespec *, const char *);
void process_new_generation_by_fd_abort(struct process *, struct peer *,
	int, gfarm_error_t, const char *);


void process_attach_peer(struct process *, struct peer *);
void process_detach_peer(struct process *, struct peer *, const char *);

gfarm_pid_t process_get_pid(struct process *);
struct user *process_get_user(struct process *);
struct tenant *process_get_tenant(struct process *);
gfarm_ino_t process_get_root_inum(struct process *);
gfarm_uint64_t process_get_root_igen(struct process *);

gfarm_error_t process_verify_fd(struct process *, struct peer *, int,
	const char *);
gfarm_error_t process_record_replica_spec(struct process *, struct peer *, int,
	int, char *, const char *);
gfarm_error_t process_get_file_inode(struct process *, struct peer *, int,
	struct inode **, const char *);
gfarm_error_t process_get_file_writable(struct process *, struct peer *, int,
	const char *);

gfarm_error_t process_get_dir_offset(struct process *, struct peer *, int,
	gfarm_off_t *, const char *);
gfarm_error_t process_set_dir_offset(struct process *, struct peer *, int,
	gfarm_off_t, const char *);
gfarm_error_t process_get_dir_key(struct process *, struct peer *, int,
	char **, int *, const char *);
gfarm_error_t process_set_dir_key(struct process *, struct peer *, int,
	char *, int, const char *);
gfarm_error_t process_clear_dir_key(struct process *, struct peer *, int,
	const char *);
gfarm_error_t process_get_path_for_trace_log(struct process *, struct peer *,
	int, char **, const char *);
gfarm_error_t process_set_path_for_trace_log(struct process *, struct peer *,
	int, char *, const char *);

struct replica_spec {
	int desired_number;
	char *repattr;
};

void replica_spec_free(struct replica_spec *);
void replica_spec_dup(struct replica_spec *, struct replica_spec *);

struct file_opening {
	/*
	 * end marker:
	 * 	{fo->opening_prev, fo->opening_next}
	 *	== &fo->inode->u.c.state->openings
	 */
	struct file_opening *opening_prev, *opening_next;

	struct inode *inode;
	int flag;

	struct peer *opener;
	union {
		struct opening_file {
			struct peer *spool_opener;
			struct host *spool_host;
			struct replica_spec replica_spec;

			/* only used by client initiated replication */
			struct client_initiated_replication *replica_source;
		} f;
		struct opening_dir {
			gfarm_off_t offset;
			char *key;
		} d;
	} u;
	gfarm_uint64_t	gen;

	char *path_for_trace_log; /* XXX FIXME not maintained if "." or ".." */
};

struct file_opening *file_opening_alloc(struct inode *,
	struct peer *, struct host *, int);
void file_opening_free(struct file_opening *, gfarm_mode_t);
struct host *file_opening_replicating_dst(struct file_opening *);
void file_opening_replication_invalidate(struct file_opening *);
int file_opening_replication_is_invalidated_from(struct file_opening *,
	struct host *);

/*
 * a client opened a file:
 *		file_opening:opener == client_peer
 *		file_opening:u.f.spool_opener == NULL
 * then, a gfsd reopened it:
 *		file_opening:opener == client_peer
 *		file_opening:u.f.spool_opener == gfsd_peer
 * then
 *	(a) client closed the file:
 *		file_opening:opener == NULL
 *		file_opening:u.f.spool_opener == gfsd_peer
 *	(b) gfsd closed the file:
 *		file_opening:opener == client_peer
 *		file_opening:u.f.spool_opener == NULL
 *
 * a gfsd opened a file:
 *		file_opening:opener == gfsd_peer
 *		file_opening:u.f.spool_opener == gfsd_peer
 */

struct dirset;
gfarm_error_t process_open_file(struct process *, struct inode *,
	gfarm_int32_t, int, struct peer *, struct host *,
	struct dirset *, gfarm_int32_t *);
gfarm_error_t process_schedule_file(struct process *,
	struct peer *, int, gfarm_int32_t *, struct host ***, const char *);
int process_fd_is_for_modification(struct process *, struct peer *, int,
	gfarm_ino_t *, gfarm_uint64_t *, gfarm_int32_t *, const char *);
gfarm_error_t process_reopen_file(struct process *,
	struct peer *, struct host *, int,
	gfarm_ino_t *, gfarm_uint64_t *, gfarm_int32_t *,
	gfarm_int32_t *, gfarm_int32_t *, const char *);
gfarm_error_t process_close_file(struct process *, struct peer *, int, char **,
	const char *);
gfarm_error_t process_close_file_read(struct process *, struct peer *, int,
	struct gfarm_timespec *, const char *);
enum inode_close_mode;
gfarm_error_t process_close_file_write(struct process *, struct peer *, int,
	enum inode_close_mode,
	gfarm_off_t, struct gfarm_timespec *, struct gfarm_timespec *,
	gfarm_int32_t *, gfarm_ino_t *, gfarm_int64_t *, gfarm_int64_t *,
	char **, const char *);

gfarm_error_t process_cksum_set(struct process *, struct peer *, int,
	const char *, size_t, const char *,
	gfarm_int32_t, struct gfarm_timespec *, const char *);
gfarm_error_t process_cksum_get(struct process *, struct peer *, int,
	char **, size_t *, char **, gfarm_int32_t *, const char *);
gfarm_error_t process_get_file_opening(struct process *, struct peer *, int,
	struct file_opening **, const char *);
gfarm_error_t process_getgen(struct process *, struct peer *, int,
	gfarm_uint64_t *, const char *);


struct peer;
gfarm_error_t gfm_server_process_alloc(struct peer *, int, int);
gfarm_error_t gfm_server_process_alloc_child(struct peer *, int, int);
gfarm_error_t gfm_server_process_free(struct peer *, int, int);
gfarm_error_t gfm_server_process_set(struct peer *, int, int);
gfarm_error_t gfm_server_process_fd_info(struct peer *, int, int);

gfarm_error_t gfm_server_bequeath_fd(struct peer *, int, int);
gfarm_error_t gfm_server_inherit_fd(struct peer *, int, int);

gfarm_error_t process_replication_request(struct process *, struct peer *,
	struct host *, struct host *, int, gfarm_int32_t, const char *);
gfarm_error_t process_replica_adding(struct process *, struct peer *, int,
	struct host *, struct host *, int, struct inode **,
	char **, size_t *, char *, gfarm_int32_t *, const char *);
gfarm_error_t process_replica_added(struct process *, struct peer *, int,
	struct host *, int, gfarm_int32_t, gfarm_int32_t, int,
	gfarm_int64_t, gfarm_int32_t, gfarm_off_t,
	const char *, size_t, const char *,
	gfarm_int32_t, const char *);
