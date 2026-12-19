#!/bin/sh

# a client keeps a file open for writing on this host, and the master gfmd
# is restarted or failed over:
# - the file cannot be written on another host until the close
# - the close succeeds, and the file has what the client wrote
# - nothing is moved to /lost+found
# - the file can be written on another host after the close

. `dirname $0`/common.sh

setup_file
start_writer
restart_gfmd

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

write_on_other ||
	fail "cannot write the file on $OTHER_HOST: `cat $localtmp.tmp`"
same_content_on $OTHER_HOST $other ||
	fail "the file does not have what was written on $OTHER_HOST"

exit_code=$exit_pass
