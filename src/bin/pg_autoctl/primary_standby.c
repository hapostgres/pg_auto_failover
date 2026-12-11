/*
 * src/bin/pg_autoctl/primary_standby.c
 *     API to manage a local postgres database cluster
 *
 * Copyright (c) Microsoft Corporation. All rights reserved.
 * Licensed under the PostgreSQL License.
 *
 */
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "postgres_fe.h"

#include "config.h"
#include "env_utils.h"
#include "file_utils.h"
#include "keeper.h"
#include "log.h"
#include "parsing.h"
#include "pgctl.h"
#include "pghba.h"
#include "pgsql.h"
#include "primary_standby.h"
#include "runprogram.h"
#include "signals.h"
#include "state.h"
#include "string_utils.h"
#include "system_utils.h"
#include "timeline_history.h"


static bool local_postgres_wait_until_ready(LocalPostgresServer *postgres);

static void local_postgres_update_pg_failures_tracking(LocalPostgresServer *postgres,
													   bool pgIsRunning);

/*
 * Default settings for postgres databases managed by pg_auto_failover.
 * These settings primarily ensure that streaming replication is
 * possible and synchronous replication is the default.
 *
 * listen_addresses and port are placeholder values in this array and are
 * replaced with dynamic values from the setup when used.
 */
#define DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER \
	{ "shared_preload_libraries", "pg_stat_statements" }, \
	{ "listen_addresses", "'*'" }, \
	{ "port", "5432" }, \
	{ "max_wal_senders", "12" }, \
	{ "max_replication_slots", "12" }, \
	{ "wal_level", "'logical'" }, /* the default; postgres_add_default_settings() \
	                               * patches this entry to 'replica' for a \
	                               * non-Citus node created with \
	                               * --wal-level replica -- see there. */ \
	{ "wal_log_hints", "on" }, \
	{ "wal_sender_timeout", "'30s'" }, \
	{ "hot_standby_feedback", "on" }, \
	{ "hot_standby", "on" }, \
	{ "synchronous_commit", "on" }, \
	{ "logging_collector", "on" }, \
	{ "log_destination", "stderr" }, \
	{ "log_directory", "log" }, \
	{ "log_min_messages", "info" }, \
	{ "log_connections", "off" }, \
	{ "log_disconnections", "off" }, \
	{ "log_lock_waits", "on" }, \
	{ "password_encryption", "md5" }, \
	{ "ssl", "off" }, \
	{ "ssl_ca_file", "" }, \
	{ "ssl_crl_file", "" }, \
	{ "ssl_cert_file", "" }, \
	{ "ssl_key_file", "" }, \
	{ "ssl_ciphers", "'" DEFAULT_SSL_CIPHERS "'" }

#define DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER_PRE_13 \
	DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER, \
	{ "wal_keep_segments", "512" }

#define DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER_13 \
	DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER, \
	{ "wal_keep_size", "'8 GB'" }

GUC postgres_default_settings_pre_13[] = {
	DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER_PRE_13,
	{ NULL, NULL }
};

GUC postgres_default_settings_13[] = {
	DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER_13,
	{ NULL, NULL }
};

/*
 * Postgres 17 adds the slot-sync worker (sync_replication_slots) that keeps
 * failover-enabled logical replication slots in sync on a physical standby,
 * which is what lets a CDC consumer's slot survive promotion. It is only
 * useful together with hot_standby_feedback (already on above) and a
 * primary_conninfo that includes dbname (handled separately in
 * prepare_recovery_settings()); it is a no-op when no failover slot exists,
 * so it's safe to enable unconditionally on every 17+ node rather than
 * behind a separate opt-in setting.
 */
GUC postgres_default_settings_17[] = {
	DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER_13,
	{ "sync_replication_slots", "on" },
	{ NULL, NULL }
};

GUC citus_default_settings_pre_13[] = {
	DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER_PRE_13,
	{ "shared_preload_libraries", "'citus,pg_stat_statements'" },
	{ "wal_level", "logical" },
	{ "citus.node_conninfo", "'sslmode=prefer'" },
	{ "citus.cluster_name", "'default'" },
	{ "citus.use_secondary_nodes", "'never'" },
	{ "citus.local_hostname", "'localhost'" },
	{ NULL, NULL }
};

GUC citus_default_settings_13[] = {
	DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER_13,
	{ "shared_preload_libraries", "'citus,pg_stat_statements'" },
	{ "wal_level", "logical" },
	{ "citus.node_conninfo", "'sslmode=prefer'" },
	{ "citus.cluster_name", "'default'" },
	{ "citus.use_secondary_nodes", "'never'" },
	{ "citus.local_hostname", "'localhost'" },
	{ NULL, NULL }
};

GUC citus_default_settings_17[] = {
	DEFAULT_GUC_SETTINGS_FOR_PG_AUTO_FAILOVER_13,
	{ "shared_preload_libraries", "'citus,pg_stat_statements'" },
	{ "wal_level", "logical" },
	{ "citus.node_conninfo", "'sslmode=prefer'" },
	{ "citus.cluster_name", "'default'" },
	{ "citus.use_secondary_nodes", "'never'" },
	{ "citus.local_hostname", "'localhost'" },
	{ "sync_replication_slots", "on" },
	{ NULL, NULL }
};


/*
 * local_postgres_init_internal initializes an interface for managing a local
 * postgres server with the given setup. unlinkStatusFile controls whether
 * any stale pg_autoctl.pg file is removed: that file is the postgres
 * controller sub-process's only signal for whether Postgres is expected to
 * be running, so removing it is only safe when this process is actually
 * going to take over managing Postgres. A read-only, one-shot command
 * sharing this init path (e.g. `pg_autoctl show state --local`, see #1154)
 * must not delete it out from under a live controller.
 */
static void
local_postgres_init_internal(LocalPostgresServer *postgres,
							 PostgresSetup *pgSetup,
							 bool unlinkStatusFile)
{
	char connInfo[MAXCONNINFO];

	pg_setup_get_local_connection_string(pgSetup, connInfo);
	pgsql_init(&postgres->sqlClient, connInfo, PGSQL_CONN_LOCAL);

	postgres->postgresSetup = *pgSetup;

	/* reset PostgreSQL restart failures tracking */
	postgres->pgFirstStartFailureTs = 0;
	postgres->pgStartRetries = 0;

	/* set the local instance kind from the configuration. */
	postgres->pgKind = pgSetup->pgKind;

	if (!local_postgres_set_status_path(postgres, unlinkStatusFile))
	{
		/* errors have already been logged */
		exit(EXIT_CODE_BAD_STATE);
	}
}


/*
 * local_postgres_init initializes an interface for managing a local
 * postgres server with the given setup.
 */
void
local_postgres_init(LocalPostgresServer *postgres, PostgresSetup *pgSetup)
{
	local_postgres_init_internal(postgres, pgSetup, true);
}


/*
 * local_postgres_init_read_only is the same as local_postgres_init, without
 * removing a pre-existing pg_autoctl.pg file: for read-only, one-shot
 * commands that must not interfere with a Postgres controller process that
 * might currently be managing this same PGDATA (see #1154).
 */
void
local_postgres_init_read_only(LocalPostgresServer *postgres,
							  PostgresSetup *pgSetup)
{
	local_postgres_init_internal(postgres, pgSetup, false);
}


/*
 * local_postgres_set_status_path sets the file pathname to the pg_autoctl.pg
 * file that we use to signal the Postgres controller if Postgres is expected
 * to be running or not.
 *
 * When the file does not exist, the controller do nothing, so it's safe to
 * always remove the file at startup.
 */
bool
local_postgres_set_status_path(LocalPostgresServer *postgres, bool unlink)
{
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	LocalExpectedPostgresStatus *pgStatus = &(postgres->expectedPgStatus);

	/* normalize our PGDATA path when it exists on-disk already */
	if (directory_exists(pgSetup->pgdata))
	{
		/* normalize the existing path to PGDATA */
		if (!normalize_filename(pgSetup->pgdata, pgSetup->pgdata, MAXPGPATH))
		{
			/* errors have already been logged */
			return false;
		}
	}

	log_trace("local_postgres_set_status_path: %s", pgSetup->pgdata);

	/* initialize our Postgres state file path */
	if (!build_xdg_path(pgStatus->pgStatusPath,
						XDG_RUNTIME,
						pgSetup->pgdata,
						KEEPER_POSTGRES_STATE_FILENAME))
	{
		/* highly unexpected */
		log_error("Failed to build pg_autoctl postgres state file pathname, "
				  "see above for details.");
		exit(EXIT_CODE_INTERNAL_ERROR);
	}

	log_trace("local_postgres_set_status_path: %s", pgStatus->pgStatusPath);

	/* local_postgres_init removes any stale pg_autoctl.pg file */
	if (unlink && !local_postgres_unlink_status_file(postgres))
	{
		/* errors have already been logged */
		return false;
	}

	return true;
}


/*
 * local_postgres_unlink_status_file unlinks the file we use to communicate
 * with the Postgres controller, so that this process won't interfere with
 * whatever the user is doing durning maintenance (such as stop Postgres).
 */
bool
local_postgres_unlink_status_file(LocalPostgresServer *postgres)
{
	LocalExpectedPostgresStatus *pgStatus = &(postgres->expectedPgStatus);

	log_trace("local_postgres_unlink_status_file: %s", pgStatus->pgStatusPath);

	return unlink_file(pgStatus->pgStatusPath);
}


/*
 * local_postgres_UpdatePgFailuresTracking updates our tracking of PostgreSQL
 * restart failures.
 */
static void
local_postgres_update_pg_failures_tracking(LocalPostgresServer *postgres,
										   bool pgIsRunning)
{
	if (pgIsRunning)
	{
		/* reset PostgreSQL restart failures tracking */
		postgres->pgFirstStartFailureTs = 0;
		postgres->pgStartRetries = 0;
		postgres->pgIsRunning = true;
	}
	else
	{
		uint64_t now = time(NULL);

		/* update PostgreSQL restart failure tracking */
		if (postgres->pgFirstStartFailureTs == 0)
		{
			postgres->pgFirstStartFailureTs = now;
		}
		++postgres->pgStartRetries;
	}
}


/*
 * local_postgres_finish closes our connection to the local PostgreSQL
 * server, if needs be.
 */
void
local_postgres_finish(LocalPostgresServer *postgres)
{
	pgsql_finish(&postgres->sqlClient);
}


/*
 * local_postgres_update updates the LocalPostgresServer pgSetup information
 * with what we discover from the newly created Postgres instance. Typically
 * used just after a pg_basebackup.
 */
bool
local_postgres_update(LocalPostgresServer *postgres, bool postgresNotRunningIsOk)
{
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	PostgresSetup newPgSetup = { 0 };
	bool missingPgdataIsOk = true;

	/* in case a connection is still established, now is time to close */
	(void) local_postgres_finish(postgres);

	if (!pg_setup_init(&newPgSetup, pgSetup,
					   missingPgdataIsOk,
					   postgresNotRunningIsOk))
	{
		/* errors have already been logged */
		return false;
	}

	(void) local_postgres_init(postgres, &newPgSetup);

	return true;
}


