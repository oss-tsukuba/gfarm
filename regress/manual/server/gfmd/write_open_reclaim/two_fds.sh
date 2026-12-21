#!/bin/sh

# a client keeps a file open for writing on this host by two descriptors,
# i.e. one gfsd process has two writers of the file, the master gfmd is
# restarted or failed over, and the gfsd process connects to the new
# master once more after it claimed the file:
# - the gfsd process claims the file for each descriptor, and the claims
#   are moved to the new connection
# - the file cannot be written on another host until the closes
# - both closes succeed, and the file has what both descriptors wrote
# - nothing is moved to /lost+found
#
# NOTE: this takes about 60 seconds.

. `dirname $0`/common.sh

write_twice=manual/server/gfmd/write_open_reclaim/write_twice/write_twice
if [ ! -x $write_twice ]; then
	echo >&2 "need $write_twice"
	exit $exit_unsupported
fi
expected=$localtmp.expected
printf '1111\n2222\n\n' >$expected	# the last byte is that of $old

setup_file
mkfifo $fifo || fail "cannot make a FIFO"
$write_twice $GFSD_HOST_NAME $gfile <$fifo &
writer_pid=$!
exec 3>$fifo
sleep 3
kill -0 $writer_pid 2>/dev/null || fail "cannot open the file"
gfsd_pid=`$SUDO pgrep -n -f '^gfsd: client'`
[ -n "$gfsd_pid" ] || fail "no gfsd process for the client"

restart_gfmd

# the signal of the notification of a failover
$SUDO kill -USR1 $gfsd_pid || fail "cannot send a signal to the gfsd process"
sleep 45

if write_on_other; then
	fail "the file can be written on $OTHER_HOST"
fi
[ X"`get_stat Gen`" = X"$gen" ] || fail "the generation is changed"

close_writer || fail "the close failed (write_twice: $writer_status)"
gfsd_pid=
[ X"`get_stat Gen`" != X"$gen" ] || fail "the generation is not updated"
same_content_on $GFSD_HOST_NAME $expected ||
	fail "the file does not have what was written"
[ -z "`lostf_list`" ] || fail "`lostf_list` in $LOSTF_DIR"

exit_code=$exit_pass
