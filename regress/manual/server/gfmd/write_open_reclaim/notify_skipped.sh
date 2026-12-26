#!/bin/sh

# the same as gfsd_kill.sh, but gfmd does not send the notification of
# the failover to this host, since the back channel connects to gfmd
# before that.  the back channel process of the gfsd asks the process
# for the client to claim the file instead, when it has connected to gfmd.
#
# NOTE: this needs "failover_notify_delay 5" in gfmd.conf of the gfmd
# which becomes the master, otherwise this passes without testing that.
# this takes about 50 seconds.

. `dirname $0`/common.sh

setup_file
start_writer
restart_gfmd

if write_on_other; then
	fail "the file can be written on $OTHER_HOST"
fi

# if the file is not claimed, gfmd waits 600 seconds
$SUDO kill -KILL $gfsd_pid || fail "cannot kill the gfsd process"
gfsd_pid=
wait_write_on_other 60 ||
	fail "cannot write the file on $OTHER_HOST: `cat $localtmp.tmp`"
same_content_on $OTHER_HOST $other ||
	fail "the file does not have what was written on $OTHER_HOST"

exit_code=$exit_pass
