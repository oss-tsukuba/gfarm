#!/bin/sh
set -xeu
status=1
PROG=$(basename $0)
trap '[ $status = 0 ] && echo All set || echo NG: $PROG; exit $status' 0 1 2 15

# shellcheck source=topology.sh
. "$(dirname "$0")/topology.sh"

: ${CHECK_RETRY_MAX:=30}

check_retry()
{
	tries=0
	while ! "$@"; do
		tries=$((tries + 1))
		echo "check_retry: $* failed ($tries/$CHECK_RETRY_MAX)"
		[ $tries -ge "$CHECK_RETRY_MAX" ] && return 1
		sleep 1
	done
}

build_pkg=false
gfarm_config=all
initialize_gfarm=false
install_option=
san_option=
clean_option=
use_gsi=true
REGRESS=false
REGRESS_FULL=false
REGRESS_GFARM2FS=false
REGRESS_GFARM2FS_FULL=false

: ${ASAN_OPTIONS=halt_on_error=false:log_exe_name=true:log_path=/var/tmp/gfarm.log.asan}
LSAN_SUPP=$(cd $(dirname $0) && pwd)/lsan.supp
# fast_unwind_on_malloc=0: lsan.supp does not match a stack truncated by
# the fast unwinder at a library built without frame pointers
: ${LSAN_OPTIONS=halt_on_error=false:log_exe_name=true:log_path=/var/tmp/gfarm.log.lsan:suppressions=$LSAN_SUPP:fast_unwind_on_malloc=0}
: ${UBSAN_OPTIONS=halt_on_error=false:log_exe_name=true:log_path=/var/tmp/gfarm.log.ubsan}
TSAN_SUPP=$(cd $(dirname $0) && pwd)/tsan.supp
: ${TSAN_OPTIONS=halt_on_error=false:log_exe_name=true:log_path=/var/tmp/gfarm.log.tsan:suppressions=$TSAN_SUPP}
export ASAN_OPTIONS LSAN_OPTIONS UBSAN_OPTIONS TSAN_OPTIONS

while [ $# -gt 0 ]
do
	case $1 in
	pkg) build_pkg=true
	     REGRESS=false ;;
	min) gfarm_config=min
	     install_option=single
	     REGRESS=false ;;
	init) initialize_gfarm=true ;;
	regress|regress_full)
	     $build_pkg || {
	     gfarm_config=all
	     install_option=
	     REGRESS=true
	     [ $1 = "regress_full" ] && REGRESS_FULL=true
	     } ;;
	regress_gfarm2fs|regress_gfarm2fs_full)
	     $build_pkg || {
	     gfarm_config=all
	     install_option=
	     REGRESS_GFARM2FS=true
	     [ $1 = "regress_gfarm2fs_full" ] && REGRESS_GFARM2FS_FULL=true
	     } ;;
	asan|tsan)
	     san_option="$1" ;;
	skip_gsi)
	     use_gsi=false ;;
	clean)
	     clean_option=clean ;;
	*) exit 1 ;;
	esac
	shift
done
install_option="$install_option $san_option $clean_option"

# sanity
[ -f ./install.sh ]
[ -f ./config.sh ]
DISTDIR=$PWD

# for GitHub Actions:
# change the owner of /home/runner/local from root to runner
sudo chown `id -un` ~/local

# set up .nodelist
sh ./setup.sh

# Remove saved metadata, configured databases, and spool contents only on
# explicit request. The default path restores the saved metadata below.
if $initialize_gfarm; then
	sh ./reset-gfarm-data.sh "$gfarm_config"
fi

# install Gfarm
if $build_pkg; then
	(cd && sh $DISTDIR/mkrpm.sh)
	sh ./install-rpm.sh
else
	(cd ~/gfarm && sh $DISTDIR/install.sh $install_option)
fi
gfarm-pcp -p ~/.nodelist .
[ -f ~/.gfarm2rc ] && gfarm-prun -a -p "mv ~/.gfarm2rc ~/.gfarm2rc.bak
	> /dev/null 2>&1"

