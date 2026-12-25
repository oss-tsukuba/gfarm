#!/bin/sh

# threads fail over the connection to gfmd while other threads read.
# see also the comment in gfs_pio_failover_threads.c

. ./regress.conf

gftmp1=$gftmp.1
gftmp2=$gftmp.2
gftmp3=$gftmp.3
gftmp4=$gftmp.4

trap 'gfrm -f $gftmp1 $gftmp2 $gftmp3 $gftmp4; rm -f $localtmp;
	exit $exit_trap' $trap_sigs

# different contents and sizes, so that a read of a wrong file is detected
register_files() {
	i=1
	for f in $gftmp1 $gftmp2 $gftmp3 $gftmp4; do
		$awk -v i=$i 'BEGIN { for (j = 0; j < i * 10; j++)
			printf "file%d-%d\n", i, j }' > $localtmp &&
		gfreg $localtmp $f || return 1
		i=`expr $i + 1`
	done
}

if register_files; then
	if $testbin/gfs_pio_failover_threads \
	    $gftmp1 $gftmp2 $gftmp3 $gftmp4 10; then
		exit_code=$exit_pass
	fi
else
	echo >&2 "gfreg failed"
fi

gfrm -f $gftmp1 $gftmp2 $gftmp3 $gftmp4
rm -f $localtmp
exit $exit_code
