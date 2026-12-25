#!/bin/sh

# a thread breaks the connection to gfmd, while other threads use files.
# see also the comment in gfs_pio_failover_disconnect.c

. ./regress.conf

# 2 readers, a shared file and an opener, see NFILES
files="1 2 3 4"

trap 'gfrm -rf $gftmp; rm -f $localtmp; exit $exit_trap' $trap_sigs

# different contents, so that a read of a wrong file is detected
register_files() {
	gfmkdir $gftmp || return 1
	for i in $files; do
		echo "file $i" > $localtmp &&
		gfreg $localtmp $gftmp/$i || return 1
	done
}

if register_files; then
	if $testbin/gfs_pio_failover_disconnect \
	    `for i in $files; do echo $gftmp/$i; done` $gftmp 20
	then
		exit_code=$exit_pass
	fi
else
	echo >&2 "cannot create the files"
fi

gfrm -rf $gftmp
rm -f $localtmp
exit $exit_code
