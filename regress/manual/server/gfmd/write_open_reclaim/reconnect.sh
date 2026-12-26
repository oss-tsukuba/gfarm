#!/bin/sh

# a client keeps a file open for writing on this host, the master gfmd
# is restarted or failed over, and the gfsd process for the client
# connects to the new master once more after it claimed the file
# (that happens when it reconnected by a connection error before
# the notification of the failover arrives):
# - the gfsd process claims the file again by the new connection
# - the file cannot be written on another host until the close, even
#   after gfmd waited for the claim (30 seconds)
# - the close succeeds, and the file has what the client wrote
# - nothing is moved to /lost+found
#
# NOTE: this takes about 60 seconds.
# the second claim usually arrives after gfmd freed the first connection.
# to test the other order, build gfmd with a delay of a few seconds
# before protocol_finish() at a protocol error in protocol_service().

. `dirname $0`/common.sh

setup_file
start_writer
restart_gfmd

# the signal of the notification of a failover
$SUDO kill -USR1 $gfsd_pid || fail "cannot send a signal to the gfsd process"
sleep 45

if write_on_other; then
	fail "the file can be written on $OTHER_HOST"
fi
[ X"`get_stat Gen`" = X"$gen" ] || fail "the generation is changed"

close_writer || fail "the close failed (gfs_pio_test: $writer_status)"
gfsd_pid=
[ X"`get_stat Gen`" != X"$gen" ] || fail "the generation is not updated"
same_content_on $GFSD_HOST_NAME $new ||
	fail "the file does not have what was written"
[ -z "`lostf_list`" ] || fail "`lostf_list` in $LOSTF_DIR"

exit_code=$exit_pass
