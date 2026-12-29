#!/bin/sh

set -eu

UPDATE="${1:-}"

HOSTS="keycloak jwt-server jwt-server2 http-gw-https"

cd minica

remove_key() {
	HOST=$1
	rm -f "$HOST"/*.pem
}

if [ "$UPDATE" = "--update" ]; then
	rm -f minica.pem minica-key.pem
	for h in $HOSTS; do
		remove_key "$h"
	done
fi

# MINICA_SKIP_BUILD is set when the gfarm-minica image is already built
if [ -z "${MINICA_SKIP_BUILD:-}" ] &&
	! docker image inspect gfarm-minica >/dev/null 2>&1; then
	docker build . -t gfarm-minica
fi

# Run minica as the invoking user, so that the generated files are owned by
# the user.  In rootless Docker, the root user in a container is mapped to the
# invoking user, and other users are mapped to subordinate UIDs, which cannot
# write to this directory.
if docker info --format '{{.SecurityOptions}}' | grep -q rootless; then
	USER_OPT=
else
	USER_OPT="-u $(id -u):$(id -g)"
fi
MINICA="docker run --rm $USER_OPT -w /minica -v .:/minica gfarm-minica"

create_key() {
	HOST=$1
	$MINICA -domains "$HOST"
	chmod go+r ./*.pem
	chmod go+rx "$HOST"
	chmod go+r "$HOST"/*.pem
}

for h in $HOSTS; do
	if [ ! -f "$h/cert.pem" ] || [ ! -f "$h/key.pem" ]; then
		create_key "$h"
	fi
done