/*
 * local_postgres_wait_until_ready waits until Postgres is accepting
 * connections and updates our failure tracking counters accordingly.
 *
 * We always go through pg_setup_wait_until_is_ready rather than short-
 * circuiting on pg_is_running().  pg_is_running() (= pg_ctl status) returns
 * true as soon as the postmaster PID file exists, which can happen before the
 * postmaster has written PM_STATUS_READY or PM_STATUS_STANDBY to that file.
 * Skipping the wait when the process already existed was the source of a race
 * where a FSM transition could report a new state to the monitor while
 * Postgres was still refusing TCP connections.
 *
 * A single 10s wait isn't enough when Postgres has a lot of WAL to replay
 * before reaching consistency, typically after a pg_rewind. Rather than
 * failing after that first timeout, we keep retrying and use pg_control's
 * "Latest checkpoint's REDO location" (updated at every restartpoint) as a
 * progress signal: we only give up once several consecutive attempts show
 * no advance at all.
 *
 * That extra patience only makes sense when Postgres actually started and
 * is busy recovering: pgSetup->pm_status is then STARTING (or another known
 * status), because pg_setup_wait_until_is_ready() managed to read the
 * postmaster.pid file at least once. When Postgres never starts at all
 * (e.g. a fatal configuration error making it exit immediately on every
 * attempt, as in test_ensure.py's inject_error_in_node2), postmaster.pid
 * never appears and pm_status stays POSTMASTER_STATUS_UNKNOWN -- waiting
 * longer can't help a process that never ran, so we fail on the spot
 * instead of burning LOCAL_POSTGRES_MAX_STALLED_ATTEMPTS * 10s for nothing.
 */
#define LOCAL_POSTGRES_MAX_STALLED_ATTEMPTS 5

static bool
local_postgres_wait_until_ready(LocalPostgresServer *postgres)
{
	PostgresSetup *pgSetup = &(postgres->postgresSetup);

	int timeout = 10;       /* wait for Postgres for 10s at a time */
	bool pgIsRunning = false;

	uint64_t minRecoveryEndLSN = InvalidXLogRecPtr;
	uint64_t previousRedoLSN = InvalidXLogRecPtr;
	int stalledAttempts = 0;

	if (pg_controldata(pgSetup, true) &&
		parseLSN(pgSetup->control.minRecoveryEndLSN, &minRecoveryEndLSN) &&
		!XLogRecPtrIsInvalid(minRecoveryEndLSN))
	{
		log_info("Waiting for Postgres to replay WAL up to the minimum "
				 "recovery ending location %s before it accepts connections",
				 pgSetup->control.minRecoveryEndLSN);
	}

	for (;;)
	{
		/* main logging is done in the Postgres controller sub-process */
		pgIsRunning = pg_setup_wait_until_is_ready(pgSetup, timeout, LOG_DEBUG);

		if (pgIsRunning)
		{
			break;
		}

		if (pgSetup->pm_status == POSTMASTER_STATUS_UNKNOWN)
		{
			/* Postgres never even started during this attempt: no point
			 * in waiting for a progress signal that can't come. */
			break;
		}

		uint64_t currentRedoLSN = InvalidXLogRecPtr;
		bool madeProgress = false;

		if (pg_controldata(pgSetup, true) &&
			parseLSN(pgSetup->control.latestCheckpointRedoLSN, &currentRedoLSN) &&
			currentRedoLSN > previousRedoLSN)
		{
			previousRedoLSN = currentRedoLSN;
			madeProgress = true;
		}

		if (!XLogRecPtrIsInvalid(minRecoveryEndLSN) &&
			!XLogRecPtrIsInvalid(currentRedoLSN) &&
			currentRedoLSN < minRecoveryEndLSN)
		{
			char bytesStr[BUFSIZE] = { 0 };

			pretty_print_bytes(bytesStr, BUFSIZE,
							   minRecoveryEndLSN - currentRedoLSN);

			log_info("Postgres is still replaying WAL to reach consistency: "
					 "%s left to replay", bytesStr);
		}

		stalledAttempts = madeProgress ? 0 : stalledAttempts + 1;

		if (stalledAttempts >= LOCAL_POSTGRES_MAX_STALLED_ATTEMPTS)
		{
			break;
		}
	}

	/* update connection string for connection to postgres */
	(void) local_postgres_update_pg_failures_tracking(postgres, pgIsRunning);

	if (pgIsRunning)
	{
		/* update pgSetup cache with new Postgres pid and all */
		local_postgres_init(postgres, pgSetup);

		log_debug("local_postgres_wait_until_ready: Postgres is running "
				  "with pid %d", pgSetup->pidFile.pid);
	}
	else
	{
		log_error("Failed to ensure that Postgres is running in \"%s\" "
				  "after %d attempts without any recorded progress",
				  pgSetup->pgdata, stalledAttempts);
	}

	return pgIsRunning;
}


/*
 * ensure_postgres_service_is_running signals the Postgres controller service
 * that Postgres is expected to be running, by updating the expectedPgStatus
 * file to the proper values, and then wait until Postgres is running before
 * returning true in case of success.
 */
bool
ensure_postgres_service_is_running(LocalPostgresServer *postgres)
{
	LocalExpectedPostgresStatus *pgStatus = &(postgres->expectedPgStatus);

	/* update our data structure in-memory, then on-disk */
	if (!keeper_set_postgres_state_running(&(pgStatus->state),
										   pgStatus->pgStatusPath))
	{
		/* errors have already been logged */
		return false;
	}

	return local_postgres_wait_until_ready(postgres);
}


/*
 * ensure_postgres_service_is_running_as_subprocess signals the Postgres
 * controller service that Postgres is expected to be running as a subprocess
 * of pg_autoctl, by updating the expectedPgStatus file to the proper values,
 * and then wait until Postgres is running before returning true in case of
 * success.
 */
bool
ensure_postgres_service_is_running_as_subprocess(LocalPostgresServer *postgres)
{
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	LocalExpectedPostgresStatus *pgStatus = &(postgres->expectedPgStatus);

	bool pgIsRunning = pg_is_running(pgSetup->pg_ctl, pgSetup->pgdata);

	/* update our data structure in-memory, then on-disk */
	if (!keeper_set_postgres_state_running_as_subprocess(&(pgStatus->state),
														 pgStatus->pgStatusPath))
	{
		/* errors have already been logged */
		return false;
	}

	/*
	 * If Postgres was already running before we wrote a new expected status
	 * file, then the Postgres controller might be up to stop and then restart
	 * Postgres. This happens when the already running Postgres is not a
	 * subprocess of this pg_autoctl process, and only the controller has the
	 * right information to check that (child process pid for "postgres").
	 *
	 * Because we are lacking information, we just wait for some time before
	 * checking if Postgres is running (again)
	 */
	if (pgIsRunning)
	{
		sleep(PG_AUTOCTL_KEEPER_SLEEP_TIME);
	}

	return local_postgres_wait_until_ready(postgres);
}


/*
 * ensure_postgres_service_is_running signals the Postgres controller service
 * that Postgres is expected to not be running, by updating the
 * expectedPgStatus file to the proper values, and then wait until Postgres is
 * stopped before returning true in case of success.
 */
bool
ensure_postgres_service_is_stopped(LocalPostgresServer *postgres)
{
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	LocalExpectedPostgresStatus *pgStatus = &(postgres->expectedPgStatus);

	int timeout = 10;       /* wait for Postgres for 10s */

	log_trace("keeper_ensure_postgres_is_stopped");

	/* update our data structure in-memory, then on-disk */
	if (!keeper_set_postgres_state_stopped(&(pgStatus->state),
										   pgStatus->pgStatusPath))
	{
		/* errors have already been logged */
		return false;
	}

	return pg_setup_wait_until_is_stopped(pgSetup, timeout, LOG_DEBUG);
}


/*
 * primary_checkpoint issues a single CHECKPOINT against the local Postgres
 * instance, if it's currently running; a safe no-op otherwise. Meant to be
 * called a couple of times in a row by callers that need to reduce the
 * amount of work left for the final CHECKPOINT Postgres itself issues at
 * shutdown time (see fsm_checkpoint_and_stop_postgres() in
 * fsm_transition.c, and `pg_autoctl restart postgres` in cli_restart.c,
 * which both do exactly that before a planned stop).
 */
bool
primary_checkpoint(LocalPostgresServer *postgres)
{
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	PGSQL *pgsql = &(postgres->sqlClient);

	if (!pg_setup_is_running(pgSetup))
	{
		return true;
	}

	return pgsql_checkpoint(pgsql);
}


/*
 * primary_has_replica returns whether the local postgres server has a
 * replica that is connecting using the given user name.
 */
bool
primary_has_replica(LocalPostgresServer *postgres, char *userName, bool *hasStandby)
{
	PGSQL *pgsql = &(postgres->sqlClient);

	log_trace("primary_has_replica");

	bool result = pgsql_has_replica(pgsql, userName, hasStandby);

	pgsql_finish(pgsql);
	return result;
}


/*
 * upstream_has_replication_slot checks whether the upstream server already has
 * created our replication slot.
 */
bool
upstream_has_replication_slot(ReplicationSource *upstream,
							  PostgresSetup *pgSetup,
							  bool *hasReplicationSlot)
{
	NodeAddress *primaryNode = &(upstream->primaryNode);

	PostgresSetup upstreamSetup = { 0 };
	PGSQL upstreamClient = { 0 };
	char connectionString[MAXCONNINFO] = { 0 };
	char savedPgPassword[BUFSIZE] = { 0 };
	bool passwordSet = false;

	/* prepare a PostgresSetup that allows preparing a connection string */
	strlcpy(upstreamSetup.username, PG_AUTOCTL_REPLICA_USERNAME, NAMEDATALEN);
	strlcpy(upstreamSetup.dbname, pgSetup->dbname, NAMEDATALEN);
	strlcpy(upstreamSetup.pghost, primaryNode->host, _POSIX_HOST_NAME_MAX);
	upstreamSetup.pgport = primaryNode->port;
	upstreamSetup.ssl = pgSetup->ssl;

	/*
	 * Build the connection string as if to a local node, but we tweaked the
	 * pgsetup to target the primary node by changing its pghost and pgport.
	 */
	pg_setup_get_local_connection_string(&upstreamSetup, connectionString);

	/*
	 * When a replication password is configured (e.g. --auth md5), supply it
	 * via PGPASSWORD so that the connection to the upstream node can
	 * authenticate.  Save and restore any existing value.
	 */
	if (!IS_EMPTY_STRING_BUFFER(upstream->password))
	{
		if (env_exists("PGPASSWORD"))
		{
			if (!get_env_copy("PGPASSWORD", savedPgPassword, sizeof(savedPgPassword)))
			{
				return false;
			}
		}
		setenv("PGPASSWORD", upstream->password, 1);
		passwordSet = true;
	}

	if (!pgsql_init(&upstreamClient, connectionString, PGSQL_CONN_UPSTREAM))
	{
		/* errors have already been logged */
		if (passwordSet)
		{
			setenv("PGPASSWORD", savedPgPassword, 1);
		}
		return false;
	}

	bool result = pgsql_replication_slot_exists(&upstreamClient,
												upstream->slotName,
												hasReplicationSlot);
	PQfinish(upstreamClient.connection);

	if (passwordSet)
	{
		setenv("PGPASSWORD", savedPgPassword, 1);
	}

	return result;
}


/*
 * primary_create_replication_slot (re)creates a replication slot. The
 * replication slot will not have its LSN initialized until first use. The
 * return value indicates whether the operation was successful.
 */
