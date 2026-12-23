/*
 * cli.c — command-line helpers: tool arguments, per-tool help, exit status, version
 * and the persistent `config` store.
 */
#include "cli/cli.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/platform.h"
#include "foundation/str_util.h"
#include "mcp/mcp.h" // cbm_mcp_tool_input_schema — CLI flag parser + per-tool --help

#include <sqlite3.h>
#include <yyjson/yyjson.h>

#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum {
    CLI_BUF_512 = 512,
    CLI_BUF_256 = 256,
    CLI_BUF_4K = 4096,
    CLI_SKIP_ONE = 1,
    CLI_PAIR_LEN = 2,
    CLI_ERR = -1,
    CLI_OK = 0,
    CLI_TRUE = 1,
    CLI_STRTOL_BASE = 10, /* decimal base for strtol */
    SQL_NUL_TERM = -1,    /* sqlite3 length = -1 means NUL-terminated */
    SQL_PARAM_1 = 1,      /* sqlite3_bind parameter index 1 */
    SQL_PARAM_2 = 2,      /* sqlite3_bind parameter index 2 */
    MIN_ARGC_CMD = 3,     /* minimum argc for a subcommand with key and value */
    MIN_ARGC_GET = 2,     /* minimum argc for a subcommand with key */
};

/* ── Exit status ──────────────────────────────────────────────── */

bool cbm_cli_mcp_result_is_error(const char *result) {
    if (!result) {
        return false;
    }
    yyjson_doc *document = yyjson_read(result, strlen(result), 0);
    yyjson_val *root = document ? yyjson_doc_get_root(document) : NULL;
    yyjson_val *error = yyjson_is_obj(root) ? yyjson_obj_get(root, "isError") : NULL;
    bool is_error = yyjson_is_bool(error) && yyjson_get_bool(error);
    yyjson_doc_free(document);
    return is_error;
}

/* One override, parsed strictly: a typo must not silently disable a gate, so
 * anything that is not a whole number falls back to the documented default.
 * cbm_env_long is the project's strict reader for exactly this case: it
 * refuses empty text, blanks, trailing junk and values too large for a long
 * (strtol would clamp those to LONG_MAX, a ceiling no run can exceed), and it
 * reads the Windows environment the same way every other setting does. */
static long cli_gate_threshold(const char *name, long fallback) {
    long value = 0;
    return cbm_env_long(name, &value) ? value : fallback;
}

/* The contract is opt-in. Unset, empty, or "0" leaves the historical 0/1
 * status untouched, so no existing caller sees a new code until it asks. */
static bool cli_gate_enabled(void) {
    const char *raw = getenv("CBM_GATE");
    return raw && raw[0] && strcmp(raw, "0") != 0;
}

int cbm_cli_index_exit_status(const char *result, int base_status) {
    if (!result || !cli_gate_enabled()) {
        return base_status;
    }
    yyjson_doc *envelope = yyjson_read(result, strlen(result), 0);
    if (!envelope) {
        return base_status;
    }
    yyjson_val *root = yyjson_doc_get_root(envelope);
    yyjson_val *content = yyjson_is_obj(root) ? yyjson_obj_get(root, "content") : NULL;
    yyjson_val *first = yyjson_is_arr(content) ? yyjson_arr_get_first(content) : NULL;
    const char *text = first ? yyjson_get_str(yyjson_obj_get(first, "text")) : NULL;

    int status = base_status;
    yyjson_doc *payload = text ? yyjson_read(text, strlen(text), 0) : NULL;
    yyjson_val *proot = payload ? yyjson_doc_get_root(payload) : NULL;
    if (yyjson_is_obj(proot)) {
        const char *state = yyjson_get_str(yyjson_obj_get(proot, "status"));
        const char *reason = yyjson_get_str(yyjson_obj_get(proot, "reason"));
        if (state && strcmp(state, "error") == 0) {
            status = (reason && strcmp(reason, "target_unavailable") == 0)
                         ? CBM_CLI_EXIT_TARGET
                         : (base_status != CBM_CLI_EXIT_OK ? base_status : CBM_CLI_EXIT_FAILURE);
        } else if (base_status == CBM_CLI_EXIT_OK) {
            long unusable = (long)yyjson_get_int(yyjson_obj_get(proot, "parse_unusable_count"));
            long partial = (long)yyjson_get_int(yyjson_obj_get(proot, "parse_partial_count"));
            long files = (long)yyjson_get_int(yyjson_obj_get(proot, "files_indexed"));
            long max_unusable = cli_gate_threshold("CBM_GATE_MAX_UNUSABLE", 0);
            long max_partial_pct = cli_gate_threshold("CBM_GATE_MAX_PARTIAL_PCT", 10);
            /* "degraded" means the published graph could not be opened or
             * counted — a quality failure by any reading, so it joins the two
             * parse thresholds. */
            bool degraded = strcmp(state ? state : "", "degraded") == 0;
            bool too_many_unusable = max_unusable >= 0 && unusable > max_unusable;
            /* Integer arithmetic on purpose: a percentage compared through a
             * double would make the threshold depend on rounding. */
            bool too_many_partial =
                max_partial_pct >= 0 && files > 0 && partial * 100 > max_partial_pct * files;
            if (degraded || too_many_unusable || too_many_partial) {
                status = CBM_CLI_EXIT_QUALITY;
            }
        }
    }
    if (payload) {
        yyjson_doc_free(payload);
    }
    yyjson_doc_free(envelope);
    return status;
}

