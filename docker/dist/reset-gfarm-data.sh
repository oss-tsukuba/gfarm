#!/bin/sh
set -eu

mode=${1:-all}
script_dir=$(CDPATH='' cd -- "$(dirname "$0")" && pwd)
# shellcheck source=topology.sh
. "$script_dir/topology.sh"
spool_dir=$(sh "$script_dir/spool-dir.sh")
case $mode in
min)
	metadata_hosts=$GFARM_MIN_NODES
	spool_hosts=$GFARM_MIN_NODES
	;;
all)
	metadata_hosts=$GFARM_METADATA_NODES
	spool_hosts=$GFARM_ALL_NODES
	;;
*)
	echo "usage: $0 [all|min]" >&2
	exit 2
	;;
esac

unconfigured=false
for node in $metadata_hosts; do
	if ! $unconfigured; then
		if [ "$node" = "c1" ]; then
			if [ -f /etc/gfmd.conf ] || \
			    [ -f /usr/local/etc/gfmd.conf ]; then
				sh "$script_dir/unconfig.sh"
				unconfigured=true
			fi
		elif ssh "$node" "[ -f /etc/gfmd.conf ] || \
		    [ -f /usr/local/etc/gfmd.conf ]"; then
			# The shared checkout path must expand on this host.
			# shellcheck disable=SC2029
			ssh "$node" "cd '$script_dir' && sh ./unconfig.sh"
			unconfigured=true
		fi
	fi

	if [ "$node" = "c1" ]; then
		if mountpoint -q /var/gfarm-metadata; then
			sudo find /var/gfarm-metadata -mindepth 1 -maxdepth 1 \
			    -exec rm -rf -- '{}' +
		fi
	else
		ssh "$node" "if mountpoint -q /var/gfarm-metadata; then \
			sudo find /var/gfarm-metadata -mindepth 1 \
			    -maxdepth 1 \
			    -exec rm -rf -- '{}' +; \
		fi"
	fi
done

for node in $spool_hosts; do
	if [ "$node" = "c1" ]; then
		if [ -d "$spool_dir" ]; then
			sudo find "$spool_dir" -mindepth 1 -maxdepth 1 \
			    -exec rm -rf -- '{}' +
		fi
	else
		# Expand the selected spool path in this SSH command.
		# shellcheck disable=SC2029
		ssh "$node" "if [ -d '$spool_dir' ]; then \
			sudo find '$spool_dir' -mindepth 1 -maxdepth 1 \
			    -exec rm -rf -- '{}' +; fi"
	fi
done

sudo rm -rf "$HOME/local/gfarm-metadata-backup"
