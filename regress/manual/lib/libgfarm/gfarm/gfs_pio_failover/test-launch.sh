#!/bin/sh

: ${srcdir:=.}

. ${srcdir}/env.sh

setup_rep() {
	get_gfsd
	gfrep -D $GFSD0 $GF_TMPF
	gfrm -h $GFSD1 $GF_TMPF
}

type=$1
mode=$2

if [ "$mode" = "auto" ]; then
	autoopt="-auto"
fi

case "$type" in

realpath|rename|statfs|chmod|lchmod|chown|lchown|\
stat|lstat|fstat|stat_cksum|fstat_cksum|pio_cksum|\
utimes|lutimes|remove|unlink|link|symlink|\
sched-read|sched-open-write|sched-create-write|\
close|close-open|close-open2|fhopen-file|\
read|read-stat|open-read-loop|getc|seek|seek-dirty|\
write|write-stat|write-flush|write-flush-stat|\
putc|truncate|flush|sync|datasync|read-close-read|\
getxattr|lgetxattr|getattrplus|lgetattrplus|setxattr|lsetxattr|\
removexattr|lremovexattr|fgetxattr|fsetxattr|fremovexattr|\
listxattr|llistxattr|getxmlattr|lgetxmlattr|setxmlattr|lsetxmlattr|\
listxmlattr|llistxmlattr|removexmlattr|lremovexmlattr|\
findxmlattr|getxmlent|closexmlattr|\
shhosts-domainfile|rep-info|rep-list)
	$PROG $autoopt $type $GF_TMPF
	;;

recvfile|recvfile-stat|recvfile-close-recvfile)
	$PROG $autoopt $type $GF_TMPF $TMPD
	;;

open-recvfile-loop)
	$PROG $autoopt $type $GF_TMPF $TMPD/0
	;;

sched-recvfile|\
sched-open-sendfile|sched-create-sendfile|\
sendfile|sendfile-stat)
	$PROG $autoopt $type $GF_TMPF $TMPF
	;;

write-long-loop|\
write-verify-long-loop)
	$PROG $autoopt $type $GF_TMPF 120 10 1
	;;

sendfile-long-loop)
	$PROG $autoopt $type $GF_TMPF $TMPF 120 10 1
	;;

gfarm2fs-failover)
	sh ${srcdir}/gfarm2fs-failover.sh 45
	;;

statfsnode)
	get_gfsd
	$PROG $autoopt $type $GFSD0 $GF_TMPF
	;;

readlink)
	$PROG $autoopt $type $GF_TMPF_SLNK
	;;

rmdir|mkdir|\
opendir|opendirplus|opendirplusxattr|\
readdir|readdir2|readdirplus|readdirplusxattr|\
seekdir|seekdirplusxattr)
	$PROG $autoopt $type $GF_TMPF $GF_TMPD
	;;

closedir|closedirplus|closedirplusxattr)
	$PROG $autoopt $type $GF_TMPD
	;;

shhosts|shhosts-domainall)
	get_gfsd
	$PROG $autoopt $type $GFSD0
	;;

rep-to|migrate-to)
	setup_rep
	$PROG $autoopt $type $GF_TMPF $GFSD1 $GFSD1_PORT
	;;

rep-fromto|migrate-fromto)
	setup_rep
	$PROG $autoopt $type $GF_TMPF $GFSD0 $GFSD0_PORT $GFSD1 $GFSD1_PORT
	;;

rep-toreq)
	setup_rep
	$PROG $autoopt $type $GF_TMPF $GFSD1
	;;

rep-fromtoreq)
	setup_rep
	$PROG $autoopt $type $GF_TMPF $GFSD0 $GFSD1
	;;

rep-remove)
	get_gfsd
	gfrep -D $GFSD0 $GF_TMPF
	gfrep -D $GFSD1 $GF_TMPF
	$PROG $autoopt $type $GF_TMPF $GFSD1
	;;

*)
	echo Invalid type: $type
	exit 1
	;;
esac

EXIT_CODE=$?
${srcdir}/teardown.sh

exit $EXIT_CODE
