#!/bin/sh

# a file which has replicas on this host and another host is updated on
# the other host, and gfmd requests the replication of the new generation
# to this host, where a file which gfmd does not know is in the spool:
# the same as replica_add.sh

. `dirname $0`/common.sh

setup_contents $data/65byte

for c in same prefix differ; do
	f=$gftmp/$c
	gfreg -h $OTHER_HOST $data/1byte $f &&
	gfrep -q -S $OTHER_HOST -D $GFSD_HOST_NAME $f &&
	gfncopy -s 2 $f || fail "$c: cannot create a file"
	inum=`get_inum $f`
	gen=`expr \`get_gen $f\` + 1`
	eval inum_$c=$inum gen_$c=$gen
	eval put_unknown_file $inum $gen \$$c ||
		fail "$c: cannot put a file in the spool"

	$gfs_pio_test -w -t -h $OTHER_HOST -O $f <$content ||
		fail "$c: cannot update the file"
	[ X"`get_gen $f`" = X"$gen" ] ||
		fail "$c: the generation is `get_gen $f`, $gen is expected"
	wait_replica_on $f $GFSD_HOST_NAME ||
		fail "$c: the file is not replicated"
	same_content_on $f $GFSD_HOST_NAME $content ||
		fail "$c: the replica does not have the content of the file"
	check_unknown_file $c $inum $gen
done

restart_gfsd || fail "cannot restart the gfsd"
for c in differ same prefix; do
	eval check_lostf $c \$inum_$c \$gen_$c
	same_content_on $gftmp/$c $GFSD_HOST_NAME $content ||
		fail "$c: the replica is changed by the restart of the gfsd"
done

exit_code=$exit_pass