bool
primary_create_replication_slot(LocalPostgresServer *postgres,
								char *replicationSlotName)
{
	PGSQL *pgsql = &(postgres->sqlClient);

	log_trace("primary_create_replication_slot(%s)", replicationSlotName);

	bool result = pgsql_create_replication_slot(pgsql, replicationSlotName);

	pgsql_finish(pgsql);
	return result;
}


/*
 * primary_drop_replication_slot drops a replication slot if it exists. The
 * return value indicates whether the operation was successful.
 */
bool
primary_drop_replication_slot(LocalPostgresServer *postgres,
							  char *replicationSlotName)
{
	PGSQL *pgsql = &(postgres->sqlClient);

	log_trace("primary_drop_replication_slot");

	bool result = pgsql_drop_replication_slot(pgsql, replicationSlotName);

	pgsql_finish(pgsql);
	return result;
}


/*
 * primary_drop_all_replication_slots drops all the replication slots found on
 * a node.
 *
 * When a node has been demoted, the replication slots that used to be
 * maintained by the streaming replication protocol are now going to be
 * maintained "manually" by pg_autoctl using pg_replication_slot_advance().
 *
 * There is a problem in pg_replication_slot_advance() in that it only
 * maintains the restart_lsn property of a replication slot, it does not
 * maintain the xmin of it. When re-using the pre-existing replication slots,
 * we want to have a NULL xmin, so we drop the slots, and then create them
 * again.
 */
bool
primary_drop_all_replication_slots(LocalPostgresServer *postgres)
{
	NodeAddressArray otherNodesArray = { 0 };

	log_info("Dropping replication slots (to reset their xmin)");

	if (!postgres_replication_slot_create_and_drop(postgres, &otherNodesArray))
	{
		log_error("Failed to drop replication slots on the local Postgres "
				  "instance, see above for details");
		return false;
	}

	/*
	 * Postgres 17+ CDC continuity (issue #1188): the query above only ever
	 * touches physical slots matching our own naming pattern, so a logical
	 * failover slot this node still owns from being primary survives it
	 * untouched. If that slot is a stale (failover AND NOT synced) leftover
	 * -- which is exactly what it is, now that we're becoming a standby --
	 * it blocks the slot-sync worker from ever starting, so drop it here
	 * too. This can be reached either after a clean demotion or, via
	 * fsm_rewind_or_init(), after one interrupted by demote_timeout.
	 */
	if (pg_setup_synchronized_standby_slots_supported(&(postgres->postgresSetup)))
	{
		if (!postgres_drop_stale_failover_slots(postgres))
		{
			log_error("Failed to drop stale failover replication slots on "
					  "the local Postgres instance, see above for details");
			return false;
		}
	}

	return true;
}


/*
 * postgres_replication_slot_create_and_drop drops the replication slots that
 * belong to dropped nodes on a primary server, and creates replication slots
 * for newly created nodes on the monitor.
 */
bool
postgres_replication_slot_create_and_drop(LocalPostgresServer *postgres,
										  NodeAddressArray *nodeArray)
{
	PGSQL *pgsql = &(postgres->sqlClient);

	log_trace("postgres_replication_slot_drop_removed");

	bool result = pgsql_replication_slot_create_and_drop(pgsql, nodeArray);

	pgsql_finish(pgsql);
	return result;
}


/*
 * postgres_drop_stale_failover_slots drops stale (failover AND NOT synced)
 * logical replication slots on the local Postgres instance. See
 * pgsql_drop_stale_failover_slots() and primary_drop_all_replication_slots()
 * (issue #1188) for the rationale.
 */
bool
postgres_drop_stale_failover_slots(LocalPostgresServer *postgres)
{
	PGSQL *pgsql = &(postgres->sqlClient);

	log_trace("postgres_drop_stale_failover_slots");

	bool result = pgsql_drop_stale_failover_slots(pgsql);

	pgsql_finish(pgsql);
	return result;
}


/*
 * postgres_replication_slot_advance advances the current confirmed position of
 * the given replication slot up to the given LSN position.
 */
bool
postgres_replication_slot_maintain(LocalPostgresServer *postgres,
								   NodeAddressArray *nodeArray)
{
	PGSQL *pgsql = &(postgres->sqlClient);

	log_trace("postgres_replication_slot_maintain");

	bool result = pgsql_replication_slot_maintain(pgsql, nodeArray);

	pgsql_finish(pgsql);
	return result;
}


/*
 * primary_enable_synchronous_replication enables synchronous replication
 * on a primary postgres node.
 */
bool
primary_set_synchronous_standby_names(LocalPostgresServer *postgres)
{
	PGSQL *pgsql = &(postgres->sqlClient);

	log_info("Setting synchronous_standby_names to '%s'",
			 postgres->synchronousStandbyNames);

	bool result =
		pgsql_set_synchronous_standby_names(pgsql,
											postgres->synchronousStandbyNames);

	pgsql_finish(pgsql);
	return result;
}


/*
 * primary_set_synchronized_standby_slots sets the Postgres 17+
 * synchronized_standby_slots GUC on a primary postgres node, so that
 * failover-enabled logical replication slots (CDC) survive a promotion.
 *
 * Postgres versions before 17 don't have this GUC at all, so we skip
 * applying it there rather than fail an ALTER SYSTEM SET against an unknown
 * parameter name.
 */
bool
primary_set_synchronized_standby_slots(LocalPostgresServer *postgres)
{
	PGSQL *pgsql = &(postgres->sqlClient);

	if (!pg_setup_synchronized_standby_slots_supported(&(postgres->postgresSetup)))
	{
		log_debug("Skipping synchronized_standby_slots: "
				  "not supported before Postgres 17");
		return true;
	}

	log_info("Setting synchronized_standby_slots to '%s'",
			 postgres->synchronizedStandbySlots);

	bool result =
		pgsql_set_synchronized_standby_slots(pgsql,
											 postgres->synchronizedStandbySlots);

	pgsql_finish(pgsql);
	return result;
}


/*
 * primary_disable_synchronous_replication disables synchronous replication
 * on a primary postgres node.
 */
bool
primary_disable_synchronous_replication(LocalPostgresServer *postgres)
{
	PGSQL *pgsql = &(postgres->sqlClient);

	log_trace("primary_disable_synchronous_replication");

	bool result = pgsql_disable_synchronous_replication(pgsql);

	pgsql_finish(pgsql);
	return result;
}


/*
 * postgres_add_default_settings ensures that postgresql.conf includes a
 * postgresql-auto-failover.conf file that sets a number of good defaults for
 * settings related to streaming replication and running pg_auto_failover.
 */
bool
postgres_add_default_settings(LocalPostgresServer *postgres,
							  const char *hostname)
{
	PGSQL *pgsql = &(postgres->sqlClient);
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	char configFilePath[MAXPGPATH];
	GUC *default_settings = NULL;
	GUC patchedSettings[32] = { 0 };
	char walLevelValue[NAMEDATALEN + 2] = { 0 };

	log_trace("postgres_add_default_settings (%s) [%d]",
			  nodeKindToString(postgres->pgKind),
			  pgSetup->control.pg_control_version);

	/* configFilePath = $PGDATA/postgresql.conf */
	join_path_components(configFilePath, pgSetup->pgdata, "postgresql.conf");

	/* in case of errors, pgsql_ functions finish the connection */
	pgsql_finish(pgsql);

	/*
	 * default settings are different depending on Postgres version and Citus
	 * usage, so fetch the curent pg_control_version and make a decision
	 * depending on that.
	 *
	 * Note that many calls to postgres_add_default_settings happen before we
	 * have had the opportunity to call pg_controldata, so now is a good time
	 * to do that.
	 */
	if (pgSetup->control.pg_control_version == 0)
	{
		bool missingPgdataIsOk = false;

		if (!pg_controldata(pgSetup, missingPgdataIsOk))
		{
			/* errors have already been logged */
			return false;
		}
	}

	if (pgSetup->control.pg_control_version < 1300)
	{
		if (IS_CITUS_INSTANCE_KIND(postgres->pgKind))
		{
			default_settings = citus_default_settings_pre_13;
		}
		else
		{
			default_settings = postgres_default_settings_pre_13;
		}
	}
	else if (pg_setup_synchronized_standby_slots_supported(pgSetup))
	{
		if (IS_CITUS_INSTANCE_KIND(postgres->pgKind))
		{
			default_settings = citus_default_settings_17;
		}
		else
		{
			default_settings = postgres_default_settings_17;
		}
	}
	else
	{
		if (IS_CITUS_INSTANCE_KIND(postgres->pgKind))
		{
			default_settings = citus_default_settings_13;
		}
		else
		{
			default_settings = postgres_default_settings_13;
		}
	}

	/*
	 * wal_level already defaults to 'logical' in the non-Citus
	 * default_settings arrays above: CDC continuity (see docs/cdc.rst)
	 * needs it on any node that might ever become primary, which in
	 * pg_auto_failover is every node in the group. Citus nodes already
	 * force 'logical' unconditionally for Citus's own unrelated needs, so
	 * they're left out of this override entirely.
	 *
	 * --wal-level replica at node creation time (pgSetup->walLevel) is the
	 * one case that needs patching: a non-Citus node opting back out, for
	 * clusters that know they'll never use CDC and would rather not pay
	 * wal_level=logical's WAL-volume and catalog xmin-retention cost. The
	 * static default_settings array is copied into a local, patched array
	 * here rather than hardcoding the opt-out into it, so there's exactly
	 * one place that decides the actual value written to postgresql.conf.
	 */
	if (!IS_CITUS_INSTANCE_KIND(postgres->pgKind) &&
		!IS_EMPTY_STRING_BUFFER(pgSetup->walLevel) &&
		strcmp(pgSetup->walLevel, "logical") != 0)
	{
		int i = 0;
		int maxEntries = (int) (sizeof(patchedSettings) /
								sizeof(patchedSettings[0]));

		sformat(walLevelValue, sizeof(walLevelValue), "'%s'", pgSetup->walLevel);

		for (i = 0; default_settings[i].name != NULL && i < maxEntries - 1; i++)
		{
			patchedSettings[i] = default_settings[i];

			if (strcmp(default_settings[i].name, "wal_level") == 0)
			{
				patchedSettings[i].value = walLevelValue;
			}
		}
		patchedSettings[i].name = NULL;
		patchedSettings[i].value = NULL;

		default_settings = patchedSettings;
	}

	if (!pg_add_auto_failover_default_settings(pgSetup,
											   hostname,
											   configFilePath,
											   default_settings))
	{
		log_error("Failed to add default settings to postgresql.conf: couldn't "
				  "write the new postgresql.conf, see above for details");
		return false;
	}

	return true;
}


/*
 * primary_create_user_with_hba creates a user and updates pg_hba.conf
 * to allow the user to connect from the given hostname.
 */
