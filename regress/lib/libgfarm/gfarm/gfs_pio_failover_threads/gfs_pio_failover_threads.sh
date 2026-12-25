#!/bin/sh

# threads fail over the connection to gfmd while other threads read.
# see also the comment in gfs_pio_failover_threads.c

. ./regress.conf

# 4 readers, a shared file and 4 openers, see NFILES
files="1 2 3 4 5 6 7 8 9"

trap 'gfrm -rf $gftmp; rm -f $localtmp; exit $exit_trap' $trap_sigs

# different contents and sizes, so that a read of a wrong file is detected
register_files() {
	gfmkdir $gftmp || return 1
	for i in $files; do
		$awk -v i=$i 'BEGIN { for (j = 0; j < i * 10; j++)
			printf "file%d-%d\n", i, j }' > $localtmp &&
		gfreg $localtmp $gftmp/$i || return 1
	done
}

if register_files; then
	if $testbin/gfs_pio_failover_threads \
	    `for i in $files; do echo $gftmp/$i; done` 10; then
		exit_code=$exit_pass
	fi
else
	echo >&2 "gfreg failed"
fi

gfrm -rf $gftmp
rm -f $localtmp
exit $exit_code
