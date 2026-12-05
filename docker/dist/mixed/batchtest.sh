#!/bin/sh
set -xeu
status=1
trap '[ $status = 0 ] && echo Done || echo NG; exit $status' 0 1 2 15

DOCKEREXEC="docker exec -u $USER -w /home/$USER/gfarm/docker/dist/mixed gfarm-c1"

# clean up
make down-v

docker compose up -d

# JWT-Server
(cd ../jwt-server && make init && docker compose up -d)

# execute a script
$DOCKEREXEC sh all.sh

# SASL XOAUTH2 test
$DOCKEREXEC sh ../check-oauth.sh

# multitenant test
$DOCKEREXEC sh ../check-multitenant.sh

# clean up
make down-v

status=0