bool
primary_create_user_with_hba(LocalPostgresServer *postgres, char *userName,
							 char *password, char *hostname,
							 char *authMethod, HBAEditLevel hbaLevel,
							 int connlimit)
{
	PGSQL *pgsql = &(postgres->sqlClient);
	bool login = true;
	bool superuser = false;
	bool replication = false;
	char hbaFilePath[MAXPGPATH];

	log_trace("primary_create_user_with_hba");

	if (!pgsql_create_user(pgsql, userName, password,
						   login, superuser, replication, connlimit))
	{
		log_error("Failed to create user \"%s\" on local postgres server",
				  userName);
		return false;
	}

	if (!pgsql_get_hba_file_path(pgsql, hbaFilePath, MAXPGPATH))
	{
		log_error("Failed to set the pg_hba rule for user \"%s\": couldn't get "
				  "hba_file from local postgres server", userName);
		return false;
	}

	if (!pghba_ensure_host_rule_exists(hbaFilePath,
									   postgres->postgresSetup.ssl.active,
									   HBA_DATABASE_ALL,
									   NULL,
									   userName,
									   hostname,
									   authMethod,
									   hbaLevel))
	{
		log_error("Failed to set the pg_hba rule for user \"%s\"", userName);
		return false;
	}

	if (!pgsql_reload_conf(pgsql))
	{
		log_error("Failed to reload pg_hba settings after updating pg_hba.conf");
		return false;
	}

	pgsql_finish(pgsql);

	return true;
}


/*
 * primary_create_replication_user creates a user that allows the secondary
 * to connect for replication.
 */
bool
primary_create_replication_user(LocalPostgresServer *postgres,
								char *replicationUsername,
								char *replicationPassword)
{
	PGSQL *pgsql = &(postgres->sqlClient);
	bool login = true;
	bool superuser = true;
	bool replication = true;
	int connlimit = -1;

	log_trace("primary_create_replication_user");

	bool result = pgsql_create_user(pgsql, replicationUsername, replicationPassword,
									login, superuser, replication, connlimit);

	pgsql_finish(pgsql);

	return result;
}


/*
 * standby_init_replication_source initializes a replication source structure
 * with given arguments. If the upstreamNode is NULL, then the
 * replicationSource.primary structure slot is not updated.
 *
 * Note that we just store the pointers to all those const char *arguments
 * here, expect for the upstreamNode there's no copying involved.
 */
bool
standby_init_replication_source(LocalPostgresServer *postgres,
								NodeAddress *upstreamNode,
								const char *username,
								const char *password,
								const char *slotName,
								const char *maximumBackupRate,
								const char *backupDirectory,
								const char *targetLSN,
								SSLOptions sslOptions,
								int currentNodeId)
{
	ReplicationSource *upstream = &(postgres->replicationSource);

	if (upstreamNode != NULL)
	{
		upstream->primaryNode.nodeId = upstreamNode->nodeId;

		strlcpy(upstream->primaryNode.name,
				upstreamNode->name, _POSIX_HOST_NAME_MAX);

		strlcpy(upstream->primaryNode.host,
				upstreamNode->host, _POSIX_HOST_NAME_MAX);

		upstream->primaryNode.port = upstreamNode->port;
	}

	strlcpy(upstream->userName, username, NAMEDATALEN);
	strlcpy(upstream->dbname, postgres->postgresSetup.dbname, NAMEDATALEN);

	if (password != NULL)
	{
		strlcpy(upstream->password, password, MAXCONNINFO);
	}

	strlcpy(upstream->slotName, slotName, MAXCONNINFO);
	strlcpy(upstream->maximumBackupRate,
			maximumBackupRate,
			MAXIMUM_BACKUP_RATE_LEN);
	strlcpy(upstream->backupDir, backupDirectory, MAXCONNINFO);

	if (targetLSN != NULL)
	{
		strlcpy(upstream->targetLSN, targetLSN, PG_LSN_MAXLENGTH);
	}

	upstream->sslOptions = sslOptions;

	/* prepare our application_name */
	sformat(upstream->applicationName, MAXCONNINFO,
			"%s%d",
			REPLICATION_APPLICATION_NAME_PREFIX,
			currentNodeId);

	return true;
}


/*
 * standby_init_database tries to initialize PostgreSQL as a hot standby. It uses
 * pg_basebackup to do so. Returns false on failure.
 */
bool
standby_init_database(LocalPostgresServer *postgres,
					  const char *hostname,
					  bool skipBaseBackup)
{
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	ReplicationSource *upstream = &(postgres->replicationSource);

	log_trace("standby_init_database");
	log_info("Initialising PostgreSQL as a hot standby");

	if (pg_setup_pgdata_exists(pgSetup) && pg_setup_is_running(pgSetup))
	{
		log_info("Target directory exists: \"%s\", stopping PostgreSQL",
				 pgSetup->pgdata);

		/* try to stop PostgreSQL, stop here if that fails */
		if (!ensure_postgres_service_is_stopped(postgres))
		{
			log_error("Failed to initialize a standby: "
					  "the database directory exists "
					  "and postgres could not be stopped");
			return false;
		}
	}

	/*
	 * Now, we know that pgdata either doesn't exists or belongs to a stopped
	 * PostgreSQL instance. We can safely proceed with pg_basebackup.
	 *
	 * We might be asked to skip pg_basebackup when the PGDATA directory has
	 * already been prepared externally: typically we are creating a standby
	 * node and it was faster to install PGDATA from a file system snapshot or
	 * a backup/recovery tooling.
	 */
	if (skipBaseBackup)
	{
		log_info("Skipping base backup to use pre-existing PGDATA at \"%s\"",
				 pgSetup->pgdata);
	}
	else
	{
		/*
		 * pg_basebackup has this bug where it will copy over the whole PGDATA
		 * contents even if the WAL receiver subprocess fails early, typically
		 * when the replication slot does not exist on the target connection.
		 *
		 * We want to protect against this case here, so we manually check that
		 * the replication exists before calling pg_basebackup.
		 */
		bool hasReplicationSlot = false;

		/*
		 * When initialising from another standby (in REPORT_LSN, if there is
		 * currently no primary node and no candidate node either), we don't
		 * require a replication slot on the upstream node.
		 */
		bool needsReplicationSlot = !IS_EMPTY_STRING_BUFFER(upstream->slotName);

		if (needsReplicationSlot &&
			!upstream_has_replication_slot(upstream,
										   pgSetup,
										   &hasReplicationSlot))
		{
			/* errors have already been logged */
			return false;
		}

		if (!needsReplicationSlot || hasReplicationSlot)
		{
			/* first, make sure we can connect with "replication" */
			if (!pgctl_identify_system(upstream))
			{
				log_error("Failed to connect to the primary with a replication "
						  "connection string. See above for details");
				return false;
			}

			/* now pg_basebackup from our upstream node */
			if (!pg_basebackup(pgSetup->pgdata, pgSetup->pg_ctl, upstream))
			{
				return false;
			}
		}
		else
		{
			log_error("The replication slot \"%s\" has not been created yet "
					  "on the primary node " NODE_FORMAT,
					  upstream->slotName,
					  upstream->primaryNode.nodeId,
					  upstream->primaryNode.name,
					  upstream->primaryNode.host,
					  upstream->primaryNode.port);
			return false;
		}
	}

	/* we have a new PGDATA, update our pgSetup information */
	if (!local_postgres_update(postgres, true))
	{
		log_error("Failed to update our internal Postgres representation "
				  "after pg_basebackup, see above for details");
		return false;
	}

	/* now setup the replication configuration (primary_conninfo etc) */
	if (!pg_setup_standby_mode(pgSetup->control.pg_control_version,
							   pgSetup->pgdata,
							   pgSetup->pg_ctl,
							   upstream))
	{
		log_error("Failed to setup Postgres as a standby after pg_basebackup");
		return false;
	}

	/*
	 * When --ssl-self-signed has been used, now is the time to build a
	 * self-signed certificate for the server. We place the certificate and
	 * private key in $PGDATA/server.key and $PGDATA/server.crt
	 *
	 * In particular we override the certificates that we might have fetched
	 * from the primary as part of pg_basebackup: we're not a backup, we're a
	 * standby node, we need our own certificate (even if self-signed).
	 */
	if (pgSetup->ssl.createSelfSignedCert)
	{
		if (!pg_create_self_signed_cert(pgSetup, hostname))
		{
			log_error("Failed to create SSL self-signed certificate, "
					  "see above for details");
			return false;
		}
	}

	/*
	 * We might have local edits to implement to the PostgreSQL
	 * configuration, such as a specific listen_addresses or different TLS
	 * key and cert locations. By changing this before starting postgres these
	 * new settings will automatically be applied.
	 */
	if (!postgres_add_default_settings(postgres, hostname))
	{
		log_error("Failed to add default settings to the secondary, "
				  "see above for details.");
		return false;
	}

	if (!ensure_postgres_service_is_running(postgres))
	{
		return false;
	}

	log_info("PostgreSQL started on port %d", pgSetup->pgport);

	return true;
}


/*
 * primary_rewind_to_standby brings a database directory of a failed primary back
 * into a state where it can become the standby of the new primary.
 */
bool
primary_rewind_to_standby(LocalPostgresServer *postgres)
{
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	ReplicationSource *replicationSource = &(postgres->replicationSource);
	NodeAddress *primaryNode = &(replicationSource->primaryNode);

	log_trace("primary_rewind_to_standby");
	log_info("Rewinding PostgreSQL to follow new primary node " NODE_FORMAT,
			 primaryNode->nodeId,
			 primaryNode->name,
			 primaryNode->host,
			 primaryNode->port);

	if (!ensure_postgres_service_is_stopped(postgres))
	{
		log_error("Failed to stop postgres to do rewind");
		return false;
	}

	if (!postgres_maybe_do_crash_recovery(postgres))
	{
		log_error("Failed to implement Postgres crash recovery "
				  "before calling pg_rewind");
		return false;
	}

	/* before pg_rewind, make sure we can connect with "replication" */
	if (!pgctl_identify_system(replicationSource))
	{
		log_error("Failed to connect to the primary node " NODE_FORMAT
				  "with a replication connection string. "
				  "See above for details",
				  primaryNode->nodeId,
				  primaryNode->name,
				  primaryNode->host,
				  primaryNode->port);
	}

	if (!pg_rewind(pgSetup->pgdata, pgSetup->pg_ctl, replicationSource))
	{
		log_error("Failed to rewind old data directory");
		return false;
	}

	if (!pg_setup_standby_mode(pgSetup->control.pg_control_version,
							   pgSetup->pgdata,
							   pgSetup->pg_ctl,
							   replicationSource))
	{
		log_error("Failed to setup Postgres as a standby, after rewind");
		return false;
	}

	if (!ensure_postgres_service_is_running(postgres))
	{
		log_error("Failed to start postgres after rewind");
		return false;
	}

	return true;
}


/*
 * postgres_maybe_do_crash_recovery implements a round of Postgres crash
 * recovery for the local instance of Postgres when pg_rewind would otherwise
 * fail because of its internal checks.
 */
