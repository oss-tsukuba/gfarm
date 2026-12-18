#!/bin/sh
set -xeu
status=1
trap '[ $status = 0 ] && echo Done || echo NG; exit $status' 0 1 2 15

option=
DISTS=
RETAIN=false
while [ $# -gt 0 ]
do
	case $1 in
	regress|regress_full|regress_gfarm2fs|regress_gfarm2fs_full)
	    option="$option $1" ;;
	retain-data)
	    RETAIN=true ;;
	ubuntu|ubuntu2404|debian13|\
	    rockylinux10|rockylinux9|almalinux8|\
	    fedora44|opensuse16|centos7|centos7a)
	    DISTS="$DISTS $1" ;;
	*) exit 1 ;;
	esac
	shift
done

[ -n "$option" ] || option=min

[ -n "$DISTS" ] || DISTS="ubuntu ubuntu2404 debian13 \
	rockylinux10 rockylinux9 almalinux8 fedora44 opensuse16"

DOCKEREXEC="docker exec -u $USER -w /home/$USER/gfarm/docker/dist gfarm-c1"
# a file kept across the distributions by retain-data
RETAIN_FILE=/batchtest-retain-data
RETAINED=false

test()
{
	script="$2"
	opt="$3"

	DIST=$1 docker compose build --build-arg UID=$(id -u) c1
	DIST=$1 docker compose up -d

	# execute a script
	$DOCKEREXEC sh $script $opt clean

	if $RETAINED; then
		$DOCKEREXEC sh -c "gfexport $RETAIN_FILE | cmp - README.md"
	fi

	# SASL XOAUTH2 test
	$DOCKEREXEC sh ./check-oauth.sh $opt

	# Multitenant test
	$DOCKEREXEC sh ./check-multitenant.sh $opt

	if $RETAIN; then
		$RETAINED || $DOCKEREXEC gfreg README.md $RETAIN_FILE
		RETAINED=true
		sh ./dump-metadata.sh
	fi
	docker compose down -t 2
}

# create certificates
sh ./minica.sh

# clean up
make down-v

# JWT Server
docker compose build --build-arg UID=$(id -u) c1
docker compose up -d	# for gfarm_net
(cd jwt-server && make init && docker compose up -d)
docker compose down -t 2

for d in $DISTS
do
	test $d all.sh "$option"
	case $d in
	ubuntu*|debian*) ;;
	*) test $d all.sh "pkg $option" ;;
	esac
done

# clean up
make down-v

status=0
