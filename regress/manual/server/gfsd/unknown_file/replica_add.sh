#!/bin/sh

# a replica is created by gfrep, where a file which gfmd does not know is
# in the spool:
# - the replica has the content of the file in gfmd
# - the file which was in the spool is used as the replica without
#   receiving it, if it has the same size and the same checksum
# - it is removed, if it has the same content as the first part of
#   the replica
# - otherwise it is moved to the top directory of the spool, and is
#   registered to /lost+found when the gfsd is restarted

. `dirname $0`/common.sh

setup_contents $data/65byte

for c in same prefix differ; do
	f=$gftmp/$c
	gfreg -h $OTHER_HOST $content $f || fail "$c: cannot create a file"
	inum=`get_inum $f`
	gen=`get_gen $f`
	eval inum_$c=$inum gen_$c=$gen
	eval put_unknown_file $inum $gen \$$c ||
		fail "$c: cannot put a file in the spool"

	gfrep -q -S $OTHER_HOST -D $GFSD_HOST_NAME $f ||
		fail "$c: gfrep failed"
	has_replica_on $f $GFSD_HOST_NAME || fail "$c: no replica"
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