# install Gfarm2fs
PKG=gfarm2fs; export PKG
[ -d ~/gfarm/$PKG ] ||
	(cd ~/gfarm && git clone https://github.com/oss-tsukuba/$PKG.git)
if $build_pkg; then
	(cd ~/gfarm && sh $DISTDIR/mkrpm.sh)
	sh ./install-rpm.sh
else
	(cd ~/gfarm/$PKG && sh $DISTDIR/install.sh $install_option)
fi

# install jwt-logon
PKG=jwt-logon; export PKG
[ -d ~/gfarm/$PKG ] ||
	(cd ~/gfarm && git clone https://github.com/oss-tsukuba/$PKG.git)
if $build_pkg; then
	(cd ~/gfarm && sh $DISTDIR/mkrpm.sh)
	sh ./install-rpm.sh
else
	(cd ~/gfarm/$PKG && sudo make PREFIX=/usr/local install > /dev/null &&
	 gfarm-prun -p "(cd gfarm/$PKG && sudo make PREFIX=/usr/local install
		 > /dev/null)")
fi

# install jwt-agent
PKG=jwt-agent; export PKG
[ -d ~/gfarm/$PKG ] ||
	(cd ~/gfarm && git clone https://github.com/oss-tsukuba/$PKG.git)
if $build_pkg; then
	(cd ~/gfarm && sh $DISTDIR/mkrpm.sh)
	sh ./install-rpm.sh
else
	(cd ~/gfarm/$PKG && make clean > /dev/null && make > /dev/null &&
	 sudo make PREFIX=/usr/local install > /dev/null &&
	 gfarm-prun -p "(cd gfarm/$PKG && sudo make PREFIX=/usr/local install
		 > /dev/null)")
fi

# install scitokens-cpp before cyrus-sasl-xoauth2-idp
# when building RPMs for openSUSE
if $build_pkg && type lsb_release >/dev/null 2>&1 &&
	[ "$(lsb_release -i | awk '{print $NF}')" = openSUSE ]; then
	PKG=scitokens-cpp; export PKG
	(cd ~/gfarm && sh $DISTDIR/mkrpm.sh)
	sh ./install-rpm.sh
fi

# install cyrus-sasl-xoauth2-idp
PKG=cyrus-sasl-xoauth2-idp; export PKG
sasl_libdir=$(pkg-config --variable=libdir libsasl2)
[ -d ~/gfarm/$PKG ] ||
	(cd ~/gfarm && git clone https://github.com/oss-tsukuba/$PKG.git)
if $build_pkg; then
	(cd ~/gfarm && sh $DISTDIR/mkrpm.sh)
	sh ./install-rpm.sh
else
	(cd ~/gfarm/$PKG && autoreconf -fi &&
	 sh $DISTDIR/install.sh $install_option)
fi

{
cat <<EOF
log_level: 7
mech_list: XOAUTH2 ANONYMOUS PLAIN
xoauth2_scope: hpci
xoauth2_aud: hpci
xoauth2_user_claim: hpci.id
xoauth2_issuers: https://keycloak:8443/auth/realms/HPCI
EOF
[ -n "${https_proxy:-}" ] && echo "proxy: ${https_proxy}"
[ -n "${no_proxy:-}" ] && echo "no_proxy: ${no_proxy}"
} | sudo tee "$sasl_libdir/sasl2/gfarm.conf" >/dev/null

{
cat <<EOF
xoauth2_user_claim: hpci.id
EOF
} | sudo tee "$sasl_libdir/sasl2/gfarm-client.conf" >/dev/null

cp $sasl_libdir/sasl2/gfarm*.conf ~/local
gfarm-prun -p sudo cp local/gfarm*.conf $sasl_libdir/sasl2
rm ~/local/gfarm*.conf

# if "asan" or "tsan" option specified, saslpasswd2 needs $LD_PRELOAD setting"
LIBXSAN=$(ldd /usr/local/bin/gfstatus |
	awk '$1 ~ /lib(hwa|a|l|ub|t)san\.so\./ && $2 == "=>" {
		if (p) p = p ":" $3; else p = $3 } END {print p}')

# setarch -R: libasan of GCC 11 (e.g. Rocky Linux 9) preloaded into a
# program built without it crashes by SEGV at random with ASLR, when
# vm.mmap_rnd_bits is 32
PASS=PASSWORD
gfarm-prun -p -a \
  "echo $PASS | sudo ${LIBXSAN:+setarch -R env LD_PRELOAD=$LIBXSAN} saslpasswd2 -c $(id -un)"
gfarm-prun -p -a \
  "sudo chown _gfarmfs /etc/sasldb2 /etc/sasl2/sasldb2 > /dev/null 2>&1 || :"

# set up certificates
sh ./key.sh
sh ./userkey.sh
sh ./cert.sh
sh ./usercert.sh
sh ./tlscert.sh

if [ $gfarm_config = all ]; then
	# set up Gfarm-1 with 5 nodes
	echo "$GFARM_PRIMARY_CLUSTER_NODES" |
	    GFARM_START_GFSD=false sh ./config.sh - &
	pids=$!

	# set up Gfarm-2 to Gfarm-4 with 1 node
	for h in $GFARM_FEDERATED_CLUSTER_NODES; do
		echo "$h" | ssh "$h" GFARM_START_GFSD=false \
		    sh "$PWD/config.sh" - &
		pids="$pids $!"
	done
	config_status=0
	for pid in $pids; do
		wait $pid || config_status=1
	done
	[ $config_status = 0 ]
else
	echo c1 | GFARM_START_GFSD=false sh ./config.sh -
fi

# Restore logical metadata after config.sh has created the target-DIST setup.
sh ./restore-metadata.sh "$gfarm_config"

# Start gfsd only after restored metadata matches the preserved spool volumes.
if [ $gfarm_config = all ]; then
	for h in $GFARM_ALL_GFSD_NODES; do
		ssh "$h" sudo systemctl start gfsd
	done
else
	sudo systemctl start gfsd
fi

# Check installation
AUTH=
for a in $(gfstatus -S | grep 'client auth' | grep -v not | awk '{ print $3 }')
do
	[ $a = gsi ] && $use_gsi && AUTH="$AUTH gsi gsi_auth"
	[ $a = tls ] && AUTH="$AUTH tls_sharedsecret tls_client_certificate"
	[ $a = sasl ] && AUTH="$AUTH sasl sasl_auth anonymous anonymous_auth"
done
AUTH="$AUTH sharedsecret"
for a in $AUTH
do
	echo "*** $a ***"
	sh ./edconf.sh $a > /dev/null
	check_retry sh ./check.sh
	if [ $gfarm_config = all ]; then
		for h in $GFARM_FEDERATED_CLUSTER_NODES; do
			ssh $h sh $PWD/edconf.sh $a > /dev/null
			check_retry ssh $h sh $PWD/check.sh
		done
	fi
	case $a in
	gsi*|\
	tls_sharedsecret|sasl_auth|anonymous_auth)
		$REGRESS_FULL || $REGRESS_GFARM2FS_FULL || continue ;;
	esac
	$REGRESS_GFARM2FS && ~/gfarm/gfarm2fs/regress/regress.sh

	$build_pkg && continue
	$REGRESS && sh ./regress.sh
	$REGRESS && sh ./regress-xattr.sh
done

status=0
