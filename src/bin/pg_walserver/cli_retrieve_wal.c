/*
 * src/bin/pg_walserver/cli_retrieve_wal.c
 *   See cli_retrieve_wal.h.
 *
 * Licensed under the PostgreSQL License.
 *
 */

#include "postgres_fe.h"

#include "commandline.h"

#include "cli_retrieve_wal.h"
#include "cli_root.h"
#include "defaults.h"
#include "fetch_client.h"
#include "log.h"

static int cli_retrieve_wal_getopt(int argc, char **argv);
static void cli_retrieve_wal_command_run(int argc, char **argv);


/*
 * pg_walserver retrieve-wal <filename> <destination-path>
 *                       --cluster <name> --host <host> [--port <port>]
 *                       [--user <name>] [--sslmode <mode>]
 */

static WsWalServerTarget retrieveTarget = { 0 };

CommandLine retrieve_wal_command =
	make_command("retrieve-wal",
				 "Fetch one WAL/.backup file from a pg_walserver cluster "
				 "(restore_command)",
				 "<filename> <destination-path> --cluster <name> --host <host> "
				 "[--port <port>] [--user <name>] [--sslmode <mode>]",
				 "  --cluster  cluster to restore from\n"
				 "  --host     pg_walserver host\n"
				 "  --port     pg_walserver port (default: 6543)\n"
				 "  --user     role name (default: "
				 PG_AUTOCTL_REPLICA_USERNAME
				 ")\n"
				 "  --sslmode  libpq sslmode (default: prefer)\n",
				 cli_retrieve_wal_getopt, cli_retrieve_wal_command_run);


/*
 * ws_retrieve_fetch_file connects to target (pg_walserver itself, never a
 * Postgres primary -- see this file's own header comment for why it
 * doesn't reuse cli_upstream.c) and fetches filename into outputPath via
 * fetch_client.c's own ws_fetch_file_client(), which does
 * the actual FETCH_FILE round trip and the same-directory-temp-file-plus-
 * rename dance that keeps a killed/interrupted restore from leaving a
 * partial file at outputPath. Returns true on success, false with an
 * error already logged (by ws_fetch_file_client() itself) on any failure,
 * including the ordinary "not found" case restore_command hits at the end
 * of recovery -- this function does not try to tell that apart from any
 * other failure, exactly matching PostgreSQL's own restore_command
 * contract of "nonzero means try the next thing" either way.
 */
bool
ws_retrieve_fetch_file(const WsWalServerTarget *target,
					   const char *filename, const char *outputPath)
{
	return ws_fetch_file_client(target->host, target->port, target->user,
								target->cluster, target->sslmode,
								"pg_walserver_retrieve_wal",
								filename, outputPath) == 0;
}


/*
 * cli_retrieve_wal_getopt parses retrieve-wal's flags (--cluster/--host/--port/
 * --user/--sslmode), the same shape and defaults cli_archive_getopt() above
 * uses -- both call the one shared cli_wal_target_getopt() (cli_wal_target.c).
 */
static int
cli_retrieve_wal_getopt(int argc, char **argv)
{
	return cli_wal_target_getopt(argc, argv, &retrieveTarget);
}


/*
 * cli_retrieve_wal_command_run reads the two positional arguments a Postgres
 * restore_command is invoked with -- %f (the bare filename recovery wants
 * next) then %p (the local path it must be written to), the reverse order
 * of archive_command's own %p/%f (see cli_archive_command_run() above) --
 * left in argv once cli_retrieve_wal_getopt() has consumed every flag, then
 * runs ws_retrieve_fetch_file(). Exit code matches PostgreSQL's own
 * restore_command contract exactly: 0 with the file written on success, 1
 * on any failure (including the ordinary "not found" case at the end of
 * recovery), so PostgreSQL decides what to do next the same way it always
 * does.
 */
static void
cli_retrieve_wal_command_run(int argc, char **argv)
{
	if (argc != 2)
	{
		log_fatal("retrieve-wal requires exactly two arguments: <filename> "
				  "<destination-path> (the \"%%f\" and \"%%p\" a Postgres "
				  "restore_command is invoked with)");
		commandline_print_usage(&ws_root, stderr);
		exit(1);
	}

	if (retrieveTarget.cluster[0] == '\0' || retrieveTarget.host[0] == '\0')
	{
		log_fatal("retrieve-wal requires --cluster and --host");
		exit(1);
	}

	exit(ws_retrieve_fetch_file(&retrieveTarget, argv[0], argv[1]) ? 0 : 1);
}
