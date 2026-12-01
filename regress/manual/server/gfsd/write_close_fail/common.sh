# common part of the tests in this directory.  see README

BASE_DIR=`dirname $0`
TEST_CONFIG=$BASE_DIR/config.sh
LOSTF_DIR=/lost+found
PAUSE=10		# seconds between the flush and the close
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
if [ -z "$GFSD_RESTART_COMMAND" ]; then
	echo >&2 "need GFSD_RESTART_COMMAND in $TEST_CONFIG"
	exit $exit_unsupported
fi
if [ -z "$GFSD_SPOOL_DIR" ]; then
	echo >&2 "need GFSD_SPOOL_DIR in $TEST_CONFIG"
	exit $exit_unsupported
fi
case $USE_SUDO in
true)	SUDO=sudo; SUDO_GFARMFS="sudo -u _gfarmfs";;
false)	SUDO=; SUDO_GFARMFS=;;
*)	echo >&2 "need USE_SUDO (true or false) in $TEST_CONFIG"
	exit $exit_unsupported;;
esac
if $SUDO_GFARMFS test -d $GFSD_SPOOL_DIR/data; then
	:
else
	echo >&2 "$GFSD_SPOOL_DIR: not a spool directory of this host"
	exit $exit_unsupported
fi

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

if [ `gfsched -w | wc -l` -lt 2 ]; then
	echo >&2 "need two or more file system nodes"
	exit $exit_unsupported
fi

gfile=$gftmp/file
old=$localtmp.old
new=$data/65byte
lostf=
writer_pid=

clean_all() {
	[ -n "$writer_pid" ] && kill -KILL $writer_pid 2>/dev/null
	rm -f $old $localtmp.tmp
	[ -n "$lostf" ] && gfrm -f $LOSTF_DIR/$lostf
	gfrm -rf $gftmp
}

fail() {
	echo >&2 "FAIL: $*"
	gfstat $gfile >&2
	gfwhere -a $gfile >&2
	exit_code=$exit_fail
	exit
}

# a file which has replicas on $GFSD_HOST_NAME and another host.
# sets $OTHER_HOST, $inum, $gen and $lostf (the name of the replica of
# this generation on $GFSD_HOST_NAME in /lost+found)
setup_file() {
	echo 0123456789 >$old &&
	gfmkdir $gftmp &&
	gfncopy -s 2 $gftmp &&
	gfreg -h $GFSD_HOST_NAME $old $gfile ||
		fail "cannot create a file"
	# the other replica is created by the automatic replication,
	# or by gfrep if that is not done
	gfrep -q -N 2 $gfile >/dev/null 2>&1
	wait_replicas 2 || fail "cannot create replicas"
	OTHER_HOST=`gfwhere $gfile | tr ' ' '\n' |
		grep -v "^$GFSD_HOST_NAME\$" | head -1`
	inum=`get_stat Inode`
	gen=`get_stat Gen`
	lostf=`printf '%016X%016X' $inum $gen`-$GFSD_HOST_NAME
}

get_stat() {
	gfstat $gfile | sed -n "s/.*$1: *\([0-9][0-9]*\).*/\1/p"
}

spool_file() {
	printf '%016X %016X\n' $inum $gen | sed \
	's|\(........\)\(..\)\(..\)\(..\)\(..\) \(.*\)|\1/\2/\3/\4/\5\6|' |
	sed "s|^|$GFSD_SPOOL_DIR/data/|"
}

# overwrites the file with $new on $GFSD_HOST_NAME, flushes it,
# and closes it $PAUSE seconds later
start_writer() {
	$gfs_pio_test -w -h $GFSD_HOST_NAME -O -F -P $PAUSE $gfile <$new &
	writer_pid=$!
	sleep 3
}

# the exit status of gfs_pio_test, 3 means that the close failed
wait_writer() {
	wait $writer_pid
	writer_status=$?
	writer_pid=
	return $writer_status
}

gfsd_client_pid() {
	$SUDO pgrep -n -f '^gfsd: client'
}

same_content() {
	gfexport $1 >$localtmp.tmp 2>/dev/null && cmp -s $localtmp.tmp $2
}

has_replica_on() {
	gfwhere $gfile 2>/dev/null | tr ' ' '\n' | grep "^$1\$" >/dev/null
}

wait_replicas() {
	i=0
	while [ `gfwhere $gfile 2>/dev/null | wc -w` -lt $1 ]; do
		i=`expr $i + 1`
		[ $i -gt $WAIT_MAX ] && return 1
		sleep 1
	done
	return 0
}

wait_lostf() {
	i=0
	until gfstat $LOSTF_DIR/$lostf >/dev/null 2>&1; do
		i=`expr $i + 1`
		[ $i -gt $WAIT_MAX ] && return 1
		sleep 1
	done
	return 0
}

restart_gfsd() {
	$SUDO $GFSD_RESTART_COMMAND || return 1
	i=0
	until gfsched -w | grep "^$GFSD_HOST_NAME\$" >/dev/null; do
		i=`expr $i + 1`
		[ $i -gt $WAIT_MAX ] && return 1
		sleep 1
	done
	return 0
}

exit_code=$exit_trap
trap 'clean_all; exit $exit_code' 0 $trap_sigs
