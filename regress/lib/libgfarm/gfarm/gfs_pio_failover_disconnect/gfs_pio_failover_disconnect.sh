#!/bin/sh

# a thread breaks the connection to gfmd, while other threads use files.
# see also the comment in gfs_pio_failover_disconnect.c

. ./regress.conf

gftmp1=$gftmp/1
gftmp2=$gftmp/2

trap 'gfrm -rf $gftmp; rm -f $localtmp; exit $exit_trap' $trap_sigs

# different contents, so that a read of a wrong file is detected
if gfmkdir $gftmp &&
   echo first file > $localtmp && gfreg $localtmp $gftmp1 &&
   echo the second file > $localtmp && gfreg $localtmp $gftmp2; then
	if $testbin/gfs_pio_failover_disconnect $gftmp1 $gftmp2 $gftmp 20
	then
		exit_code=$exit_pass
	fi
else
	echo >&2 "cannot create the files"
fi

gfrm -rf $gftmp
rm -f $localtmp
exit $exit_code
