#!/bin/sh
#
# save the metadata of each Gfarm cluster to the gfarm-dist-data volume,
# which config.sh restores
#
set -eu

running()
{
	[ "$(docker inspect -f '{{.State.Running}}' gfarm-$1 2>/dev/null)" \
		= true ]
}

dexec()
{
	h=$1
	shift
	docker exec -u "$USER" gfarm-$h "$@"
}

# $1: the master configured by config.sh, $2...: metadata servers
dump()
{
	file=/var/gfarm-data/$1/metadata.sql
	node=
	for h; do
		running $h && node=$h && break
	done
	[ -n "$node" ] || return 0
	dexec $node sh -c \
		'[ -f /etc/gfmd.conf ] || [ -f /usr/local/etc/gfmd.conf ]' ||
		return 0

	# the master may not be $1 after failover
	master=$(dexec $node gfmdhost -l |
		awk '$2 == "master" { print $6 }')
	if [ -z "$master" ]; then
		# no gfmd is running; the dump of this cluster is kept
		# unless config.sh has restored it
		if dexec $node sudo test -s $file; then
			echo "$1: no master; $file is kept"
			return 0
		fi
		echo >&2 "$1: no master is running"
		return 1
	fi

	dexec $master sh -c '
		# stop gfmd to save all updates
		sudo systemctl stop gfmd
		if sudo gfdump.postgresql -d -f $1.tmp; then
			sudo mv $1.tmp $1
		else
			sudo rm -f $1.tmp
			sudo systemctl start gfmd
			exit 1
		fi' sh $file
	echo "$1: metadata of $master saved to $file"
}

dump c1 c1 c2 c3
dump c6 c6
dump c7 c7
dump c8 c8