/* ── Version ──────────────────────────────────────────────────── */

static const char *cli_version = "dev";

void cbm_cli_set_version(const char *ver) {
    if (ver) {
        cli_version = ver;
    }
}

const char *cbm_cli_get_version(void) {
    return cli_version;
}

/* ── Config store (persistent key-value in _config.db) ─────────── */

struct cbm_config {
    sqlite3 *db;
};

/* A commit holds _config.db's lock for milliseconds, so its release is an event
 * that always comes; the bound only catches a wedged holder. Each busy wait is
 * logged once (SQLite restarts the attempt count for every lock attempt). */
enum { CONFIG_BUSY_TIMEOUT_MS = 3000, CONFIG_BUSY_STEP_MS = 10 };

static int config_busy_wait(void *context, int attempts) {
    (void)context;
    if (attempts == 0) {
        cbm_log_warn("config_db.busy_wait", "action", "waiting for a settings writer");
    }
    if ((long long)attempts * CONFIG_BUSY_STEP_MS >= CONFIG_BUSY_TIMEOUT_MS) {
        return 0;
    }
    sqlite3_sleep(CONFIG_BUSY_STEP_MS);
    return 1;
}

cbm_config_t *cbm_config_open(const char *cache_dir) {
    if (!cache_dir) {
        return NULL;
    }

    char dbpath[4096];
    int dbpath_length = snprintf(dbpath, sizeof(dbpath), "%s/" CBM_CONFIG_DB_FILENAME, cache_dir);
    if (dbpath_length < 0 || (size_t)dbpath_length >= sizeof(dbpath)) {
        return NULL;
    }

    /* Ensure directory exists */
    (void)cbm_mkdir_p(cache_dir, 0750);

    char file_api_path[sizeof(dbpath) + 8];
    sqlite3 *db = NULL;
    if (!cbm_path_for_file_api(dbpath, file_api_path, sizeof(file_api_path)) ||
        sqlite3_open_v2(file_api_path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) !=
            SQLITE_OK) {
        if (db) {
            sqlite3_close(db);
        }
        return NULL;
    }
    /* Another process mid-commit is waited out. */
    sqlite3_busy_handler(db, config_busy_wait, NULL);

    /* Create table if not exists */
    const char *sql = "CREATE TABLE IF NOT EXISTS config (key TEXT PRIMARY KEY, value TEXT)";
    char *err_msg = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &err_msg) != SQLITE_OK) {
        sqlite3_free(err_msg);
        sqlite3_close(db);
        return NULL;
    }

    cbm_config_t *cfg = calloc(CBM_ALLOC_ONE, sizeof(*cfg));
    if (!cfg) {
        sqlite3_close(db);
        return NULL;
    }
    cfg->db = db;
    return cfg;
}

void cbm_config_close(cbm_config_t *cfg) {
    if (!cfg) {
        return;
    }
    if (cfg->db) {
        sqlite3_close(cfg->db);
    }
    free(cfg);
}

const char *cbm_config_get(cbm_config_t *cfg, const char *key, const char *default_val) {
    static CBM_TLS char result_buf[CLI_BUF_4K];
    if (!cfg || !key) {
        return default_val;
    }

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(cfg->db, "SELECT value FROM config WHERE key = ?", SQL_NUL_TERM, &stmt,
                           NULL) != SQLITE_OK) {
        return default_val;
    }
    sqlite3_bind_text(stmt, SQL_PARAM_1, key, SQL_NUL_TERM, SQLITE_TRANSIENT);

    const char *result = default_val;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *val = (const char *)sqlite3_column_text(stmt, 0);
        if (val) {
            snprintf(result_buf, sizeof(result_buf), "%s", val);
            result = result_buf;
        }
    }
    sqlite3_finalize(stmt);
    return result;
}