bool
postgres_maybe_do_crash_recovery(LocalPostgresServer *postgres)
{
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	ReplicationSource *replicationSource = &(postgres->replicationSource);

	LocalExpectedPostgresStatus *pgStatus = &(postgres->expectedPgStatus);

	/* update our service controller for Postgres to release control */
	if (!keeper_set_postgres_state_unknown(&(pgStatus->state),
										   pgStatus->pgStatusPath))
	{
		/* errors have already been logged */
		return false;
	}

	/* we don't log the output for pg_ctl_status here */
	int status = pg_ctl_status(pgSetup->pg_ctl, pgSetup->pgdata, false);

	if (status != PG_CTL_STATUS_NOT_RUNNING)
	{
		log_error("Failed to prepare for crash recovery: "
				  "Postgres is not stopped");
		return false;
	}

	/*
	 * pg_rewind fails when the target cluster (meaning the local Postgres
	 * instance) is either running or has not been shutdown correctly. Time to
	 * use pg_controldata and see if the DBState there is to pg_rewind liking.
	 */
	const bool missingPgdataIsOk = false;

	if (!pg_controldata(pgSetup, missingPgdataIsOk))
	{
		/* errors have already been logged */
		return false;
	}

	/*
	 * We know that Postgres is not running thanks to pg_ctl_status, and we
	 * just grabbed the output from pg_controldata. We can now implement the
	 * same pre-condition checks as in Postgres pg_rewind.c.
	 */
	if (pgSetup->control.state != DB_SHUTDOWNED &&
		pgSetup->control.state != DB_SHUTDOWNED_IN_RECOVERY)
	{
		/*
		 * Before calling pg_rewind, attempt crash recovery on the Postgres
		 * instance and then shutdown.
		 */
		ReplicationSource crashRecoveryReplicationSource = { 0 };

		log_info("Postgres needs to enter crash recovery before pg_rewind.");

		crashRecoveryReplicationSource = *replicationSource;

		/* we target the earlier consistent state possible, or 'immediate' */
		strlcpy(crashRecoveryReplicationSource.targetLSN,
				"immediate",
				sizeof(crashRecoveryReplicationSource.targetLSN));

		/* pause when reaching target to avoid creating a new local timeline */
		strlcpy(crashRecoveryReplicationSource.targetAction,
				"pause",
				sizeof(crashRecoveryReplicationSource.targetAction));

		/*
		 * "immediate" is always a well-defined, reachable target (the
		 * earliest consistent state), unlike an arbitrary peer LSN
		 * snapshot -- so it's safe to let Postgres enforce reaching it via
		 * its own recovery_target_lsn/action GUCs.
		 */
		crashRecoveryReplicationSource.pauseAtRecoveryTarget = true;

		strlcpy(crashRecoveryReplicationSource.targetTimeline,
				"current",
				sizeof(crashRecoveryReplicationSource.targetTimeline));

		if (!pg_setup_standby_mode(pgSetup->control.pg_control_version,
								   pgSetup->pgdata,
								   pgSetup->pg_ctl,
								   &crashRecoveryReplicationSource))
		{
			log_error("Failed to setup for crash recovery "
					  "in preparation for pg_rewind");
			return false;
		}

		/*
		 * Now that the configuration file is ready and asks for Postgres
		 * shutdown when reaching crash recovery time, we start postgres as a
		 * sub-process here and wait for it to terminate.
		 */
		fflush(stdout);
		fflush(stderr);

		/* time to create the node_active sub-process */
		pid_t fpid = fork();

		switch (fpid)
		{
			case -1:
			{
				log_error("Failed to fork the postgres supervisor process");
				return false;
			}

			case 0:
			{
				/* execv() the postgres binary directly, as a sub-process */
				(void) pg_ctl_postgres(pgSetup->pg_ctl,
									   pgSetup->pgdata,
									   pgSetup->pgport,
									   pgSetup->listen_addresses,

				                       /* do not open the service just yet */
									   false);

				/* unexpected */
				log_fatal("BUG: returned from service_keeper_runprogram()");
				exit(EXIT_CODE_INTERNAL_ERROR);
			}

			default:
			{
				/* wait until postgres crash recovery is done */
				for (;;)
				{
					int timeout = 30;

					if (pg_setup_wait_until_is_ready(pgSetup, timeout, LOG_INFO))
					{
						break;
					}
				}

				/* get Postgres current LSN after recovery, might be useful */
				PGSQL *pgsql = &(postgres->sqlClient);

				if (pgsql_get_postgres_metadata(pgsql,
												&pgSetup->is_in_recovery,
												postgres->pgsrSyncState,
												postgres->currentLSN,
												&(pgSetup->control)))
				{
					log_info("Postgres has finished crash recovery at LSN %s",
							 postgres->currentLSN);
				}
				else
				{
					log_error("Failed to get Postgres metadata, continuing");
				}


				/*
				 * Now stop Postgres by just killing our child process, and
				 * wait until the child process has finished with waitpid().
				 */
				int wpid;

				do {
					if (kill(fpid, SIGTERM) != 0)
					{
						log_error("Failed to send SIGTERM to "
								  "Postgres pid %d: %m", fpid);
						return false;
					}

					wpid = waitpid(fpid, &status, WNOHANG);

					if (wpid == -1)
					{
						log_warn("Failed to wait until Postgres is done: %m");
					}

					/* waitpid could be WIFSTOPPED, then try again */
				} while (!(WIFEXITED(status) || !WIFSIGNALED(status)));

				if (WIFEXITED(status) && WEXITSTATUS(status) == EXIT_CODE_QUIT)
				{
					return true;
				}
				else if (WIFEXITED(status))
				{
					int returnCode = WEXITSTATUS(status);

					log_warn("Postgres has finished crash recovery with "
							 "exit code %d",
							 returnCode);

					(void) pg_log_startup(pgSetup->pgdata, LOG_INFO);
				}
				else
				{
					log_error("BUG: can't make sense of waitpid() exit code");
					return false;
				}
			}
		}
	}

	return true;
}


/*
 * standby_promotion_advanced_timeline verifies that reaching a not-in-recovery
 * state genuinely came from a real Postgres promotion -- which always
 * allocates a new, strictly higher timeline and writes a pg_wal/<TLI>.history
 * file recording the switchpoint -- rather than from ordinary crash recovery
 * of a data directory whose standby.signal had already been removed.
 *
 * That second case is not hypothetical: a premature standby.signal removal
 * (or a restart racing one) can make Postgres boot as an ordinary,
 * non-standby server and complete plain crash recovery on its current
 * timeline -- reaching a not-in-recovery state without ever going through
 * the real promotion code path at all, and ending up stuck on its old
 * timeline, indistinguishable by number from a demoted former primary. See
 * standby_cleanup_as_primary's own comment for the specific sequence this
 * guards against.
 *
 * priorTLI is the timeline this node was on before this promotion attempt;
 * pass 0 when checking idempotently (no promotion was attempted in this
 * call, e.g. the "already not in recovery" early return below) to rely
 * solely on the on-disk history-file evidence.
 */
static bool
standby_promotion_advanced_timeline(LocalPostgresServer *postgres,
									uint32_t priorTLI)
{
	PGSQL *pgsql = &(postgres->sqlClient);
	PostgresSetup *pgSetup = &(postgres->postgresSetup);

	if (!pgsql_get_postgres_metadata(pgsql,
									 &(pgSetup->is_in_recovery),
									 postgres->pgsrSyncState,
									 postgres->currentLSN,
									 &(pgSetup->control)))
	{
		log_error("Failed to fetch Postgres metadata to verify promotion");
		return false;
	}

	uint32_t currentTLI = pgSetup->control.timeline_id;

	if (currentTLI <= 1)
	{
		log_error("Promotion could not be confirmed: still on timeline %d, "
				  "which is never reached by a genuine promotion",
				  currentTLI);
		return false;
	}

	if (priorTLI > 0 && currentTLI <= priorTLI)
	{
		log_error("Promotion did not advance the timeline: still on "
				  "timeline %d, same as before promoting",
				  currentTLI);
		return false;
	}

	IdentifySystem system = { 0 };

	if (!keeper_fetch_local_timeline_history(pgSetup, currentTLI, &system))
	{
		log_error("Failed to read local timeline history to verify promotion");
		return false;
	}

	/*
	 * A genuine promotion to currentTLI always writes a history file
	 * recording its parent timeline's switchpoint, so the parsed history has
	 * at least one ancestor entry plus the current tip (count > 1). A node
	 * that never really left its prior timeline only ever has the bare tip
	 * (count == 1, see keeper_fetch_local_timeline_history).
	 */
	if (system.timelines.count <= 1)
	{
		log_error("Promotion to timeline %d could not be confirmed: no "
				  "local history file records how this timeline started; "
				  "refusing to trust an unverified promotion",
				  currentTLI);
		return false;
	}

	log_info("Confirmed promotion to timeline %d", currentTLI);

	return true;
}


/*
 * standby_promote promotes a standby postgres server to primary.
 */
bool
standby_promote(LocalPostgresServer *postgres)
{
	PGSQL *pgsql = &(postgres->sqlClient);
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	bool inRecovery = false;

	log_trace("standby_promote");

	if (!pgsql_is_in_recovery(pgsql, &inRecovery))
	{
		log_error("Failed to promote standby: couldn't determine whether postgres "
				  "is in recovery mode");
		return false;
	}

	if (!inRecovery)
	{
		log_info("Skipping promotion: postgres is not in recovery mode");

		/*
		 * Ensure idempotency: if in the last run we managed to promote, but
		 * failed to checkpoint, we still need to checkpoint. But first make
		 * sure this really is a prior promotion and not the "reached
		 * not-in-recovery without ever really promoting" failure mode
		 * documented on standby_promotion_advanced_timeline.
		 */
		if (!standby_promotion_advanced_timeline(postgres, 0))
		{
			log_error("Refusing to proceed: postgres is not in recovery "
					  "mode, but this does not look like a genuine prior "
					  "promotion, see above for details");
			return false;
		}

		if (!pgsql_checkpoint(pgsql))
		{
			log_error("Failed to checkpoint after promotion");
			return false;
		}

		return true;
	}

	uint32_t priorTLI = pgSetup->control.timeline_id;

	/*
	 * When we were prepared by fast_forward (standby_fetch_missing_wal),
	 * targetLSN is our own application-level "caught up enough to promote"
	 * threshold (see ReplicationSource.pauseAtRecoveryTarget) rather than a
	 * Postgres recovery target -- this node just streams normally.
	 * Fast_forward itself already confirmed replay had reached that point
	 * once -- but every Postgres restart since then (and there can be
	 * several, e.g. the prepare_promotion / stop_replication transitions
	 * each reconfigure and restart Postgres for unrelated reasons) starts
	 * recovery over from the last checkpoint, which is not guaranteed to be
	 * at or past the target either. Re-verify it here, on whichever
	 * instance is actually about to receive the promote request, rather
	 * than trusting a check some earlier, possibly since-restarted instance
	 * made.
	 */
	if (!IS_EMPTY_STRING_BUFFER(postgres->replicationSource.targetLSN))
	{
		char currentLSN[PG_LSN_MAXLENGTH] = { 0 };
		bool hasReachedLSN = false;

		do {
			if (asked_to_stop || asked_to_stop_fast)
			{
				log_trace("standby_promote: signaled");
				pgsql_finish(pgsql);
				return false;
			}

			if (!pgsql_has_reached_target_lsn(pgsql,
											  postgres->replicationSource.targetLSN,
											  currentLSN,
											  &hasReachedLSN))
			{
				/* errors have already been logged */
				return false;
			}

			if (!hasReachedLSN)
			{
				log_info("Waiting for recovery to reach LSN %s before "
						 "promoting (currently at %s)",
						 postgres->replicationSource.targetLSN,
						 currentLSN);
				pg_usleep(AWAIT_PROMOTION_SLEEP_TIME_MS * 1000);
			}
		} while (!hasReachedLSN);
	}

	/* disconnect from PostgreSQL now */
	pgsql_finish(pgsql);

	/*
	 * The Postgres controller service (service_postgres_ctl.c, a separate
	 * process from this one) polls every 100ms and would otherwise
	 * interpret Postgres's own transient unavailability while ending
	 * recovery and switching timeline as "Postgres died", forcing a
	 * restart of its own right in the middle of the promotion -- see the
	 * same reasoning in standby_fetch_missing_wal. Tell it to stand down
	 * for the duration of this wait and hand control back once we're done
	 * either way.
	 */
	if (!keeper_set_postgres_state_unknown(&(postgres->expectedPgStatus.state),
										   postgres->expectedPgStatus.pgStatusPath))
	{
		log_error("Failed to signal the Postgres controller service to "
				  "stand down during promotion");
		return false;
	}

	log_info("Promoting postgres");

	if (!pg_ctl_promote(pgSetup->pg_ctl, pgSetup->pgdata))
	{
		log_error("Failed to promote standby: see pg_ctl promote errors above");
		return false;
	}

	do {
		log_info("Waiting for postgres to promote");
		pg_usleep(AWAIT_PROMOTION_SLEEP_TIME_MS * 1000);

		if (asked_to_stop || asked_to_stop_fast)
		{
			log_trace("standby_promote: signaled");
			pgsql_finish(pgsql);

			return false;
		}

		if (!pgsql_is_in_recovery(pgsql, &inRecovery))
		{
			log_error("Failed to determine whether postgres is in "
					  "recovery mode after promotion");
			return false;
		}
	} while (inRecovery);

	/* hand control back to the Postgres controller service */
	if (!keeper_set_postgres_state_running(&(postgres->expectedPgStatus.state),
										   postgres->expectedPgStatus.pgStatusPath))
	{
		log_error("Failed to signal the Postgres controller service to "
				  "resume supervising Postgres after promotion");
		return false;
	}

	if (!standby_promotion_advanced_timeline(postgres, priorTLI))
	{
		log_error("Failed to promote standby: reached a not-in-recovery "
				  "state without genuinely promoting, see above for details");
		return false;
	}

	/*
	 * It's necessary to do a checkpoint before allowing the old primary to
	 * rewind, since there can be a race condition in which pg_rewind detects
	 * no change in timeline in the pg_control file, but a checkpoint is
	 * already in progress causing the timelines to diverge before replication
	 * starts.
	 */
	if (!pgsql_checkpoint(pgsql))
	{
		log_error("Failed to checkpoint after promotion");
		return false;
	}

	/* cleanup our standby setup */
	if (!pg_cleanup_standby_mode(pgSetup->control.pg_control_version,
								 pgSetup->pg_ctl,
								 pgSetup->pgdata,
								 pgsql))
	{
		log_error("Failed to clean-up Postgres replication settings, "
				  "see above for details");
		return false;
	}

	/* disconnect from PostgreSQL now */
	pgsql_finish(pgsql);

	return true;
}


