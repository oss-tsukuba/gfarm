#!/bin/sh
#
# usage: gfarm2fs-failover.sh [seconds]
#
# processes keep using a gfarm2fs, while gfmd fails over every 15 seconds
# (failover-loop-start.sh).  gfarm2fs is multi-threaded by default, and
# its threads share the connection to gfmd and fail it over, see #1441.
# every operation must succeed, and every data read must be the same as
# the data written.  the master gfmd must change at least once while
# the processes run, otherwise the test would pass without a failover.
#
# the processes:
# - read_opened: keep a file opened, and read it block by block.
# - read_whole: open, read and close a file repeatedly.
# - write_opened: keep a file opened, write it block by block,
#	then close and verify it.
# - write_whole: create, write and close a file, then verify it.
# - stat_dir: list the directory with the attributes.
#
# exits with 6 (unsupported), if gfarm2fs is not installed.
# needs Linux: fusermount, and dd of GNU coreutils (iflag=fullblock).

: ${srcdir:=.}

. ${srcdir}/env.sh

DURATION=${1:-45}
MNT=/tmp/gfarm2fs_failover_test.mnt
LTMP=/tmp/gfarm2fs_failover_test.local
GFDIR=/tmp/gfarm2fs_failover_test
DIR=$MNT$GFDIR
BS=65536
NBLOCKS=256	# 16 MiB
HANG_TIMEOUT=120	# seconds after $DURATION, to regard as a hang
EXIT_UNSUPPORTED=6

if ! type gfarm2fs >/dev/null 2>&1; then
	echo "gfarm2fs is not installed, skipped"
	exit $EXIT_UNSUPPORTED
fi

# kill the workers, and their commands which may hang in gfarm2fs.
# the workers first, so that they do not start another command, but
# their commands are not their children any more then.
kill_workers() {
	commands=`for pid in $pids; do pgrep -P $pid; done`
	kill $pids 2>/dev/null
	[ -z "$commands" ] || kill $commands 2>/dev/null
}

# whether gfarm2fs of this test remains
gfarm2fs_remains() {
	pgrep -u `id -u` -f "$gfarm2fs_pattern" >/dev/null 2>&1
}

# gfarm2fs of this test
gfarm2fs_pattern="^gfarm2fs -o direct_io $MNT\$"

cleanup() {
	# -z: a process which hangs may still use it
	fusermount -u -z $MNT 2>/dev/null
	# gfarm2fs exits by itself after the unmount, unless it hangs
	for sig in "" TERM KILL; do
		[ -z "$sig" ] ||
		    pkill -$sig -u `id -u` -f "$gfarm2fs_pattern" 2>/dev/null
		for i in 1 2 3; do
			gfarm2fs_remains || break 2
			sleep 1
		done
	done
	rmdir $MNT 2>/dev/null
	rm -rf $LTMP
	gfrm -rf $GFDIR 2>/dev/null
}

error() {
	echo "`date +%T` $*" >> $LTMP/errors
}

running() {
	[ `date +%s` -lt $end ]
}

read_opened() {
	file=$1
	n=0
	while running; do
		# "command": do not exit the shell, if the redirection fails
		if ! { command exec 3< $DIR/$file; } 2> $LTMP/$file.err; then
			error "read_opened $file open:" `cat $LTMP/$file.err`
			sleep 1
			continue
		fi
		b=0
		while [ $b -lt $NBLOCKS ] && running; do
			if ! dd bs=$BS count=1 iflag=fullblock <&3 \
			    > $LTMP/$file.got 2> $LTMP/$file.err; then
				error "read_opened $file block $b:" \
				    `cat $LTMP/$file.err`
				break
			fi
			dd if=$LTMP/data bs=$BS skip=$b count=1 \
			    of=$LTMP/$file.exp 2>/dev/null
			if ! cmp -s $LTMP/$file.got $LTMP/$file.exp; then
				error "read_opened $file block $b: differs"
				break
			fi
			b=`expr $b + 1`
			n=`expr $n + 1`
		done
		exec 3<&-
	done
	echo $n > $LTMP/done.read_opened.$file
}

read_whole() {
	file=$1
	n=0
	while running; do
		if ! cmp $DIR/$file $LTMP/data > $LTMP/$file.cmp 2>&1; then
			error "read_whole $file:" `cat $LTMP/$file.cmp`
		fi
		n=`expr $n + 1`
	done
	echo $n > $LTMP/done.read_whole.$file
}

write_opened() {
	file=$1
	n=0
	while running; do
		if ! { command exec 4> $DIR/$file; } 2> $LTMP/$file.err; then
			error "write_opened $file open:" `cat $LTMP/$file.err`
			sleep 1
			continue
		fi
		b=0
		while [ $b -lt $NBLOCKS ]; do
			if ! dd if=$LTMP/data bs=$BS skip=$b count=1 \
			    2> $LTMP/$file.err >&4; then
				error "write_opened $file block $b:" \
				    `cat $LTMP/$file.err`
				break
			fi
			b=`expr $b + 1`
		done
		exec 4>&-
		if [ $b -eq $NBLOCKS ] &&
		    ! cmp $DIR/$file $LTMP/data > $LTMP/$file.cmp 2>&1; then
			error "write_opened $file:" `cat $LTMP/$file.cmp`
		fi
		n=`expr $n + 1`
	done
	echo $n > $LTMP/done.write_opened.$file
}

