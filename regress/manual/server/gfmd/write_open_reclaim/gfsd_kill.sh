#!/bin/sh

# a client keeps a file open for writing on this host, the master gfmd
# is restarted or failed over, and the gfsd process for the client is
# killed after it claimed the file to the new master:
# - the file cannot be written on another host before that
# - it can be written on another host after that; gfmd waits 30 seconds
#   for the gfsd process to claim the file again
#
# NOTE: this takes about 50 seconds.

. `dirname $0`/common.sh

setup_file
start_writer
restart_gfmd

if write_on_other; then
	fail "the file can be written on $OTHER_HOST"
fi

$SUDO kill -KILL $gfsd_pid || fail "cannot kill the gfsd process"
gfsd_pid=
# gfmd waits for another claim
if write_on_other; then
	fail "the file can be written on $OTHER_HOST right after the kill"
fi
wait_write_on_other 60 ||
	fail "cannot write the file on $OTHER_HOST: `cat $localtmp.tmp`"
same_content_on $OTHER_HOST $other ||
	fail "the file does not have what was written on $OTHER_HOST"

exit_code=$exit_pass
