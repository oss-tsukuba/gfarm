#!/bin/sh

# the gfsd process for a client dies before the close of a written file
# in read_only mode:
# - the close fails
# - the replica which may be modified is not read in read_only mode,
#   and the file keeps the previous content and the previous generation
# - when read_only mode is disabled, the replica is abandoned
# - what was written is moved to /lost+found by the spool check,
#   when the gfsd is restarted
#
# this test makes the whole file system read_only for a while.

. `dirname $0`/common.sh

read_only() {
	gfstatus -Mm "read_only $1" >/dev/null
}

trap 'read_only disable 2>/dev/null; clean_all; exit $exit_code' \
	0 $trap_sigs

setup_file
start_writer
pid=`gfsd_client_pid`
[ -n "$pid" ] || fail "cannot find the gfsd process for the client"
read_only enable || fail "cannot enable read_only mode"
$SUDO kill -KILL $pid || fail "cannot kill the gfsd process"

wait_writer
[ $writer_status -ne 0 ] || fail "the close did not fail"
sleep 3
[ X"`get_stat Gen`" = X"$gen" ] || fail "the generation is changed"
has_replica_on $GFSD_HOST_NAME &&
	fail "the replica on $GFSD_HOST_NAME is still valid in read_only mode"
same_content $gfile $old ||
	fail "the file does not have the previous content in read_only mode"

read_only disable || fail "cannot disable read_only mode"
sleep 3
has_replica_on $GFSD_HOST_NAME &&
	fail "the replica on $GFSD_HOST_NAME is valid after read_only mode"
[ X"`get_stat Gen`" = X"$gen" ] || fail "the generation is changed"
same_content $gfile $old || fail "the file does not have the previous content"
$SUDO_GFARMFS test -f `spool_file` ||
	fail "the replica on $GFSD_HOST_NAME is removed before the restart"

# the replica is moved, only if it was abandoned
restart_gfsd || fail "cannot restart gfsd"
wait_lostf || fail "$LOSTF_DIR/$lostf does not exist"
same_content $LOSTF_DIR/$lostf $new ||
	fail "$LOSTF_DIR/$lostf does not have what was written"
same_content $gfile $old || fail "the file does not have the previous content"

exit_code=$exit_pass
