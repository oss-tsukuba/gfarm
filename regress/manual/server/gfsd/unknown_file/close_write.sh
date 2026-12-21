#!/bin/sh

# a file is updated on this host, where a file which gfmd does not know is
# at the pathname of the new generation in the spool:
# - the close succeeds, and the file has what was written
# - the file which was in the spool is registered to /lost+found
#   right after the close

. `dirname $0`/common.sh

setup_contents $data/65byte

f=$gftmp/file
gfreg -h $GFSD_HOST_NAME $data/1byte $f || fail "cannot create a file"
inum=`get_inum $f`
gen=`expr \`get_gen $f\` + 1`
put_unknown_file $inum $gen $differ || fail "cannot put a file in the spool"
l=`lostf_name $inum $gen`
lostfs=$l

$gfs_pio_test -w -t -h $GFSD_HOST_NAME -O $f <$content ||
	fail "cannot update the file"
[ X"`get_gen $f`" = X"$gen" ] ||
	fail "the generation is `get_gen $f`, $gen is expected"
same_content_on $f $GFSD_HOST_NAME $content ||
	fail "the file does not have what was written"
wait_replica_on $LOSTF_DIR/$l $GFSD_HOST_NAME ||
	fail "$LOSTF_DIR/$l does not exist"
gfexport $LOSTF_DIR/$l >$localtmp.tmp && cmp -s $localtmp.tmp $differ ||
	fail "$LOSTF_DIR/$l does not have the content"
$SUDO_GFARMFS test ! -e `aside_file $inum $gen` ||
	fail "`aside_file $inum $gen` remains"

exit_code=$exit_pass
