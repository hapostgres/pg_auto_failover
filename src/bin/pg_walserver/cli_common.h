/*
 * src/bin/pg_walserver/cli_common.h
 *   Tiny CLI plumbing shared by nearly every pg_walserver sub-command's own
 *   getopt callback -- currently just ws_prefill_pgdata_from_env(), see
 *   cli_common.c's own header comment.
 *
 * Licensed under the PostgreSQL License.
 *
 */

#ifndef WS_CLI_COMMON_H
#define WS_CLI_COMMON_H

#include <stdbool.h>
#include <time.h>

#include "parson.h"

/* set by --json / -J on the listing commands */
extern bool wsOutputJSON;

void ws_prefill_pgdata_from_env(char *pgdata);
void ws_print_json(JSON_Value *js);
void ws_json_set_string(JSON_Object *object, const char *name, const char *value);
void ws_json_set_time(JSON_Object *object, const char *name, time_t t);

#endif /* WS_CLI_COMMON_H */
