#!/bin/sh

# a file opened for writing is reopened after a failover of the connection
# to gfmd.  see also the comment in gfs_pio_failover_write.c

. ./regress.conf

trap 'gfrm -rf $gftmp; rm -f $localtmp; exit $exit_trap' $trap_sigs

# both on another host and on the host of the client, if they exist
remote=`$regress/bin/get_remote_gfhost`
local=`$regress/bin/get_local_gfhost`
hosts="$remote $local"
[ -n "$remote$local" ] || exit $exit_unsupported

# longer than what is written, so that a truncation is needed.
# no automatic replication, so that the file stays on that gfsd only
register_files() {
	gfmkdir $gftmp || return 1
	gfncopy -s 1 $gftmp || return 1
	echo "the contents before the test, which are truncated" > $localtmp
	for host in $hosts; do
		gfreg -h $host $localtmp $gftmp/$host || return 1
	done
	gfreg $localtmp $gftmp/other
}

if register_files; then
	exit_code=$exit_pass
	for host in $hosts; do
		if [ X"$host" = X"$local" ]; then where=local
		else where=remote; fi
		$testbin/gfs_pio_failover_write $gftmp/$host $gftmp/other \
		    $where || exit_code=$exit_fail
	done
else
	echo >&2 "cannot create the files"
fi

gfrm -rf $gftmp
rm -f $localtmp
exit $exit_code
