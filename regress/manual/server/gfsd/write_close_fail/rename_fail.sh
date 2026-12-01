#!/bin/sh

# the rename of the replica at the close of a written file fails:
# - the close fails
# - the file keeps the previous content and the previous generation
# - what was written is moved to /lost+found by gfsd

. `dirname $0`/common.sh

setup_file
start_writer
$SUDO_GFARMFS rm -f `spool_file` || fail "cannot remove the replica"

wait_writer
[ $writer_status -eq 3 ] ||
	fail "the close did not fail (gfs_pio_test: $writer_status)"
[ X"`get_stat Gen`" = X"$gen" ] || fail "the generation is changed"
same_content $gfile $old || fail "the file does not have the previous content"
# the replica must not be treated as corrupted by the read above
has_replica_on $OTHER_HOST || fail "the replica on $OTHER_HOST is lost"
wait_lostf || fail "$LOSTF_DIR/$lostf does not exist"
same_content $LOSTF_DIR/$lostf $new ||
	fail "$LOSTF_DIR/$lostf does not have what was written"

exit_code=$exit_pass