/*
 * check_postgresql_settings returns true when our minimal set of PostgreSQL
 * settings are correctly setup on the target server.
 */
bool
check_postgresql_settings(LocalPostgresServer *postgres, bool *settings_are_ok)
{
	PGSQL *pgsql = &(postgres->sqlClient);
	bool isCitusInstanceKind = IS_CITUS_INSTANCE_KIND(postgres->pgKind);

	bool result = pgsql_check_postgresql_settings(pgsql,
												  isCitusInstanceKind,
												  settings_are_ok);

	pgsql_finish(pgsql);
	return result;
}


/*
 * primary_standby_has_caught_up loops over a SQL query on the primary that
 * checks the current reported LSN from the standby's replication slot.
 */
bool
primary_standby_has_caught_up(LocalPostgresServer *postgres)
{
	PGSQL *pgsql = &(postgres->sqlClient);

	char standbyCurrentLSN[PG_LSN_MAXLENGTH] = { 0 };
	bool hasReachedLSN = false;

	/* ensure some WAL level traffic to move things forward */
	if (!pgsql_checkpoint(pgsql))
	{
		log_error("Failed to checkpoint before checking "
				  "if a standby has caught-up to LSN %s",
				  postgres->standbyTargetLSN);
		return false;
	}

	if (!pgsql_one_slot_has_reached_target_lsn(pgsql,
											   postgres->standbyTargetLSN,
											   standbyCurrentLSN,
											   &hasReachedLSN))
	{
		/* errors have already been logged */
		return false;
	}

	if (hasReachedLSN)
	{
		log_info("Standby reached LSN %s, thus advanced past LSN %s",
				 standbyCurrentLSN, postgres->standbyTargetLSN);

		/* cache invalidation */
		bzero((void *) postgres->standbyTargetLSN, PG_LSN_MAXLENGTH);

		return true;
	}
	else
	{
		log_info("Standby reached LSN %s, waiting for LSN %s",
				 standbyCurrentLSN, postgres->standbyTargetLSN);

		return false;
	}
}


/*
 * standby_follow_new_primary rewrites the replication setup to follow the new
 * primary after a failover.
 */
bool
standby_follow_new_primary(LocalPostgresServer *postgres)
{
	PGSQL *pgsql = &(postgres->sqlClient);
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	ReplicationSource *replicationSource = &(postgres->replicationSource);
	NodeAddress *primaryNode = &(replicationSource->primaryNode);

	log_info("Follow new primary node " NODE_FORMAT,
			 primaryNode->nodeId,
			 primaryNode->name,
			 primaryNode->host,
			 primaryNode->port);

	/* when we have a primary, only proceed if we can reach it */
	if (!IS_EMPTY_STRING_BUFFER(replicationSource->primaryNode.host))
	{
		if (!pgctl_identify_system(replicationSource))
		{
			log_error("Failed to establish a replication connection "
					  "to the new primary, see above for details");
			return false;
		}
	}

	/* cleanup our existing standby setup, including postgresql.auto.conf */
	if (!pg_cleanup_standby_mode(pgSetup->control.pg_control_version,
								 pgSetup->pg_ctl,
								 pgSetup->pgdata,
								 pgsql))
	{
		log_error("Failed to clean-up Postgres replication settings, "
				  "see above for details");
		return false;
	}

	/* we might be back from maintenance and find Postgres is not running */
	if (pg_is_running(pgSetup->pg_ctl, pgSetup->pgdata))
	{
		log_info("Stopping Postgres at \"%s\"", pgSetup->pgdata);

		if (!ensure_postgres_service_is_stopped(postgres))
		{
			log_error("Failed to stop Postgres at \"%s\"", pgSetup->pgdata);
			return false;
		}
	}

	if (!pg_setup_standby_mode(pgSetup->control.pg_control_version,
							   pgSetup->pgdata,
							   pgSetup->pg_ctl,
							   replicationSource))
	{
		log_error("Failed to setup Postgres as a standby");
		return false;
	}

	log_info("Restarting Postgres at \"%s\"", pgSetup->pgdata);

	if (!ensure_postgres_service_is_running(postgres))
	{
		log_error("Failed to restart Postgres after changing its "
				  "primary conninfo, see above for details");
		return false;
	}

	return true;
}


/*
 * standby_fetch_missing_wal sets up replication to fetch up to given
 * recovery_target_lsn (inclusive) with a recovery_target_action set to
 * 'promote' so that as soon as we get our WAL bytes we are promoted to being a
 * primary.
 */
bool
standby_fetch_missing_wal(LocalPostgresServer *postgres)
{
	PGSQL *pgsql = &(postgres->sqlClient);
	ReplicationSource *replicationSource = &(postgres->replicationSource);
	NodeAddress *upstreamNode = &(replicationSource->primaryNode);

	char currentLSN[PG_LSN_MAXLENGTH] = { 0 };
	bool hasReachedLSN = false;

	log_info("Fetching WAL from upstream node " NODE_FORMAT
			 "up to LSN %s",
			 upstreamNode->nodeId,
			 upstreamNode->name,
			 upstreamNode->host,
			 upstreamNode->port,
			 replicationSource->targetLSN);

	/* apply new replication source to fetch missing WAL bits */
	if (!standby_restart_with_current_replication_source(postgres))
	{
		log_error("Failed to setup replication "
				  "from upstream node " NODE_FORMAT
				  ", see above for details",
				  upstreamNode->nodeId,
				  upstreamNode->name,
				  upstreamNode->host,
				  upstreamNode->port);
	}

	/*
	 * This node's recovery configuration is deliberately left WITHOUT a
	 * recovery_target_lsn (see ReplicationSource.pauseAtRecoveryTarget):
	 * targetLSN here is a snapshot of another standby's current replay
	 * position, not necessarily a genuine WAL record boundary, and asking
	 * Postgres to enforce it as a hard recovery target can leave it waiting
	 * forever for a record that will never arrive. Instead this node just
	 * streams normally, and we decide for ourselves, by polling
	 * pg_last_wal_replay_lsn(), once replay has caught up to at least
	 * targetLSN -- which is all fast-forward ever needed. The eventual
	 * pg_ctl promote (issued later, by standby_promote) then completes
	 * recovery at wherever replay genuinely stands, which is always a valid
	 * position.
	 *
	 * The Postgres controller service (service_postgres_ctl.c, a separate
	 * process from this one) polls every 100ms and, as long as the expected
	 * status we just set via standby_restart_with_current_replication_source
	 * above is RUNNING, would otherwise interpret any transient
	 * unavailability during that wait as "Postgres died" and force a
	 * restart of its own. Tell it to stand down for the duration -- same
	 * mechanism postgres_maybe_do_crash_recovery uses -- and hand control
	 * back once we're done either way.
	 */
	if (!keeper_set_postgres_state_unknown(&(postgres->expectedPgStatus.state),
										   postgres->expectedPgStatus.pgStatusPath))
	{
		log_error("Failed to signal the Postgres controller service to "
				  "stand down during fast-forward");
		return false;
	}

	/*
	 * Now loop until replay has reached our targetLSN.
	 */
	while (!hasReachedLSN)
	{
		if (asked_to_stop || asked_to_stop_fast)
		{
			log_trace("standby_fetch_missing_wal_and_promote: signaled");
			break;
		}

		if (!pgsql_has_reached_target_lsn(pgsql,
										  replicationSource->targetLSN,
										  currentLSN,
										  &hasReachedLSN))
		{
			/* errors have already been logged */
			return false;
		}

		if (!hasReachedLSN)
		{
			log_info("Postgres recovery is at LSN %s, waiting for LSN %s",
					 currentLSN, replicationSource->targetLSN);
			pg_usleep(AWAIT_PROMOTION_SLEEP_TIME_MS * 1000);
		}
	}

	/* done with fast-forwarding, keep the value for node_active() call */
	strlcpy(postgres->currentLSN, currentLSN, PG_LSN_MAXLENGTH);

	/* we might have been interrupted before the end */
	if (!hasReachedLSN)
	{
		log_error("Fast-forward reached LSN %s, target LSN is %s",
				  postgres->currentLSN,
				  replicationSource->targetLSN);
		pgsql_finish(pgsql);
		return false;
	}

	/* hand control back to the Postgres controller service */
	if (!keeper_set_postgres_state_running(&(postgres->expectedPgStatus.state),
										   postgres->expectedPgStatus.pgStatusPath))
	{
		log_error("Failed to signal the Postgres controller service to "
				  "resume supervising Postgres after fast-forward");
		return false;
	}

	log_info("Fast-forward is done, now at LSN %s", postgres->currentLSN);

	/*
	 * It's necessary to do a checkpoint before allowing the old primary to
	 * rewind, since there can be a race condition in which pg_rewind detects
	 * no change in timeline in the pg_control file, but a checkpoint is
	 * already in progress causing the timelines to diverge before replication
	 * starts.
	 */
	if (!pgsql_checkpoint(pgsql))
	{
		log_error("Failed to checkpoint after fast-forward to LSN %s",
				  postgres->currentLSN);
		return false;
	}

	/* disconnect from PostgreSQL now */
	pgsql_finish(pgsql);

	return true;
}


