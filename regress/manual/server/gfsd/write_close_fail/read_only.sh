#!/bin/sh

# gfmd becomes read_only while the generation update at the close of
# a written file is pending, and the gfsd process for the client dies
# after the rename of the replica:
# - the close fails
# - the replicas of the previous generation are kept, and the file
#   cannot be read in read_only mode
# - when read_only mode is disabled, gfmd asks the gfsd about the replica,
#   and the file has what was written
#
# this test needs gdb to stop the gfsd process between
# GFM_PROTO_CLOSE_WRITE_V2_8 and GFM_PROTO_GENERATION_UPDATED_V2_8,
# and makes the whole file system read_only for a while.

. `dirname $0`/common.sh

if type gdb >/dev/null 2>&1; then
	:
else
	echo >&2 "need gdb"
	exit $exit_unsupported
fi

gdbcmd=$localtmp.gdb
waitcmd=$localtmp.wait
stopped=$localtmp.stopped
go=$localtmp.go

read_only() {
	gfstatus -Mm "read_only $1" >/dev/null
}

trap 'read_only disable 2>/dev/null; $SUDO rm -f $stopped $go; \
	rm -f $gdbcmd $waitcmd; clean_all; exit $exit_code' 0 $trap_sigs

wait_file() {
	i=0
	until [ -f $1 ]; do
		i=`expr $i + 1`
		[ $i -gt $WAIT_MAX ] && return 1
		sleep 1
	done
	return 0
}

wait_settled() {
	i=0
	# the replica may be already replicated to $OTHER_HOST again
	until [ X"`get_stat Size`" = X"$new_size" ] &&
	    gfwhere -a $gfile 2>/dev/null | tr ' ' '\n' |
	    grep "^$GFSD_HOST_NAME\$" >/dev/null; do
		i=`expr $i + 1`
		[ $i -gt $WAIT_MAX ] && return 1
		sleep 1
	done
	return 0
}

setup_file
old_size=`get_stat Size`
new_size=`wc -c <$new | tr -d ' '`
start_writer
pid=`gfsd_client_pid`
[ -n "$pid" ] || fail "cannot find the gfsd process for the client"

# the gfsd process is killed after this script makes gfmd read_only
cat >$waitcmd <<_EOF_
i=0
until [ -f $go ] || [ \$i -gt $WAIT_MAX ]; do
	i=\`expr \$i + 1\`
	sleep 1
done
_EOF_
cat >$gdbcmd <<_EOF_
handle SIGUSR1 nostop noprint pass
handle SIGPIPE nostop noprint pass
break gfm_client_generation_updated_v2_8_request
continue
shell touch $stopped
shell sh $waitcmd
kill
_EOF_
$SUDO gdb -p $pid -batch -x $gdbcmd >/dev/null 2>&1 &
gdb_pid=$!

wait_file $stopped ||
	fail "the gfsd process does not stop at the generation update"
read_only enable || fail "cannot enable read_only mode"
$SUDO touch $go
wait $gdb_pid

wait_writer
[ $writer_status -ne 0 ] || fail "the close did not fail"
sleep 3
new_gen=`get_stat Gen`
[ X"$new_gen" != X"$gen" ] || fail "the generation is not updated"
[ X"`get_stat Size`" = X"$old_size" ] ||
	fail "the size is changed in read_only mode"
# the replica of the previous generation is held, not removed
gfwhere -a $gfile | tr ' ' '\n' | grep "^$OTHER_HOST\$" >/dev/null ||
	fail "the replica on $OTHER_HOST is not kept in read_only mode"

gfexport $gfile >/dev/null 2>&1 &&
	fail "the file can be read in read_only mode"

read_only disable || fail "cannot disable read_only mode"
wait_settled || fail "the file is not settled after read_only mode"
[ X"`get_stat Gen`" = X"$new_gen" ] || fail "the generation is changed"
same_content $gfile $new || fail "the file does not have what was written"

exit_code=$exit_pass
