# pg_walserver standalone tests (~30 min).
# These specs exercise pg_walserver as a standalone replication-protocol
# server: wire protocol, WAL capture, PITR, streaming standby bootstrap,
# TLS client certs, SNI routing, archive push/pull/cleanup, reload, pid1
# signal handling, and list/ps/status CLI commands.
#
# pg_walserver is built into the standard run image alongside pg_autoctl,
# so no separate image is needed.  Run on PG17 only: the WAL protocol and
# archiving semantics are not PostgreSQL-version-specific, and running on
# every version would roughly double the CI wall-clock time for no coverage
# gain (the specs contain no PG-version-gated code paths).
pg_walserver_standalone
pg_walserver_capture
pg_walserver_archive_command
pg_walserver_archive_cleanup
pg_walserver_sni_routing
pg_walserver_clientcert
pg_walserver_pitr_and_secondary
pg_walserver_reload
pg_walserver_pid1
pg_walserver_list_ps_status
