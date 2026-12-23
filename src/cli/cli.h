/*
 * cli.h — command-line helpers: tool arguments, per-tool help, exit status, version
 * and the persistent `config` store.
 */
#ifndef CBM_CLI_H
#define CBM_CLI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ── Version ──────────────────────────────────────────────────── */

/* Set the version string (called from main). */
void cbm_cli_set_version(const char *ver);

/* Get the version string. */
const char *cbm_cli_get_version(void);

/* ── CLI tool arguments (flags / --args-file / --help) ────────── */

/* Top-level `cli --help` text printed by run_cli() in src/main.c. */
#define CBM_CLI_USAGE                                                                         \
    "Usage: codebase-memory-mcp cli [--quiet] [--progress] [--verbose] [--json] <tool_name> " \
    "[json_args]\n"                                                                           \
    "  --quiet     Show errors only; cannot combine with --progress or outer --verbose\n"     \
    "  --progress  Show lifecycle progress even when stderr is redirected\n"                  \
    "  --verbose   Include informational logs (preserves CBM_LOG_LEVEL=debug)\n"              \
    "  --json      Print the raw MCP result envelope\n"                                       \
    "  Tools that accept format support --format tree|json (default: tree).\n"                \
    "  --format json prints payload JSON; outer --json prints the full MCP envelope.\n"

/* Convert `--flag value` / `--flag=value` / bare-boolean `--flag` arguments for
 * a tool into a JSON arguments object string, using the tool's input_schema to
 * type values (string/integer/boolean) and to collect repeated flags into
 * array-typed properties. kebab-case flags map to snake_case keys
 * (--repo-path -> repo_path). A bare `--` ends flag parsing. On error returns
 * NULL and, if err_out is non-NULL, sets *err_out to a heap message the caller
 * must free. Caller frees the returned JSON string. */
char *cbm_cli_build_args_json(const char *tool_name, int argc, char **argv, char **err_out);

/* What a descriptor is, as far as the stdin argument gate cares. */
typedef enum {
    CBM_CLI_STDIN_TERMINAL = 0, /* interactive: nothing piped to read */
    CBM_CLI_STDIN_FILE = 1,     /* regular file (`< args.json`): always reaches EOF */
    CBM_CLI_STDIN_STREAM = 2,   /* pipe, socket, device: EOF only when the writer closes */
} cbm_cli_stdin_kind_t;

/* Classify an open descriptor: terminal (isatty), regular file (fstat), else stream. */
cbm_cli_stdin_kind_t cbm_cli_stdin_kind(int fd);

/* Decide whether `cli <tool>` may take its JSON arguments from stdin, given
 * that no --args-file, raw-JSON positional and no --flag form was supplied.
 * Never from a terminal, never for a tool whose input_schema declares no
 * properties. A regular file is read for any tool that takes arguments; a
 * stream only for a tool with a REQUIRED argument. A tool callable without
 * arguments (list_projects) is complete with `{}`, and an inherited stream
 * nobody closes would block that read forever (#1359). */
bool cbm_cli_args_from_stdin_allowed(const char *tool_name, cbm_cli_stdin_kind_t stdin_kind);

/* Print per-tool help (usage + the tool's flags with type/description/required)
 * derived from its input_schema, to stdout. Returns 0 if the tool is known,
 * non-zero (and prints nothing) if it is not. */
int cbm_cli_print_tool_help(const char *tool_name);

/* Inspect a raw MCP tool-result envelope. Returns true only when the root
 * object carries the exact boolean field `isError: true`; malformed JSON,
 * strings, and nested lookalikes are not tool errors. */
bool cbm_cli_mcp_result_is_error(const char *result);

