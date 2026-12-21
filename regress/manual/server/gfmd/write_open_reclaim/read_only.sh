#!/bin/sh

# a client keeps a file open for writing on this host without writing it,
# the master gfmd is restarted or failed over, and is set to read_only
# mode before the client closes the file:
# - the close succeeds, and gfmd keeps running in read_only mode
#   (an earlier version of the change aborted gfmd at
#   GFM_PROTO_WRITE_OPEN_RELEASE in read_only mode)
# - the file can be written on another host after read_only mode is
#   disabled
#
# NOTE: this test takes about 40 seconds, since the client closes the
# file PAUSE seconds after the open, which should be after the restart.

. `dirname $0`/common.sh

PAUSE=30	# seconds

read_only_mode() {
	gfstatus -M read_only 2>/dev/null
}

setup_file
case `read_only_mode` in
disable*) :;;
*)	fail "gfmd is in read_only mode";;
esac

$gfs_pio_test -h $GFSD_HOST_NAME -R 5 -P $PAUSE $gfile >/dev/null &
writer_pid=$!
sleep 3
kill -0 $writer_pid 2>/dev/null || fail "cannot open the file"

restart_gfmd
if write_on_other; then
	fail "the file can be written on $OTHER_HOST"
fi
kill -0 $writer_pid 2>/dev/null ||
	fail "the file was closed before read_only mode, PAUSE is too short"
gfstatus -Mm 'read_only enable' || fail "cannot enable read_only mode"
read_only=true

close_writer || fail "the close failed (gfs_pio_test: $writer_status)"
sleep 3
# read_only mode is disabled, if gfmd was restarted
case `read_only_mode` in
enable*) :;;
*)	fail "gfmd does not keep running in read_only mode";;
esac

gfstatus -Mm 'read_only disable' || fail "cannot disable read_only mode"
read_only=
wait_write_on_other 30 ||
	fail "cannot write the file on $OTHER_HOST: `cat $localtmp.tmp`"
same_content_on $OTHER_HOST $other ||
	fail "the file does not have what was written on $OTHER_HOST"

exit_code=$exit_pass
