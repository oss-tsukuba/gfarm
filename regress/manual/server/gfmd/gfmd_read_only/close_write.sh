#!/bin/sh

. ./regress.conf

SLEEP_TIME=3
# the gfsd retries the close in read_only mode at the interval of
# spool_server_read_only_retry_interval (10 seconds by default) at most
WAIT_MAX=30
gfs_pio_test=`dirname $testbin`		# regress/manual/server/gfmd
gfs_pio_test=`dirname $gfs_pio_test`	# regress/manual/server
gfs_pio_test=`dirname $gfs_pio_test`	# regress/manual
gfs_pio_test=`dirname $gfs_pio_test`	# regress/
gfs_pio_test=$gfs_pio_test/lib/libgfarm/gfarm/gfs_pio_test/gfs_pio_test

if $regress/bin/am_I_gfarmadm; then
  :
else
  exit $exit_unsupported
fi

exit_code=$exit_trap
trap 'gfstatus -Mm "read_only disable"; gfrm -rf $gftmp; exit $exit_code' \
	0 $trap_sigs

size() {
	gfls -l $gftmp | awk '{print $5}'
}

$gfs_pio_test -cw -O -F -P $SLEEP_TIME <$data/65byte $gftmp &
writer=$!
sleep 1

gfstatus -Mm 'read_only enable'
# the close fails at once with "close delayed until read-only mode is disabled"
wait $writer
[ X"`size`" = X0 ] || { exit_code=$exit_fail; exit; }

sleep $SLEEP_TIME
[ X"`size`" = X0 ] || { exit_code=$exit_fail; exit; }

gfstatus -Mm 'read_only disable'
i=0
until [ X"`size`" = X65 ]; do
	i=`expr $i + 1`
	[ $i -gt $WAIT_MAX ] && { exit_code=$exit_fail; exit; }
	sleep 1
done

exit_code=$exit_pass
