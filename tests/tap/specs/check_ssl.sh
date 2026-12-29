#!/bin/sh
#
# Port of PGNode.check_ssl() from tests/pgautofailover_utils.py, run inside a
# node or monitor container:
#
#   check_ssl.sh monitor|primary|standby <ssl> <sslmode> [<key> <crt> [<ca>]]
#
set -eu

role=$1
ssl=$2
sslmode=$3
key=${4:-}
crt=${5:-}
ca=${6:-}

fail()
{
    echo "check_ssl: $*"
    exit 1
}

setting()
{
    psql -U docker -d postgres -XAtc "select current_setting('$1')"
}

expect_eq()
{
    [ "$2" = "$3" ] || fail "$1 is \"$2\", expected \"$3\""
}

check_uri()
{
    case "$2" in
        *"sslmode=$sslmode"*) ;;
        *) fail "$1 lacks sslmode=$sslmode: $2" ;;
    esac
    if [ -n "$ca" ]; then
        case "$2" in
            *"sslrootcert=$ca"*) ;;
            *) fail "$1 lacks sslrootcert=$ca: $2" ;;
        esac
    fi
}

check_file()
{
    [ -n "$3" ] || return 0
    test -f "$3" || fail "$3 does not exist"
    expect_eq "$1" "$(setting "$1")" "$3"
    expect_eq "$2" "$(pg_autoctl config get "$2")" "$3"
}

expect_eq ssl "$(setting ssl)" "$ssl"
expect_eq ssl.sslmode "$(pg_autoctl config get ssl.sslmode)" "$sslmode"

if [ "$role" != monitor ]; then
    ciphers=ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES256-GCM-SHA384
    ciphers=$ciphers:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384
    ciphers=$ciphers:ECDHE-ECDSA-AES128-SHA256:ECDHE-ECDSA-AES256-SHA384
    ciphers=$ciphers:ECDHE-RSA-AES128-SHA256:ECDHE-RSA-AES256-SHA384
    expect_eq ssl_ciphers "$(setting ssl_ciphers)" "$ciphers"
fi

if [ "$role" = monitor ] || [ -z "${SKIP_MONITOR_URI:-}" ]; then
    check_uri "show uri --formation monitor" \
              "$(pg_autoctl show uri --formation monitor)"
fi

# On a data node the monitor URI is the one given at create time, rewritten
# by "pg_autoctl enable ssl".  Set SKIP_MONITOR_URI for nodes created with a
# URI that names no sslmode.
if [ "$role" != monitor ]; then
    if [ -z "${SKIP_MONITOR_URI:-}" ]; then
        check_uri pg_autoctl.monitor "$(pg_autoctl config get pg_autoctl.monitor)"
    fi
    check_uri "show uri --formation default" \
              "$(pg_autoctl show uri --formation default)"
fi

check_file ssl_key_file ssl.key_file "$key"
check_file ssl_cert_file ssl.cert_file "$crt"
check_file ssl_ca_file ssl.ca_file "$ca"

if [ "$role" = standby ]; then
    check_uri primary_conninfo "$(setting primary_conninfo)"
fi
