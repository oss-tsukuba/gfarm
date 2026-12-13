#!/bin/sh
set -xeu
status=1
PROG=$(basename $0)
trap '[ $status = 0 ] && echo Done || echo NG: $PROG; \
	rm -f $TMPF $TMPCONF; exit $status' 0 1 2 15

TMPF=/tmp/$PROG-$$
TMPCONF=~/local/gfarm2.conf-$(hostname)-$$
hostfile=$1
[ X"$hostfile" = X- ] && {
	hostfile=$TMPF
	cat > $hostfile
} || [ -f $hostfile ]

# master metadata server
: ${USER:=$(id -un)}
grid-proxy-init -q || :
DN=$(grid-proxy-info -identity || :)
CONFIG_OPTIONS="-A $USER -r -d sha1 -X"
metadata_mount=/var/gfarm-metadata
metadata_db_dir=$metadata_mount/pgsql
metadata_link_command=:
if mountpoint -q "$metadata_mount"; then
	# Use child directories so unconfig can remove them without unmounting.
	CONFIG_OPTIONS="$CONFIG_OPTIONS -l $metadata_db_dir"
	CONFIG_OPTIONS="$CONFIG_OPTIONS -j $metadata_mount/journal"
	# Let gfdump and operators use the default PostgreSQL path.
	legacy_db_dir=/var/gfarm-pgsql
	if [ -e "$legacy_db_dir" ] && [ ! -L "$legacy_db_dir" ]; then
		echo "$legacy_db_dir exists and is not a symlink" >&2
		exit 1
	fi
	if [ -L "$legacy_db_dir" ] &&
	    [ "$(readlink "$legacy_db_dir")" != "$metadata_db_dir" ]; then
		echo "$legacy_db_dir points to an unexpected target" >&2
		exit 1
	fi
	# gfarm-prun folds newlines into spaces before invoking SSH.
	metadata_link_command="\
		if [ -L '$legacy_db_dir' ]; then \
			target=\$(readlink '$legacy_db_dir'); \
			[ \"\$target\" = '$metadata_db_dir' ]; \
		else \
			sudo ln -sT '$metadata_db_dir' '$legacy_db_dir'; \
		fi"
fi
if [ X"$DN" = X ]; then
	sudo config-gfarm $CONFIG_OPTIONS
else
	# Keep the spaces in the GSI DN as part of a single argument.
	sudo config-gfarm $CONFIG_OPTIONS -D "$DN"
fi
sh -ec "$metadata_link_command"

# find CONFDIR
for d in /etc /usr/local/etc
do
	[ -f $d/gfmd.conf ] && break
done
[ -f $d/gfmd.conf ] && CONFDIR=$d || exit 1

# update gfarm2.conf
set $(cat $hostfile)
MASTER=$1 && ML="$MASTER"
if [ $# -gt 1 ]; then
	shift; SSLAVE=$1; ML="$ML $SSLAVE"; GL="$SSLAVE"
else
	SSLAVE=; GL="$MASTER"
fi
if [ $# -gt 1 ]; then
	shift; ASLAVE=$1; ML="$ML $ASLAVE"; GL="$GL $ASLAVE"
else
	ASLAVE=
fi
if [ $# -gt 1 ]; then
	shift; GL="$GL $*"
fi
cat <<_EOF_ | sudo tee -a $CONFDIR/gfarm2.conf > /dev/null
metadb_server_list $ML
_EOF_
cp $CONFDIR/gfarm2.conf $TMPCONF

# slave metadata servers
gfmdhost -m $MASTER -C siteA
if [ X"$SSLAVE" != X ]; then
gfmdhost -c $SSLAVE -C siteA
[ X"$ASLAVE" = X ] || gfmdhost -c $ASLAVE -C siteB
sleep 3
sudo gfdump.postgresql -d -f d

for h in $SSLAVE $ASLAVE; do echo $h; done > $TMPF
gfarm-pcp -h $TMPF d .
gfarm-prun -p -h $TMPF "
	sudo config-gfarm -N $CONFIG_OPTIONS &&
	$metadata_link_command &&
	sudo systemctl start gfarm-pgsql &&
	sudo gfdump.postgresql -r -f d &&
	rm d &&

	sudo cp $TMPCONF $CONFDIR/gfarm2.conf"
sudo rm d
fi

# gfsd
spool_dir=$(sh "$(dirname "$0")/spool-dir.sh")
: "${GFARM_START_GFSD:=true}"
for h in $GL; do echo $h; done > $TMPF
gfarm-prun -a -p -h $TMPF "
	sudo mkdir -p $CONFDIR &&
	sudo cp $TMPCONF $CONFDIR/gfarm2.conf &&
	sudo config-gfsd '$spool_dir'"
for h in $GL; do
	gfhost -c -a $(ssh $h gfarm.arch.guess) -p 600 -n $(nproc) $h
done
if $GFARM_START_GFSD; then
	gfarm-prun -a -p -h $TMPF sudo systemctl start gfsd
fi

status=0