bool cbm_config_get_bool(cbm_config_t *cfg, const char *key, bool default_val) {
    const char *val = cbm_config_get(cfg, key, NULL);
    if (!val) {
        return default_val;
    }
    if (strcmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcmp(val, "on") == 0) {
        return true;
    }
    if (strcmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcmp(val, "off") == 0) {
        return false;
    }
    return default_val;
}

int cbm_config_get_int(cbm_config_t *cfg, const char *key, int default_val) {
    const char *val = cbm_config_get(cfg, key, NULL);
    if (!val) {
        return default_val;
    }
    char *endptr;
    long v = strtol(val, &endptr, CLI_STRTOL_BASE);
    if (endptr == val || *endptr != '\0') {
        return default_val;
    }
    return (int)v;
}

int cbm_config_set(cbm_config_t *cfg, const char *key, const char *value) {
    if (!cfg || !key || !value) {
        return CLI_ERR;
    }

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(cfg->db, "INSERT OR REPLACE INTO config (key, value) VALUES (?, ?)",
                           SQL_NUL_TERM, &stmt, NULL) != SQLITE_OK) {
        return CLI_ERR;
    }
    sqlite3_bind_text(stmt, SQL_PARAM_1, key, SQL_NUL_TERM, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, SQL_PARAM_2, value, SQL_NUL_TERM, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt) == SQLITE_DONE ? 0 : CLI_ERR;
    sqlite3_finalize(stmt);
    return rc;
}

int cbm_config_delete(cbm_config_t *cfg, const char *key) {
    if (!cfg || !key) {
        return CLI_ERR;
    }

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(cfg->db, "DELETE FROM config WHERE key = ?", SQL_NUL_TERM, &stmt,
                           NULL) != SQLITE_OK) {
        return CLI_ERR;
    }
    sqlite3_bind_text(stmt, SQL_PARAM_1, key, SQL_NUL_TERM, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt) == SQLITE_DONE ? 0 : CLI_ERR;
    sqlite3_finalize(stmt);
    return rc;
}

/* ── Config CLI subcommand ────────────────────────────────────── */

/* THE config-key table. list, get, help, and key validation all read this one
 * definition, so a key cannot exist with different defaults in different
 * subcommands again: `config list` used to print stored-or-DEFAULT while
 * `config get` printed stored-or-EMPTY — every unset key (and every typo'd
 * key, at exit 0) "got" an empty string, indistinguishable from a real value
 * (#1522). The defaults here mirror the runtime readers' fallbacks
 * (cbm_config_get_bool/int call sites); keep them in sync. */
typedef struct {
    const char *key;
    const char *default_value;
    const char *help;
} config_key_def_t;

static const config_key_def_t CONFIG_KEYS[] = {
    {CBM_CONFIG_AUTO_INDEX, "false", "Enable auto-indexing on MCP session start"},
    {CBM_CONFIG_AUTO_INDEX_LIMIT, "50000", "Max files for auto-indexing new projects"},
    {CBM_CONFIG_AUTO_UPDATE, "true",
     "Bring the index of C and C++ up to date before a question is answered"},
    {CBM_CONFIG_AUTO_WATCH, "false",
     "Watch session projects in a background thread and re-index on git changes"},
    {CBM_CONFIG_WATCH_NON_GIT, "false",
     "With auto_watch, also poll non-git project roots (file-tree scan)"},
    {CBM_CONFIG_IGNORE_WORKTREES, "false", "Skip linked git worktrees when indexing automatically"},
};

static const config_key_def_t *config_key_lookup(const char *key) {
    for (size_t i = 0; key && i < sizeof(CONFIG_KEYS) / sizeof(CONFIG_KEYS[0]); i++) {
        if (strcmp(CONFIG_KEYS[i].key, key) == 0) {
            return &CONFIG_KEYS[i];
        }
    }
    return NULL;
}

static void config_print_unknown_key(const char *key) {
    (void)fprintf(stderr, "error: unknown config key: %s\nKnown keys:", key ? key : "");
    for (size_t i = 0; i < sizeof(CONFIG_KEYS) / sizeof(CONFIG_KEYS[0]); i++) {
        (void)fprintf(stderr, " %s", CONFIG_KEYS[i].key);
    }
    (void)fprintf(stderr, "\n");
}

