#!/bin/sh

# a client closes a written file in read_only mode (#1406):
# - the close fails at once with "close delayed until read-only mode is
#   disabled" (GFARM_ERR_CLOSE_DELAYED_BY_READ_ONLY)
# - the file keeps the previous generation in read_only mode
# - when read_only mode is disabled, the gfsd completes the close,
#   and the file has what was written in the next generation
#
# this test makes the whole file system read_only for a while.

. `dirname $0`/common.sh

READ_ONLY_SECONDS=${READ_ONLY_SECONDS-20}
DELAYED="close delayed until read-only mode is disabled"
EXIT_GF_CLOSE=3		# gfs_pio_test

read_only() {
	gfstatus -Mm "read_only $1" >/dev/null
}

trap 'read_only disable 2>/dev/null; rm -f $localtmp.err; clean_all;
	exit $exit_code' 0 $trap_sigs

setup_file
# opens, writes, flushes, and closes $PAUSE seconds later
$gfs_pio_test -w -h $GFSD_HOST_NAME -O -F -P $PAUSE $gfile <$new \
	2>$localtmp.err &
writer_pid=$!
sleep 3
read_only enable || fail "cannot enable read_only mode"
t0=`date +%s`

wait_writer
[ $writer_status -eq $EXIT_GF_CLOSE ] ||
	fail "the close did not fail with the delay (gfs_pio_test:" \
	    "$writer_status): `cat $localtmp.err`"
[ `expr \`date +%s\` - $t0` -le $PAUSE ] ||
	fail "the close waited for read_only mode"
grep "gfs_pio_close: $DELAYED" $localtmp.err >/dev/null ||
	fail "no error of the delay: `cat $localtmp.err`"

sleep $READ_ONLY_SECONDS
[ X"`get_stat Gen`" = X"$gen" ] ||
	fail "the generation is changed in read_only mode"

read_only disable || fail "cannot disable read_only mode"
i=0
until [ X"`get_stat Gen`" != X"$gen" ]; do
	i=`expr $i + 1`
	[ $i -gt $WAIT_MAX ] && fail "the close is not completed"
	sleep 1
done
[ X"`get_stat Gen`" = X"`expr $gen + 1`" ] ||
	fail "the generation is `get_stat Gen`, expected `expr $gen + 1`"
has_replica_on $GFSD_HOST_NAME ||
	fail "the replica on $GFSD_HOST_NAME is not valid"
same_content $gfile $new || fail "the file does not have what was written"

exit_code=$exit_pass
