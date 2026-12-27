/*
 * src/bin/pg_walserver/cli_ps.c
 *   See cli_ps.h.
 *
 *   Cross-process visibility mechanism: "pg_walserver ps" runs as a brand
 *   new process, entirely separate from any running "pg_walserver serve" --
 *   it cannot read receivewal.c's own in-process receivewalClusters/receivewalServices
 *   arrays, or accept_loop.c's own bootstrapChildren array, because those
 *   simply do not exist in this process's address space. Two mechanisms
 *   were considered:
 *
 *     - /proc scraping: every embedded receivewal worker child is exec()'d as
 *       "pg_walserver internal service pg-receivewal --cluster <key> ..."
 *       (receivewal.c), so its own cluster key IS recoverable from
 *       /proc/<pid>/cmdline by any process willing to walk /proc looking
 *       for it. This would work for the receivewal worker set alone.
 *
 *     - a small state file "serve" itself keeps current (ps_state.h),
 *       written from the exact same in-process data "ps" would otherwise
 *       have to reconstruct.
 *
 *   This file uses the state file (ws_ps_state_read(), ps_state.h), for
 *   two reasons documented in full in ps_state.h's own header comment:
 *   the one-shot bootstrap-backup job is a *plain* fork(), with no
 *   exec() and therefore no distinguishable /proc/<pid>/cmdline at all --
 *   /proc scraping cannot see it, only "serve"'s own in-process
 *   bootstrapChildren[] bookkeeping (accept_loop.c) knows the pid<->cluster
 *   mapping for it -- and restart counts/precise start times live in
 *   process_supervisor.h's own in-memory ring buffer, which has no /proc
 *   equivalent either. A state file "serve" already has every one of
 *   those answers to write is simpler, and strictly more complete, than
 *   mixing a /proc-based answer for one kind of child with an entirely
 *   different, file-based one for the other two.
 *
 *   Liveness: read_pidfile() (src/bin/common/pidfile.c) already performs a
 *   real kill(pid, 0) check and removes a stale pidfile -- reused as-is,
 *   both to decide whether "serve" itself is running at all, and (this
 *   file's own extra kill(pid, 0) calls) whether a specific receivewal worker/
 *   bootstrap pid the state file remembers is still actually alive: the
 *   state file is refreshed at most once a second (accept_loop.c's own
 *   refresh_ps_state()), so a pid it names could, in the narrow window
 *   since the last refresh, have already exited.
 *
 * Licensed under the PostgreSQL License.
 *
 */

#include <getopt.h>
#include <signal.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

#include "postgres_fe.h"

#include "commandline.h"

#include "cli_common.h"
#include "cli_ps.h"
#include "cli_root.h"
#include "file_utils.h"
#include "log.h"
#include "pidfile.h"
#include "ps_state.h"
#include "string_utils.h"
#include "system_utils.h"

static int cli_ps_getopt(int argc, char **argv);
static void cli_ps_command_run(int argc, char **argv);


/*
 * pg_walserver ps --pgdata <path>
 */

static char psPgdata[MAXPGPATH] = { 0 };

static struct option psLongOptions[] = {
	{ "json", no_argument, NULL, 'J' },
	{ "pgdata", required_argument, NULL, 'D' },
	{ NULL, 0, NULL, 0 }
};

CommandLine ps_command =
	make_command("ps",
				 "Show pg_walserver serve's own process-level status "
				 "(pid, receivewal workers, bootstrap jobs)",
				 "--pgdata <path> [--json]",
				 "  --pgdata  data directory (default: PGDATA)\n"
				 "  --json    output in JSON format\n",
				 cli_ps_getopt, cli_ps_command_run);


static void
ws_ps_print_json(pid_t servePid, const WsPsState *state, bool haveState)
{
	JSON_Value *js = json_value_init_object();
	JSON_Object *root = json_value_get_object(js);
	JSON_Value *jsWorkers = json_value_init_array();
	JSON_Value *jsBootstraps = json_value_init_array();

	json_object_set_boolean(root, "running", true);
	json_object_set_number(root, "pid", (int) servePid);
	ws_json_set_time(root, "started_at", haveState ? state->serveStartedAt : 0);

	for (int i = 0; haveState && i < state->receivewalWorkerCount; i++)
	{
		const WsPsReceivewalEntry *c = &state->receivewalWorkers[i];
		bool running = c->pid > 0 && kill(c->pid, 0) == 0;
		JSON_Value *jsItem = json_value_init_object();
		JSON_Object *item = json_value_get_object(jsItem);

		json_object_set_string(item, "cluster", c->clusterKey);
		json_object_set_number(item, "pid", (int) c->pid);
		json_object_set_boolean(item, "running", running);
		ws_json_set_time(item, "started_at", running ? c->startedAt : 0);
		json_object_set_number(item, "restarts", c->restarts);
		ws_json_set_string(item, "lsn", c->lsn);

		if (c->lsn[0] != '\0')
		{
			json_object_set_number(item, "timeline", c->lsnTimeline);
		}
		else
		{
			json_object_set_null(item, "timeline");
		}

		ws_json_set_time(item, "lsn_observed_at", c->lsnObservedAt);
		json_array_append_value(json_value_get_array(jsWorkers), jsItem);
	}

	for (int i = 0; haveState && i < state->bootstrapCount; i++)
	{
		const WsPsBootstrapEntry *b = &state->bootstraps[i];
		bool running = b->pid > 0 && kill(b->pid, 0) == 0;
		JSON_Value *jsItem = json_value_init_object();
		JSON_Object *item = json_value_get_object(jsItem);

		json_object_set_string(item, "cluster", b->clusterKey);
		json_object_set_number(item, "pid", (int) b->pid);
		json_object_set_boolean(item, "running", running);
		ws_json_set_time(item, "started_at", running ? b->startedAt : 0);
		json_array_append_value(json_value_get_array(jsBootstraps), jsItem);
	}

	json_object_set_value(root, "receivewal_workers", jsWorkers);
	json_object_set_value(root, "bootstraps", jsBootstraps);
	ws_print_json(js);
}