/* ── Index exit contract ──────────────────────────────────────────
 *
 * A freshness gate must not have to read anyone's account of itself: it reads
 * the process status. `index_repository` therefore grades its own outcome.
 *
 *   0   indexed, quality at or above the thresholds
 *   1   hard failure (pipeline fell over inside a reachable repository)
 *   10  indexed, but below a quality threshold — a graph that exists and lies
 *       about how much of the tree it covers is worse than no graph
 *   11  target unavailable: repo_path is absent, unreadable, or not a directory
 *
 * 1 keeps its historical meaning so existing `|| fail` scripts are unaffected;
 * 10 and 11 are new and carve out cases that used to return 0 and 1.
 *
 * STABLE CONTRACT: these four values are public. CI pipelines branch on them,
 * so they are never renumbered or reused for another outcome. 2 is
 * deliberately not a verdict: shells and CI tooling read 2 as a usage error, so
 * a verdict on 2 could not be told apart from a mistyped command line.
 *
 * The contract is opt-in: it applies only when CBM_GATE is set to a non-empty
 * value other than "0". Without it the CLI exits exactly as before, so a
 * caller that never asked for grading never sees a new code.
 *
 * Thresholds, both overridable by environment:
 *   CBM_GATE_MAX_UNUSABLE     (default 0)   absolute count of unparsable files
 *   CBM_GATE_MAX_PARTIAL_PCT  (default 10)  parse_partial_count / files_indexed
 * A threshold set to a negative value disables that check.
 *
 * The two numbers differ on purpose and must not be collapsed into one: a file
 * that did not parse at all is a defect and gets no tolerance, while partial
 * parsing marks constructs this grammar does not cover — a property of language
 * support, not of index quality, and normal at a few percent in a large tree.
 * A gate its own repository cannot pass gets switched off, which protects
 * nothing. */
enum {
    CBM_CLI_EXIT_OK = 0,
    CBM_CLI_EXIT_FAILURE = 1,
    CBM_CLI_EXIT_QUALITY = 10,
    CBM_CLI_EXIT_TARGET = 11,
};

/* Grade an index_repository result envelope. `base_status` is what the
 * ordinary isError mapping already produced; it is preserved unless the
 * payload justifies a more specific code. Unparsable payloads change
 * nothing — silence is never upgraded into a verdict. */
int cbm_cli_index_exit_status(const char *result, int base_status);

/* ── Config store (persistent key-value, backed by _config.db) ── */

typedef struct cbm_config cbm_config_t;

/* Open the config store in the given cache directory.
 * Creates _config.db if it doesn't exist. Returns NULL on error. */
cbm_config_t *cbm_config_open(const char *cache_dir);

/* Close the config store. */
void cbm_config_close(cbm_config_t *cfg);

/* Get a config value. Returns default_val if key not found. The result is a
 * per-thread buffer, overwritten by the next call on that thread. */
const char *cbm_config_get(cbm_config_t *cfg, const char *key, const char *default_val);

/* Get a config value as bool. "true"/"1"/"on" → true, "false"/"0"/"off" → false,
 * anything else → default_val. */
bool cbm_config_get_bool(cbm_config_t *cfg, const char *key, bool default_val);

/* Get a config value as int. Returns default_val if not found or invalid. */
int cbm_config_get_int(cbm_config_t *cfg, const char *key, int default_val);

/* Set a config value. Returns 0 on success. */
int cbm_config_set(cbm_config_t *cfg, const char *key, const char *value);

/* Delete a config key. Returns 0 on success. */
int cbm_config_delete(cbm_config_t *cfg, const char *key);

/* Well-known config keys */
#define CBM_CONFIG_AUTO_INDEX "auto_index"
#define CBM_CONFIG_AUTO_INDEX_LIMIT "auto_index_limit"
#define CBM_CONFIG_AUTO_UPDATE "auto_update"
#define CBM_CONFIG_AUTO_WATCH "auto_watch"
#define CBM_CONFIG_WATCH_NON_GIT "watch_non_git"
#define CBM_CONFIG_IGNORE_WORKTREES "ignore_worktrees"

/* config: get/set/list/reset runtime config values. */
int cbm_cmd_config(int argc, char **argv);

#endif /* CBM_CLI_H */