int cbm_cmd_config(int argc, char **argv) {
    if (argc == 0 || !argv || strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0) {
        printf("Usage: codebase-memory-mcp config <command> [args]\n\n");
        printf("Commands:\n");
        printf("  list             Show all config values\n");
        printf("  get <key>        Get a config value\n");
        printf("  set <key> <val>  Set a config value\n");
        printf("  reset <key>      Reset a key to default\n\n");
        printf("Config keys:\n");
        for (size_t i = 0; i < sizeof(CONFIG_KEYS) / sizeof(CONFIG_KEYS[0]); i++) {
            printf("  %-25s  default=%-10s  %s\n", CONFIG_KEYS[i].key, CONFIG_KEYS[i].default_value,
                   CONFIG_KEYS[i].help);
        }
        return 0;
    }

    const char *cache_dir = cbm_resolve_cache_dir();
    if (!cache_dir) {
        (void)fprintf(stderr, "error: cannot resolve the cache directory (set CBM_CACHE_DIR or "
                              "USERPROFILE)\n");
        return CLI_TRUE;
    }

    cbm_config_t *cfg = cbm_config_open(cache_dir);
    if (!cfg) {
        (void)fprintf(stderr, "error: cannot open config database\n");
        return CLI_TRUE;
    }

    int rc = 0;
    if (strcmp(argv[0], "list") == 0 || strcmp(argv[0], "ls") == 0) {
        printf("Configuration:\n");
        for (size_t i = 0; i < sizeof(CONFIG_KEYS) / sizeof(CONFIG_KEYS[0]); i++) {
            printf("  %-25s = %-10s\n", CONFIG_KEYS[i].key,
                   cbm_config_get(cfg, CONFIG_KEYS[i].key, CONFIG_KEYS[i].default_value));
        }
    } else if (strcmp(argv[0], "get") == 0) {
        if (argc < MIN_ARGC_GET) {
            (void)fprintf(stderr, "Usage: config get <key>\n");
            rc = CLI_TRUE;
        } else {
            const config_key_def_t *def = config_key_lookup(argv[CLI_SKIP_ONE]);
            if (!def) {
                config_print_unknown_key(argv[CLI_SKIP_ONE]);
                rc = CLI_TRUE;
            } else {
                /* Stored value or the key's real default — the same fallback
                 * the runtime readers use. `""` here was #1522's bug 2: every
                 * unset key read as empty with exit 0. */
                printf("%s\n", cbm_config_get(cfg, def->key, def->default_value));
            }
        }
    } else if (strcmp(argv[0], "set") == 0) {
        if (argc < MIN_ARGC_CMD) {
            (void)fprintf(stderr, "Usage: config set <key> <value>\n");
            rc = CLI_TRUE;
        } else if (!config_key_lookup(argv[CLI_SKIP_ONE])) {
            config_print_unknown_key(argv[CLI_SKIP_ONE]);
            rc = CLI_TRUE;
        } else if (cbm_config_set(cfg, argv[CLI_SKIP_ONE], argv[CLI_PAIR_LEN]) == 0) {
            printf("%s = %s\n", argv[CLI_SKIP_ONE], argv[CLI_PAIR_LEN]);
        } else {
            (void)fprintf(stderr, "error: failed to set %s\n", argv[CLI_SKIP_ONE]);
            rc = CLI_TRUE;
        }
    } else if (strcmp(argv[0], "reset") == 0) {
        if (argc < MIN_ARGC_GET) {
            (void)fprintf(stderr, "Usage: config reset <key>\n");
            rc = CLI_TRUE;
        } else if (!config_key_lookup(argv[CLI_SKIP_ONE])) {
            config_print_unknown_key(argv[CLI_SKIP_ONE]);
            rc = CLI_TRUE;
        } else {
            cbm_config_delete(cfg, argv[CLI_SKIP_ONE]);
            printf("%s reset to default\n", argv[CLI_SKIP_ONE]);
        }
    } else {
        (void)fprintf(stderr, "Unknown config command: %s\n", argv[0]);
        rc = CLI_TRUE;
    }

    cbm_config_close(cfg);
    return rc;
}

/* ── CLI tool arguments (flags / --args-file / --help) ────────────── */

/* Flag-name normalization: kebab-case CLI flags map to snake_case JSON keys
 * (--name-pattern -> name_pattern). In-place; buffer is NUL-terminated. */
static void cli_kebab_to_snake(char *s) {
    for (; *s; s++) {
        if (*s == '-') {
            *s = '_';
        }
    }
}

