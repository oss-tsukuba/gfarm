#!/bin/sh
set -xeu
status=1
trap '[ $status = 0 ] && echo Done || echo NG; exit $status' 0 1 2 15

option=
SUPPORTED_DEBIAN="ubuntu ubuntu2404 debian13"
SUPPORTED_RHEL="rockylinux10 rockylinux9 almalinux8 fedora44 \
opensuse16 centos7 centos7a"
DEBIAN=
RHEL=
DIST_SPECIFIED=false
DIST_ORDER=
DIST_COUNT=0
FIRST_DIST=
SECOND_DIST=
PRESERVE_DATA=false

contains()
{
	case " $2 " in
	*" $1 "*) return 0 ;;
	*) return 1 ;;
	esac
}

while [ $# -gt 0 ]
do
	case $1 in
	regress|regress_full|regress_gfarm2fs|regress_gfarm2fs_full)
	    option="$option $1" ;;
	retain-data)
	    PRESERVE_DATA=true ;;
	*)
	    if contains "$1" "$SUPPORTED_DEBIAN"; then
		DEBIAN="$DEBIAN $1"
	    elif contains "$1" "$SUPPORTED_RHEL"; then
		RHEL="$RHEL $1"
	    else
		exit 1
	    fi
	    DIST_ORDER="$DIST_ORDER $1"
	    DIST_SPECIFIED=true
	    DIST_COUNT=$((DIST_COUNT + 1))
	    [ -n "$FIRST_DIST" ] || FIRST_DIST=$1
	    SECOND_DIST=$1 ;;
	esac
	shift
done

if $PRESERVE_DATA; then
	if ! $DIST_SPECIFIED || [ "$DIST_COUNT" -ne 2 ] ||
	    [ "$FIRST_DIST" = "$SECOND_DIST" ]; then
		echo "retain-data requires two different DIST values" \
		    "in source-to-target order" >&2
		exit 2
	fi
fi

$DIST_SPECIFIED || {
	DEBIAN=$SUPPORTED_DEBIAN
	RHEL=$SUPPORTED_RHEL
}
[ X"$DEBIAN" = X ] && DEBIAN=NONE
[ X"$RHEL" = X ] && RHEL=NONE

DOCKEREXEC="docker exec -u $USER -w /home/$USER/gfarm/docker/dist gfarm-c1"
PERSISTENCE_FILE_READY=false

test()
{
	script="$2"
	opt="$3"
	package=${4:-false}
	setup_opt=$opt
	# Retention checks cover metadata and spool data
	# across the full cluster.
	if ! $PRESERVE_DATA && [ -z "$opt" ]; then
		setup_opt="min $setup_opt"
	fi
	if $package; then
		setup_opt="pkg $setup_opt"
	fi

	DIST=$1 docker compose build --build-arg UID=$(id -u) c1
	DIST=$1 docker compose up -d

	# execute a script
	# setup_opt is a space-separated list of all.sh arguments.
	# shellcheck disable=SC2086
	$DOCKEREXEC sh "$script" $setup_opt clean

	if $PRESERVE_DATA && $PERSISTENCE_FILE_READY; then
		$DOCKEREXEC sh ./test-data-persistence.sh verify
	fi

	# SASL XOAUTH2 test
	$DOCKEREXEC sh ./check-oauth.sh $opt

	# Multitenant test
	$DOCKEREXEC sh ./check-multitenant.sh $opt

	if $PRESERVE_DATA; then
		if ! $PERSISTENCE_FILE_READY; then
			$DOCKEREXEC sh ./test-data-persistence.sh seed
			PERSISTENCE_FILE_READY=true
		fi
		make down-dist
	else
		make down-dist-v
	fi
}

# create certificates
sh ./minica.sh

# clean up
make -C jwt-server down-v
make down-dist-v

# JWT Server
docker compose build --build-arg UID=$(id -u) c1
docker compose up -d	# for gfarm_net
(cd jwt-server && make init && docker compose up -d)
make down-dist-v

if $PRESERVE_DATA; then
	# Preserve the user's source-to-target order for the migration check.
	for d in $DIST_ORDER; do
		test "$d" all.sh "$option"
		case " $RHEL " in
		*" $d "*) test "$d" all.sh "$option" true ;;
		esac
	done
else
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
		test $d all.sh "$option" true
	done
fi

# clean up
if $PRESERVE_DATA; then
	docker compose run --rm --no-deps --user "$USER" --entrypoint rm c1 \
	    -f "/home/$USER/local/gfarm-batchtest-persistence.expected"
fi
make -C jwt-server down-v
make down-dist-v

status=0