/*
 * standby_restart_with_no_primary sets up recovery parameters without a
 * primary_conninfo, so as to force disconnect from the primary and still
 * remain a standby that can report its current LSN position, for instance.
 */
bool
standby_restart_with_current_replication_source(LocalPostgresServer *postgres)
{
	PGSQL *pgsql = &(postgres->sqlClient);
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	ReplicationSource *replicationSource = &(postgres->replicationSource);

	/* when we have a primary, only proceed if we can reach it */
	if (!IS_EMPTY_STRING_BUFFER(replicationSource->primaryNode.host))
	{
		if (!pgctl_identify_system(replicationSource))
		{
			log_error("Failed to establish a replication connection "
					  "to the primary node, see above for details");
			return false;
		}
	}

	/* cleanup our existing standby setup, including postgresql.auto.conf */
	if (!pg_cleanup_standby_mode(pgSetup->control.pg_control_version,
								 pgSetup->pg_ctl,
								 pgSetup->pgdata,
								 pgsql))
	{
		log_error("Failed to clean-up Postgres replication settings, "
				  "see above for details");
		return false;
	}

	log_info("Stopping Postgres at \"%s\"", pgSetup->pgdata);

	if (!ensure_postgres_service_is_stopped(postgres))
	{
		log_error("Failed to stop Postgres at \"%s\"", pgSetup->pgdata);
		return false;
	}

	if (!pg_setup_standby_mode(pgSetup->control.pg_control_version,
							   pgSetup->pgdata,
							   pgSetup->pg_ctl,
							   replicationSource))
	{
		log_error("Failed to setup Postgres as a standby, after rewind");
		return false;
	}

	log_info("Restarting Postgres at \"%s\"", pgSetup->pgdata);

	if (!ensure_postgres_service_is_running(postgres))
	{
		log_error("Failed to restart Postgres after changing its "
				  "primary conninfo, see above for details");
		return false;
	}

	return true;
}


/*
 * standby_cleanup_as_primary removes the standby setup (standby.signal,
 * primary_conninfo, ...) from the data directory.
 *
 * This is called from two different moments in the FSM, with two different
 * expectations of the currently-running Postgres process:
 *
 *  1. fast_forward -> prepare_promotion (fsm_citus_cleanup_and_resume_as_primary
 *     for Citus nodes only -- fsm_cleanup_as_primary, its non-Citus
 *     counterpart, deliberately does NOT call this function; see its own
 *     comment): Postgres is still running as an ordinary streaming standby,
 *     caught up to at least the fast-forward target LSN (see
 *     standby_fetch_missing_wal) but NOT promoted yet -- the actual pg_ctl
 *     promote only happens later, from standby_promote(). Restarting
 *     Postgres here, after standby.signal has been removed but before a
 *     real promotion took place, makes it boot as an ordinary (non-standby)
 *     server and complete plain crash recovery on its CURRENT timeline --
 *     reaching a not-in-recovery state without ever genuinely promoting,
 *     indistinguishable by timeline number from a demoted former primary.
 *     standby_promote()'s own standby_promotion_advanced_timeline check
 *     catches that case defensively, but this function itself only removes
 *     the on-disk standby setup and must NOT restart Postgres, leaving the
 *     running process untouched and ready for the FSM's later, explicit
 *     pg_ctl promote.
 *
 *  2. prepare_promotion -> stop_replication (fsm_promote_standby): called
 *     right after standby_promote() has genuinely promoted this node (new,
 *     strictly higher timeline, confirmed via standby_promotion_advanced_timeline).
 *     Here too we only need to remove the on-disk standby setup so that a
 *     later restart of this now-primary node doesn't accidentally pick stale
 *     replication configuration back up; the already-promoted, running
 *     process needs no restart of its own.
 */
bool
standby_cleanup_as_primary(LocalPostgresServer *postgres)
{
	PGSQL *pgsql = &(postgres->sqlClient);
	PostgresSetup *pgSetup = &(postgres->postgresSetup);

	log_info("Cleaning-up Postgres replication settings");

	if (!pg_cleanup_standby_mode(pgSetup->control.pg_control_version,
								 pgSetup->pg_ctl,
								 pgSetup->pgdata,
								 pgsql))
	{
		log_error("Failed to clean-up Postgres replication settings, "
				  "see above for details");
		return false;
	}

	return true;
}


/*
 * standby_verify_timeline_ancestry checks whether the local timeline is a
 * genuine ancestor of the upstream's current timeline, using the upstream's
 * own TIMELINE_HISTORY data (already fetched into
 * postgres->replicationSource.system.timelines by the pgctl_identify_system()
 * call that standby_check_timeline_with_upstream() makes before calling us).
 *
 * Unlike a bare timeline-number comparison, this can tell "genuine ancestor,
 * just behind" apart from "diverged, but the timeline number still happens to
 * be lower": it walks the upstream's linear timeline history (oldest ancestor
 * first, current tip last) looking for the entry whose tli matches our local
 * timeline, and confirms our local checkpoint LSN lies strictly before the
 * point where that timeline was superseded (entry.end). If our checkpoint is
 * past that point, we replayed WAL that the upstream's lineage never
 * produced: a genuine fork, not just lag.
 *
 * Sets *isAncestor to true when ancestry is confirmed (or trivially, when the
 * timelines already match), and to false both when a genuine divergence is
 * detected and when the local timeline doesn't appear in the upstream's
 * history at all (unrelated history); callers should treat both as "needs
 * pg_rewind", not "just keep retrying".
 *
 * Returns false when the local checkpoint LSN could not be determined. That
 * says nothing about the timelines: callers should retry rather than rewind.
 */
static bool
standby_verify_timeline_ancestry(LocalPostgresServer *postgres,
								 bool *isAncestor)
{
	ReplicationSource *replicationSource = &(postgres->replicationSource);
	NodeAddress *primaryNode = &(replicationSource->primaryNode);
	TimeLineHistory *timelines = &(replicationSource->system.timelines);

	uint32_t localTLI = postgres->postgresSetup.control.timeline_id;
	uint64_t localLSN = 0;

	/*
	 * pgsql_get_postgres_metadata() does not fetch the latest checkpoint
	 * LSN, only pg_controldata does. Read it into a copy of our setup, so
	 * that the timeline id our caller just fetched from the running server
	 * is left alone.
	 */
	PostgresSetup pgSetup = postgres->postgresSetup;
	bool missingPgdataIsOk = false;

	if (!pg_controldata(&pgSetup, missingPgdataIsOk))
	{
		log_error("Failed to read the local latest checkpoint LSN from "
				  "pg_controldata, see above for details");
		return false;
	}

	if (!parseLSN(pgSetup.control.latestCheckpointLSN, &localLSN))
	{
		log_error("Failed to parse local latest checkpoint LSN \"%s\"",
				  pgSetup.control.latestCheckpointLSN);
		return false;
	}

	for (int i = 0; i < timelines->count; i++)
	{
		TimeLineHistoryEntry *entry = &(timelines->history[i]);

		if (entry->tli != localTLI)
		{
			continue;
		}

		/* entry->end is InvalidXLogRecPtr (0) only for the current tip */
		*isAncestor =
			XLogRecPtrIsInvalid(entry->end) || localLSN < entry->end;

		if (!*isAncestor)
		{
			log_error("Local timeline %d diverges from upstream " NODE_FORMAT
					  ": local checkpoint is at %X/%X, but timeline %d was "
					  "superseded at %X/%X -- pg_rewind is required",
					  localTLI,
					  primaryNode->nodeId,
					  primaryNode->name,
					  primaryNode->host,
					  primaryNode->port,
					  (uint32) (localLSN >> 32),
					  (uint32) localLSN,
					  localTLI,
					  (uint32) (entry->end >> 32),
					  (uint32) entry->end);
		}

		return true;
	}

	log_error("Local timeline %d does not appear in the timeline history "
			  "reported by upstream " NODE_FORMAT,
			  localTLI,
			  primaryNode->nodeId,
			  primaryNode->name,
			  primaryNode->host,
			  primaryNode->port);

	*isAncestor = false;

	return true;
}


/*
 * standby_check_timeline_with_upstream returns true when the current timeline
 * on the local node (a standby) is the same as the timeline fetched on the
 * upstream node setup in its replicationSource.
 */
