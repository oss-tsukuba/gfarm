# common part of the tests in this directory.  see README

BASE_DIR=`dirname $0`
TEST_CONFIG=$BASE_DIR/config.sh
LOSTF_DIR=/lost+found
WAIT_MAX=120		# seconds

if [ ! -r ./regress.conf ]; then
	echo >&2 "change the directory to regress of the build directory"
	exit 6
fi
. ./regress.conf

if [ ! -r $TEST_CONFIG ]; then
	echo >&2 "need $TEST_CONFIG"
	exit $exit_unsupported
fi
. $TEST_CONFIG

if [ -z "$GFSD_HOST_NAME" ]; then
	echo >&2 "need GFSD_HOST_NAME in $TEST_CONFIG"
	exit $exit_unsupported
fi
if [ -z "$GFMD_RESTART_COMMAND" ]; then
	echo >&2 "need GFMD_RESTART_COMMAND in $TEST_CONFIG"
	exit $exit_unsupported
fi
case $USE_SUDO in
true)	SUDO=sudo;;
false)	SUDO=;;
*)	echo >&2 "need USE_SUDO (true or false) in $TEST_CONFIG"
	exit $exit_unsupported;;
esac

if $regress/bin/am_I_gfarmroot; then
	:
else
	echo >&2 "you must be a member of gfarmroot"
	exit $exit_unsupported
fi

gfs_pio_test=lib/libgfarm/gfarm/gfs_pio_test/gfs_pio_test
if [ ! -x $gfs_pio_test ]; then
	echo >&2 "need $gfs_pio_test"
	exit $exit_unsupported
fi

if gfsched -w | grep "^$GFSD_HOST_NAME\$" >/dev/null; then
	:
else
	echo >&2 "$GFSD_HOST_NAME: not available"
	exit $exit_unsupported
fi
OTHER_HOST=`gfsched -w | grep -v "^$GFSD_HOST_NAME\$" | head -1`
if [ -z "$OTHER_HOST" ]; then
	echo >&2 "need two or more file system nodes"
	exit $exit_unsupported
fi

gfile=$gftmp/file
old=$localtmp.old
new=$data/65byte	# what the first client writes
other=$localtmp.other	# what is written on the other host
fifo=$localtmp.fifo
writer_pid=
gfsd_pid=
read_only=
inum=

clean_all() {
	[ -n "$read_only" ] && gfstatus -Mm 'read_only disable'
	[ -n "$gfsd_pid" ] && $SUDO kill -CONT $gfsd_pid 2>/dev/null
	[ -n "$writer_pid" ] && kill -KILL $writer_pid 2>/dev/null
	exec 3>&-
	rm -f $old $other $fifo $localtmp.tmp $localtmp.expected
	for _f in `lostf_list`; do gfrm -f $LOSTF_DIR/$_f; done
	gfrm -rf $gftmp
}

fail() {
	echo >&2 "FAIL: $*"
	gfstat $gfile >&2
	gfwhere -a $gfile >&2
	exit_code=$exit_fail
	exit
}

get_stat() {
	gfstat $gfile | sed -n "s/.*$1: *\([0-9][0-9]*\).*/\1/p"
}

has_replica_on() {
	gfwhere $gfile 2>/dev/null | tr ' ' '\n' | grep "^$1\$" >/dev/null
}

# the replicas of this file on this host in /lost+found
lostf_list() {
	[ -n "$inum" ] && gfls $LOSTF_DIR 2>/dev/null |
		grep "^`printf '%016X' $inum`.*-$GFSD_HOST_NAME\$"
}

# $1: host, $2: local file
same_content_on() {
	gfexport -h $1 $gfile >$localtmp.tmp 2>/dev/null &&
		cmp -s $localtmp.tmp $2
}

# a file which has replicas on $GFSD_HOST_NAME and $OTHER_HOST
setup_file() {
	echo 0123456789 >$old &&
	echo "written on the other host" >$other &&
	gfmkdir $gftmp &&
	gfncopy -s 2 $gftmp &&
	gfreg -h $GFSD_HOST_NAME $old $gfile &&
	gfrep -q -S $GFSD_HOST_NAME -D $OTHER_HOST $gfile ||
		fail "cannot create a file"
	has_replica_on $OTHER_HOST || fail "cannot create replicas"
	inum=`get_stat Inode`
	gen=`get_stat Gen`
}

# overwrites the file with $new on $GFSD_HOST_NAME, flushes it,
# and keeps it open until close_writer: the client waits for the end of
# its input, which is a FIFO.
# sets $gfsd_pid, the gfsd process for the client
start_writer() {
	mkfifo $fifo || fail "cannot make a FIFO"
	$gfs_pio_test -w -h $GFSD_HOST_NAME -W `wc -c <$new` -F -W 1 \
		$gfile <$fifo &
	writer_pid=$!
	exec 3>$fifo
	cat $new >&3
	sleep 3
	kill -0 $writer_pid 2>/dev/null || fail "cannot open the file"
	gfsd_pid=`$SUDO pgrep -n -f '^gfsd: client'`
	[ -n "$gfsd_pid" ] || fail "no gfsd process for the client"
}

# makes the client close the file.
# the exit status of gfs_pio_test, 3 means that the close failed
close_writer() {
	exec 3>&-
	wait $writer_pid
	writer_status=$?
	writer_pid=
	return $writer_status
}

# overwrites the file with $other on $OTHER_HOST
write_on_other() {
	$gfs_pio_test -w -t -h $OTHER_HOST -O $gfile <$other 2>$localtmp.tmp
}

restart_gfmd() {
	$GFMD_RESTART_COMMAND || fail "GFMD_RESTART_COMMAND failed"
	i=0
	until [ `gfsched -w 2>/dev/null |
	    egrep -c "^($GFSD_HOST_NAME|$OTHER_HOST)\$"` -eq 2 ]; do
		i=`expr $i + 1`
		[ $i -gt $WAIT_MAX ] &&
			fail "the file system nodes do not come back"
		sleep 1
	done
	# the gfsd process claims the file when it knows the new master
	sleep 5
}

# waits until the file can be written on $OTHER_HOST.  $1: seconds
wait_write_on_other() {
	i=0
	until write_on_other; do
		i=`expr $i + 5`
		[ $i -gt $1 ] && return 1
		sleep 5
	done
	return 0
}

exit_code=$exit_trap
trap 'clean_all; exit $exit_code' 0 $trap_sigs
