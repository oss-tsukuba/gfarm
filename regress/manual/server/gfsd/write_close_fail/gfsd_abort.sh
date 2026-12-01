#!/bin/sh

# the gfsd process for a client dies before the close of a written file:
# - the close fails
# - the replica which may be modified is not valid any more,
#   and the file keeps the previous content and the previous generation
# - what was written is moved to /lost+found by the spool check,
#   when the gfsd is restarted

. `dirname $0`/common.sh

setup_file
start_writer
pid=`gfsd_client_pid`
[ -n "$pid" ] || fail "cannot find the gfsd process for the client"
$SUDO kill -KILL $pid || fail "cannot kill the gfsd process"

wait_writer
[ $writer_status -ne 0 ] || fail "the close did not fail"
sleep 3
[ X"`get_stat Gen`" = X"$gen" ] || fail "the generation is changed"
has_replica_on $GFSD_HOST_NAME &&
	fail "the replica on $GFSD_HOST_NAME is still valid"
same_content $gfile $old || fail "the file does not have the previous content"
$SUDO_GFARMFS test -f `spool_file` ||
	fail "the replica on $GFSD_HOST_NAME is removed before the restart"

restart_gfsd || fail "cannot restart gfsd"
wait_lostf || fail "$LOSTF_DIR/$lostf does not exist"
same_content $LOSTF_DIR/$lostf $new ||
	fail "$LOSTF_DIR/$lostf does not have what was written"
same_content $gfile $old || fail "the file does not have the previous content"

exit_code=$exit_pass
