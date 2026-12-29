#!/bin/sh
#
# monitor_disabled.pgaf, test_010: run "pg_autoctl manual fsm nodes set" with
# the current LSN positions of node1 (primary) and node2 (standby), as
# tests/test_monitor_disabled.py does.
#
set -eu

lsn()
{
    if [ "$1" = "$(hostname)" ]; then
        psql -U docker -d postgres -XAtc "select $2"
    else
        psql -XAtc IDENTIFY_SYSTEM \
             "host=$1 user=pgautofailover_replicator replication=true" \
            | cut -d'|' -f3
    fi
}

lsn1=$(lsn node1 'pg_current_wal_flush_lsn()')
lsn2=$(lsn node2 'pg_last_wal_receive_lsn()')

case "$lsn1$lsn2" in
    */*/*) ;;
    *) echo "nodes_set: could not read LSNs: \"$lsn1\" \"$lsn2\""; exit 1 ;;
esac

sed -e "/\"node_id\":1,/s|\"0/1\"|\"$lsn1\"|" \
    -e "/\"node_id\":2,/s|\"0/1\"|\"$lsn2\"|" \
    /etc/pgaf/specs/monitor_disabled_nodes123.json > /tmp/nodes.json

cat /tmp/nodes.json
pg_autoctl manual fsm nodes set /tmp/nodes.json