bool
standby_check_timeline_with_upstream(LocalPostgresServer *postgres)
{
	ReplicationSource *replicationSource = &(postgres->replicationSource);
	NodeAddress *primaryNode = &(replicationSource->primaryNode);

	/* fetch timeline information from the upstream node */
	if (!pgctl_identify_system(replicationSource))
	{
		log_error("Failed to establish a replication connection "
				  "to the new primary, see above for details");
		return false;
	}

	/* fetch most recent local metadata, including the timeline id. */
	if (!pgsql_get_postgres_metadata(&(postgres->sqlClient),
									 &(postgres->postgresSetup.is_in_recovery),
									 postgres->pgsrSyncState,
									 postgres->currentLSN,
									 &(postgres->postgresSetup.control)))
	{
		log_error("Failed to update the local Postgres metadata");
		return false;
	}

	uint32_t upstreamTimeline = replicationSource->system.timeline;
	uint32_t localTimeline = postgres->postgresSetup.control.timeline_id;

	/* we might not be connected to the primary yet */
	if (localTimeline == 0)
	{
		log_warn("Current received timeline is unknown, pg_autoctl will "
				 "retry this transition.");
		return false;
	}

	/*
	 * Streaming replication is supposed to be a clean history replay (no
	 * PITR shenanigans), so it is not normally expected that our local
	 * timeline would be ahead of the upstream's. When it happens (#683: this
	 * node was promoted, or otherwise advanced, outside of pg_autoctl's
	 * control, and is now being pointed at an upstream that never saw that
	 * promotion), there is no common-ancestor question to settle first the
	 * way there is when we're behind: we hold local WAL the upstream does
	 * not have, on a timeline it will never grow into, so no amount of
	 * waiting resolves it and pg_rewind is unconditionally required to
	 * reach a common history.
	 */
	if (upstreamTimeline < localTimeline)
	{
		log_warn("Local timeline %d is ahead of upstream " NODE_FORMAT
				 "'s timeline %d; rewinding to reach a common history",
				 localTimeline,
				 primaryNode->nodeId,
				 primaryNode->name,
				 primaryNode->host,
				 primaryNode->port,
				 upstreamTimeline);

		if (!primary_rewind_to_standby(postgres))
		{
			log_error("Failed to rewind after detecting that our local "
					  "timeline is ahead of the upstream, see above for "
					  "details");
			return false;
		}

		/* re-fetch local metadata: the rewind changed our timeline/LSN */
		if (!pgsql_get_postgres_metadata(&(postgres->sqlClient),
										 &(postgres->postgresSetup.is_in_recovery),
										 postgres->pgsrSyncState,
										 postgres->currentLSN,
										 &(postgres->postgresSetup.control)))
		{
			log_error("Failed to update the local Postgres metadata "
					  "after rewind");
			return false;
		}

		localTimeline = postgres->postgresSetup.control.timeline_id;

		log_info("Reached timeline %d after rewind, upstream node " NODE_FORMAT
				 " is at timeline %d",
				 localTimeline,
				 primaryNode->nodeId,
				 primaryNode->name,
				 primaryNode->host,
				 primaryNode->port,
				 upstreamTimeline);

		return upstreamTimeline == localTimeline;
	}
	else if (upstreamTimeline > localTimeline)
	{
		/*
		 * Being behind is normal while still catching up: most of the time
		 * our local timeline is a genuine ancestor of the upstream's, and we
		 * just haven't replayed our way to its tip yet. But it can also mean
		 * we've diverged onto a dead branch (see #683) -- in which case no
		 * amount of retrying will ever let us reach it through ordinary
		 * streaming replication. Tell the two apart using the upstream's own
		 * timeline history.
		 */
		bool isAncestor = false;

		if (!standby_verify_timeline_ancestry(postgres, &isAncestor))
		{
			log_warn("Failed to check whether local timeline %d is an "
					 "ancestor of the timeline of upstream node " NODE_FORMAT
					 ", pg_autoctl will retry this transition.",
					 localTimeline,
					 primaryNode->nodeId,
					 primaryNode->name,
					 primaryNode->host,
					 primaryNode->port);

			return false;
		}

		if (isAncestor)
		{
			log_warn("Current timeline on upstream node " NODE_FORMAT
					 " is %d, and current timeline on this standby node is "
					 "still %d",
					 primaryNode->nodeId,
					 primaryNode->name,
					 primaryNode->host,
					 primaryNode->port,
					 upstreamTimeline,
					 localTimeline);

			return false;
		}

		log_warn("Local timeline %d has diverged from upstream " NODE_FORMAT
				 "; rewinding to reach a common history",
				 localTimeline,
				 primaryNode->nodeId,
				 primaryNode->name,
				 primaryNode->host,
				 primaryNode->port);

		if (!primary_rewind_to_standby(postgres))
		{
			log_error("Failed to rewind after detecting a timeline "
					  "divergence, see above for details");
			return false;
		}

		/* re-fetch local metadata: the rewind changed our timeline/LSN */
		if (!pgsql_get_postgres_metadata(&(postgres->sqlClient),
										 &(postgres->postgresSetup.is_in_recovery),
										 postgres->pgsrSyncState,
										 postgres->currentLSN,
										 &(postgres->postgresSetup.control)))
		{
			log_error("Failed to update the local Postgres metadata "
					  "after rewind");
			return false;
		}

		localTimeline = postgres->postgresSetup.control.timeline_id;

		log_info("Reached timeline %d after rewind, upstream node " NODE_FORMAT
				 " is at timeline %d",
				 localTimeline,
				 primaryNode->nodeId,
				 primaryNode->name,
				 primaryNode->host,
				 primaryNode->port,
				 upstreamTimeline);

		return upstreamTimeline == localTimeline;
	}
	else if (upstreamTimeline == localTimeline)
	{
		/*
		 * Matching timeline numbers alone is not proof of a shared history:
		 * two nodes can each keep believing they're on timeline N when one
		 * of them never genuinely left it through a real promotion (see
		 * standby_promotion_advanced_timeline and the fast_forward race it
		 * guards against) while independently generating its own local WAL
		 * on that same numbered timeline. pg_rewind itself trusts a bare
		 * timeline-number match without checking further -- a known,
		 * documented limitation shared with Patroni's own rewind-decision
		 * code -- so this check doesn't rely on it alone either.
		 *
		 * What a genuine, unbroken standby can never do is get ahead of its
		 * own upstream in LSN terms while remaining on the exact same
		 * timeline: ordinary streaming replication only ever replays WAL
		 * the upstream produced. If our local position is past what the
		 * upstream reports as its own current position, we hold WAL bytes
		 * it never produced -- the same genuine divergence #683 handles for
		 * differing timeline numbers, just not expressed as one here.
		 */
		uint64_t upstreamLSN = 0;
		uint64_t localLSN = 0;

		if (!parseLSN(replicationSource->system.xlogpos, &upstreamLSN))
		{
			log_error("Failed to parse upstream node " NODE_FORMAT
					  "'s reported LSN \"%s\"",
					  primaryNode->nodeId,
					  primaryNode->name,
					  primaryNode->host,
					  primaryNode->port,
					  replicationSource->system.xlogpos);
			return false;
		}

		if (!parseLSN(postgres->currentLSN, &localLSN))
		{
			log_error("Failed to parse local current LSN \"%s\"",
					  postgres->currentLSN);
			return false;
		}

		if (localLSN > upstreamLSN)
		{
			log_warn("Local timeline %d matches upstream " NODE_FORMAT
					 "'s timeline, but local LSN %s is past upstream's "
					 "reported LSN %s; this is not reachable through "
					 "ordinary streaming replication, rewinding to reach a "
					 "common history",
					 localTimeline,
					 primaryNode->nodeId,
					 primaryNode->name,
					 primaryNode->host,
					 primaryNode->port,
					 postgres->currentLSN,
					 replicationSource->system.xlogpos);

			if (!primary_rewind_to_standby(postgres))
			{
				log_error("Failed to rewind after detecting a same-timeline "
						  "LSN divergence, see above for details");
				return false;
			}

			/* re-fetch local metadata: the rewind changed our timeline/LSN */
			if (!pgsql_get_postgres_metadata(&(postgres->sqlClient),
											 &(postgres->postgresSetup.is_in_recovery),
											 postgres->pgsrSyncState,
											 postgres->currentLSN,
											 &(postgres->postgresSetup.control)))
			{
				log_error("Failed to update the local Postgres metadata "
						  "after rewind");
				return false;
			}

			localTimeline = postgres->postgresSetup.control.timeline_id;

			log_info("Reached timeline %d after rewind, upstream node "
					 NODE_FORMAT " is at timeline %d",
					 localTimeline,
					 primaryNode->nodeId,
					 primaryNode->name,
					 primaryNode->host,
					 primaryNode->port,
					 upstreamTimeline);

			return upstreamTimeline == localTimeline;
		}

		log_info("Reached timeline %d, same as upstream node " NODE_FORMAT,
				 localTimeline,
				 primaryNode->nodeId,
				 primaryNode->name,
				 primaryNode->host,
				 primaryNode->port);
	}

	return upstreamTimeline == localTimeline;
}


/*
 * primary_start_analyze_after_promotion forks a child that runs
 * "vacuumdb --all --analyze-only" in the background, redirecting its output
 * to PGDATA/pg_analyze_after_promotion_tliN.log where N is the current
 * timeline ID.  One log file per promotion; they accumulate so that history
 * is not lost when the node is promoted again.  The parent returns immediately
 * so promotion is never delayed.  Returns false only when fork(2) itself
 * fails; a failure to exec is handled in the child.
 *
 * If a previous vacuumdb child from an earlier promotion is still running
 * when this is called, it is killed before the new one is started.
 */
bool
primary_start_analyze_after_promotion(LocalPostgresServer *postgres)
{
	PostgresSetup *pgSetup = &(postgres->postgresSetup);
	char vacuumdb_path[MAXPGPATH];
	char logpath[MAXPGPATH];
	char portStr[32];
	int logfd;
	pid_t pid;

	/* kill any previous vacuumdb child that is still in flight */
	if (postgres->analyzeAfterPromotionPid != 0)
	{
		log_info("Sending SIGTERM to previous ANALYZE process (pid %d) "
				 "before starting a new one",
				 postgres->analyzeAfterPromotionPid);
		(void) kill(postgres->analyzeAfterPromotionPid, SIGTERM);

		/* reap it so it doesn't become a zombie */
		(void) waitpid(postgres->analyzeAfterPromotionPid, NULL, 0);

		postgres->analyzeAfterPromotionPid = 0;
		postgres->analyzeAfterPromotionLogPath[0] = '\0';
	}

	path_in_same_directory(pgSetup->pg_ctl, "vacuumdb", vacuumdb_path);
	sformat(logpath, sizeof(logpath), "%s/pg_analyze_after_promotion_tli%u.log",
			pgSetup->pgdata, pgSetup->control.timeline_id);
	sformat(portStr, sizeof(portStr), "%d", pgSetup->pgport);

	/*
	 * Open the log file in the parent so that we can report the error here
	 * rather than losing it inside the child.  The child inherits the fd
	 * across fork() and execute_program() will dup2() it onto stdout/stderr
	 * before exec(), so there is no need for the child to open it again.
	 */
	logfd = open(logpath, FOPEN_FLAGS_W, 0600);

	if (logfd < 0)
	{
		log_error("Failed to open ANALYZE log file \"%s\": %m", logpath);
		return false;
	}

	char *args[] = {
		(char *) vacuumdb_path,
		"--all", "--analyze-only",
		"--verbose",
		"--no-password",
		"--host", pgSetup->pghost,
		"--port", portStr,
		"--username", pgSetup->username,
		NULL
	};

	Program prog = { 0 };

	initialize_program(&prog, args, false);
	prog.capture = false;
	prog.stdOutFd = logfd;
	prog.stdErrFd = logfd;

	/*
	 * We need the child to run in the background (non-blocking), so we fork
	 * here and call execute_program() in the child.  execute_program() does
	 * the dup2(logfd, STDOUT/STDERR) and execv() dance for us.
	 */
	fflush(stdout);
	fflush(stderr);

	pid = fork();

	if (pid < 0)
	{
		log_error("Failed to fork vacuumdb for ANALYZE after promotion: %m");
		close(logfd);
		free_program(&prog);
		return false;
	}

	if (pid == 0)
	{
		/* child: execute_program() dup2s logfd and execs vacuumdb */
		execute_program(&prog);

		/* execute_program() only returns on failure */
		_exit(EXIT_CODE_INTERNAL_ERROR);
	}

	/* parent: close our copy of the log fd (child has its own) */
	close(logfd);
	free_program(&prog);

	postgres->analyzeAfterPromotionPid = pid;
	postgres->analyzeAfterPromotionStartTime = (uint64_t) time(NULL);
	strlcpy(postgres->analyzeAfterPromotionLogPath, logpath, MAXPGPATH);

	log_info("Running ANALYZE on all databases after promotion "
			 "(pid %d, log: %s)", pid, logpath);

	return true;
}


/*
 * primary_check_analyze_completion is called each keeper tick.  When a
 * background vacuumdb child is running it reaps it with WNOHANG and logs the
 * outcome.  The check is a no-op when no child is in flight.
 */
void
primary_check_analyze_completion(LocalPostgresServer *postgres)
{
	if (postgres->analyzeAfterPromotionPid == 0)
	{
		return;
	}

	int status = 0;
	pid_t result = waitpid(postgres->analyzeAfterPromotionPid, &status, WNOHANG);

	if (result == 0)
	{
		/* child still running */
		return;
	}

	double elapsed =
		(double) (time(NULL) - (time_t) postgres->analyzeAfterPromotionStartTime);
	char elapsedStr[9] = { 0 };

	(void) IntervalToString(elapsed, elapsedStr, sizeof(elapsedStr));

	if (result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0)
	{
		log_info("ANALYZE completed on all databases after promotion in %s",
				 elapsedStr);
	}
	else
	{
		int exitCode = (result > 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;

		log_warn("ANALYZE after promotion failed (exit %d) after %s, "
				 "see %s",
				 exitCode,
				 elapsedStr,
				 postgres->analyzeAfterPromotionLogPath);
	}

	postgres->analyzeAfterPromotionPid = 0;
	postgres->analyzeAfterPromotionStartTime = 0;
	postgres->analyzeAfterPromotionLogPath[0] = '\0';
}
