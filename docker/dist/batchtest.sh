#!/bin/sh
set -xeu
status=1
trap '[ $status = 0 ] && echo Done || echo NG; exit $status' 0 1 2 15

option=
DEBIAN=
RHEL=
DIST_SPECIFIED=false
while [ $# -gt 0 ]
do
	case $1 in
	regress|regress_full|regress_gfarm2fs|regress_gfarm2fs_full)
	    option="$option $1" ;;
	ubuntu|ubuntu2404|debian13)
	    DEBIAN="$DEBIAN $1"; DIST_SPECIFIED=true ;;
	rockylinux10|rockylinux9|almalinux8|\
	    fedora44|opensuse16|centos7|centos7a)
	    RHEL="$RHEL $1"; DIST_SPECIFIED=true ;;
	*) exit 1 ;;
	esac
	shift
done

[ -n "$option" ] || option=min

$DIST_SPECIFIED || {
	DEBIAN="ubuntu ubuntu2404 debian13"
	#DEBIAN="ubuntu"
	RHEL="rockylinux10 rockylinux9 almalinux8 fedora44 opensuse16"
	#RHEL="rockylinux10 rockylinux9 almalinux8"
}
[ X"$DEBIAN" = X ] && DEBIAN=NONE
[ X"$RHEL" = X ] && RHEL=NONE

DOCKEREXEC="docker exec -u $USER -w /home/$USER/gfarm/docker/dist gfarm-c1"

test()
{
	script="$2"
	opt="$3"

	DIST=$1 docker compose build --build-arg UID=$(id -u) c1
	DIST=$1 docker compose up -d

	# execute a script
	$DOCKEREXEC sh $script $opt clean

	# SASL XOAUTH2 test
	$DOCKEREXEC sh ./check-oauth.sh $opt

	# Multitenant test
	$DOCKEREXEC sh ./check-multitenant.sh $opt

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

# debian
for d in $DEBIAN
do
	[ X"$d" = XNONE ] && break
	test $d all.sh "$option"
done

# RHEL
for d in $RHEL
do
	[ X"$d" = XNONE ] && break
	test $d all.sh "$option"
	test $d all.sh "pkg $option"
done

# clean up
make down-v

status=0
