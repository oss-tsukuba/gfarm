#!/bin/sh
set -eu

script_dir=$(CDPATH='' cd -- "$(dirname "$0")" && pwd)
# shellcheck source=topology.sh
. "$script_dir/topology.sh"

if [ "${1-}" = "--one" ]; then
	shift
	node=${1:?metadata node required}
	case " $GFARM_METADATA_MASTERS " in
	*" $node "*) ;;
	*) exit 2 ;;
	esac
	leave_stopped=${2:-false}
	case $leave_stopped in true|false) ;; *) exit 2 ;; esac

	conf=
	for candidate in /etc/gfmd.conf /usr/local/etc/gfmd.conf; do
		if [ -f "$candidate" ]; then conf=$candidate; break; fi
	done

	metadata_has_files=false
	for directory in /var/gfarm-metadata/pgsql \
	    /var/gfarm-metadata/journal; do
		if [ -d "$directory" ] && sudo find "$directory" \
		    -mindepth 1 -print -quit | grep -q .; then
			metadata_has_files=true
		fi
	done
	if [ -z "$conf" ]; then
		if $metadata_has_files; then
			echo "$node has metadata data but no gfmd.conf;" \
			    "refusing to remove it" >&2
			exit 1
		fi
		echo "$node is not configured; skipping metadata dump"
		exit 0
	fi

	backup_dir=$HOME/local/gfarm-metadata-backup
	sudo install -d -m 700 "$backup_dir"
	tmp=$backup_dir/.${node}.sql.$$
	gfmd_was_active=false
	cleanup()
	{
		status=$?
		trap - 0 HUP INT TERM
		sudo rm -f "$tmp" || status=1
		if $gfmd_was_active &&
		    { [ "$status" -ne 0 ] || ! $leave_stopped; }; then
			sudo systemctl start gfmd || status=1
		fi
		exit "$status"
	}
	trap cleanup 0
	trap 'exit 1' HUP INT TERM
	if sudo systemctl is-active --quiet gfmd; then
		gfmd_was_active=true
		sudo systemctl stop gfmd
	fi
	sudo gfdump.postgresql -d -f "$tmp"
	sudo test -s "$tmp"
	sudo chmod 600 "$tmp"
	sudo mv -f "$tmp" "$backup_dir/$node.sql"
	echo "$node metadata saved to $backup_dir/$node.sql"
	exit 0
fi

leave_stopped=false
if [ "${1-}" = "--leave-stopped" ]; then
	leave_stopped=true
	shift
fi
case ${1-} in
--*)
	echo "usage: $0 [--leave-stopped] [project]" >&2
	exit 2
	;;
esac

project=${1-}
if [ -z "$project" ]; then
	project=$(sh "$(dirname "$0")/compose-project.sh")
fi
test -n "$project"
container_user=${CONTAINER_USER:?CONTAINER_USER is required}
# The checkout is mounted at this path inside each container.
script_path=/home/$container_user/gfarm/docker/dist/dump-metadata.sh
stopped_nodes=

recover_stopped_nodes()
{
	status=$?
	trap - 0 HUP INT TERM
	if [ "$status" -ne 0 ] && $leave_stopped; then
		for node in $stopped_nodes; do
			docker exec --user "$container_user" "gfarm-$node" \
			    sudo systemctl start gfmd || :
		done
	fi
	exit "$status"
}
trap recover_stopped_nodes 0
trap 'exit 1' HUP INT TERM

metadata_volume_exists()
{
	docker volume ls -q \
	    --filter "label=com.docker.compose.project=$project" \
	    --filter "label=com.docker.compose.volume=metadata-$1" | grep -q .
}

for node in $GFARM_METADATA_MASTERS; do
	container=gfarm-$node
	if ! docker inspect "$container" >/dev/null 2>&1; then
		if metadata_volume_exists "$node"; then
			echo "$container is absent; metadata volume exists." \
			    "Start it with the original DIST first." >&2
			exit 1
		fi
		continue
	fi
	state=$(docker inspect --format '{{.State.Status}}' "$container")
	if [ "$state" != running ]; then
		if metadata_volume_exists "$node"; then
			echo "$container is $state; metadata volume exists." \
			    "Start it with the original DIST first." >&2
			exit 1
		fi
		continue
	fi
	if $leave_stopped && docker exec --user "$container_user" \
	    "$container" sudo systemctl is-active --quiet gfmd; then
		stopped_nodes="$stopped_nodes $node"
	fi
	docker exec --user "$container_user" "$container" \
	    sh "$script_path" --one "$node" "$leave_stopped"
done
trap - 0 HUP INT TERM
