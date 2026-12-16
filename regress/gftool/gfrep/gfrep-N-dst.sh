#!/bin/sh

# gfrep -N with fewer destination hosts than the number of replicas:
# the replica is created on the destination host, and gfrep does not
# report "no space" for the replicas which have no host to be created on

. ./regress.conf

gf_file=$gftmp/file
dst_hostfile=$localtmp/dst
err=$localtmp/err

clean_test() {
	rm -rf $localtmp
	gfrm -rf $gftmp
}

trap 'clean_test; exit $exit_trap' $trap_sigs

hosts=`gfsched -w`
[ `echo "$hosts" | wc -l` -ge 2 ] || exit $exit_unsupported
src=`echo "$hosts" | sed -n 1p`
dst=`echo "$hosts" | sed -n 2p`

mkdir $localtmp &&
gfmkdir $gftmp &&
gfncopy -s 1 $gftmp &&
gfreg -h $src $data/1byte $gf_file &&
echo $dst > $dst_hostfile || { clean_test; exit $exit_fail; }

if gfrep -q -H $dst_hostfile -N 2 $gf_file 2> $err; then
	echo "gfrep -N 2 to one host unexpectedly succeeded"
elif grep 'no space' $err > /dev/null; then
	echo "gfrep reports no space:"
	cat $err
elif grep 'no filesystem node' $err > /dev/null; then
	if gfwhere $gf_file | tr ' ' '\n' | grep -x $dst > /dev/null; then
		exit_code=$exit_pass
	else
		echo "no replica on $dst:"
		gfwhere $gf_file
	fi
else
	echo "unexpected error of gfrep:"
	cat $err
fi

clean_test
exit $exit_code
