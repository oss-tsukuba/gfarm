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
# "data" does not exist until the first replica is created
if $SUDO_GFARMFS test -d $GFSD_SPOOL_DIR -a -w $GFSD_SPOOL_DIR; then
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

OTHER_HOST=`gfsched -w | grep -v "^$GFSD_HOST_NAME\$" | head -1`
if [ -z "$OTHER_HOST" ]; then
	echo >&2 "need two or more file system nodes"
	exit $exit_unsupported
fi

# the content of a file, and the files which are put in the spool
content=$localtmp.content
same=$localtmp.same
prefix=$localtmp.prefix
differ=$localtmp.differ
lostfs=
# the files which were put in the spool, and their names in the top directory
spoolfs=

clean_all() {
	rm -f $content $same $prefix $differ $localtmp.tmp
	for f in $lostfs; do gfrm -f $LOSTF_DIR/$f; done
	gfrm -rf $gftmp
	# they remain if a test fails, and would be registered to /lost+found
	# at the next restart of the gfsd
	# the user may not read the spool, expand the pattern as the owner
	for f in $spoolfs; do $SUDO_GFARMFS sh -c "rm -f $f $f-[0-9]*"; done
}

fail() {
	echo >&2 "FAIL: $*"
	exit_code=$exit_fail
	exit
}

# $1: the content of a file
setup_contents() {
	cp $1 $content &&
	cp $content $same &&
	head -c 20 $content >$prefix &&
	tr 0-9a-z a-z0-9 <$content >$differ &&
	[ -s $prefix ] || fail "cannot prepare the contents"
	cmp -s $content $differ
	[ $? -eq 1 ] || fail "cannot prepare the contents (not different)"
}

# $1: file
get_inum() {
	gfstat $1 | sed -n 's/.*Inode: *\([0-9][0-9]*\).*/\1/p'
}

get_gen() {
	gfstat $1 | sed -n 's/.*Gen: *\([0-9][0-9]*\).*/\1/p'
}

# $1: inode number, $2: generation
lostf_name() {
	echo `printf '%016X%016X' $1 $2`-$GFSD_HOST_NAME
}

spool_file() {
	printf '%016X %016X\n' $1 $2 | sed \
	's|\(........\)\(..\)\(..\)\(..\)\(..\) \(.*\)|\1/\2/\3/\4/\5\6|' |
	sed "s|^|$GFSD_SPOOL_DIR/data/|"
}

# the name to which gfsd moves the file in the top directory of the spool
aside_file() {
	printf '%016X %016X\n' $1 $2 | sed \
	's|\(........\)\(..\)\(..\)\(..\)\(..\) \(.*\)|\1_\2_\3_\4_\5\6|' |
	sed "s|^|$GFSD_SPOOL_DIR/data_|"
}

# puts a file which gfmd does not know in the spool
# $1: inode number, $2: generation, $3: local file
put_unknown_file() {
	_f=`spool_file $1 $2`
	spoolfs="$spoolfs $_f `aside_file $1 $2`"
	$SUDO_GFARMFS mkdir -p `dirname $_f` &&
	$SUDO_GFARMFS cp $3 $_f.tmp$$ &&
	$SUDO_GFARMFS mv $_f.tmp$$ $_f
}

# $1: gfarm file, $2: host, $3: local file
same_content_on() {
	gfexport -h $2 $1 >$localtmp.tmp 2>/dev/null && cmp -s $localtmp.tmp $3
}

# $1: file, $2: host
has_replica_on() {
	gfwhere $1 2>/dev/null | tr ' ' '\n' | grep "^$2\$" >/dev/null
}

wait_replica_on() {
	i=0
	until has_replica_on $1 $2; do
		i=`expr $i + 1`
		[ $i -gt $WAIT_MAX ] && return 1
		sleep 1
	done
	return 0
}

# $1: name in /lost+found
wait_lostf() {
	i=0
	until gfstat $LOSTF_DIR/$1 >/dev/null 2>&1; do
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

# checks what gfsd did with the file which was put by put_unknown_file,
# after a replica was created at its pathname.
# $1: same, prefix or differ, $2: inode number, $3: generation
check_unknown_file() {
	_a=`aside_file $2 $3`
	_l=`lostf_name $2 $3`
	case $1 in
	differ)	$SUDO_GFARMFS cmp -s $_a $differ ||
			fail "$1: $_a does not have the content";;
	*)	$SUDO_GFARMFS test ! -e $_a || fail "$1: $_a is not removed";;
	esac
	# the entry is removed even if it is not expected
	lostfs="$lostfs $_l"
}

# after a restart of the gfsd
check_lostf() {
	_a=`aside_file $2 $3`
	_l=`lostf_name $2 $3`
	case $1 in
	differ)	wait_lostf $_l || fail "$1: $LOSTF_DIR/$_l does not exist"
		gfexport $LOSTF_DIR/$_l >$localtmp.tmp &&
		cmp -s $localtmp.tmp $differ ||
			fail "$1: $LOSTF_DIR/$_l does not have the content"
		$SUDO_GFARMFS test ! -e $_a || fail "$1: $_a remains";;
	*)	gfstat $LOSTF_DIR/$_l >/dev/null 2>&1 &&
			fail "$1: $LOSTF_DIR/$_l exists";;
	esac
	return 0
}

exit_code=$exit_trap
trap 'clean_all; exit $exit_code' 0 $trap_sigs

gfmkdir $gftmp && gfncopy -s 1 $gftmp || fail "cannot make a directory"
