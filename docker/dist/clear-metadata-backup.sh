#!/bin/sh
set -eu

project=${1-}
if [ -z "$project" ]; then
	project=$(sh "$(dirname "$0")/compose-project.sh")
fi
test -n "$project"
container_user=${CONTAINER_USER:-$(id -un)}
local_volume=$(docker volume ls -q \
	--filter "label=com.docker.compose.project=$project" \
	--filter "label=com.docker.compose.volume=local")
[ -n "$local_volume" ] || exit 0

container=gfarm-c1
if docker inspect "$container" >/dev/null 2>&1 &&
	[ "$(docker inspect --format \
	    '{{.State.Status}}' "$container")" = running ]; then
	docker exec --user root "$container" rm -rf -- \
	    "/home/$container_user/local/gfarm-metadata-backup"
else
	# Compose run creates c1's named data volumes; the caller removes them.
	docker compose run --rm --no-deps --user root --entrypoint sh c1 \
	    -c 'rm -rf -- "$1"' sh \
	    "/home/$container_user/local/gfarm-metadata-backup"
fi