write_whole() {
	file=$1
	n=0
	while running; do
		if ! cp $LTMP/data $DIR/$file 2> $LTMP/$file.err; then
			error "write_whole $file:" `cat $LTMP/$file.err`
		elif ! cmp $DIR/$file $LTMP/data > $LTMP/$file.cmp 2>&1; then
			error "write_whole $file:" `cat $LTMP/$file.cmp`
		fi
		n=`expr $n + 1`
	done
	echo $n > $LTMP/done.write_whole.$file
}

stat_dir() {
	n=0
	while running; do
		if ! ls -l $DIR > /dev/null 2> $LTMP/ls.err; then
			error "stat_dir:" `cat $LTMP/ls.err`
		fi
		n=`expr $n + 1`
	done
	echo $n > $LTMP/done.stat_dir
}

get_master() {
	gfmdhost -l 2>/dev/null |
	    awk '/^\+/ && $2 == "master" { print $(NF-1) }'
}

# count the changes of the master gfmd, i.e. the failovers
watch_master() {
	n=0
	old=`get_master`
	while running; do
		sleep 1
		new=`get_master`
		if [ -z "$new" ]; then
			continue	# e.g. during a switch
		elif [ -z "$old" ]; then
			old=$new
		elif [ X"$new" != X"$old" ]; then
			n=`expr $n + 1`
			old=$new
		fi
	done
	echo $n > $LTMP/failovers
}

cleanup
pids=
watchdog=
trap 'kill_workers; pkill -P $watchdog 2>/dev/null;
	${srcdir}/failover-loop-end.sh; cleanup; exit 1' 1 2 15
if ! mkdir -p $MNT $LTMP || ! gfmkdir $GFDIR; then
	echo "cannot create the directories"
	cleanup
	exit 1
fi
dd if=/dev/urandom of=$LTMP/data bs=$BS count=$NBLOCKS 2>/dev/null
if ! gfreg $LTMP/data $GFDIR/r1 || ! gfreg $LTMP/data $GFDIR/r2; then
	echo "cannot create the files"
	cleanup
	exit 1
fi
# direct_io: read and write through gfarm2fs, not the page cache
if ! gfarm2fs -o direct_io $MNT; then
	echo "cannot mount gfarm2fs"
	cleanup
	exit 1
fi

end=`expr \`date +%s\` + $DURATION`

read_opened r1 & pids="$pids $!"
read_opened r2 & pids="$pids $!"
read_whole r1 & pids="$pids $!"
read_whole r2 & pids="$pids $!"
write_opened w1 & pids="$pids $!"
write_opened w2 & pids="$pids $!"
write_whole w3 & pids="$pids $!"
write_whole w4 & pids="$pids $!"
stat_dir & pids="$pids $!"
nworkers=`echo $pids | wc -w`
watch_master & pids="$pids $!"
# start the failovers 2 seconds later, after the workers open their files
sleep 2
${srcdir}/failover-loop-start.sh `expr $DURATION - 2` &
# a worker which hangs in gfarm2fs is a failure
# a command which waits for gfarm2fs cannot be killed until gfarm2fs
# ends, so end gfarm2fs first.
# $LTMP/finished: the sleep may end just when the workers end
( sleep `expr $DURATION + $HANG_TIMEOUT` && ! [ -f $LTMP/finished ] &&
  touch $LTMP/timeout &&
  { fusermount -u -z $MNT 2>/dev/null
    pkill -KILL -u `id -u` -f "$gfarm2fs_pattern" 2>/dev/null
    kill_workers; } ) &
watchdog=$!
# wait for the workers, but not for failover-loop-start.sh
wait $pids
# see that gfarm2fs still works, while the watchdog can end gfarm2fs
# which hangs
if [ -d $DIR ]; then
	touch $LTMP/working
fi
touch $LTMP/finished
# the sleep of the watchdog, which ends the watchdog by "&&"
pkill -P $watchdog 2>/dev/null

${srcdir}/failover-loop-end.sh

# the number of blocks or files processed by each process
for done in $LTMP/done.*; do
	echo "`basename $done | sed 's/^done\.//'`: `cat $done`"
done
if [ -f $LTMP/timeout ]; then
	error "some processes hung, and were killed"
fi
if [ `ls $LTMP/done.* | wc -l` -ne $nworkers ]; then
	error "some processes did not finish:" `ls $LTMP/done.*`
fi
failovers=`cat $LTMP/failovers 2>/dev/null`
echo "failovers: ${failovers:-unknown}"
if [ "${failovers:-0}" -lt 1 ]; then
	error "gfmd did not fail over"
fi
# gfarm2fs is killed after the timeout
if ! [ -f $LTMP/timeout ] && ! [ -f $LTMP/working ]; then
	error "gfarm2fs is not working"
fi
if [ -f $LTMP/errors ]; then
	echo "errors:"
	cat $LTMP/errors
	EXIT_CODE=1
else
	EXIT_CODE=0
fi
cleanup
exit $EXIT_CODE