/* snake_case JSON key -> kebab-case flag name (for --help display). In-place. */
static void cli_snake_to_kebab(char *s) {
    for (; *s; s++) {
        if (*s == '_') {
            *s = '-';
        }
    }
}

/* Heap-format a one-argument error message for *err_out. Caller frees. */
static char *cli_heap_msgf(const char *fmt, const char *arg) {
    char buf[CLI_BUF_512];
    snprintf(buf, sizeof(buf), fmt, arg);
    return cbm_strdup(buf);
}

/* Levenshtein distance for near-miss flag suggestions (two-row DP; inputs
 * are schema property names, well under the buffer sizes used here). */
static int cli_edit_distance(const char *a, const char *b) {
    enum { CLI_ED_MAX = 128 };
    size_t la = strlen(a);
    size_t lb = strlen(b);
    if (la >= CLI_ED_MAX || lb >= CLI_ED_MAX) {
        return CLI_ED_MAX;
    }
    int prev[CLI_ED_MAX + 1];
    int cur[CLI_ED_MAX + 1];
    for (size_t j = 0; j <= lb; j++) {
        prev[j] = (int)j;
    }
    for (size_t i = 1; i <= la; i++) {
        cur[0] = (int)i;
        for (size_t j = 1; j <= lb; j++) {
            int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            int del = prev[j] + 1;
            int ins = cur[j - 1] + 1;
            int sub = prev[j - 1] + cost;
            int m = del < ins ? del : ins;
            cur[j] = m < sub ? m : sub;
        }
        memcpy(prev, cur, (lb + 1) * sizeof(int));
    }
    return prev[lb];
}

/* Closest schema property to `key` for a "did you mean" suggestion, or NULL
 * when nothing is plausibly near (distance > half the key length, min 2). */
static const char *cli_closest_prop(yyjson_val *props, const char *key) {
    const char *best = NULL;
    int best_d = 0;
    size_t idx;
    size_t max;
    yyjson_val *k;
    yyjson_val *v;
    yyjson_obj_foreach(props, idx, max, k, v) {
        const char *name = yyjson_get_str(k);
        if (!name) {
            continue;
        }
        int d = cli_edit_distance(key, name);
        if (!best || d < best_d) {
            best = name;
            best_d = d;
        }
    }
    int limit = (int)(strlen(key) / 2);
    if (limit < 2) {
        limit = 2;
    }
    return (best && best_d <= limit) ? best : NULL;
}

/* True if the schema's required[] array contains `key`. */
static bool cli_schema_required_has(yyjson_val *required, const char *key) {
    if (!required || !yyjson_is_arr(required)) {
        return false;
    }
    size_t idx;
    size_t max;
    yyjson_val *v;
    yyjson_arr_foreach(required, idx, max, v) {
        if (yyjson_is_str(v) && strcmp(yyjson_get_str(v), key) == 0) {
            return true;
        }
    }
    return false;
}

/* Look up a property's JSON-schema "type" string (string/integer/number/
 * boolean/array). Returns NULL when the schema or property is unknown — the
 * caller then treats the value as a plain string. */
static const char *cli_schema_type(yyjson_val *props, const char *key) {
    if (!props || !yyjson_is_obj(props)) {
        return NULL;
    }
    yyjson_val *p = yyjson_obj_get(props, key);
    if (!p || !yyjson_is_obj(p)) {
        return NULL;
    }
    yyjson_val *t = yyjson_obj_get(p, "type");
    return (t && yyjson_is_str(t)) ? yyjson_get_str(t) : NULL;
}

/* Append a typed value to the output object under `key`. For array-typed
 * properties, repeated flags accumulate into a single JSON array. */
