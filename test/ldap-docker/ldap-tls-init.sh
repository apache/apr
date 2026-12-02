#!/bin/bash -e
#
# Start a standalone OpenLDAP container offering ldap://, StartTLS and
# ldaps://, for use with test/testldap.c.
#
# Usage: ldap-tls-init.sh [--run [TESTALL [testall args...]]]
#
#   (no arguments)  (re)create the container and print how to run the tests.
#   --run           also run testall, with the required environment set.
#                   The container is only (re)created if it is not already
#                   running. TESTALL defaults to ./testall, and the testall
#                   arguments default to "-v testldap".
#
# Needs only docker (or podman) and openssl on the host. The Dockerfile and
# LDIF files next to this script are copies of the httpd-framework ones
# (httpd/test/travis_Dockerfile_slapd.centos, scripts/slapd-config-mdb.ldif
# and scripts/suffix.ldif).
#
# Environment:
#   DOCKER      docker or podman binary
#   GSKCAPICMD  IBM GSKit key tool; if found, an IBM CMS key database
#               (certs/ca.kdb) trusting the CA is built for the IBM LDAP SDK

here=$(cd "$(dirname "$0")" && pwd)
DOCKER=${DOCKER:-$(command -v docker || command -v podman)}
IMAGE=apr_ldap_slapd
NAME=apr_ldap_tls
LDAP_PORT=8391
LDAPS_PORT=8636
CERTS=$here/certs

