#!/bin/sh
#
# Crash a node whose pg_autoctl was started by a spec step (not the container's
# PID 1): SIGQUIT to pg_autoctl and stop Postgres, then wait until both are
# gone so that pg_autoctl can be started again.
#
pg_autoctl stop --immediate
pg_ctl --mode immediate stop > /dev/null 2>&1

for i in $(seq 60); do
    if ! pg_autoctl status > /dev/null 2>&1 && ! pg_ctl status > /dev/null 2>&1
    then
        exit 0
    fi
    sleep 1
done

echo "crash_node: pg_autoctl or Postgres is still running"
exit 1