static void cli_add_typed(yyjson_mut_doc *out, yyjson_mut_val *obj, const char *key,
                          const char *type, const char *value, bool have_value) {
    if (type && strcmp(type, "array") == 0) {
        yyjson_mut_val *arr = yyjson_mut_obj_get(obj, key);
        if (!arr || !yyjson_mut_is_arr(arr)) {
            arr = yyjson_mut_arr(out);
            yyjson_mut_obj_add(obj, yyjson_mut_strcpy(out, key), arr);
        }
        /* The help prints `--paths <array>`, and a caller who writes the
         * array literally — `--paths '["lib","t"]'` — used to get ONE element
         * holding that literal text (2026-09-16 probe: check_index_coverage
         * reported the fake path `["lib","t"]`). A value that parses as a JSON
         * array contributes its elements; anything else is one element. */
        if (have_value && value && value[0] == '[') {
            yyjson_doc *lit = yyjson_read(value, strlen(value), 0);
            yyjson_val *lit_root = lit ? yyjson_doc_get_root(lit) : NULL;
            if (lit_root && yyjson_is_arr(lit_root)) {
                size_t idx;
                size_t max;
                yyjson_val *elem;
                yyjson_arr_foreach(lit_root, idx, max, elem) {
                    if (yyjson_is_str(elem)) {
                        yyjson_mut_arr_add_strcpy(out, arr, yyjson_get_str(elem));
                    } else {
                        yyjson_mut_arr_add_val(arr, yyjson_val_mut_copy(out, elem));
                    }
                }
                yyjson_doc_free(lit);
                return;
            }
            if (lit) {
                yyjson_doc_free(lit);
            }
        }
        yyjson_mut_arr_add_strcpy(out, arr, have_value ? value : "");
        return;
    }

    yyjson_mut_val *vv;
    if (type && strcmp(type, "boolean") == 0) {
        bool b = !have_value || strcmp(value, "true") == 0 || strcmp(value, "1") == 0 ||
                 strcmp(value, "yes") == 0;
        vv = yyjson_mut_bool(out, b);
    } else if (type && strcmp(type, "integer") == 0) {
        char *endp = NULL;
        const char *v = have_value ? value : "";
        long n = strtol(v, &endp, CLI_STRTOL_BASE);
        vv = (endp && endp != v && *endp == '\0') ? yyjson_mut_int(out, (int64_t)n)
                                                  : yyjson_mut_strcpy(out, v);
    } else if (type && strcmp(type, "number") == 0) {
        char *endp = NULL;
        const char *v = have_value ? value : "";
        double d = strtod(v, &endp);
        vv = (endp && endp != v && *endp == '\0') ? yyjson_mut_real(out, d)
                                                  : yyjson_mut_strcpy(out, v);
    } else {
        /* string or unknown type */
        vv = yyjson_mut_strcpy(out, have_value ? value : "");
    }
    yyjson_mut_obj_add(obj, yyjson_mut_strcpy(out, key), vv);
}

cbm_cli_stdin_kind_t cbm_cli_stdin_kind(int fd) {
    bool terminal = _isatty(fd) != 0;
    if (terminal) {
        return CBM_CLI_STDIN_TERMINAL;
    }
    struct stat state;
    if (fstat(fd, &state) == 0 && S_ISREG(state.st_mode)) {
        return CBM_CLI_STDIN_FILE;
    }
    return CBM_CLI_STDIN_STREAM;
}

/* Schema→decision core of the stdin gate, split out so every schema shape
 * stays TESTED whatever the shipped tool table holds.
 *   no properties   -> never: stdin cannot carry anything the tool accepts.
 *   optional only   -> a regular file only. The bare call is already complete
 *                      with `{}`, so blocking on a stream for optional extras
 *                      is the #1359 deadlock again — #1181 gave list_projects
 *                      paging properties and re-opened exactly that hang for
 *                      every caller that leaves an inherited pipe open (ssh,
 *                      Node spawn). A `< args.json` file always reaches EOF.
 *   any required    -> file or stream: the bare call cannot succeed anyway, so
 *                      the documented `echo '<json>' | cli <tool>` channel is
 *                      the only way this invocation can carry its arguments. */
static bool cli_stdin_allowed_for_schema(const char *schema_str, cbm_cli_stdin_kind_t stdin_kind) {
    if (stdin_kind == CBM_CLI_STDIN_TERMINAL) {
        return false;
    }
    yyjson_doc *schema_doc = yyjson_read(schema_str, strlen(schema_str), 0);
    if (!schema_doc) {
        /* The schemas are compile-time constants, so a parse failure means a
         * malformed literal rather than caller input. Keep the documented stdin
         * channel rather than silently narrowing it on a schema we could not
         * read — the gate must only ever fire on positive evidence about the
         * tool's arguments. */
        return true;
    }
    yyjson_val *root = yyjson_doc_get_root(schema_doc);
    yyjson_val *props = yyjson_obj_get(root, "properties");
    yyjson_val *required = yyjson_obj_get(root, "required");
    bool accepts_arguments = props && yyjson_is_obj(props) && yyjson_obj_size(props) > 0;
    bool requires_arguments = required && yyjson_is_arr(required) && yyjson_arr_size(required) > 0;
    yyjson_doc_free(schema_doc);
    if (!accepts_arguments) {
        return false;
    }
    return requires_arguments || stdin_kind == CBM_CLI_STDIN_FILE;
}

