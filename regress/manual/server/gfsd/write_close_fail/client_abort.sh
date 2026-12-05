#!/bin/sh

# a client dies before the close of a written file:
# gfsd closes the file, and the file has what was written

. `dirname $0`/common.sh

setup_file
start_writer
kill -KILL $writer_pid || fail "cannot kill the client"
wait $writer_pid 2>/dev/null
writer_pid=

i=0
until [ X"`get_stat Gen`" != X"$gen" ]; do
	i=`expr $i + 1`
	[ $i -gt $WAIT_MAX ] && fail "the generation is not changed"
	sleep 1
done
same_content $gfile $new || fail "the file does not have what was written"
wait_replicas 2 || fail "the number of the replicas is not restored"
# the other replica is created again, and it may be on another host
for h in `gfwhere $gfile`; do
	gfexport -h $h $gfile | cmp -s - $new ||
		fail "the replica on $h does not have what was written"
done
lostf=	# nothing in /lost+found

exit_code=$exit_pass
