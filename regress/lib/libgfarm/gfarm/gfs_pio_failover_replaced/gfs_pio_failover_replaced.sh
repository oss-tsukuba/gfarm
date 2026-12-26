#!/bin/sh

# the connection to gfmd is replaced without a failover, while files are
# opened.  see also the comment in gfs_pio_failover_replaced.c

. ./regress.conf

files="1 2 3"

trap 'gfrm -rf $gftmp; rm -f $localtmp; exit $exit_trap' $trap_sigs

# the files must be on the same gfsd, and not on the host of the client,
# where they are read without gfsd.  otherwise this does not test the problem.
host=`$regress/bin/get_remote_gfhost` || exit $exit_unsupported

# different contents, so that a read of a wrong file is detected.
# no automatic replication, so that the files stay on that gfsd only
register_files() {
	gfmkdir $gftmp || return 1
	gfncopy -s 1 $gftmp || return 1
	for i in $files; do
		echo "file $i" > $localtmp &&
		gfreg -h $host $localtmp $gftmp/$i || return 1
	done
}

if register_files; then
	if $testbin/gfs_pio_failover_replaced \
	    `for i in $files; do echo $gftmp/$i; done`
	then
		exit_code=$exit_pass
	fi
else
	echo >&2 "cannot create the files"
fi

gfrm -rf $gftmp
rm -f $localtmp
exit $exit_code