bool cbm_cli_args_from_stdin_allowed(const char *tool_name, cbm_cli_stdin_kind_t stdin_kind) {
    /* An interactive run has nothing piped to read: consulting the terminal
     * would just sit waiting for the user to type JSON. Unchanged by #1359 —
     * this is why the hang was only ever reachable from automation. */
    if (stdin_kind == CBM_CLI_STDIN_TERMINAL) {
        return false;
    }

    /* WHY the schema gate (#1359): a non-interactive stdin used to be accepted
     * as piped arguments unconditionally, and cli_slurp_stream reads to EOF. An
     * ordinary non-interactive caller never sends that EOF — Node's
     * child_process.spawn defaults to stdio:['pipe','pipe','pipe'] and the
     * parent must call child.stdin.end() explicitly, which almost nobody does
     * for a command they are not writing to. fd 0 then stays open with no
     * writer and the read never returns; the reporter's shell script was still
     * parked in fread(0) fourteen minutes later. A call that is complete
     * without arguments must therefore never wait on such a stream: see
     * cli_stdin_allowed_for_schema for which schemas that covers. */
    const char *schema_str = cbm_mcp_tool_input_schema(tool_name);
    if (!schema_str) {
        /* Unknown tool: dispatch rejects it by name and no stdin content can
         * change that verdict, so do not block for input we would discard. */
        return false;
    }

    return cli_stdin_allowed_for_schema(schema_str, stdin_kind);
}

char *cbm_cli_build_args_json(const char *tool_name, int argc, char **argv, char **err_out) {
    if (err_out) {
        *err_out = NULL;
    }

    /* The tool's input_schema (may be NULL for an unknown tool — then every
     * value is treated as a string). Static lifetime; do not free. */
    const char *schema_str = cbm_mcp_tool_input_schema(tool_name);
    yyjson_doc *schema_doc = NULL;
    yyjson_val *props = NULL;
    if (schema_str) {
        schema_doc = yyjson_read(schema_str, strlen(schema_str), 0);
        if (schema_doc) {
            props = yyjson_obj_get(yyjson_doc_get_root(schema_doc), "properties");
        }
    }

    yyjson_mut_doc *out = yyjson_mut_doc_new(NULL);
    if (!out) {
        if (schema_doc) {
            yyjson_doc_free(schema_doc);
        }
        return NULL;
    }
    yyjson_mut_val *obj = yyjson_mut_obj(out);
    yyjson_mut_doc_set_root(out, obj);

    bool ok = true;
    for (int i = 0; i < argc && ok; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            break; /* end of flag parsing */
        }
        if (strncmp(arg, "--", CLI_PAIR_LEN) != 0) {
            if (err_out) {
                *err_out = cli_heap_msgf("unexpected argument '%s' (expected --flag value)", arg);
            }
            ok = false;
            break;
        }

        const char *body = arg + CLI_PAIR_LEN; /* skip leading "--" */
        const char *eq = strchr(body, '=');
        char key[CLI_BUF_256];
        const char *value = NULL;
        bool have_value = false;

        if (eq) {
            /* --key=value : split on the FIRST '='; value may contain '='/spaces. */
            size_t klen = (size_t)(eq - body);
            if (klen >= sizeof(key)) {
                klen = sizeof(key) - CLI_SKIP_ONE;
            }
            memcpy(key, body, klen);
            key[klen] = '\0';
            value = eq + CLI_SKIP_ONE;
            have_value = true;
        } else {
            snprintf(key, sizeof(key), "%s", body);
            /* Consume the next token as the value unless it is itself a flag
             * (then this is a bare boolean/string flag). */
            if (i + CLI_SKIP_ONE < argc &&
                strncmp(argv[i + CLI_SKIP_ONE], "--", CLI_PAIR_LEN) != 0) {
                value = argv[i + CLI_SKIP_ONE];
                have_value = true;
                i++;
            }
        }

        cli_kebab_to_snake(key);
        const char *type = cli_schema_type(props, key);

        /* Unknown flag for a known tool: reject loudly (#997). Silently
         * typing it as a string ships it as an ignored JSON arg — the
         * server applies its default and the caller gets silently-wrong
         * output (e.g. `trace_path --max-depth 1` traced at depth 3). */
        if (props && !type) {
            char kebab_key[CLI_BUF_256];
            snprintf(kebab_key, sizeof(kebab_key), "%s", key);
            cli_snake_to_kebab(kebab_key);
            const char *close = cli_closest_prop(props, key);
            char suggestion[CLI_BUF_256] = "";
            if (close) {
                char close_kebab[CLI_BUF_256];
                snprintf(close_kebab, sizeof(close_kebab), "%s", close);
                cli_snake_to_kebab(close_kebab);
                snprintf(suggestion, sizeof(suggestion), " (did you mean --%s?)", close_kebab);
            }
            if (err_out) {
                char buf[CLI_BUF_512];
                snprintf(buf, sizeof(buf),
                         "unknown flag --%s for this tool%s — run 'cli %s --help' for the "
                         "supported flags",
                         kebab_key, suggestion, tool_name);
                *err_out = cbm_strdup(buf);
            }
            ok = false;
            break;
        }

        if (type && strcmp(type, "array") == 0 && !have_value) {
            if (err_out) {
                *err_out = cli_heap_msgf("flag --%s requires a value", key);
            }
            ok = false;
            break;
        }

        cli_add_typed(out, obj, key, type, value, have_value);
    }

    char *result = NULL;
    if (ok) {
        size_t len = 0;
        result = yyjson_mut_write(out, 0, &len); /* malloc'd; caller frees */
    }

    yyjson_mut_doc_free(out);
    if (schema_doc) {
        yyjson_doc_free(schema_doc);
    }
    return result;
}

