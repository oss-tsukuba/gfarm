#!/bin/sh

# two threads reconnect their files to gfsd at the same time.
# see also the comment in gfs_pio_reconnect_threads.c

. ./regress.conf

gftmp1=$gftmp.1
gftmp2=$gftmp.2

trap 'gfrm -f $gftmp1 $gftmp2; exit $exit_trap' $trap_sigs

if gfreg $data/65byte $gftmp1 && gfreg $data/65byte $gftmp2; then
	if $testbin/gfs_pio_reconnect_threads $gftmp1 $gftmp2 20; then
		exit_code=$exit_pass
	fi
else
	echo >&2 "gfreg failed"
fi

gfrm -f $gftmp1 $gftmp2
exit $exit_code