/*
 * ws_ps_report prints "serve"'s own process-level status for --pgdata.
 * Returns true (having printed a clean "not running" message, never an
 * error) when no "serve" is currently running for this --pgdata at all;
 * false only on a genuine problem (e.g. no --pgdata given).
 */
bool
ws_ps_report(const char *pgdata)
{
	if (pgdata == NULL || pgdata[0] == '\0')
	{
		log_error("--pgdata is required (or set the PGDATA environment "
				  "variable)");
		return false;
	}

	char pidfilePath[MAXPGPATH] = { 0 };

	sformat(pidfilePath, sizeof(pidfilePath), "%s/pg_walserver.pid", pgdata);

	pid_t servePid = 0;

	if (!read_pidfile(pidfilePath, &servePid))
	{
		if (wsOutputJSON)
		{
			JSON_Value *js = json_value_init_object();

			json_object_set_boolean(json_value_get_object(js), "running", false);
			ws_print_json(js);
			return true;
		}

		fformat(stdout, "pg_walserver is not running (no pidfile at \"%s\")\n",
				pidfilePath);
		return true;
	}

	WsPsState state = { 0 };
	bool haveState = ws_ps_state_read(pgdata, &state);

	if (wsOutputJSON)
	{
		ws_ps_print_json(servePid, &state, haveState);
		return true;
	}

	char serveUptime[32] = { 0 };

	format_elapsed_time(haveState ? state.serveStartedAt : 0, serveUptime,
						sizeof(serveUptime));

	int childCount = haveState ? (state.receivewalWorkerCount + state.bootstrapCount) : 0;

	fformat(stdout, "pg_walserver(%d) running, uptime %s\n",
			(int) servePid, serveUptime);

	if (childCount == 0)
	{
		return true;
	}

	int printed = 0;

	for (int i = 0; i < state.receivewalWorkerCount; i++)
	{
		const WsPsReceivewalEntry *c = &state.receivewalWorkers[i];
		bool running = c->pid > 0 && kill(c->pid, 0) == 0;
		char uptime[32] = { 0 };
		bool isLast = (++printed == childCount);

		format_elapsed_time(running ? c->startedAt : 0, uptime, sizeof(uptime));

		char lsnStr[64] = { 0 };

		if (c->lsn[0] != '\0')
		{
			long age = (long) (time(NULL) - c->lsnObservedAt);

			if (age < 0)
			{
				age = 0;
			}

			sformat(lsnStr, sizeof(lsnStr), ", lsn %s (timeline %u, %lds ago)",
					c->lsn, c->lsnTimeline, age);
		}

		fformat(stdout, "%s receivewal(%d) %s, %s, uptime %s, restarts %d%s\n",
				isLast ? "`--" : "|--",
				(int) c->pid, c->clusterKey,
				running ? "running" : "stopped", uptime, c->restarts, lsnStr);
	}

	for (int i = 0; i < state.bootstrapCount; i++)
	{
		const WsPsBootstrapEntry *b = &state.bootstraps[i];
		bool running = b->pid > 0 && kill(b->pid, 0) == 0;
		char uptime[32] = { 0 };
		bool isLast = (++printed == childCount);

		format_elapsed_time(running ? b->startedAt : 0, uptime, sizeof(uptime));

		fformat(stdout, "%s bootstrap(%d) %s, %s, uptime %s\n",
				isLast ? "`--" : "|--",
				(int) b->pid, b->clusterKey,
				running ? "running" : "done", uptime);
	}

	return true;
}


/*
 * cli_ps_getopt parses "pg_walserver ps"'s own flags into the
 * file-scope statics above.
 */
static int
cli_ps_getopt(int argc, char **argv)
{
	optind = 0;
	ws_prefill_pgdata_from_env(psPgdata);

	wsOutputJSON = false;

	int c;

	while ((c = getopt_long(argc, argv, "D:J", psLongOptions, NULL)) != -1)
	{
		switch (c)
		{
			case 'D':
			{
				strlcpy(psPgdata, optarg, sizeof(psPgdata));
				break;
			}

			case 'J':
			{
				wsOutputJSON = true;
				break;
			}

			default:
			{
				commandline_print_usage(&ws_root, stderr);
				exit(1);
			}
		}
	}

	return optind;
}


/*
 * cli_ps_command_run runs "pg_walserver ps" against the options cli_ps_getopt
 * parsed above, then exit()s with its own result.
 */
static void
cli_ps_command_run(int argc, char **argv)
{
	(void) argc;
	(void) argv;

	exit(ws_ps_report(psPgdata) ? 0 : 1);
}
