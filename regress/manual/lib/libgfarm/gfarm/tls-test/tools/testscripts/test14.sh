#!/bin/sh

TOP_DIR=`dirname $0`
TOP_DIR=`cd ${TOP_DIR}; pwd`
TOP_DIR=`cd ${TOP_DIR}/../../; pwd`

. ${TOP_DIR}/tools/testscripts/lib/funcs.sh

ENV_DIR="${TOP_DIR}/test_dir"
debug_flag=0
fail_num=0

# funcs.
usage(){
	cat << EOS >&2
Usage:

	OPTION:
		-d			Debug flag
		-h			Help
EOS
exit 0
}

# test funcs.
#
# --verify_self_certificate: the TLS functions verify the own certificate
# when the context is created, as libgfarm always does.  The other tests
# do not specify it, since many of them use a certificate which cannot be
# verified with the CA path of the side itself.

# 14-1
test_14_1() {
    # server: only the end-entity certificate, the CA path has only the
    # root CA.  the server cannot verify its own certificate, and
    # fails to create the context (exit status 2).
    # (timeout: the server waits for a client, if it starts)

    run_test_for_server "14-1" \
        "timeout 10 ${TOP_DIR}/tls-test -s \
        --once \
        --allow_no_crl \
        --tls_ca_certificate_path ${ENV_DIR}/A/cacerts_root \
        --tls_certificate_file ${ENV_DIR}/A/server/server.crt \
        --tls_key_file ${ENV_DIR}/A/server/server.key \
        --verify_self_certificate" ${debug_flag}

    if [ $? -ne 0 ]; then
	    fail_num=`expr ${fail_num} + 1`
    fi
}

# 14-2
test_14_2() {
    # server: the certificate chain, the CA path has only the root CA.

    run_test "14-2" \
        "${TOP_DIR}/tls-test -s \
        --once \
        --allow_no_crl \
        --tls_ca_certificate_path ${ENV_DIR}/A/cacerts_root \
        --tls_certificate_chain_file ${ENV_DIR}/A/server/server_cat_all.crt \
        --tls_key_file ${ENV_DIR}/A/server/server.key \
        --verify_self_certificate" \
        "${TOP_DIR}/tls-test \
        --allow_no_crl \
        --tls_ca_certificate_path ${ENV_DIR}/A/cacerts_root \
        --verify_self_certificate" ${debug_flag}

    if [ $? -ne 0 ]; then
	    fail_num=`expr ${fail_num} + 1`
    fi
}

# 14-3
test_14_3() {
    # client (mutual authentication): only the end-entity certificate,
    # the CA path has only the root CA.  the client cannot verify its
    # own certificate, and fails to create the context (exit status 2).

    run_test_for_client "14-3" \
        "${TOP_DIR}/tls-test \
        --allow_no_crl \
        --tls_ca_certificate_path ${ENV_DIR}/A/cacerts_root \
        --tls_certificate_file ${ENV_DIR}/A/client/client.crt \
        --tls_key_file ${ENV_DIR}/A/client/client.key \
        --mutual_authentication \
        --verify_self_certificate" ${debug_flag}

    if [ $? -ne 0 ]; then
	    fail_num=`expr ${fail_num} + 1`
    fi
}

# 14-4
test_14_4() {
    # mutual authentication: the certificate chains on both sides,
    # the CA paths have only the root CA.

    run_test "14-4" \
        "${TOP_DIR}/tls-test -s \
        --once \
        --allow_no_crl \
        --tls_ca_certificate_path ${ENV_DIR}/A/cacerts_root \
        --tls_certificate_chain_file ${ENV_DIR}/A/server/server_cat_all.crt \
        --tls_key_file ${ENV_DIR}/A/server/server.key \
        --mutual_authentication \
        --verify_self_certificate" \
        "${TOP_DIR}/tls-test \
        --allow_no_crl \
        --tls_ca_certificate_path ${ENV_DIR}/A/cacerts_root \
        --tls_certificate_chain_file ${ENV_DIR}/A/client/client_cat_all.crt \
        --tls_key_file ${ENV_DIR}/A/client/client.key \
        --mutual_authentication \
        --verify_self_certificate" ${debug_flag}

    if [ $? -ne 0 ]; then
	    fail_num=`expr ${fail_num} + 1`
    fi
}

# main.

## Opts. ##
while getopts d OPT; do
	case ${OPT} in
		d) debug_flag=1;;
		h) usage;;
		*) usage;;
	esac
done
shift `expr $OPTIND - 1`

test_14_1
test_14_2
test_14_3
test_14_4

exit ${fail_num}