static void cli_print_schema_value(const yyjson_val *value) {
    if (yyjson_is_str(value)) {
        fputs(yyjson_get_str(value), stdout);
        return;
    }
    char *json = yyjson_val_write(value, 0, NULL);
    if (json) {
        fputs(json, stdout);
        free(json);
    }
}

int cbm_cli_print_tool_help(const char *tool_name) {
    const char *schema_str = cbm_mcp_tool_input_schema(tool_name);
    if (!schema_str) {
        return CLI_ERR;
    }

    yyjson_doc *doc = yyjson_read(schema_str, strlen(schema_str), 0);
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    yyjson_val *props = root ? yyjson_obj_get(root, "properties") : NULL;
    yyjson_val *required = root ? yyjson_obj_get(root, "required") : NULL;

    printf("Usage:\n");
    printf("  codebase-memory-mcp cli %s --flag value [--flag2 value2 ...]\n", tool_name);
    printf("  codebase-memory-mcp cli %s --args-file <path-to-json>\n", tool_name);
    printf("  echo '<json>' | codebase-memory-mcp cli %s\n", tool_name);
    printf("  codebase-memory-mcp cli %s '<raw-json-args>'\n", tool_name);

    printf("\nFlags:\n");
    if (props && yyjson_is_obj(props)) {
        yyjson_obj_iter iter;
        yyjson_obj_iter_init(props, &iter);
        yyjson_val *pkey;
        while ((pkey = yyjson_obj_iter_next(&iter)) != NULL) {
            yyjson_val *pval = yyjson_obj_iter_get_val(pkey);
            const char *name = yyjson_get_str(pkey);
            if (!name) {
                continue;
            }
            const char *type = "string";
            const char *desc = "";
            yyjson_val *choices = NULL;
            yyjson_val *default_value = NULL;
            if (yyjson_is_obj(pval)) {
                yyjson_val *t = yyjson_obj_get(pval, "type");
                if (t && yyjson_is_str(t)) {
                    type = yyjson_get_str(t);
                }
                yyjson_val *d = yyjson_obj_get(pval, "description");
                if (d && yyjson_is_str(d)) {
                    desc = yyjson_get_str(d);
                }
                choices = yyjson_obj_get(pval, "enum");
                default_value = yyjson_obj_get(pval, "default");
            }
            char flag[CLI_BUF_256];
            snprintf(flag, sizeof(flag), "%s", name);
            cli_snake_to_kebab(flag);
            bool req = cli_schema_required_has(required, name);
            printf("  --%s <", flag);
            if (choices && yyjson_is_arr(choices) && yyjson_arr_size(choices) > 0) {
                size_t idx;
                size_t max;
                yyjson_val *choice;
                yyjson_arr_foreach(choices, idx, max, choice) {
                    if (idx > 0) {
                        fputc('|', stdout);
                    }
                    cli_print_schema_value(choice);
                }
            } else {
                fputs(type, stdout);
            }
            fputc('>', stdout);
            if (req) {
                fputs(" [required]", stdout);
            }
            if (default_value) {
                fputs(" [default: ", stdout);
                cli_print_schema_value(default_value);
                fputc(']', stdout);
            }
            if (desc[0]) {
                printf("  %s", desc);
            }
            printf("\n");
        }
    }

    if (doc) {
        yyjson_doc_free(doc);
    }
    return CLI_OK;
}