run=
if [ "$1" = "--run" ]; then
    run=1
    shift
    testall=${1:-./testall}
    [ $# -gt 0 ] && shift
    if [ ! -x "$testall" ]; then
        echo "testall not found at '$testall'; build it with" \
             "'make -C test testall' or pass its path after --run" >&2
        exit 1
    fi
elif [ $# -gt 0 ]; then
    echo "usage: $0 [--run [TESTALL [testall args...]]]" >&2
    exit 1
fi

# Environment testldap needs. Use 127.0.0.1, not localhost: the server
# certificate's SAN covers it, whereas OpenLDAP rejects "localhost" here (it
# may resolve to ::1).
# IBM CMS key database (with a .sth stash) trusting the CA, for the IBM
# (Tivoli) LDAP SDK. Skipped if GSKit's key tool is not available.
make_kdb() {
    local gsk=${GSKCAPICMD:-$(command -v gsk8capicmd_64 || command -v gsk8capicmd || command -v gskcapicmd || true)}
    [ -f $CERTS/ca.kdb ] && return 0
    [ -n "$gsk" ] && [ -f $CERTS/ca.crt ] || return 0
    $gsk -keydb -create -db $CERTS/ca.kdb -pw apr-ldap-test -stash
    $gsk -cert -add -db $CERTS/ca.kdb -stashed -label "APR LDAP test CA" \
        -file $CERTS/ca.crt -trust enable
}

set_test_env() {
    # pass the CA through APR (APR_LDAP_OPT_TLS_CERT), not LDAPTLS_CACERT,
    # so the tests exercise APR's own certificate handling
    unset LDAPTLS_CACERT
    export TESTLDAP_CACERT=$CERTS/ca.crt
    make_kdb
    if [ -f $CERTS/ca.kdb ]; then
        export TESTLDAP_KDB=$CERTS/ca.kdb
    fi
    export TESTLDAP=127.0.0.1:$LDAP_PORT
    export TESTLDAP_TLS=127.0.0.1:$LDAP_PORT
    export TESTLDAPS=127.0.0.1:$LDAPS_PORT
    export TESTLDAP_DN=cn=admin,dc=example,dc=com
    export TESTLDAP_PASS=travis
}

run_testall() {
    local testdir
    testall=$(cd "$(dirname "$testall")" && pwd)/$(basename "$testall")
    testdir=$(dirname "$testall")

    # apr_ldap-2.so is dlopen()ed at run time; prefer the copy in the build
    # tree (<builddir>/ldap/.libs) if there is one.
    if [ -d "$testdir/../ldap/.libs" ]; then
        export LD_LIBRARY_PATH="$(cd "$testdir/../ldap/.libs" && pwd)${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    fi

    set_test_env
    # testall reads data/ relative to the current directory
    cd "$testdir"
    [ $# -gt 0 ] || set -- -v testldap
    exec "$testall" "$@"
}

if [ -n "$run" ] && \
   [ "$(${DOCKER} inspect -f '{{.State.Running}}' $NAME 2>/dev/null)" = true ]; then
    run_testall "$@"
fi

# Throw-away CA and server certificate.
if [ ! -f $CERTS/server.crt ]; then
    mkdir -p $CERTS
    openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
        -subj "/CN=APR LDAP test CA" \
        -keyout $CERTS/ca.key -out $CERTS/ca.crt
    openssl req -newkey rsa:2048 -nodes -subj "/CN=localhost" \
        -keyout $CERTS/server.key -out $CERTS/server.csr
    printf 'subjectAltName=DNS:localhost,IP:127.0.0.1\n' > $CERTS/san.cnf
    openssl x509 -req -days 3650 -in $CERTS/server.csr \
        -CA $CERTS/ca.crt -CAkey $CERTS/ca.key -CAcreateserial \
        -extfile $CERTS/san.cnf -out $CERTS/server.crt
    # the "ldap" user inside the container must be able to read the key
    chmod 644 $CERTS/server.key
fi

${DOCKER} image inspect $IMAGE >/dev/null 2>&1 || \
    ${DOCKER} build -t $IMAGE $here

${DOCKER} rm -f $NAME >/dev/null 2>&1 || true
${DOCKER} run -d --name $NAME \
    -p $LDAP_PORT:389 -p $LDAPS_PORT:636 \
    -v $CERTS:/certs:ro \
    $IMAGE \
    /usr/sbin/slapd -u ldap -d1 -h 'ldap:// ldaps:// ldapi:///' >/dev/null

# wait for slapd to accept local config connections
for i in $(seq 30); do
    ${DOCKER} exec -i $NAME /usr/bin/ldapsearch -Y EXTERNAL -H ldapi:// \
        -b cn=config -s base dn >/dev/null 2>&1 && break
    sleep 1
done

ldapi="${DOCKER} exec -i $NAME /usr/bin/ldapadd -Y EXTERNAL -H ldapi://"

# CentOS Stream slapd: root DN/password/suffix, and the usual schema
$ldapi < $here/slapd-config-mdb.ldif
for sc in cosine inetorgperson nis; do
    $ldapi -f /etc/openldap/schema/${sc}.ldif
done

# TLS configuration
$ldapi <<EOF
dn: cn=config
changetype: modify
replace: olcTLSCACertificateFile
olcTLSCACertificateFile: /certs/ca.crt
-
replace: olcTLSCertificateFile
olcTLSCertificateFile: /certs/server.crt
-
replace: olcTLSCertificateKeyFile
olcTLSCertificateKeyFile: /certs/server.key
EOF

${DOCKER} exec -i $NAME /usr/bin/ldapadd -x -H ldap://localhost \
    -D cn=admin,dc=example,dc=com -w travis < $here/suffix.ldif

if [ -n "$run" ]; then
    run_testall "$@"
fi

cat <<EOF

LDAP with TLS is up. To run the tests, either:

  $0 --run /path/to/builddir/test/testall

or by hand, from the APR test directory:

  TESTLDAP_CACERT=$CERTS/ca.crt [TESTLDAP_KDB=$CERTS/ca.kdb] \\
  TESTLDAP=127.0.0.1:$LDAP_PORT TESTLDAP_TLS=127.0.0.1:$LDAP_PORT \\
  TESTLDAPS=127.0.0.1:$LDAPS_PORT \\
  TESTLDAP_DN=cn=admin,dc=example,dc=com TESTLDAP_PASS=travis \\
  ./testall -v testldap

Verify the server independently of APR with:

  LDAPTLS_CACERT=$CERTS/ca.crt ldapwhoami -x -H ldaps://127.0.0.1:$LDAPS_PORT \\
      -D cn=admin,dc=example,dc=com -w travis
  LDAPTLS_CACERT=$CERTS/ca.crt ldapwhoami -x -ZZ -H ldap://127.0.0.1:$LDAP_PORT \\
      -D cn=admin,dc=example,dc=com -w travis

EOF
