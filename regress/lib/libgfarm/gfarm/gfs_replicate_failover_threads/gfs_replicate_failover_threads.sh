#!/bin/sh

# a thread fails over the connection to gfmd while other threads
# replicate files.  see also the comment in gfs_replicate_failover_threads.c

. ./regress.conf

exit_code=$exit_trap
trap 'gfrm -rf $gftmp; rm -f $localtmp; exit $exit_code' 0 $trap_sigs

gfsched -w >$localtmp
if [ `sed 2q $localtmp | wc -l` -ne 2 ]; then
	exit_code=$exit_unsupported
	exit
fi
srchost=`sed -n 1p $localtmp`
dsthost=`sed -n 2p $localtmp`
srcport=`gfhost -M $srchost | $awk '{print $4}'`
dstport=`gfhost -M $dsthost | $awk '{print $4}'`
NFAILOVERS=30	# at least 100 ms apart

if
	# disable automatic replication
	gfmkdir $gftmp &&
	gfncopy -s 1 $gftmp &&

	gfreg $data/65byte $gftmp/0 &&
	gfreg -h $srchost $data/65byte $gftmp/1 &&
	gfreg -h $srchost $data/65byte $gftmp/2 &&
	gfrep -q -D $dsthost $gftmp/1 $gftmp/2 &&
	# they have two replicas, which the replica check must not remove
	gfncopy -s 2 $gftmp/1 &&
	gfncopy -s 2 $gftmp/2 &&
	# replicated and removed again and again.  the replica check must
	# not remove its second replica before this test does, and does not
	# care for a file whose number of the replicas is 0.
	gfreg -h $srchost $data/65byte $gftmp/3 &&
	gfncopy -s 0 $gftmp/3 &&

	$testbin/gfs_replicate_failover_threads \
	    $gftmp/0 $gftmp/1 $gftmp/2 $gftmp/3 \
	    $srchost $srcport $dsthost $dstport $NFAILOVERS
then
	exit_code=$exit_pass
else
	exit_code=$exit_fail
fi
