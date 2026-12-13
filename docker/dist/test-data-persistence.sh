#!/bin/sh
set -eu

mode=${1:?usage: $0 seed|verify}
expected=$HOME/local/gfarm-batchtest-persistence.expected
gfarm_file=/batchtest-data-persistence

umask 077
actual=$(mktemp "$HOME/local/gfarm-batchtest-persistence.actual.XXXXXX")
trap 'rm -f "$actual"' 0
trap 'exit 1' HUP INT TERM

case $mode in
seed)
	if gfstat "$gfarm_file" >/dev/null 2>&1; then
		echo "Gfarm test path already exists: $gfarm_file" >&2
		exit 1
	fi
	printf '%s\n' 'Gfarm batchtest cross-DIST persistence fixture.' \
	    'The target DIST must restore these exact bytes.' > "$expected"
	gfreg "$expected" "$gfarm_file"
	;;
verify)
	test -s "$expected"
	;;
*)
	echo "usage: $0 seed|verify" >&2
	exit 2
	;;
esac

gfexport "$gfarm_file" > "$actual"
if ! cmp -s "$expected" "$actual"; then
	echo "Gfarm data differs after DIST setup: $gfarm_file" >&2
	exit 1
fi
echo "Gfarm data persistence verified: $gfarm_file"
