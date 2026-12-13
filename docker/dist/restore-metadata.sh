#!/bin/sh
set -eu

script_dir=$(CDPATH='' cd -- "$(dirname "$0")" && pwd)
# shellcheck source=topology.sh
. "$script_dir/topology.sh"

mode=${1:-all}
backup_dir=$HOME/local/gfarm-metadata-backup

# `gfdump.postgresql -r` stops gfmd while replacing the database,
# then restarts it.
restore_cluster()
{
	dump=$1
	shift
	file=$backup_dir/$dump.sql
	if ! sudo test -s "$file"; then
		echo "no saved metadata for $dump"
		return
	fi

	for node do
		echo "restoring $dump metadata on $node"
		if [ "$node" = "c1" ]; then
			sudo gfdump.postgresql -r -f "$file"
		else
			ssh "$node" sudo gfdump.postgresql -r -f "$file"
		fi
	done
}

case $mode in
min)
	restore_cluster c1 c1
	;;
all)
	# This list intentionally expands into separate node arguments.
	# shellcheck disable=SC2086
	restore_cluster c1 $GFARM_PRIMARY_METADATA_NODES
	for node in $GFARM_FEDERATED_CLUSTER_NODES; do
		restore_cluster "$node" "$node"
	done
	;;
*)
	echo "usage: $0 [all|min]" >&2
	exit 2
	;;
esac
