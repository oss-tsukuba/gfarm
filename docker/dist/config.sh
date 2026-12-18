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

# The metadata (PostgreSQL data and journal) and the spool of each node
# are in the gfarm-dist-data volume, out of OverlayFS, by the symlinks from
# the default paths.  The spools and the metadata dump (dump-metadata.sh)
# are kept across DIST.
DATADIR=/var/gfarm-data
for h in $(cat $hostfile); do
	ssh $h "for p in metadata spool; do
		sudo mkdir -p $DATADIR/$h/\$p &&
		sudo ln -sfnT $DATADIR/$h/\$p /var/gfarm-\$p || exit 1
	done"
done
DUMP=$DATADIR/$(hostname)/metadata.sql
RESTORE=false
sudo test -s $DUMP && RESTORE=true
# /var/gfarm-pgsql cannot be a symlink for config-gfarm
CONFIG_OPTIONS="-A $USER -r -d sha1 -X -l /var/gfarm-metadata/pgsql"
# gfdump.postgresql and config-gfarm-update read the admin password in it
PGSQL_LINK="sudo ln -sfnT /var/gfarm-metadata/pgsql /var/gfarm-pgsql"
# PostgreSQL data and journal of another DIST cannot be used; they are
# removed unless Gfarm is configured
CLEAN="[ -f /etc/gfmd.conf ] || [ -f /usr/local/etc/gfmd.conf ] ||
	sudo rm -rf /var/gfarm-metadata/pgsql /var/gfarm-metadata/journal"

sh -c "$CLEAN"
if $RESTORE; then
	# Restore the metadata before gfmd and gfsd start; gfsd moves
	# the files unknown to gfmd to /lost+found.  The slaves restore
	# the same metadata, and the default master in it, which may be
	# another host after a failover, becomes the master.
	sudo config-gfarm -N $CONFIG_OPTIONS
	$PGSQL_LINK
	sudo systemctl start gfarm-pgsql
	sudo gfdump.postgresql -r -f $DUMP	# starts gfmd
elif [ X"$DN" = X ]; then
	sudo config-gfarm $CONFIG_OPTIONS
	$PGSQL_LINK
else
	# Keep the spaces in the GSI DN as part of a single argument.
	sudo config-gfarm $CONFIG_OPTIONS -D "$DN"
	$PGSQL_LINK
fi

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

# slave metadata servers; the restored metadata has them
$RESTORE || gfmdhost -m $MASTER -C siteA
if [ X"$SSLAVE" != X ]; then
for h in $SSLAVE $ASLAVE; do echo $h; done > $TMPF
# the dump for the slaves, in the volume shared by all nodes
SDUMP=$DUMP
if ! $RESTORE; then
	gfmdhost -c $SSLAVE -C siteA
	[ X"$ASLAVE" = X ] || gfmdhost -c $ASLAVE -C siteB
	sleep 3
	SDUMP=$DUMP.slave
	sudo gfdump.postgresql -d -f $SDUMP
fi
gfarm-prun -p -h $TMPF "
	$CLEAN &&
	sudo config-gfarm -N $CONFIG_OPTIONS &&
	$PGSQL_LINK &&
	sudo systemctl start gfarm-pgsql &&
	sudo gfdump.postgresql -r -f $SDUMP &&
	sudo cp $TMPCONF $CONFDIR/gfarm2.conf"
$RESTORE || sudo rm $SDUMP
fi

# gfsd
for h in $GL; do
	# without the dump, the spool is the one of an old cluster
	$RESTORE || ssh $h "sudo rm -rf $DATADIR/$h/spool &&
		sudo mkdir $DATADIR/$h/spool"
	# the restored metadata has the host
	gfhost $h > /dev/null 2>&1 ||
		gfhost -c -a $(ssh $h gfarm.arch.guess) -p 600 -n $(nproc) $h
done
for h in $GL; do echo $h; done > $TMPF
gfarm-prun -a -p -h $TMPF "
	sudo mkdir -p $CONFDIR &&
	sudo cp $TMPCONF $CONFDIR/gfarm2.conf &&
	sudo config-gfsd"
gfarm-prun -a -p -h $TMPF sudo systemctl start gfsd

# not to restore it again, after all metadata servers restore it
if $RESTORE; then
	sudo mv $DUMP $DUMP.restored
fi

status=0
