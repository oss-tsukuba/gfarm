#!/bin/sh

# threads fail over the connection to gfmd while other threads read.
# see also the comment in gfs_pio_failover_threads.c

. ./regress.conf

gftmp1=$gftmp.1
gftmp2=$gftmp.2
gftmp3=$gftmp.3
gftmp4=$gftmp.4

trap 'gfrm -f $gftmp1 $gftmp2 $gftmp3 $gftmp4; exit $exit_trap' $trap_sigs

if gfreg $data/65byte $gftmp1 && gfreg $data/65byte $gftmp2 &&
   gfreg $data/65byte $gftmp3 && gfreg $data/65byte $gftmp4; then
	if $testbin/gfs_pio_failover_threads \
	    $gftmp1 $gftmp2 $gftmp3 $gftmp4 10; then
		exit_code=$exit_pass
	fi
else
	echo >&2 "gfreg failed"
fi

gfrm -f $gftmp1 $gftmp2 $gftmp3 $gftmp4
exit $exit_code
