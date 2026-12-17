#!/bin/sh

# a client keeps a file open for writing on this host, the gfsd process for
# the client is stopped, and the master gfmd is restarted or failed over.
# the gfsd process cannot claim the file, so the new master abandons the
# writer after metadb_server_heartbeat_interval * 2.  then the file is
# updated on another host, the new generation is replicated to this host,
# and the gfsd process closes the file at last:
# - the close is refused, the generation is not changed
# - both replicas have what was written on the other host
# - what the first client wrote is in /lost+found
#
# NOTE: this test takes a long time, metadb_server_heartbeat_interval * 2
# (360 seconds by default) or more, since it waits for the abandonment.

ABANDON_WAIT_MAX=${ABANDON_WAIT_MAX:-480}	# seconds
. `dirname $0`/common.sh

echo >&2 "this test takes metadb_server_heartbeat_interval * 2" \
	"(360 seconds by default) or more"

setup_file
start_writer
$SUDO kill -STOP $gfsd_pid || fail "cannot stop the gfsd process"
restart_gfmd

if write_on_other; then
	fail "the file can be written on $OTHER_HOST"
fi
wait_write_on_other $ABANDON_WAIT_MAX ||
	fail "the writer is not abandoned: `cat $localtmp.tmp`"
gen2=`get_stat Gen`
[ X"$gen2" != X"$gen" ] || fail "the generation is not updated"

i=0
until has_replica_on $GFSD_HOST_NAME; do
	gfrep -q -S $OTHER_HOST -D $GFSD_HOST_NAME $gfile >/dev/null 2>&1
	i=`expr $i + 1`
	[ $i -gt $WAIT_MAX ] && fail "cannot replicate the file to this host"
	sleep 1
done

# the gfsd process closes the file, since the client is gone
kill -KILL $writer_pid
wait $writer_pid 2>/dev/null
writer_pid=
$SUDO kill -CONT $gfsd_pid || fail "cannot continue the gfsd process"
gfsd_pid=

i=0
until [ -n "`lostf_list`" ]; do
	i=`expr $i + 1`
	[ $i -gt $WAIT_MAX ] && fail "nothing in $LOSTF_DIR"
	sleep 1
done
lostf=`lostf_list | head -1`
gfexport $LOSTF_DIR/$lostf >$localtmp.tmp && cmp -s $localtmp.tmp $new ||
	fail "$LOSTF_DIR/$lostf does not have what was written"
[ X"`get_stat Gen`" = X"$gen2" ] ||
	fail "the generation is `get_stat Gen`, $gen2 is expected"
same_content_on $OTHER_HOST $other ||
	fail "the replica on $OTHER_HOST does not have the update"
same_content_on $GFSD_HOST_NAME $other ||
	fail "the replica on $GFSD_HOST_NAME does not have the update"

exit_code=$exit_pass
