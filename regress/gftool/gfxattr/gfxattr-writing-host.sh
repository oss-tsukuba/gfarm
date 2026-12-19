#!/bin/sh

# gfarm.writing_host is the record of the writing host, which gfmd keeps
# while a file is opened for writing on a file system node (#1422).
# it is internal: not listed, and cannot be read, set nor removed.

. ./regress.conf

gfs_pio_test=./lib/libgfarm/gfarm/gfs_pio_test/gfs_pio_test
attrname=gfarm.writing_host
file=$gftmp
writer_pid=

cleanup() {
	[ -n "$writer_pid" ] && kill $writer_pid 2>/dev/null
	gfrm -f $file
	rm -f $localtmp
}

fail() {
	echo >&2 "FAIL: $*"
	cleanup
	exit $exit_fail
}

trap 'cleanup; exit $exit_trap' $trap_sigs

gfreg $data/1byte $file || fail "cannot create a file"

# keep the file opened for writing: write, flush and pause
$gfs_pio_test -w -W 1 -F -P 60 $file <$data/65byte &
writer_pid=$!
sleep 2
kill -0 $writer_pid 2>/dev/null || fail "cannot open the file for writing"

gfxattr -l $file >$localtmp || fail "gfxattr -l failed"
if grep "^$attrname\$" $localtmp >/dev/null; then
	fail "$attrname is listed"
fi
if gfxattr -g $file $attrname >/dev/null 2>&1; then
	fail "$attrname can be read"
fi
if echo "1 1 host" | gfxattr -s $file $attrname 2>/dev/null; then
	fail "$attrname can be set"
fi
if gfxattr -r $file $attrname 2>/dev/null; then
	fail "$attrname can be removed"
fi

kill $writer_pid
wait $writer_pid 2>/dev/null
writer_pid=

# and when the file is not opened
if echo "1 1 host" | gfxattr -s $file $attrname 2>/dev/null; then
	fail "$attrname can be set to a file which is not opened"
fi

cleanup
exit $exit_pass
