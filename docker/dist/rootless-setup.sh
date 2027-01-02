#!/bin/sh
# Run this after "docker compose up -d".  This does nothing for rootful Docker.
#
# In rootless Docker, the source tree mounted from the host is owned by
# root:root in the containers, where the group root is the group of the
# invoking user.  Make it the primary group of the user in the containers,
# to write to the source tree with the group permission.
set -eu

docker info --format '{{.SecurityOptions}}' | grep -q rootless || exit 0

for c in $(docker compose ps -q); do
	docker exec -u root "$c" sh -c '
		set -e
		usermod -g 0 "$1" >/dev/null
		git config --system --replace-all safe.directory "*"
		# RPM based distributions have /etc/bashrc, others bash.bashrc
		rc=/etc/bashrc
		[ -f $rc ] || rc=/etc/bash.bashrc
		grep -qx "umask 002" $rc || echo "umask 002" >>$rc
	' sh "$USER"
done
