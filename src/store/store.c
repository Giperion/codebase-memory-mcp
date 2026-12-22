/*
 * store.c — SQLite graph store implementation.
 *
 * Implements the opaque cbm_store_t handle with prepared statement caching,
 * schema initialization, and all CRUD operations for nodes, edges, projects,
 * file hashes, search and BFS traversal.
 */

// for ISO timestamp

#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include "foundation/constants.h"
#include "foundation/hash_table.h"
#include "foundation/mem_core.h"

enum {
    ST_COL_1 = 1,
    ST_COL_2 = 2,
    ST_COL_3 = 3,
    ST_COL_4 = 4,
    ST_COL_5 = 5,
    ST_COL_6 = 6,
    ST_COL_7 = 7,
    ST_COL_8 = 8,
    ST_COL_9 = 9,
    ST_COL_10 = 10,
    ST_BUF_16 = 16,
    ST_BUF_64 = 64,
    /* #1083: warn when a PASSIVE checkpoint sees a WAL this large (frames) but
     * can't reset it — ~1 GiB at a 4 KiB page, far past the healthy ~1000-frame
     * autocheckpoint, so it only fires under genuine starvation. */
    ST_WAL_STARVE_WARN_FRAMES = 262144,
    /* file: URI for the immutable read-only fallback. A path is at most
     * CBM_SZ_1K; percent-encoding can triple it, plus the "file://" prefix,
     * the "?immutable=1" suffix and a leading '/'. */
    ST_QUERY_URI_MAX = 3 * 1024 + 64,
    ST_GROWTH = 2,
    ST_INIT_CAP_8 = 8,
    ST_INIT_CAP_16 = 16,
    ST_SQL_BUF = 8192,
    ST_MAX_ROW_CHECK = 5,
    ST_GLOB_MIN_LEN = 3,
    ST_GLOB_SKIP = 2,
    ST_SEARCH_MAX_BINDS = 48,   /* LIKE pre-filters + anchored-name range bounds add binds */
    ST_LIKE_POOL_MAX = 12,      /* max malloc'd LIKE strings alive during one search */
    ST_LIKE_HINT_MAX = 2,       /* max LIKE hints extracted per regex pattern */
    ST_NAME_RANGE_PREFIX = 64,  /* longest anchored name prefix seeked on */
    ST_NAME_RANGE_LETTERS = 3,  /* case-insensitive: letters expanded into case variants */
    ST_NAME_RANGE_MAX = 8,      /* 2^ST_NAME_RANGE_LETTERS name ranges (UNION ALL arms) */
    ST_NAME_RANGE_ARM_SQL = 96, /* per-arm SQL beyond the select list and WHERE */
    /* SQLite database header (fileformat2 §1.3) */
    ST_DB_HEADER_LEN = 100,
    ST_HDR_WRITE_VERSION = 18, /* 1 = rollback journal, 2 = WAL */
    ST_HDR_READ_VERSION = 19,
    ST_HDR_ROLLBACK = 1,
    ST_HDR_CHANGE_COUNTER = 24,
    ST_HDR_PAGE_COUNT = 28,
    ST_BE_SHIFT_8 = 8,
    ST_BE_SHIFT_16 = 16,
    ST_BE_SHIFT_24 = 24,
};

#define SLEN(s) (sizeof(s) - 1)
#include "store/store.h"
#include "store/graph_mem.h"

#include "foundation/compat_fs.h"
#include "foundation/platform.h"
#include "foundation/compat.h"
#include "foundation/log.h"
#include "foundation/mem_core.h"
#include "foundation/compat_regex.h"
#include "callable_sig.h"        /* cbm_qn_callable_base_len: base-match tier */
#include "foundation/mem_core.h" /* cbm_alloc: pattern buffers */
#include "foundation/str_util.h"

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

/* ── SQLite bind helpers ───────────────────────────────────────── */

/* Isolate the int-to-ptr cast that SQLITE_TRANSIENT expands to.
   A union type-pun avoids the performance-no-int-to-ptr diagnostic. */
static sqlite3_destructor_type make_transient(void) {
    union {
        uintptr_t i;
        sqlite3_destructor_type fn;
    } u;
    u.i = (uintptr_t)CBM_NOT_FOUND;
    return u.fn;
}
#define BIND_TRANSIENT (make_transient())

static int bind_text(sqlite3_stmt *s, int col, const char *v) {
    return sqlite3_bind_text(s, col, v, CBM_NOT_FOUND, BIND_TRANSIENT);
}

/* ── Internal store structure ───────────────────────────────────── */

struct cbm_store {
    sqlite3 *db;
    const void *progress_owner; /* exclusive native progress guard token */
    const char *db_path;        /* heap-allocated, or NULL for :memory: */
    char errbuf[CBM_SZ_512];
    bool read_batch;                /* a read batch's transaction is open */
    uint64_t read_batch_started_ms; /* when it was last (re)begun */
    /* In-memory adjacency (graph_mem.h). Only a read-only query store of a
     * sealed (rollback-journal) DB qualifies, keyed by its generation and
     * file state (store_rollback_file_state). Acquired on the first walk,
     * released at close. */
    bool query_store;
    bool graph_mem_tried;
    cbm_graph_mem_t *graph_mem;
    cbm_graph_mem_types_t graph_mem_degree_mask; /* search's in_deg/out_deg types */

    /* Prepared statements (lazily initialized, cached for lifetime) */
    sqlite3_stmt *stmt_upsert_node;
    sqlite3_stmt *stmt_find_node_by_id;
    sqlite3_stmt *stmt_find_node_by_qn;
    sqlite3_stmt *stmt_find_node_by_qn_any; /* QN lookup without project filter */
    sqlite3_stmt *stmt_find_nodes;
    sqlite3_stmt *stmt_find_nodes_by_name;
    sqlite3_stmt *stmt_find_nodes_by_name_any; /* name lookup without project filter */
    sqlite3_stmt *stmt_find_nodes_by_label;
    sqlite3_stmt *stmt_find_nodes_by_file;
    sqlite3_stmt *stmt_count_nodes;
    sqlite3_stmt *stmt_delete_nodes_by_project;
    sqlite3_stmt *stmt_delete_nodes_by_file;
    sqlite3_stmt *stmt_delete_nodes_by_label;

    sqlite3_stmt *stmt_insert_edge;
    sqlite3_stmt *stmt_find_edges_by_source;
    sqlite3_stmt *stmt_find_edges_by_target;
    sqlite3_stmt *stmt_find_edges_by_source_type;
    sqlite3_stmt *stmt_find_edges_by_target_type;
    sqlite3_stmt *stmt_find_edges_by_type;
    sqlite3_stmt *stmt_count_edges;
    sqlite3_stmt *stmt_count_edges_by_type;
    sqlite3_stmt *stmt_delete_edges_by_project;
    sqlite3_stmt *stmt_delete_edges_by_type;

    sqlite3_stmt *stmt_upsert_project;
    sqlite3_stmt *stmt_get_project;
    sqlite3_stmt *stmt_list_projects;
    sqlite3_stmt *stmt_delete_project;

    sqlite3_stmt *stmt_upsert_file_hash;
    sqlite3_stmt *stmt_get_file_hashes;
    sqlite3_stmt *stmt_delete_file_hash;
    sqlite3_stmt *stmt_delete_file_hashes;
};

/* ── Helpers ────────────────────────────────────────────────────── */

static void store_set_error(cbm_store_t *s, const char *msg) {
    snprintf(s->errbuf, sizeof(s->errbuf), "%s", msg);
}

static void store_set_error_sqlite(cbm_store_t *s, const char *prefix) {
    snprintf(s->errbuf, sizeof(s->errbuf), "%s: %s", prefix, sqlite3_errmsg(s->db));
}

static int exec_sql(cbm_store_t *s, const char *sql) {
    if (!s || !s->db) {
        return CBM_STORE_ERR;
    }
    char *err = NULL;
    int rc = sqlite3_exec(s->db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        snprintf(s->errbuf, sizeof(s->errbuf), "exec: %s", err ? err : "unknown");
        sqlite3_free(err);
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

/* Safe string: returns "" if NULL. */
static const char *safe_str(const char *s) {
    return s ? s : "";
}

/* Safe properties: returns "{}" if NULL. */
static const char *safe_props(const char *s) {
    return (s && s[0]) ? s : "{}";
}

/* Duplicate a string onto the heap. */
static char *heap_strdup(const char *s) {
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s);
    char *d = malloc(len + SKIP_ONE);
    if (d) {
        memcpy(d, s, len + SKIP_ONE);
    }
    return d;
}

/* Prepare a statement (cached). If already prepared, reset+clear. */
/* ── Read batch ────────────────────────────────────────────────────
 * A read tool issues thousands of small statements. In autocommit mode each
 * one takes and drops the database file lock and stats the journal and WAL
 * files — most of a whole-graph count(*)'s time. A read batch runs them in one
 * deferred read transaction, renewed every ST_READ_BATCH_MS at the next
 * statement: a writer never waits behind the batch much longer than that, and
 * every statement still reads data committed at most that long ago (while the
 * batch holds a rollback-journal database's shared lock, no commit happens).
 * Committing a read transaction is allowed with read statements still
 * stepping; their lock is then held until they finish, as before. */
enum { ST_READ_BATCH_MS = 100 };

bool cbm_store_read_batch_begin(cbm_store_t *s) {
    if (!s || !s->db || s->read_batch || !sqlite3_get_autocommit(s->db)) {
        return false;
    }
    if (sqlite3_exec(s->db, "BEGIN DEFERRED;", NULL, NULL, NULL) != SQLITE_OK) {
        return false;
    }
    s->read_batch = true;
    s->read_batch_started_ms = cbm_now_ms();
    return true;
}

void cbm_store_read_batch_end(cbm_store_t *s) {
    if (!s || !s->read_batch) {
        return;
    }
    s->read_batch = false;
    if (s->db && !sqlite3_get_autocommit(s->db)) {
        (void)sqlite3_exec(s->db, "COMMIT;", NULL, NULL, NULL);
    }
}

void cbm_store_read_batch_expire_for_test(cbm_store_t *s) {
    if (s && s->read_batch) {
        uint64_t now = cbm_now_ms();
        s->read_batch_started_ms = now > ST_READ_BATCH_MS ? now - ST_READ_BATCH_MS : 0;
    }
}

static void read_batch_renew(cbm_store_t *s) {
    if (!s->read_batch || cbm_now_ms() - s->read_batch_started_ms < ST_READ_BATCH_MS) {
        return;
    }
    cbm_store_read_batch_end(s);
    (void)cbm_store_read_batch_begin(s);
}

static sqlite3_stmt *prepare_cached(cbm_store_t *s, sqlite3_stmt **slot, const char *sql) {
    if (!s || !s->db) {
        return NULL;
    }
    read_batch_renew(s);
    if (*slot) {
        sqlite3_reset(*slot);
        sqlite3_clear_bindings(*slot);
        return *slot;
    }
    int rc = sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, slot, NULL);
    if (rc != SQLITE_OK) {
        store_set_error_sqlite(s, "prepare");
        return NULL;
    }
    return *slot;
}

/* Get ISO-8601 timestamp. */
static void iso_now(char *buf, size_t sz) {
    time_t t = time(NULL);
    struct tm tm;
    cbm_gmtime_r(&t, &tm);
    (void)strftime(buf, sz, "%Y-%m-%dT%H:%M:%SZ",
                   &tm); // cert-err33-c: strftime only fails if buffer is too small — 21-byte ISO
                         // timestamp always fits in caller-provided buffers
}

/* ── Schema ─────────────────────────────────────────────────────── */

/* True when the edges table carries the #768 local_name_gen discriminator. */
static bool edges_schema_current(cbm_store_t *s) {
    sqlite3_stmt *probe = NULL;
    if (!s || !s->db ||
        sqlite3_prepare_v2(s->db, "SELECT local_name_gen FROM edges LIMIT 0;", CBM_NOT_FOUND,
                           &probe, NULL) != SQLITE_OK) {
        sqlite3_finalize(probe);
        return false;
    }
    sqlite3_finalize(probe);
    return true;
}

/* Best-effort probe for the BT-240 index_checkout table. Writable opens run
 * init_schema (which creates it), so false is expected only on read-only
 * legacy DBs opened via the query path — those must keep working and simply
 * report no indexed-checkout identity. */
static bool index_checkout_table_exists(cbm_store_t *s) {
    if (!s || !s->db) {
        return false;
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db,
                           "SELECT 1 FROM sqlite_master WHERE type = 'table' "
                           "AND name = 'index_checkout';",
                           CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        return false;
    }
    bool has = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return has;
}

static int init_schema(cbm_store_t *s) {
    const char *ddl =
        "CREATE TABLE IF NOT EXISTS projects ("
        "  name TEXT PRIMARY KEY,"
        "  indexed_at TEXT NOT NULL,"
        "  root_path TEXT NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS file_hashes ("
        "  project TEXT NOT NULL REFERENCES projects(name) ON DELETE CASCADE,"
        "  rel_path TEXT NOT NULL,"
        "  sha256 TEXT NOT NULL,"
        "  mtime_ns INTEGER NOT NULL DEFAULT 0,"
        "  size INTEGER NOT NULL DEFAULT 0,"
        "  PRIMARY KEY (project, rel_path)"
        ");"
        "CREATE TABLE IF NOT EXISTS nodes ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  project TEXT NOT NULL REFERENCES projects(name) ON DELETE CASCADE,"
        "  label TEXT NOT NULL,"
        "  name TEXT NOT NULL,"
        "  qualified_name TEXT NOT NULL,"
        "  file_path TEXT DEFAULT '',"
        "  start_line INTEGER DEFAULT 0,"
        "  end_line INTEGER DEFAULT 0,"
        "  properties TEXT DEFAULT '{}',"
        "  UNIQUE(project, qualified_name)"
        ");"
        /* local_name_gen (#768): IMPORTS edges carry one imported symbol's
         * local_name each, so uniqueness must discriminate on it — two named
         * imports from the same specifier are distinct edges. Non-IMPORTS
         * edges get '' (NOT NULL: NULLs never conflict in a UNIQUE index,
         * which would break their dedup entirely). Mirrors the graph-buffer
         * dedup key (make_edge_key) and the raw dump writer's DDL + hand-
         * built sqlite_autoindex_edges_1 (internal/cbm/sqlite_writer.c) —
         * keep all three in sync. */
        "CREATE TABLE IF NOT EXISTS edges ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  project TEXT NOT NULL REFERENCES projects(name) ON DELETE CASCADE,"
        "  source_id INTEGER NOT NULL REFERENCES nodes(id) ON DELETE CASCADE,"
        "  target_id INTEGER NOT NULL REFERENCES nodes(id) ON DELETE CASCADE,"
        "  type TEXT NOT NULL,"
        "  properties TEXT DEFAULT '{}',"
        "  local_name_gen TEXT GENERATED ALWAYS AS (CASE WHEN type='IMPORTS'"
        "    THEN coalesce(json_extract(properties,'$.local_name'),'') ELSE '' END),"
        "  UNIQUE(source_id, target_id, type, local_name_gen)"
        ");"
        /* One row per file: its serialized cross-file LSP surface + the
         * closure-repair metadata (surface hash, referenced-name bloom,
         * governing-config context). Written at publication from exactly the
         * def set pass_lsp_cross registered, so an incremental run can
         * rehydrate the cross registries for files it does not re-parse.
         * Deliberately SEPARATE from the graph tables (like index_coverage):
         * this is resolution input, not part of the graph. */
        "CREATE TABLE IF NOT EXISTS lsp_surface ("
        "  project TEXT NOT NULL REFERENCES projects(name) ON DELETE CASCADE,"
        "  rel_path TEXT NOT NULL,"
        "  surface_sha TEXT NOT NULL,"
        "  defs_json TEXT NOT NULL,"
        "  ref_bloom BLOB,"
        "  config_ctx TEXT NOT NULL DEFAULT '',"
        "  included_files TEXT NOT NULL DEFAULT '',"
        "  PRIMARY KEY (project, rel_path)"
        ");"
        /* Best-effort indexing-coverage signal (#963). One row per file the
         * indexer could not fully cover. `kind` says which of three things
         * happened, and `detail` means something different in each:
         *
         *   "parse_partial"   the file WAS indexed, but the parse tree had
         *                     ERROR/MISSING regions. detail = 1-based line
         *                     ranges, "start-end,start-end", with an optional
         *                     trailing "+<N>" saying N more ranges were dropped
         *                     by the producer's cap. Read those lines.
         *   "parse_unusable"  the file WAS indexed, but one range covers 80% or
         *                     more of it, so naming the lines is useless advice.
         *                     detail = the same range string. Read the source.
         *   a skip phase      the file was NOT indexed at all: "read",
         *                     "extract" or "oversized". detail = the reason.
         *
         * The first two are easy to confuse with the third, and the difference
         * matters to a reader: a skipped file is absent from the graph, while
         * the other two are present but incomplete. Name a new kind so that
         * distinction stays obvious — "parse_failed" would read as a skip.
         *
         * Deliberately SEPARATE from the graph tables: coverage is metadata
         * about the graph, not part of it. */
        "CREATE TABLE IF NOT EXISTS index_coverage ("
        "  project TEXT NOT NULL,"
        "  rel_path TEXT NOT NULL,"
        "  kind TEXT NOT NULL,"
        "  detail TEXT DEFAULT '',"
        "  PRIMARY KEY (project, rel_path, kind)"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_index_coverage_project_kind "
        "ON index_coverage(project, kind);"
        /* Derived candidate lookup: inbound traces read only this index, not
         * every file's diagnostic JSON. An empty candidate marks truncated or
         * malformed evidence, whose omitted candidates cannot be ruled out. */
        "CREATE TABLE IF NOT EXISTS index_unresolved_candidates ("
        "  project TEXT NOT NULL,"
        "  candidate TEXT NOT NULL,"
        "  rel_path TEXT NOT NULL,"
        "  kind TEXT NOT NULL DEFAULT 'unresolved_calls' CHECK(kind='unresolved_calls'),"
        "  PRIMARY KEY(project, candidate, rel_path),"
        "  FOREIGN KEY(project, rel_path, kind) "
        "    REFERENCES index_coverage(project, rel_path, kind) ON DELETE CASCADE"
        ");"
        /* One row per completed coverage persistence attempt. Kept separate
         * from projects so the existing graph schema stays compatible and
         * a missing row unambiguously means coverage metadata is unavailable. */
        "CREATE TABLE IF NOT EXISTS index_coverage_meta ("
        "  project TEXT PRIMARY KEY REFERENCES projects(name) ON DELETE CASCADE,"
        "  generation TEXT NOT NULL,"
        "  index_mode TEXT NOT NULL,"
        "  recorded_at TEXT NOT NULL,"
        "  recording_status TEXT NOT NULL,"
        "  ignored_files_stored INTEGER NOT NULL DEFAULT 0,"
        "  ignored_files_total INTEGER NOT NULL DEFAULT 0,"
        "  coverage_version INTEGER NOT NULL DEFAULT 1,"
        "  hash_records_complete INTEGER NOT NULL DEFAULT 0,"
        "  unresolved_calls_complete INTEGER NOT NULL DEFAULT 0"
        ");"
        /* BT-240: the checkout an index was built from. A table of its own,
         * not an index_coverage_meta column: it is source identity, and a new
         * table needs no migration of existing databases. */
        "CREATE TABLE IF NOT EXISTS index_checkout ("
        "  project TEXT PRIMARY KEY REFERENCES projects(name) ON DELETE CASCADE,"
        "  indexed_checkout_sha TEXT NOT NULL"
        ");";

    int rc = exec_sql(s, ddl);
    if (rc != CBM_STORE_OK) {
        return rc;
    }

    /* Schema-compat probe (#768): DBs created before the local_name_gen
     * discriminator still enforce UNIQUE(source_id,target_id,type) and lack
     * the column — the widened upsert in cbm_store_insert_edge can neither
     * prepare nor let two named imports coexist against them. SQLite cannot
     * ALTER a table-level UNIQUE constraint in place, so fail the open:
     * callers already treat an unopenable DB as incompatible (a full index
     * deletes + rebuilds it). Read-only query opens skip init_schema and keep
     * working. */
    if (!edges_schema_current(s)) {
        cbm_log_warn("store.schema", "result", "incompatible", "missing", "edges.local_name_gen");
        return CBM_STORE_ERR;
    }

    /* FTS5 contentless virtual table for BM25 full-text search.
     * Contentless (content='') means FTS5 stores only the inverted index,
     * not a copy of the source text — required for camelCase tokenization
     * because we feed it `cbm_camel_split(name)` at insert time but want
     * queries to match against the split tokens, not the original.
     * Fails silently if FTS5 is not compiled in (SQLITE_ENABLE_FTS5).
     *
     * `body` (#518/#519) carries each node's prose — its docstring — so a
     * question phrased in words rather than identifiers still finds the node.
     * It is deliberately NOT an index-format change: IF NOT EXISTS leaves a
     * legacy four-column table exactly as it is, cbm_store_fts_rebuild()
     * probes for the column before naming it, and bm25()'s surplus weight is
     * inert on a table that has no fifth column.  A database written by an
     * older build therefore keeps opening and searching — without prose —
     * instead of forcing every user to reindex. */
    {
        char *fts_err = NULL;
        int fts_rc = sqlite3_exec(s->db,
                                  "CREATE VIRTUAL TABLE IF NOT EXISTS nodes_fts USING fts5("
                                  "  name, qualified_name, label, file_path, body,"
                                  "  content='',"
                                  "  tokenize='unicode61 remove_diacritics 2'"
                                  ");",
                                  NULL, NULL, &fts_err);
        if (fts_rc != SQLITE_OK && fts_err) {
            sqlite3_free(fts_err);
        }
    }
    return CBM_STORE_OK;
}

/* ── FTS backfill ───────────────────────────────────────────────── */

/* Prose source for nodes_fts.body: the docstring each node already carries in
 * its properties JSON.  Deriving it costs no new column on `nodes` and no new
 * table, which is exactly why CBM_INDEX_FORMAT_VERSION does not move and no
 * user is forced to reindex.
 *   - the LIKE prefilter keeps the JSON parse off the large majority of nodes
 *     that have no docstring at all;
 *   - json_valid() guards the parse because json_extract() RAISES on malformed
 *     properties, and pre-fix databases contain such rows — unguarded, one bad
 *     row would abort the entire backfill. */
#define FTS_BODY_EXPR                                                         \
    "CASE WHEN properties LIKE '%\"docstring\"%' AND json_valid(properties) " \
    "THEN json_extract(properties, '$.docstring') END"

/* nodes_fts.qualified_name: the QN without the C-macro fence. A macro's QN is
 * `<module>.NAME#macro` (CBM_MACRO_QN_SUFFIX in internal/cbm/cbm.h), and `#`
 * separates tokens, so the fence would add the word "macro" to every macro
 * node a second time (the label column already says Macro). On a C repository
 * that is thousands of rows outscoring the few nodes that carry the word in
 * their NAME, enough to push those out of the BM25 candidate window. */
#define FTS_QN_EXPR                                                        \
    "CASE WHEN label = 'Macro' AND substr(qualified_name, -6) = '#macro' " \
    "THEN substr(qualified_name, 1, length(qualified_name) - 6) "          \
    "ELSE qualified_name END"

enum { FTS_SQL_BUF = 768 };

/* Does nodes_fts carry the `body` column?  A database created by an older
 * build has only the four identifier columns, and CREATE VIRTUAL TABLE IF NOT
 * EXISTS does not widen it.  Probe rather than assume: naming a column that
 * is not there would fail the backfill outright, and the contract for a legacy
 * database is "still searchable, just without prose". */
static bool fts_has_body_column(cbm_store_t *s) {
    sqlite3_stmt *probe = NULL;
    if (sqlite3_prepare_v2(s->db, "SELECT body FROM nodes_fts LIMIT 0;", CBM_NOT_FOUND, &probe,
                           NULL) != SQLITE_OK) {
        return false;
    }
    sqlite3_finalize(probe);
    return true;
}

/* One backfill attempt.  CBM_STORE_NOT_FOUND means the statement would not
 * even prepare (missing table, column or SQL function) so the caller may retry
 * with a narrower shape; CBM_STORE_ERR means the write itself failed. */
static int fts_backfill_try(cbm_store_t *s, const char *project, int64_t after_id, bool with_body,
                            bool camel) {
    char sql[FTS_SQL_BUF];
    int n = snprintf(sql, sizeof(sql),
                     "INSERT INTO nodes_fts (rowid, name, qualified_name, label, file_path%s)"
                     " SELECT id, %s, " FTS_QN_EXPR ", label, file_path%s FROM nodes%s;",
                     with_body ? ", body" : "", camel ? "cbm_camel_split(name)" : "name",
                     with_body ? ", " FTS_BODY_EXPR : "",
                     project ? " WHERE project = ?1 AND id > ?2" : "");
    if (n <= 0 || (size_t)n >= sizeof(sql)) {
        return CBM_STORE_ERR;
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        return CBM_STORE_NOT_FOUND;
    }
    if (project) {
        sqlite3_bind_text(stmt, ST_COL_1, project, CBM_NOT_FOUND, BIND_TRANSIENT);
        sqlite3_bind_int64(stmt, ST_COL_2, after_id);
    }
    int rc = sqlite3_step(stmt) == SQLITE_DONE ? CBM_STORE_OK : CBM_STORE_ERR;
    if (rc != CBM_STORE_OK) {
        store_set_error_sqlite(s, "fts_backfill");
    }
    sqlite3_finalize(stmt);
    return rc;
}

int cbm_store_fts_rebuild(cbm_store_t *s, const char *project, int64_t after_id) {
    if (!s || !s->db) {
        return CBM_STORE_ERR;
    }
    /* Wholesale only: the incremental caller adds rows to a live index. */
    if (!project &&
        exec_sql(s, "INSERT INTO nodes_fts(nodes_fts) VALUES('delete-all');") != CBM_STORE_OK) {
        return CBM_STORE_ERR;
    }
    /* Degrade one capability at a time, widest first.  Dropping `body` covers a
     * legacy four-column table or a build without JSON1; dropping
     * cbm_camel_split covers a connection where the function is not registered
     * (the pre-existing fallback).  Each attempt is a single statement, so a
     * failed one rolls itself back before the next runs. */
    const bool with_body = fts_has_body_column(s);
    const struct {
        bool body;
        bool camel;
    } ladder[] = {{true, true}, {true, false}, {false, true}, {false, false}};
    int rc = CBM_STORE_NOT_FOUND;
    for (size_t i = 0; i < sizeof(ladder) / sizeof(ladder[0]); i++) {
        if (ladder[i].body && !with_body) {
            continue;
        }
        rc = fts_backfill_try(s, project, after_id, ladder[i].body, ladder[i].camel);
        if (rc == CBM_STORE_OK) {
            return rc;
        }
    }
    return rc;
}

static int create_user_indexes(cbm_store_t *s) {
    const char *sql =
        "CREATE INDEX IF NOT EXISTS idx_nodes_label ON nodes(project, label);"
        "CREATE INDEX IF NOT EXISTS idx_nodes_name ON nodes(project, name);"
        "CREATE INDEX IF NOT EXISTS idx_nodes_file ON nodes(project, file_path);"
        "CREATE INDEX IF NOT EXISTS idx_edges_source ON edges(source_id, type);"
        "CREATE INDEX IF NOT EXISTS idx_edges_target ON edges(target_id, type);"
        "CREATE INDEX IF NOT EXISTS idx_edges_type ON edges(project, type);"
        "CREATE INDEX IF NOT EXISTS idx_edges_target_type ON edges(project, target_id, type);"
        "CREATE INDEX IF NOT EXISTS idx_edges_source_type ON edges(project, source_id, type);";
    return exec_sql(s, sql);
}

int64_t cbm_store_resolve_mmap_size(void) {
    enum { MMAP_DEFAULT = 67108864, BASE_10 = 10 }; /* default 64 MB; decimal radix */
    char buf[ST_BUF_64];
    if (cbm_safe_getenv("CBM_SQLITE_MMAP_SIZE", buf, sizeof(buf), NULL) == NULL) {
        return (int64_t)MMAP_DEFAULT;
    }
    char *end = NULL;
    long long parsed = strtoll(buf, &end, BASE_10);
    if (end == buf || *end != '\0') {
        /* Malformed — fall back to default rather than fail the store open. */
        return (int64_t)MMAP_DEFAULT;
    }
    if (parsed < 0) {
        return 0;
    }
    return (int64_t)parsed;
}

/* #1419: page cache for read-write on-disk connections, in SQLite's negative
 * KiB form. sqlite_writer.c gives every index 64 KiB pages, so SQLite's
 * default 2000 KiB holds only ~31 of them, while a delta's purge and patch
 * dirty pages across the node and edge tables and all of their indexes. The
 * transaction then spills dirty pages into the WAL and rewrites them over and
 * over (5.2 GiB of WAL writes for a one-line change on a 294 MB django index).
 * 64 MiB = 1024 pages, the budget bulk mode already used; the cache only grows
 * as pages are touched. Query connections keep the default. */
static const char ST_WRITE_CACHE_SQL[] = "PRAGMA cache_size = -65536;";

/* Configure connection pragmas.
 *   in_memory  — :memory: DB (synchronous OFF, no journal file).
 *   read_only  — query-only connection opened SQLITE_OPEN_READONLY. Runs
 *                ONLY non-writing pragmas (foreign_keys, temp_store,
 *                busy_timeout, mmap_size) and SKIPS journal_mode=WAL,
 *                wal_checkpoint and synchronous — those WRITE to the DB/WAL
 *                and would (a) mutate the DB on every read query and (b)
 *                fail on a read-only DB file / filesystem.
 * in_memory and read_only are mutually exclusive. */
static int configure_pragmas(cbm_store_t *s, bool in_memory, bool read_only) {
    int rc;
    rc = exec_sql(s, "PRAGMA foreign_keys = ON;");
    if (rc != CBM_STORE_OK) {
        return rc;
    }
    rc = exec_sql(s, "PRAGMA temp_store = MEMORY;");
    if (rc != CBM_STORE_OK) {
        return rc;
    }

    if (in_memory) {
        rc = exec_sql(s, "PRAGMA synchronous = OFF;");
    } else if (read_only) {
        /* Non-writing pragmas only — see the function comment. */
        rc = exec_sql(s, "PRAGMA busy_timeout = 10000;");
        if (rc != CBM_STORE_OK) {
            return rc;
        }
        char mmap_sql[ST_BUF_64];
        snprintf(mmap_sql, sizeof(mmap_sql), "PRAGMA mmap_size = %lld;",
                 (long long)cbm_store_resolve_mmap_size());
        rc = exec_sql(s, mmap_sql);
    } else {
        rc = exec_sql(s, "PRAGMA busy_timeout = 10000;");
        if (rc != CBM_STORE_OK) {
            return rc;
        }
        rc = exec_sql(s, "PRAGMA journal_mode = WAL;");
        if (rc != CBM_STORE_OK) {
            return rc;
        }
        /* Recover stale WAL from previous crash (best-effort).
         * PASSIVE never blocks readers and never ftruncates.
         * May fail with SQLITE_BUSY if another process holds a lock. */
        (void)sqlite3_exec(s->db, "PRAGMA wal_checkpoint(PASSIVE)", NULL, NULL, NULL);
        rc = exec_sql(s, "PRAGMA synchronous = NORMAL;");
        if (rc != CBM_STORE_OK) {
            return rc;
        }
        /* #1083: bound the WAL file so a checkpoint-starved log is physically
         * reclaimed the next time a checkpoint can reset it. Shared/live
         * checkpoints are PASSIVE (they never truncate — see
         * cbm_store_checkpoint), so without a size limit the -wal
         * file only ever grows; journal_size_limit truncates it back to N bytes
         * on the next successful
         * reset. N is far above the healthy WAL (~64 MiB: the default
         * 1000-page autocheckpoint at the 64 KiB page size sqlite_writer.c
         * gives every index), so normal indexing never triggers
         * truncate/regrow churn — it only fires after abnormal growth.
         * Shared/live paths do NOT use a TRUNCATE checkpoint: they may
         * be read concurrently. Exclusive staging publication seals separately below. */
        rc = exec_sql(s, "PRAGMA journal_size_limit = 268435456;"); /* 256 MiB */
        if (rc != CBM_STORE_OK) {
            return rc;
        }
        rc = exec_sql(s, ST_WRITE_CACHE_SQL);
        if (rc != CBM_STORE_OK) {
            return rc;
        }
        char mmap_sql[ST_BUF_64];
        snprintf(mmap_sql, sizeof(mmap_sql), "PRAGMA mmap_size = %lld;",
                 (long long)cbm_store_resolve_mmap_size());
        rc = exec_sql(s, mmap_sql);
    }
    return rc;
}

/* ── camelCase splitter for FTS5 indexing ───────────────────────── */

/* Emits the original identifier plus a space-separated split version, so FTS5's
 * whitespace tokenizer produces both `updateCloudClient` (exact match) and the
 * word tokens `update`, `cloud`, `client`.  Rules:
 *   1. insert space before an uppercase letter preceded by a lowercase letter
 *      ("updateCloud" → "update Cloud")
 *   2. insert space before an uppercase letter preceded by another uppercase
 *      but followed by a lowercase letter ("XMLParser" → "XML Parser", not
 *      "X M L Parser")
 * snake_case is already split by FTS5's unicode61 tokenizer on `_`. */
enum {
    CAMEL_SPLIT_BUF = 2048,
    SQLITE_AUTO_LEN = -1, /* sqlite3_result_text sentinel: use strlen(). */
    CAMEL_BUF_GUARD = 2,  /* reserve room for inserted space + NUL terminator. */
};

/* Module-local copy of SQLite's SQLITE_TRANSIENT sentinel ((void*)-1).
 * We construct it via memcpy from a volatile intptr_t sentinel so the
 * resulting expression isn't syntactically a direct int-to-ptr cast —
 * clang-tidy's performance-no-int-to-ptr sees the memcpy boundary and
 * doesn't flag it per-use-site. */
static sqlite3_destructor_type cbm_sqlite_transient_destructor(void) {
    static const volatile intptr_t raw = -1;
    sqlite3_destructor_type dtor = NULL;
    memcpy(&dtor, (const void *)&raw, sizeof(dtor));
    return dtor;
}
#define CBM_SQLITE_TRANSIENT (cbm_sqlite_transient_destructor())

/* True if we should insert a space BEFORE input[i] to split a camelCase word
 * boundary (lowercase→uppercase or uppercase-run→uppercase-then-lowercase). */
static bool camel_should_split(const char *input, int i) {
    if (i <= 0) {
        return false;
    }
    char curr = input[i];
    char prev = input[i - SKIP_ONE];
    char next = input[i + SKIP_ONE];
    if (curr >= 'A' && curr <= 'Z' && prev >= 'a' && prev <= 'z') {
        return true;
    }
    if (curr >= 'A' && curr <= 'Z' && prev >= 'A' && prev <= 'Z' && next >= 'a' && next <= 'z') {
        return true;
    }
    return false;
}

static void sqlite_camel_split(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    const char *input = (const char *)sqlite3_value_text(argv[0]);
    if (!input || !input[0]) {
        sqlite3_result_text(ctx, input ? input : "", SQLITE_AUTO_LEN, CBM_SQLITE_TRANSIENT);
        return;
    }
    char buf[CAMEL_SPLIT_BUF];
    int len = snprintf(buf, sizeof(buf), "%s ", input);
    if (len < 0 || len >= (int)sizeof(buf)) {
        /* Input too long — fall back to the original string unmodified. */
        sqlite3_result_text(ctx, input, SQLITE_AUTO_LEN, CBM_SQLITE_TRANSIENT);
        return;
    }
    for (int i = 0; input[i] && len < (int)sizeof(buf) - CAMEL_BUF_GUARD; i++) {
        if (camel_should_split(input, i)) {
            buf[len++] = ' ';
        }
        buf[len++] = input[i];
    }
    buf[len] = '\0';
    sqlite3_result_text(ctx, buf, len, CBM_SQLITE_TRANSIENT);
}

/* ── REGEXP function for SQLite ──────────────────────────────────── */

/* Destructor passed to sqlite3_set_auxdata — frees the cached compiled regex. */
static void regex_free_cb(void *p) {
    cbm_regex_t *re = (cbm_regex_t *)p;
    cbm_regfree(re);
    free(re);
}

/* Cache the compiled regex on argument slot 0 for the lifetime of the statement.
 * sqlite3_get_auxdata returns the cached pointer on subsequent rows (same parameter
 * value), so cbm_regcomp is called exactly once per statement instead of once per row. */
static void sqlite_regexp(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    const char *pattern = (const char *)sqlite3_value_text(argv[0]);
    const char *text = (const char *)sqlite3_value_text(argv[SKIP_ONE]);
    if (!pattern || !text) {
        sqlite3_result_int(ctx, 0);
        return;
    }

    cbm_regex_t *re = (cbm_regex_t *)sqlite3_get_auxdata(ctx, 0);
    if (!re) {
        re = malloc(sizeof(cbm_regex_t));
        if (!re) {
            sqlite3_result_error_nomem(ctx);
            return;
        }
        int rc = cbm_regcomp(re, pattern, CBM_REG_EXTENDED | CBM_REG_NOSUB);
        if (rc != 0) {
            free(re);
            sqlite3_result_error(ctx,
                                 rc == CBM_REG_ETOOBIG ? CBM_REG_ETOOBIG_REASON : "invalid regex",
                                 CBM_NOT_FOUND);
            return;
        }
        sqlite3_set_auxdata(ctx, 0, re, regex_free_cb);
    }

    sqlite3_result_int(ctx, cbm_regexec(re, text, 0, NULL, 0) == 0 ? SKIP_ONE : 0);
}

/* Case-insensitive REGEXP variant — same auxdata caching strategy. */
static void sqlite_iregexp(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    const char *pattern = (const char *)sqlite3_value_text(argv[0]);
    const char *text = (const char *)sqlite3_value_text(argv[SKIP_ONE]);
    if (!pattern || !text) {
        sqlite3_result_int(ctx, 0);
        return;
    }

    cbm_regex_t *re = (cbm_regex_t *)sqlite3_get_auxdata(ctx, 0);
    if (!re) {
        re = malloc(sizeof(cbm_regex_t));
        if (!re) {
            sqlite3_result_error_nomem(ctx);
            return;
        }
        int rc = cbm_regcomp(re, pattern, CBM_REG_EXTENDED | CBM_REG_NOSUB | CBM_REG_ICASE);
        if (rc != 0) {
            free(re);
            sqlite3_result_error(ctx,
                                 rc == CBM_REG_ETOOBIG ? CBM_REG_ETOOBIG_REASON : "invalid regex",
                                 CBM_NOT_FOUND);
            return;
        }
        sqlite3_set_auxdata(ctx, 0, re, regex_free_cb);
    }

    sqlite3_result_int(ctx, cbm_regexec(re, text, 0, NULL, 0) == 0 ? SKIP_ONE : 0);
}

/* ── Lifecycle ──────────────────────────────────────────────────── */

/* SQLite authorizer: deny dangerous operations that could be exploited via
 * SQL injection. */
static int store_authorizer(void *user_data, int action, const char *p3, const char *p4,
                            const char *p5, const char *p6) {
    (void)user_data;
    (void)p3;
    (void)p4;
    (void)p5;
    (void)p6;
    switch (action) {
    case SQLITE_ATTACH: /* ATTACH DATABASE — could create/read arbitrary files */
    case SQLITE_DETACH: /* DETACH DATABASE */
        return SQLITE_DENY;
    default:
        return SQLITE_OK;
    }
}

static cbm_store_t *store_open_internal(const char *path, bool in_memory, bool create) {
    cbm_store_t *s = calloc(CBM_ALLOC_ONE, sizeof(cbm_store_t));
    if (!s) {
        return NULL;
    }

    int flags = SQLITE_OPEN_READWRITE | (create ? SQLITE_OPEN_CREATE : 0);
    if (in_memory) {
        flags |= SQLITE_OPEN_MEMORY;
    }

    char open_path[4096];
    const char *effective_path = path;
    if (path && !in_memory) {
        if (!cbm_path_for_file_api(path, open_path, sizeof(open_path))) {
            free(s);
            return NULL;
        }
        effective_path = open_path;
    }
    int rc = sqlite3_open_v2(effective_path, &s->db, flags, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_close(s->db);
        free(s);
        return NULL;
    }

    if (path && !in_memory) {
        s->db_path = heap_strdup(path);
    }

    /* Security: block ATTACH/DETACH to prevent file creation via SQL injection.
     * The authorizer runs inside SQLite's query planner — no string-level bypass. */
    sqlite3_set_authorizer(s->db, store_authorizer, NULL);

    /* Register REGEXP function (SQLite doesn't have one built-in) */
    sqlite3_create_function(s->db, "regexp", ST_COL_2, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL,
                            sqlite_regexp, NULL, NULL);
    /* Case-insensitive variant for search with case_sensitive=false */
    sqlite3_create_function(s->db, "iregexp", ST_COL_2, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL,
                            sqlite_iregexp, NULL, NULL);
    /* camelCase splitter for FTS5 BM25 indexing */
    sqlite3_create_function(s->db, "cbm_camel_split", SKIP_ONE, SQLITE_UTF8 | SQLITE_DETERMINISTIC,
                            NULL, sqlite_camel_split, NULL, NULL);

    if (configure_pragmas(s, in_memory, false) != CBM_STORE_OK || init_schema(s) != CBM_STORE_OK ||
        create_user_indexes(s) != CBM_STORE_OK) {
        sqlite3_close(s->db);
        safe_str_free(&s->db_path);
        free(s);
        return NULL;
    }

    return s;
}

/* ── Shared page-cache slab ──────────────────────────────────────────
 *
 * Every request opens its own short-lived read-only store, and SQLite serves
 * that connection's page cache from the general allocator. Measured on native
 * Windows (#581): those blocks land in the allocator's MEDIUM size class, and a
 * handful of survivors pin a 512 KiB page each — 140 pages held ~1.4 MiB of
 * live data, roughly 2% occupancy, which no purge can reclaim because the pages
 * are in use rather than free. The arena census confirmed the allocator was
 * behaving correctly: zero free-committed slices, 58% already returned to the
 * OS. The problem was allocation SHAPE, not retention.
 *
 * Giving SQLite one contiguous slab to serve page cache from makes that memory
 * dense and bounded, and — because the slab is reused across connections —
 * removes the per-request churn that did the pinning. Costs a fixed upfront
 * commit, which is the point: bounded beats unbounded.
 *
 * Must run before SQLite initialises, so it is done once on the first open. */

cbm_store_t *cbm_store_open_memory(void) {
    return store_open_internal(":memory:", true, true);
}

cbm_store_t *cbm_store_open_path(const char *db_path) {
    if (!db_path) {
        return NULL;
    }
    return store_open_internal(db_path, false, true);
}

cbm_store_t *cbm_store_open_path_existing(const char *db_path) {
    if (!db_path) {
        return NULL;
    }
    return store_open_internal(db_path, false, false);
}

const char *cbm_store_db_path(const cbm_store_t *s) {
    return s ? s->db_path : NULL;
}

/* Build a SQLite "file:" URI with immutable=1 from a filesystem path.
 * immutable=1 bypasses WAL and locking and reads the main DB file directly —
 * used only as a fallback for read-only filesystems where the wal-index
 * (-shm) cannot be created. URI-special characters are percent-encoded.
 * Windows backslashes are normalized to '/', and a leading '/' is inserted
 * for drive-letter paths so the drive is not parsed as a URI authority.
 * Returns false if the output buffer is too small. */
static bool build_immutable_uri(const char *path, char *out, size_t out_sz) {
    static const char PREFIX[] = "file://";
    static const char SUFFIX[] = "?immutable=1";
    static const char HEX[] = "0123456789ABCDEF";
    size_t prefix_len = sizeof(PREFIX) - 1;
    size_t suffix_len = sizeof(SUFFIX) - 1;
    if (prefix_len + 1 > out_sz) {
        return false;
    }
    memcpy(out, PREFIX, prefix_len);
    size_t pos = prefix_len;

    /* Ensure the path component begins with '/' ("C:\..." gets a leading '/'
     * -> "/C:/..."). */
    if (path[0] != '/') {
        if (pos + 1 >= out_sz) {
            return false;
        }
        out[pos++] = '/';
    }

    for (const unsigned char *p = (const unsigned char *)path; *p != '\0'; p++) {
        unsigned char c = *p;
        if (c == '\\') {
            c = '/'; /* normalize Windows separators */
        }
        bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '/' || c == '.' || c == '-' || c == '_' || c == '~' || c == ':';
        if (safe) {
            if (pos + 1 >= out_sz) {
                return false;
            }
            out[pos++] = (char)c;
        } else {
            if (pos + 3 >= out_sz) {
                return false;
            }
            out[pos++] = '%';
            out[pos++] = HEX[(c >> 4) & 0xF];
            out[pos++] = HEX[c & 0xF];
        }
    }

    if (pos + suffix_len + 1 > out_sz) {
        return false;
    }
    memcpy(out + pos, SUFFIX, suffix_len);
    pos += suffix_len;
    out[pos] = '\0';
    return true;
}

/* Query tools open the project DB READ-ONLY: a read query must never
 * mutate the DB (the previous READWRITE open + WAL write-pragmas did),
 * and must work on a read-only DB file / filesystem.
 *
 * Try a plain READONLY open first — on a normal writable filesystem this
 * reads WAL frames correctly via the -shm wal-index. SQLite opens lazily,
 * so a read-only-filesystem failure (cannot create -shm for a WAL-mode
 * DB) surfaces on first access, not at open time; we probe with a trivial
 * read to force it. If the probe fails, retry once with an immutable URI
 * that bypasses WAL and reads the main DB file directly.
 *
 * No SQLITE_OPEN_CREATE on either path — a missing DB must return NULL
 * (no ghost .db for unknown/unindexed projects). Returns false with s->db
 * closed when the DB cannot be opened. */
static bool query_open_first_access(cbm_store_t *s, const char *db_path) {
    char open_path[4096];
    if (!cbm_path_for_file_api(db_path, open_path, sizeof(open_path))) {
        return false;
    }
    int rc = sqlite3_open_v2(open_path, &s->db, SQLITE_OPEN_READONLY, NULL);
    if (rc == SQLITE_OK) {
        /* Force first DB access so a read-only-FS WAL failure surfaces now. */
        if (sqlite3_exec(s->db, "SELECT 1 FROM sqlite_master LIMIT 1;", NULL, NULL, NULL) !=
            SQLITE_OK) {
            sqlite3_close(s->db);
            s->db = NULL;
            rc = SQLITE_CANTOPEN; /* trigger immutable fallback */
        }
    }
    if (rc != SQLITE_OK) {
        sqlite3_close(s->db); /* no-op if already NULL */
        s->db = NULL;
        /* A genuinely missing DB must return NULL without creating anything —
         * only retry with the immutable URI when the file exists but could not
         * be opened (the read-only-filesystem case). This also keeps the
         * common "project not found" path to a single open attempt. */
        if (!cbm_file_exists(db_path)) {
            return false;
        }
        char uri[ST_QUERY_URI_MAX];
        if (!build_immutable_uri(db_path, uri, sizeof(uri))) {
            return false;
        }
        rc = sqlite3_open_v2(uri, &s->db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, NULL);
        if (rc != SQLITE_OK) {
            /* sqlite3_open_v2 allocates a handle even on failure — must close it. */
            sqlite3_close(s->db);
            s->db = NULL;
            return false;
        }
    }
    return true;
}

#ifdef CBM_ENABLE_TEST_SEAMS
static void (*g_first_access_hook)(void *ctx) = NULL;
static void *g_first_access_hook_ctx = NULL;
void cbm_store_query_first_access_hook_for_testing(void (*hook)(void *ctx), void *ctx) {
    g_first_access_hook = hook;
    g_first_access_hook_ctx = ctx;
}
static void query_first_access_hook(void) {
    if (g_first_access_hook) {
        g_first_access_hook(g_first_access_hook_ctx);
    }
}
#else
static void query_first_access_hook(void) {}
#endif

cbm_store_t *cbm_store_open_path_query(const char *db_path) {
    if (!db_path) {
        return NULL;
    }

    cbm_store_t *s = calloc(CBM_ALLOC_ONE, sizeof(cbm_store_t));
    if (!s) {
        return NULL;
    }

    /* One query connection at a time takes its first look at the WAL. On an
     * idle DB (no connection open, -shm reset) that first read runs WAL
     * recovery, rebuilding the shared wal-index header under SQLite's write
     * lock, while another opener reads the same header lock-free before it
     * takes its read lock (walTryBeginRead). Across processes SQLite's file
     * locks order the two; between this process's request threads nothing
     * did, and TSan reported walTryBeginRead against walIndexRecover from
     * concurrent index_repository requests. Holding one process-wide mutex
     * across open + first access puts a recovery before the next connection's
     * first read. The probe is one sqlite_master read, so the hold is short. */
    sqlite3_mutex *first_access = sqlite3_mutex_alloc(SQLITE_MUTEX_STATIC_APP1);
    sqlite3_mutex_enter(first_access);
    bool opened = query_open_first_access(s, db_path);
    query_first_access_hook();
    sqlite3_mutex_leave(first_access);
    if (!opened) {
        free(s);
        return NULL;
    }

    s->db_path = heap_strdup(db_path);
    s->query_store = true;

    /* Security: block ATTACH/DETACH to prevent file creation via SQL injection. */
    sqlite3_set_authorizer(s->db, store_authorizer, NULL);

    /* Register REGEXP functions. */
    sqlite3_create_function(s->db, "regexp", ST_COL_2, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL,
                            sqlite_regexp, NULL, NULL);
    sqlite3_create_function(s->db, "iregexp", ST_COL_2, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL,
                            sqlite_iregexp, NULL, NULL);
    sqlite3_create_function(s->db, "cbm_camel_split", SKIP_ONE, SQLITE_UTF8 | SQLITE_DETERMINISTIC,
                            NULL, sqlite_camel_split, NULL, NULL);

    if (configure_pragmas(s, false, true) != CBM_STORE_OK) {
        sqlite3_close(s->db);
        safe_str_free(&s->db_path);
        free(s);
        return NULL;
    }

    return s;
}

/* ── Integrity check ───────────────────────────────────────────── */

/* Classify a SQLite result code as a transient (retryable) condition vs. a
 * hard error. SQLITE_BUSY / SQLITE_LOCKED happen when another connection holds
 * the writer lock — they are NOT evidence of corruption, yet the bare
 * cbm_store_check_integrity() treats any prepare failure as "corrupt". This
 * helper backs the verdict API so the quarantine path stops destroying healthy
 * DBs that merely lost a lock race (#1206, #1037). */
static bool st_rc_is_transient(int rc) {
    switch (rc) {
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
    case SQLITE_IOERR_LOCK:
    case SQLITE_IOERR_BLOCKED:
        return true;
    default:
        return false;
    }
}

cbm_integrity_verdict_t cbm_store_check_integrity_verdict(cbm_store_t *s) {
    if (!s || !s->db) {
        /* No handle at all — the caller could not even open the file. That is
         * an open problem, not a corruption verdict, so the DB must not be
         * quarantined (renaming it would discard a file we never read). */
        return CBM_INTEGRITY_TRANSIENT;
    }

    /* ── Shallow check (projects table shape + root_path sanity) ── */
    sqlite3_stmt *stmt = NULL;
    int rc =
        sqlite3_prepare_v2(s->db, "SELECT count(*) FROM projects;", CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        /* A prepare failure here is the #1206 trigger: under concurrent access
         * the schema lookup can return BUSY/LOCKED. Treat transient codes as
         * "do not quarantine"; only a hard error is corruption evidence. */
        return st_rc_is_transient(rc) ? CBM_INTEGRITY_TRANSIENT : CBM_INTEGRITY_CORRUPT;
    }
    cbm_integrity_verdict_t verdict = CBM_INTEGRITY_OK;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        int row_count = sqlite3_column_int(stmt, 0);
        if (row_count > ST_MAX_ROW_CHECK) {
            (void)fprintf(stderr, "ERROR store.corrupt table=projects rows=%d (expected 1)\n",
                          row_count);
            verdict = CBM_INTEGRITY_CORRUPT;
        }
    } else {
        /* step returned DONE/ERROR — for a SELECT count(*) this means the table
         * is unreadable. BUSY-family => transient; otherwise corruption. */
        int step_rc = sqlite3_errcode(s->db);
        verdict = st_rc_is_transient(step_rc) ? CBM_INTEGRITY_TRANSIENT : CBM_INTEGRITY_CORRUPT;
    }
    sqlite3_finalize(stmt);
    if (verdict != CBM_INTEGRITY_OK) {
        return verdict;
    }

    /* root_path sanity — same logic as cbm_store_check_integrity, but classify
     * prepare failures as transient vs. corrupt rather than a blanket false. */
    rc = sqlite3_prepare_v2(s->db,
                            "SELECT root_path FROM projects WHERE root_path != '' "
                            "AND NOT (substr(root_path, 1, 1) = '/' "
                            "OR (substr(root_path, 1, 1) BETWEEN 'A' AND 'Z') "
                            "OR (substr(root_path, 1, 1) BETWEEN 'a' AND 'z')) LIMIT 1;",
                            CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return st_rc_is_transient(rc) ? CBM_INTEGRITY_TRANSIENT : CBM_INTEGRITY_CORRUPT;
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *bad_path = (const char *)sqlite3_column_text(stmt, 0);
        (void)fprintf(stderr, "ERROR store.corrupt table=projects bad_root_path=%s\n",
                      bad_path ? bad_path : "(null)");
        verdict = CBM_INTEGRITY_CORRUPT;
    }
    sqlite3_finalize(stmt);
    if (verdict != CBM_INTEGRITY_OK) {
        return verdict;
    }

    /* ── Deep check: walk the btrees for page-level damage (#1037) ──
     * The shallow check above passes for a DB whose projects table is intact
     * but whose node/edge btrees are torn (observed: 185k nodes / 6k edges with
     * PRAGMA integrity_check reporting btreeInitPage errors). Only quick_check
     * catches that. quick_check is O(db size); this function runs only on the
     * quarantine decision path, never on hot opens. */
    rc = sqlite3_prepare_v2(s->db, "PRAGMA quick_check(1);", CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return st_rc_is_transient(rc) ? CBM_INTEGRITY_TRANSIENT : CBM_INTEGRITY_CORRUPT;
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *res = (const char *)sqlite3_column_text(stmt, 0);
        if (!res || strcmp(res, "ok") != 0) {
            (void)fprintf(stderr, "ERROR store.corrupt quick_check=%s\n", res ? res : "(null)");
            verdict = CBM_INTEGRITY_CORRUPT;
        }
    } else {
        int step_rc = sqlite3_errcode(s->db);
        verdict = st_rc_is_transient(step_rc) ? CBM_INTEGRITY_TRANSIENT : CBM_INTEGRITY_CORRUPT;
    }
    sqlite3_finalize(stmt);
    return verdict;
}

bool cbm_store_check_integrity(cbm_store_t *s) {
    if (!s || !s->db) {
        return false;
    }

    /* Each project gets its own .db file, so the projects table should have
     * exactly 1 row. More than 5 rows is definitely corrupt (allows some slack
     * for edge cases). Also check that root_path looks like a real path. */
    sqlite3_stmt *stmt = NULL;
    int rc =
        sqlite3_prepare_v2(s->db, "SELECT count(*) FROM projects;", CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return false;
    }

    bool ok = true;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        int row_count = sqlite3_column_int(stmt, 0);
        if (row_count > ST_MAX_ROW_CHECK) {
            (void)fprintf(stderr, "ERROR store.corrupt table=projects rows=%d (expected 1)\n",
                          row_count);
            ok = false;
        }
    }
    sqlite3_finalize(stmt);

    if (ok) {
        /* Check that root_path in projects table starts with '/' or a drive
         * letter. Corrupt DBs often have numeric strings like "826" in
         * root_path. Drive letters may be upper- OR lower-case on Windows
         * (e.g. "c:/repo", "y:/share") — rejecting lowercase here flagged
         * valid Windows paths as corrupt and deleted the DB (#227/#367). */
        rc = sqlite3_prepare_v2(s->db,
                                "SELECT root_path FROM projects WHERE root_path != '' "
                                "AND NOT (substr(root_path, 1, 1) = '/' "
                                "OR (substr(root_path, 1, 1) BETWEEN 'A' AND 'Z') "
                                "OR (substr(root_path, 1, 1) BETWEEN 'a' AND 'z')) LIMIT 1;",
                                CBM_NOT_FOUND, &stmt, NULL);
        if (rc == SQLITE_OK) {
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *bad_path = (const char *)sqlite3_column_text(stmt, 0);
                (void)fprintf(stderr, "ERROR store.corrupt table=projects bad_root_path=%s\n",
                              bad_path ? bad_path : "(null)");
                ok = false;
            }
            sqlite3_finalize(stmt);
        }
    }

    return ok;
}

cbm_store_t *cbm_store_open(const char *project) {
    if (!project) {
        return NULL;
    }
    if (!cbm_validate_project_name(project)) {
        return NULL;
    }
    const char *cdir = cbm_resolve_cache_dir();
    if (!cdir) {
        cdir = cbm_tmpdir();
    }
    char path[CBM_SZ_1K];
    snprintf(path, sizeof(path), "%s/%s.db", cdir, project);
    return store_open_internal(path, false, true);
}

static void finalize_stmt(sqlite3_stmt **s) {
    if (*s) {
        sqlite3_finalize(*s);
        *s = NULL;
    }
}

void cbm_store_close(cbm_store_t *s) {
    if (!s) {
        return;
    }
    cbm_store_read_batch_end(s);

    /* Checkpoint WAL before close to prevent orphan WAL accumulation.
     * Best-effort — silently skips if concurrent reader holds a lock. */
    if (s->db && s->db_path) {
        (void)sqlite3_wal_checkpoint_v2(s->db, NULL, SQLITE_CHECKPOINT_PASSIVE, NULL, NULL);
    }

    /* Finalize all cached statements */
    finalize_stmt(&s->stmt_upsert_node);
    finalize_stmt(&s->stmt_find_node_by_id);
    finalize_stmt(&s->stmt_find_node_by_qn);
    finalize_stmt(&s->stmt_find_node_by_qn_any);
    finalize_stmt(&s->stmt_find_nodes);
    finalize_stmt(&s->stmt_find_nodes_by_name);
    finalize_stmt(&s->stmt_find_nodes_by_name_any);
    finalize_stmt(&s->stmt_find_nodes_by_label);
    finalize_stmt(&s->stmt_find_nodes_by_file);
    finalize_stmt(&s->stmt_count_nodes);
    finalize_stmt(&s->stmt_delete_nodes_by_project);
    finalize_stmt(&s->stmt_delete_nodes_by_file);
    finalize_stmt(&s->stmt_delete_nodes_by_label);

    finalize_stmt(&s->stmt_insert_edge);
    finalize_stmt(&s->stmt_find_edges_by_source);
    finalize_stmt(&s->stmt_find_edges_by_target);
    finalize_stmt(&s->stmt_find_edges_by_source_type);
    finalize_stmt(&s->stmt_find_edges_by_target_type);
    finalize_stmt(&s->stmt_find_edges_by_type);
    finalize_stmt(&s->stmt_count_edges);
    finalize_stmt(&s->stmt_count_edges_by_type);
    finalize_stmt(&s->stmt_delete_edges_by_project);
    finalize_stmt(&s->stmt_delete_edges_by_type);

    finalize_stmt(&s->stmt_upsert_project);
    finalize_stmt(&s->stmt_get_project);
    finalize_stmt(&s->stmt_list_projects);
    finalize_stmt(&s->stmt_delete_project);

    finalize_stmt(&s->stmt_upsert_file_hash);
    finalize_stmt(&s->stmt_get_file_hashes);
    finalize_stmt(&s->stmt_delete_file_hash);
    finalize_stmt(&s->stmt_delete_file_hashes);

    /* Use sqlite3_close_v2 — auto-deallocates when last statement finalizes.
     * Prevents ASan false-positive leaks from sqlite3 internal state. */
    sqlite3_close_v2(s->db);
    cbm_graph_mem_release(s->graph_mem);
    safe_str_free(&s->db_path);
    free(s);
}

sqlite3 *cbm_store_get_db(cbm_store_t *s) {
    return s ? s->db : NULL;
}

int cbm_store_exec(cbm_store_t *s, const char *sql) {
    return exec_sql(s, sql);
}

const char *cbm_store_error(cbm_store_t *s) {
    return s ? s->errbuf : "null store";
}

/* ── Transaction ────────────────────────────────────────────────── */

int cbm_store_begin(cbm_store_t *s) {
    return exec_sql(s, "BEGIN IMMEDIATE;");
}

int cbm_store_commit(cbm_store_t *s) {
    return exec_sql(s, "COMMIT;");
}

int cbm_store_rollback(cbm_store_t *s) {
    return exec_sql(s, "ROLLBACK;");
}

/* One exclusive native progress owner per connection. SQLite has no getter
 * for an externally installed handler; direct replacement during this borrow
 * is outside the request-owned connection contract. */
static bool store_progress_acquire(cbm_store_t *s, const void *owner, int interval,
                                   int (*callback)(void *), void *context) {
    if (!s || !s->db || !owner || s->progress_owner) {
        return false;
    }
    s->progress_owner = owner;
    sqlite3_progress_handler(s->db, interval, callback, context);
    return true;
}

static bool store_progress_release(cbm_store_t *s, const void *owner) {
    if (!s || !s->db || s->progress_owner != owner) {
        return false;
    }
    sqlite3_progress_handler(s->db, 0, NULL, NULL);
    s->progress_owner = NULL;
    return true;
}

/* ── Checkpoint ─────────────────────────────────────────────────── */

int cbm_store_checkpoint(cbm_store_t *s) {
    if (!s) {
        return CBM_STORE_ERR;
    }
    /* PASSIVE never blocks readers and never truncates either file.
     * SQLite recommends PASSIVE for shared databases.
     * See https://www.sqlite.org/c3ref/c_checkpoint_full.html */
    int wal_frames = 0;
    int checkpointed = 0;
    int rc = sqlite3_wal_checkpoint_v2(s->db, NULL, SQLITE_CHECKPOINT_PASSIVE, &wal_frames,
                                       &checkpointed);
    if (rc != SQLITE_OK) {
        store_set_error_sqlite(s, "checkpoint");
        return CBM_STORE_ERR;
    }
    /* #1083: a large WAL that a PASSIVE checkpoint can't fully reset — because
     * concurrent readers hold marks — is the checkpoint-starvation signal. Warn
     * so an operator can see it (and the driving processes) before the -wal file
     * fills the disk; journal_size_limit only reclaims once a reset succeeds.
     * wal_frames = frames in the WAL, checkpointed = frames reclaimed this pass. */
    if (wal_frames >= ST_WAL_STARVE_WARN_FRAMES && checkpointed < wal_frames) {
        char frames_buf[ST_BUF_16];
        char ckpt_buf[ST_BUF_16];
        snprintf(frames_buf, sizeof(frames_buf), "%d", wal_frames);
        snprintf(ckpt_buf, sizeof(ckpt_buf), "%d", checkpointed);
        cbm_log_warn("store.wal.starving", "wal_frames", frames_buf, "checkpointed", ckpt_buf,
                     "hint",
                     "concurrent readers block the WAL reset — the -wal file keeps growing");
    }
    return exec_sql(s, "PRAGMA optimize;");
}

static int prepare_sqlite_for_publish(sqlite3 *db) {
    if (!db) {
        return CBM_STORE_ERR;
    }
    int log_frames = -1;
    int checkpointed_frames = -1;
    int rc = sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_TRUNCATE, &log_frames,
                                       &checkpointed_frames);
    if (rc != SQLITE_OK || (log_frames >= 0 && checkpointed_frames != log_frames)) {
        return CBM_STORE_ERR;
    }

    sqlite3_stmt *stmt = NULL;
    rc = sqlite3_prepare_v2(db, "PRAGMA journal_mode=DELETE;", CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return CBM_STORE_ERR;
    }
    bool delete_mode = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *mode = (const char *)sqlite3_column_text(stmt, 0);
        delete_mode = mode && strcmp(mode, "delete") == 0;
    }
    sqlite3_finalize(stmt);
    return delete_mode ? CBM_STORE_OK : CBM_STORE_ERR;
}

int cbm_store_prepare_for_publish(cbm_store_t *s) {
    if (!s || !s->db) {
        return CBM_STORE_ERR;
    }
    return prepare_sqlite_for_publish(s->db);
}

int cbm_store_prepare_path_for_replace(const char *path) {
    if (!path) {
        return CBM_STORE_ERR;
    }
    char prepare_path[4096];
    if (!cbm_path_for_file_api(path, prepare_path, sizeof(prepare_path))) {
        return CBM_STORE_ERR;
    }
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(prepare_path, &db, SQLITE_OPEN_READWRITE, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_close(db);
        return CBM_STORE_ERR;
    }
    sqlite3_busy_timeout(db, 10000);
    int result = prepare_sqlite_for_publish(db);
    if (sqlite3_close(db) != SQLITE_OK) {
        result = CBM_STORE_ERR;
    }
    return result;
}

int cbm_store_backup_path(const char *source_path, const char *staging_path) {
    if (!source_path || !staging_path) {
        return CBM_STORE_ERR;
    }
    if (cbm_remove_db_sidecars(staging_path) != 0) {
        return CBM_STORE_ERR;
    }

    char source_api[4096];
    char staging_api[4096];
    if (!cbm_path_for_file_api(source_path, source_api, sizeof(source_api)) ||
        !cbm_path_for_file_api(staging_path, staging_api, sizeof(staging_api))) {
        return CBM_STORE_ERR;
    }
    sqlite3 *source = NULL;
    sqlite3 *dest = NULL;
    int rc = sqlite3_open_v2(source_api, &source, SQLITE_OPEN_READONLY, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_close(source);
        return CBM_STORE_ERR;
    }
    sqlite3_busy_timeout(source, 10000);
    rc = sqlite3_open_v2(staging_api, &dest, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_close(dest);
        sqlite3_close(source);
        return CBM_STORE_ERR;
    }
    sqlite3_busy_timeout(dest, 10000);

    sqlite3_backup *backup = sqlite3_backup_init(dest, "main", source, "main");
    int result = CBM_STORE_ERR;
    if (backup) {
        int step_rc = sqlite3_backup_step(backup, CBM_NOT_FOUND);
        int finish_rc = sqlite3_backup_finish(backup);
        if (step_rc == SQLITE_DONE && finish_rc == SQLITE_OK) {
            result = CBM_STORE_OK;
        }
    }
    if (sqlite3_close(dest) != SQLITE_OK) {
        result = CBM_STORE_ERR;
    }
    if (sqlite3_close(source) != SQLITE_OK) {
        result = CBM_STORE_ERR;
    }
    return result;
}

int cbm_store_seal_for_atomic_publish(cbm_store_t *s) {
    if (!s || !s->db) {
        return CBM_STORE_ERR;
    }

    /* Bulk indexing deliberately relaxes synchronous writes. Restore the
     * strongest durability before copying WAL pages into the database file.
     * This staging connection is exclusively owned by the publisher. */
    if (exec_sql(s, "PRAGMA synchronous = FULL;") != CBM_STORE_OK) {
        return CBM_STORE_ERR;
    }

    int log_frames = 0;
    int checkpointed_frames = 0;
    int rc = sqlite3_wal_checkpoint_v2(s->db, NULL, SQLITE_CHECKPOINT_TRUNCATE, &log_frames,
                                       &checkpointed_frames);
    if (rc != SQLITE_OK) {
        snprintf(s->errbuf, sizeof(s->errbuf), "seal checkpoint: %s (log=%d checkpointed=%d)",
                 sqlite3_errstr(rc), log_frames, checkpointed_frames);
        return CBM_STORE_ERR;
    }

    /* PRAGMA journal_mode returns the mode SQLite actually entered. sqlite3_exec
     * would discard that result and could falsely report a successful seal. */
    sqlite3_stmt *stmt = NULL;
    rc = sqlite3_prepare_v2(s->db, "PRAGMA journal_mode = DELETE;", CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        store_set_error_sqlite(s, "seal journal_mode prepare");
        return CBM_STORE_ERR;
    }

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        store_set_error_sqlite(s, "seal journal_mode step");
        sqlite3_finalize(stmt);
        return CBM_STORE_ERR;
    }
    const char *mode = (const char *)sqlite3_column_text(stmt, 0);
    bool is_delete = mode && sqlite3_stricmp(mode, "delete") == 0;

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "seal journal_mode completion");
        sqlite3_finalize(stmt);
        return CBM_STORE_ERR;
    }
    rc = sqlite3_finalize(stmt);
    if (rc != SQLITE_OK) {
        store_set_error_sqlite(s, "seal journal_mode finalize");
        return CBM_STORE_ERR;
    }
    if (!is_delete) {
        store_set_error(s, "seal journal_mode did not enter delete mode");
        return CBM_STORE_ERR;
    }

    return CBM_STORE_OK;
}

int cbm_store_seal_existing_path_for_replace(const char *db_path) {
    if (!db_path || !db_path[0]) {
        return CBM_STORE_ERR;
    }

    /* Normalize to the Windows file-API form exactly as the primary open does
     * (cbm_store_open_internal). SQLite's win VFS needs the wide-round-tripped
     * path; the raw UTF-8 string fails to open a file that was WRITTEN through
     * the normalized form, so re-sealing a just-indexed generation returned -1
     * and finalize misreported it as "repo has no source files". */
    char seal_path[4096];
    if (!cbm_path_for_file_api(db_path, seal_path, sizeof(seal_path))) {
        return CBM_STORE_ERR;
    }
    cbm_store_t maintenance = {0};
    int rc = sqlite3_open_v2(seal_path, &maintenance.db, SQLITE_OPEN_READWRITE, NULL);
    if (rc != SQLITE_OK) {
        int primary = rc & 0xff;
        sqlite3_close(maintenance.db);
        return primary == SQLITE_CORRUPT || primary == SQLITE_NOTADB || primary == SQLITE_FORMAT
                   ? CBM_STORE_NOT_FOUND
                   : CBM_STORE_ERR;
    }
    (void)sqlite3_busy_timeout(maintenance.db, 10000);

    sqlite3_stmt *stmt = NULL;
    rc = sqlite3_prepare_v2(maintenance.db, "PRAGMA quick_check(1);", CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        int primary = rc & 0xff;
        sqlite3_close(maintenance.db);
        return primary == SQLITE_BUSY || primary == SQLITE_LOCKED || primary == SQLITE_READONLY ||
                       primary == SQLITE_CANTOPEN || primary == SQLITE_IOERR
                   ? CBM_STORE_ERR
                   : CBM_STORE_NOT_FOUND;
    }
    rc = sqlite3_step(stmt);
    const char *result = rc == SQLITE_ROW ? (const char *)sqlite3_column_text(stmt, 0) : NULL;
    bool structurally_valid = result && strcmp(result, "ok") == 0;
    int finalize_rc = sqlite3_finalize(stmt);
    if (!structurally_valid || finalize_rc != SQLITE_OK) {
        int primary = rc & 0xff;
        sqlite3_close(maintenance.db);
        return primary == SQLITE_BUSY || primary == SQLITE_LOCKED || primary == SQLITE_READONLY ||
                       primary == SQLITE_CANTOPEN || primary == SQLITE_IOERR
                   ? CBM_STORE_ERR
                   : CBM_STORE_NOT_FOUND;
    }

    /* A structurally valid SQLite file that is not recognizably a codebase
     * graph is incompatible at this destination and must be preserved before
     * replacement. Legacy graph schemas still pass this shallow identity
     * check and can be sealed without running init_schema(). */
    if (!cbm_store_check_integrity(&maintenance)) {
        sqlite3_close(maintenance.db);
        return CBM_STORE_NOT_FOUND;
    }

    int seal_rc = cbm_store_seal_for_atomic_publish(&maintenance);
    sqlite3_close(maintenance.db);
    return seal_rc;
}

/* ── Project CRUD ───────────────────────────────────────────────── */

static int rollback_savepoint_preserving_error(cbm_store_t *s, const char *rollback_sql,
                                               const char *release_sql) {
    char saved_error[sizeof(s->errbuf)];
    snprintf(saved_error, sizeof(saved_error), "%s", s->errbuf);
    (void)sqlite3_exec(s->db, rollback_sql, NULL, NULL, NULL);
    (void)sqlite3_exec(s->db, release_sql, NULL, NULL, NULL);
    snprintf(s->errbuf, sizeof(s->errbuf), "%s", saved_error);
    return CBM_STORE_ERR;
}

static bool generation_uid_is_canonical(const char *uid) {
    if (!uid || strlen(uid) != 16) {
        return false;
    }
    for (size_t i = 0; i < 16; i++) {
        if (!((uid[i] >= '0' && uid[i] <= '9') || (uid[i] >= 'a' && uid[i] <= 'f'))) {
            return false;
        }
    }
    return true;
}

static bool generation_counter_parse(const char *text, uint64_t *out) {
    if (!text || !text[0] || (text[0] == '0' && text[1] != '\0')) {
        return false;
    }
    uint64_t value = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        uint64_t digit = (uint64_t)(*p - '0');
        if (value > (UINT64_MAX - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

/* Read and validate the two generation keys. Extra store_meta keys belong to
 * other store features and are deliberately ignored. */
static int generation_metadata_read(cbm_store_t *s, bool *absent, char uid[17], char counter[21],
                                    uint64_t *counter_value) {
    *absent = false;
    sqlite3_stmt *object = NULL;
    int rc = sqlite3_prepare_v2(s->db,
                                "SELECT type FROM sqlite_schema WHERE name='store_meta' "
                                "AND type IN ('table','view') LIMIT 1;",
                                CBM_NOT_FOUND, &object, NULL);
    if (rc != SQLITE_OK) {
        store_set_error_sqlite(s, "store generation schema probe prepare");
        return CBM_STORE_ERR;
    }
    rc = sqlite3_step(object);
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(object);
        *absent = true;
        return CBM_STORE_OK;
    }
    if (rc != SQLITE_ROW) {
        store_set_error_sqlite(s, "store generation schema probe");
        sqlite3_finalize(object);
        return CBM_STORE_ERR;
    }
    const char *object_type = (const char *)sqlite3_column_text(object, 0);
    bool is_table = object_type && strcmp(object_type, "table") == 0;
    sqlite3_finalize(object);
    if (!is_table) {
        store_set_error(s, "store generation metadata is not a table");
        return CBM_STORE_ERR;
    }

    sqlite3_stmt *stmt = NULL;
    rc = sqlite3_prepare_v2(s->db,
                            "SELECT k, v, typeof(v) FROM store_meta "
                            "WHERE k IN ('db_uid','mutation_gen') ORDER BY k;",
                            CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        store_set_error_sqlite(s, "store generation metadata prepare");
        return CBM_STORE_ERR;
    }
    bool have_uid = false;
    bool have_counter = false;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *key = (const char *)sqlite3_column_text(stmt, 0);
        const char *value = (const char *)sqlite3_column_text(stmt, 1);
        const char *value_type = (const char *)sqlite3_column_text(stmt, 2);
        if (!key || !value || !value_type || strcmp(value_type, "text") != 0) {
            store_set_error(s, "store generation metadata has a non-text value");
            sqlite3_finalize(stmt);
            return CBM_STORE_ERR;
        }
        if ((size_t)sqlite3_column_bytes(stmt, 0) != strlen(key) ||
            (size_t)sqlite3_column_bytes(stmt, 1) != strlen(value) ||
            (size_t)sqlite3_column_bytes(stmt, 2) != strlen(value_type)) {
            store_set_error(s, "store generation metadata contains an embedded NUL");
            sqlite3_finalize(stmt);
            return CBM_STORE_ERR;
        }
        if (strcmp(key, "db_uid") == 0 && !have_uid && generation_uid_is_canonical(value)) {
            snprintf(uid, 17, "%s", value);
            have_uid = true;
        } else if (strcmp(key, "mutation_gen") == 0 && !have_counter &&
                   generation_counter_parse(value, counter_value)) {
            snprintf(counter, 21, "%s", value);
            have_counter = true;
        } else {
            store_set_error(s, "store generation metadata is malformed");
            sqlite3_finalize(stmt);
            return CBM_STORE_ERR;
        }
    }
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "store generation metadata scan");
        sqlite3_finalize(stmt);
        return CBM_STORE_ERR;
    }
    sqlite3_finalize(stmt);
    if (!have_uid || !have_counter) {
        store_set_error(s, "store generation metadata is incomplete");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

int cbm_store_generation_advance(cbm_store_t *s) {
    static const char savepoint[] = "SAVEPOINT cbm_generation_advance;";
    static const char rollback[] = "ROLLBACK TO cbm_generation_advance;";
    static const char release[] = "RELEASE cbm_generation_advance;";
    if (!s || !s->db) {
        return CBM_STORE_ERR;
    }
    int rc = SQLITE_OK;
    if (exec_sql(s, savepoint) != CBM_STORE_OK) {
        return CBM_STORE_ERR;
    }

    bool absent = false;
    char uid[17] = {0};
    char counter[21] = {0};
    uint64_t counter_value = 0;
    if (generation_metadata_read(s, &absent, uid, counter, &counter_value) != CBM_STORE_OK) {
        return rollback_savepoint_preserving_error(s, rollback, release);
    }
    if (absent) {
        if (sqlite3_exec(s->db,
                         "CREATE TABLE store_meta (k TEXT PRIMARY KEY, v TEXT NOT NULL);"
                         "INSERT INTO store_meta VALUES"
                         "('db_uid', lower(hex(randomblob(8))));"
                         "INSERT INTO store_meta VALUES('mutation_gen','0');",
                         NULL, NULL, NULL) != SQLITE_OK) {
            store_set_error_sqlite(s, "store generation metadata create");
            return rollback_savepoint_preserving_error(s, rollback, release);
        }
        if (generation_metadata_read(s, &absent, uid, counter, &counter_value) != CBM_STORE_OK ||
            absent) {
            if (absent) {
                store_set_error(s, "store generation metadata create did not persist");
            }
            return rollback_savepoint_preserving_error(s, rollback, release);
        }
    }
    if (counter_value == UINT64_MAX) {
        store_set_error(s, "store generation mutation counter overflow");
        return rollback_savepoint_preserving_error(s, rollback, release);
    }

    char next_counter[21];
    snprintf(next_counter, sizeof(next_counter), "%llu", (unsigned long long)(counter_value + 1));
    sqlite3_stmt *update = NULL;
    if (sqlite3_prepare_v2(s->db, "UPDATE store_meta SET v=?1 WHERE k='mutation_gen' AND v=?2;",
                           CBM_NOT_FOUND, &update, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "store generation advance prepare");
        return rollback_savepoint_preserving_error(s, rollback, release);
    }
    bind_text(update, SKIP_ONE, next_counter);
    bind_text(update, ST_COL_2, counter);
    rc = sqlite3_step(update);
    sqlite3_finalize(update);
    if (rc != SQLITE_DONE || sqlite3_changes(s->db) != 1) {
        if (rc != SQLITE_DONE) {
            store_set_error_sqlite(s, "store generation advance");
        } else {
            store_set_error(s, "store generation advance changed an unexpected row count");
        }
        return rollback_savepoint_preserving_error(s, rollback, release);
    }
    if (exec_sql(s, release) != CBM_STORE_OK) {
        return rollback_savepoint_preserving_error(s, rollback, release);
    }
    return CBM_STORE_OK;
}

int cbm_store_upsert_project(cbm_store_t *s, const char *name, const char *root_path) {
    static const char savepoint[] = "SAVEPOINT cbm_upsert_project;";
    static const char rollback[] = "ROLLBACK TO cbm_upsert_project;";
    static const char release[] = "RELEASE cbm_upsert_project;";
    if (!s || !s->db || exec_sql(s, savepoint) != CBM_STORE_OK) {
        return CBM_STORE_ERR;
    }
    sqlite3_stmt *stmt =
        prepare_cached(s, &s->stmt_upsert_project,
                       "INSERT INTO projects (name, indexed_at, root_path) VALUES (?1, ?2, ?3) "
                       "ON CONFLICT(name) DO UPDATE SET indexed_at=?2, root_path=?3;");
    if (!stmt) {
        return rollback_savepoint_preserving_error(s, rollback, release);
    }

    char ts[CBM_SZ_64];
    iso_now(ts, sizeof(ts));

    bind_text(stmt, SKIP_ONE, name);
    bind_text(stmt, ST_COL_2, ts);
    bind_text(stmt, ST_COL_3, root_path);

    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "upsert_project");
        sqlite3_reset(stmt);
        return rollback_savepoint_preserving_error(s, rollback, release);
    }
    sqlite3_reset(stmt);

    if (cbm_store_generation_advance(s) != CBM_STORE_OK) {
        return rollback_savepoint_preserving_error(s, rollback, release);
    }
    if (exec_sql(s, release) != CBM_STORE_OK) {
        return rollback_savepoint_preserving_error(s, rollback, release);
    }
    return CBM_STORE_OK;
}

/* Opaque store generation for pagination cursors: "u<db_uid>g<mutation_gen>",
 * or "legacy" only when the DB genuinely predates store_meta. */
int cbm_store_generation(cbm_store_t *s, char *buf, size_t bufsz) {
    if (!s || !s->db || !buf || bufsz == 0) {
        return CBM_STORE_ERR;
    }
    bool absent = false;
    char uid[17] = {0};
    char counter[21] = {0};
    uint64_t counter_value = 0;
    if (generation_metadata_read(s, &absent, uid, counter, &counter_value) != CBM_STORE_OK) {
        buf[0] = '\0';
        return CBM_STORE_ERR;
    }
    (void)counter_value;
    int written =
        absent ? snprintf(buf, bufsz, "legacy") : snprintf(buf, bufsz, "u%sg%s", uid, counter);
    if (written < 0 || (size_t)written >= bufsz) {
        buf[0] = '\0';
        store_set_error(s, "store generation output buffer is too small");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

int cbm_store_get_project(cbm_store_t *s, const char *name, cbm_project_t *out) {
    sqlite3_stmt *stmt =
        prepare_cached(s, &s->stmt_get_project,
                       "SELECT name, indexed_at, root_path FROM projects WHERE name = ?1;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, name);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        out->name = heap_strdup((const char *)sqlite3_column_text(stmt, 0));
        out->indexed_at = heap_strdup((const char *)sqlite3_column_text(stmt, SKIP_ONE));
        out->root_path = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_2));
        /* Cached SELECT statements must not remain parked on SQLITE_ROW.
         * Besides retaining a read transaction, an active reader prevents
         * publication from switching a fully-written staging database out of
         * WAL mode before the atomic rename. All result text is owned by the
         * caller at this point, so release the reader immediately. */
        sqlite3_reset(stmt);
        return CBM_STORE_OK;
    }
    sqlite3_reset(stmt);
    return CBM_STORE_NOT_FOUND;
}

int cbm_store_list_projects(cbm_store_t *s, cbm_project_t **out, int *count) {
    sqlite3_stmt *stmt =
        prepare_cached(s, &s->stmt_list_projects,
                       "SELECT name, indexed_at, root_path FROM projects ORDER BY name;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    /* Collect into dynamic array */
    int cap = ST_INIT_CAP_8;
    int n = 0;
    cbm_project_t *arr = malloc(cap * sizeof(cbm_project_t));

    int scan_rc1;
    while ((scan_rc1 = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n >= cap) {
            cap *= ST_GROWTH;
            arr = safe_realloc(arr, cap * sizeof(cbm_project_t));
        }
        arr[n].name = heap_strdup((const char *)sqlite3_column_text(stmt, 0));
        arr[n].indexed_at = heap_strdup((const char *)sqlite3_column_text(stmt, SKIP_ONE));
        arr[n].root_path = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_2));
        n++;
    }
    if (scan_rc1 != SQLITE_DONE) { /* SCANCHK:1:stmt */
        store_set_error_sqlite(s, "row scan aborted");
        cbm_store_free_projects(arr, n);
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }

    *out = arr;
    *count = n;
    return CBM_STORE_OK;
}

/* ── Node CRUD ──────────────────────────────────────────────────── */

int64_t cbm_store_upsert_node(cbm_store_t *s, const cbm_node_t *n) {
    sqlite3_stmt *stmt =
        prepare_cached(s, &s->stmt_upsert_node,
                       "INSERT INTO nodes (project, label, name, qualified_name, file_path, "
                       "start_line, end_line, properties) "
                       "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) "
                       "ON CONFLICT(project, qualified_name) DO UPDATE SET "
                       "label=?2, name=?3, file_path=?5, start_line=?6, end_line=?7, properties=?8 "
                       "RETURNING id;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, safe_str(n->project));
    bind_text(stmt, ST_COL_2, safe_str(n->label));
    bind_text(stmt, ST_COL_3, safe_str(n->name));
    bind_text(stmt, ST_COL_4, safe_str(n->qualified_name));
    bind_text(stmt, ST_COL_5, safe_str(n->file_path));
    sqlite3_bind_int(stmt, ST_COL_6, n->start_line);
    sqlite3_bind_int(stmt, ST_COL_7, n->end_line);
    bind_text(stmt, ST_COL_8, safe_props(n->properties_json));

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        int64_t id = sqlite3_column_int64(stmt, 0);
        sqlite3_reset(stmt); /* unblock COMMIT — RETURNING leaves stmt active */
        return id;
    }
    sqlite3_reset(stmt);
    store_set_error_sqlite(s, "upsert_node");
    return CBM_STORE_ERR;
}

/* Scan a node from current row of stmt. Heap-allocates strings. */
static void scan_node(sqlite3_stmt *stmt, cbm_node_t *n) {
    n->id = sqlite3_column_int64(stmt, 0);
    n->project = heap_strdup((const char *)sqlite3_column_text(stmt, SKIP_ONE));
    n->label = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_2));
    n->name = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_3));
    n->qualified_name = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_4));
    n->file_path = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_5));
    n->start_line = sqlite3_column_int(stmt, CBM_SZ_6);
    n->end_line = sqlite3_column_int(stmt, CBM_SZ_7);
    n->properties_json = heap_strdup((const char *)sqlite3_column_text(stmt, ST_COL_8));
}

static const char st_find_node_by_id_sql[] =
    "SELECT id, project, label, name, qualified_name, file_path, "
    "start_line, end_line, properties FROM nodes WHERE id = ?1;";

int cbm_store_find_node_by_id(cbm_store_t *s, int64_t id, cbm_node_t *out) {
    sqlite3_stmt *stmt = prepare_cached(s, &s->stmt_find_node_by_id, st_find_node_by_id_sql);
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    sqlite3_bind_int64(stmt, SKIP_ONE, id);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        scan_node(stmt, out);
        sqlite3_reset(stmt);
        return CBM_STORE_OK;
    }
    sqlite3_reset(stmt);
    return CBM_STORE_NOT_FOUND;
}

int cbm_store_find_node_by_qn(cbm_store_t *s, const char *project, const char *qn,
                              cbm_node_t *out) {
    if (!s || !s->db) {
        return CBM_STORE_ERR;
    }
    sqlite3_stmt *stmt =
        prepare_cached(s, &s->stmt_find_node_by_qn,
                       "SELECT id, project, label, name, qualified_name, file_path, "
                       "start_line, end_line, properties FROM nodes "
                       "WHERE project = ?1 AND qualified_name = ?2;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, project);
    bind_text(stmt, ST_COL_2, qn);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        scan_node(stmt, out);
        sqlite3_reset(stmt);
        return CBM_STORE_OK;
    }
    sqlite3_reset(stmt);
    return CBM_STORE_NOT_FOUND;
}

/* Generic: find multiple nodes by a single-column filter. */
static int find_nodes_generic(cbm_store_t *s, sqlite3_stmt **slot, const char *sql,
                              const char *project, const char *val, cbm_node_t **out, int *count) {
    if (!s || !s->db) {
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }
    sqlite3_stmt *stmt = prepare_cached(s, slot, sql);
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, project);
    if (val) {
        bind_text(stmt, ST_COL_2, val);
    }

    int cap = ST_INIT_CAP_16;
    int n = 0;
    cbm_node_t *arr = malloc(cap * sizeof(cbm_node_t));

    int scan_rc3;
    while ((scan_rc3 = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n >= cap) {
            cap *= ST_GROWTH;
            arr = safe_realloc(arr, cap * sizeof(cbm_node_t));
        }
        scan_node(stmt, &arr[n]);
        n++;
    }
    if (scan_rc3 != SQLITE_DONE) { /* SCANCHK:3:stmt */
        store_set_error_sqlite(s, "row scan aborted");
        cbm_store_free_nodes(arr, n);
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }

    *out = arr;
    *count = n;
    return CBM_STORE_OK;
}

int cbm_store_find_nodes_by_name(cbm_store_t *s, const char *project, const char *name,
                                 cbm_node_t **out, int *count) {
    if (!s) {
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }
    return find_nodes_generic(s, &s->stmt_find_nodes_by_name,
                              "SELECT id, project, label, name, qualified_name, file_path, "
                              "start_line, end_line, properties FROM nodes "
                              "WHERE project = ?1 AND name = ?2;",
                              project, name, out, count);
}

int cbm_store_find_nodes_by_label(cbm_store_t *s, const char *project, const char *label,
                                  cbm_node_t **out, int *count) {
    if (!s) {
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }
    return find_nodes_generic(s, &s->stmt_find_nodes_by_label,
                              "SELECT id, project, label, name, qualified_name, file_path, "
                              "start_line, end_line, properties FROM nodes "
                              "WHERE project = ?1 AND label = ?2;",
                              project, label, out, count);
}

int cbm_store_find_nodes_by_file(cbm_store_t *s, const char *project, const char *file_path,
                                 cbm_node_t **out, int *count) {
    if (!s) {
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }
    return find_nodes_generic(s, &s->stmt_find_nodes_by_file,
                              "SELECT id, project, label, name, qualified_name, file_path, "
                              "start_line, end_line, properties FROM nodes "
                              "WHERE project = ?1 AND file_path = ?2;",
                              project, file_path, out, count);
}

typedef struct {
    cbm_store_cancel_fn cancel;
    void *context;
} file_outline_cancel_guard_t;

static bool file_outline_cancelled(const file_outline_cancel_guard_t *guard) {
    return guard && guard->cancel && guard->cancel(guard->context);
}

static int file_outline_progress_cancel(void *context) {
    return file_outline_cancelled((const file_outline_cancel_guard_t *)context) ? 1 : 0;
}

static bool file_outline_build_sql(char *sql, size_t sql_size, bool count_only, int label_count) {
    int written =
        snprintf(sql, sql_size,
                 count_only ? "SELECT COUNT(*) FROM nodes WHERE project = ?1 AND file_path = ?2 "
                              "AND label NOT IN ('Module','Package','File','Folder','Project')"
                            : "SELECT name, label, qualified_name, start_line, end_line FROM nodes "
                              "WHERE project = ?1 AND file_path = ?2 "
                              "AND label NOT IN ('Module','Package','File','Folder','Project')");
    if (written < 0 || (size_t)written >= sql_size) {
        return false;
    }
    size_t used = (size_t)written;
    if (label_count > 0) {
        written = snprintf(sql + used, sql_size - used, " AND label IN (");
        if (written < 0 || (size_t)written >= sql_size - used) {
            return false;
        }
        used += (size_t)written;
        for (int i = 0; i < label_count; i++) {
            written = snprintf(sql + used, sql_size - used, "%s?%d", i > 0 ? "," : "", i + 3);
            if (written < 0 || (size_t)written >= sql_size - used) {
                return false;
            }
            used += (size_t)written;
        }
        written = snprintf(sql + used, sql_size - used, ")");
        if (written < 0 || (size_t)written >= sql_size - used) {
            return false;
        }
        used += (size_t)written;
    }
    if (!count_only) {
        int limit_bind = label_count + 3;
        int offset_bind = limit_bind + 1;
        written = snprintf(sql + used, sql_size - used,
                           " ORDER BY start_line, end_line, label COLLATE BINARY, "
                           "name COLLATE BINARY, qualified_name COLLATE BINARY, id "
                           "LIMIT ?%d OFFSET ?%d",
                           limit_bind, offset_bind);
        if (written < 0 || (size_t)written >= sql_size - used) {
            return false;
        }
    }
    return true;
}

static void file_outline_bind_common(sqlite3_stmt *stmt, const char *project, const char *file_path,
                                     const char *const *labels, int label_count) {
    bind_text(stmt, ST_COL_1, project);
    bind_text(stmt, ST_COL_2, file_path);
    for (int i = 0; i < label_count; i++) {
        bind_text(stmt, i + 3, labels[i]);
    }
}

void cbm_store_free_file_outline(cbm_file_outline_row_t *rows, int count) {
    if (!rows) {
        return;
    }
    for (int i = 0; i < count; i++) {
        free((char *)rows[i].name);
        free((char *)rows[i].label);
        free((char *)rows[i].qualified_name);
    }
    free(rows);
}

int cbm_store_get_file_outline(cbm_store_t *s, const char *project, const char *file_path,
                               const char *const *labels, int label_count, int limit, int offset,
                               cbm_store_cancel_fn cancel, void *cancel_context,
                               cbm_file_outline_row_t **out, int *count, int *total) {
    if (out) {
        *out = NULL;
    }
    if (count) {
        *count = 0;
    }
    if (total) {
        *total = 0;
    }
    if (!s || !s->db || !project || !project[0] || !file_path || !file_path[0] || !out || !count ||
        !total || label_count < 0 || label_count > CBM_STORE_FILE_OUTLINE_MAX_LABELS ||
        (label_count > 0 && !labels) || limit < 1 || limit > CBM_STORE_FILE_OUTLINE_MAX_LIMIT ||
        offset < 0) {
        return CBM_STORE_ERR;
    }
    for (int i = 0; i < label_count; i++) {
        if (!labels[i] || !labels[i][0]) {
            return CBM_STORE_ERR;
        }
    }

    file_outline_cancel_guard_t guard = {.cancel = cancel, .context = cancel_context};
    if (file_outline_cancelled(&guard)) {
        return CBM_STORE_CANCELLED;
    }
    /* Even a NULL cancellation callback must claim ownership: otherwise
     * this operation's cleanup could remove a surrounding scope's handler. */
    if (!store_progress_acquire(s, &guard, 1000, file_outline_progress_cancel, &guard)) {
        return CBM_STORE_ERR;
    }

    char sql[ST_SQL_BUF];
    if (!file_outline_build_sql(sql, sizeof(sql), true, label_count)) {
        store_progress_release(s, &guard);
        return CBM_STORE_ERR;
    }
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        store_set_error_sqlite(s, "file outline count prepare");
        store_progress_release(s, &guard);
        return CBM_STORE_ERR;
    }
    file_outline_bind_common(stmt, project, file_path, labels, label_count);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *total = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    if (rc == SQLITE_INTERRUPT || file_outline_cancelled(&guard)) {
        store_progress_release(s, &guard);
        *total = 0;
        return CBM_STORE_CANCELLED;
    }
    if (rc != SQLITE_ROW) {
        store_set_error_sqlite(s, "file outline count");
        store_progress_release(s, &guard);
        *total = 0;
        return CBM_STORE_ERR;
    }

    if (!file_outline_build_sql(sql, sizeof(sql), false, label_count)) {
        store_progress_release(s, &guard);
        *total = 0;
        return CBM_STORE_ERR;
    }
    stmt = NULL;
    rc = sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        store_set_error_sqlite(s, "file outline prepare");
        store_progress_release(s, &guard);
        *total = 0;
        return CBM_STORE_ERR;
    }
    file_outline_bind_common(stmt, project, file_path, labels, label_count);
    sqlite3_bind_int(stmt, label_count + 3, limit);
    sqlite3_bind_int(stmt, label_count + 4, offset);

    cbm_file_outline_row_t *rows = calloc((size_t)limit, sizeof(*rows));
    if (!rows) {
        sqlite3_finalize(stmt);
        store_progress_release(s, &guard);
        *total = 0;
        return CBM_STORE_ERR;
    }
    size_t text_bytes = 0U;
    int n = 0;
    bool was_cancelled = false;
    for (;;) {
        if (file_outline_cancelled(&guard)) {
            was_cancelled = true;
            break;
        }
        rc = sqlite3_step(stmt);
        if (rc != SQLITE_ROW) {
            break;
        }
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        const char *label = (const char *)sqlite3_column_text(stmt, 1);
        const char *qn = (const char *)sqlite3_column_text(stmt, 2);
        size_t row_bytes = (size_t)sqlite3_column_bytes(stmt, 0) +
                           (size_t)sqlite3_column_bytes(stmt, 1) +
                           (size_t)sqlite3_column_bytes(stmt, 2) + 3U;
        if (row_bytes > CBM_STORE_FILE_OUTLINE_MAX_TEXT_BYTES - text_bytes) {
            sqlite3_finalize(stmt);
            store_progress_release(s, &guard);
            cbm_store_free_file_outline(rows, n);
            *total = 0;
            return CBM_STORE_SCAN_LIMIT;
        }
        rows[n].name = heap_strdup(name ? name : "");
        rows[n].label = heap_strdup(label ? label : "");
        rows[n].qualified_name = heap_strdup(qn ? qn : "");
        rows[n].start_line = sqlite3_column_int(stmt, 3);
        rows[n].end_line = sqlite3_column_int(stmt, 4);
        if (!rows[n].name || !rows[n].label || !rows[n].qualified_name) {
            sqlite3_finalize(stmt);
            store_progress_release(s, &guard);
            cbm_store_free_file_outline(rows, n + 1);
            *total = 0;
            return CBM_STORE_ERR;
        }
        text_bytes += row_bytes;
        n++;
    }
    was_cancelled = was_cancelled || rc == SQLITE_INTERRUPT || file_outline_cancelled(&guard);
    sqlite3_finalize(stmt);
    store_progress_release(s, &guard);
    if (was_cancelled) {
        cbm_store_free_file_outline(rows, n);
        *total = 0;
        return CBM_STORE_CANCELLED;
    }
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "file outline rows");
        cbm_store_free_file_outline(rows, n);
        *total = 0;
        return CBM_STORE_ERR;
    }

    *out = rows;
    *count = n;
    return CBM_STORE_OK;
}

int cbm_store_count_nodes(cbm_store_t *s, const char *project) {
    if (!s || !s->db) {
        return 0;
    }
    sqlite3_stmt *stmt =
        prepare_cached(s, &s->stmt_count_nodes, "SELECT COUNT(*) FROM nodes WHERE project = ?1;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, project);
    /* A step that does not yield a row is a failed read (SQLITE_CORRUPT,
     * SQLITE_BUSY, SQLITE_IOERR), not a count of zero. Report it through the
     * error channel this function already uses for a failed prepare, so a
     * caller cannot mistake an unreadable table for an empty project. */
    int count = CBM_STORE_ERR;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        count = sqlite3_column_int(stmt, 0);
    }
    sqlite3_reset(stmt);
    return count;
}

/* ── Edge CRUD ──────────────────────────────────────────────────── */

int64_t cbm_store_insert_edge(cbm_store_t *s, const cbm_edge_t *e) {
    /* Conflict target includes local_name_gen (#768) so IMPORTS edges with
     * different local_name coexist while re-inserting the same import still
     * upserts. Must match the table's UNIQUE constraint in init_schema. */
    sqlite3_stmt *stmt =
        prepare_cached(s, &s->stmt_insert_edge,
                       "INSERT INTO edges (project, source_id, target_id, type, properties) "
                       "VALUES (?1, ?2, ?3, ?4, ?5) "
                       "ON CONFLICT(source_id, target_id, type, local_name_gen) DO UPDATE SET "
                       "properties = json_patch(properties, ?5) "
                       "RETURNING id;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, safe_str(e->project));
    sqlite3_bind_int64(stmt, PAIR_LEN, e->source_id);
    sqlite3_bind_int64(stmt, CBM_SZ_3, e->target_id);
    bind_text(stmt, ST_COL_4, safe_str(e->type));
    bind_text(stmt, ST_COL_5, safe_props(e->properties_json));

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        int64_t id = sqlite3_column_int64(stmt, 0);
        sqlite3_reset(stmt); /* unblock COMMIT — RETURNING leaves stmt active */
        return id;
    }
    sqlite3_reset(stmt);
    store_set_error_sqlite(s, "insert_edge");
    return CBM_STORE_ERR;
}

/* Scan an edge from current row of stmt. */
static void scan_edge(sqlite3_stmt *stmt, cbm_edge_t *e) {
    e->id = sqlite3_column_int64(stmt, 0);
    e->project = heap_strdup((const char *)sqlite3_column_text(stmt, SKIP_ONE));
    e->source_id = sqlite3_column_int64(stmt, CBM_SZ_2);
    e->target_id = sqlite3_column_int64(stmt, CBM_SZ_3);
    e->type = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_4));
    e->properties_json = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_5));
}

/* Generic: find multiple edges by a filter. */
static int find_edges_generic(cbm_store_t *s, sqlite3_stmt **slot, const char *sql,
                              void (*bind_fn)(sqlite3_stmt *, const void *), const void *bind_data,
                              cbm_edge_t **out, int *count) {
    if (!s || !s->db) {
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }
    sqlite3_stmt *stmt = prepare_cached(s, slot, sql);
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_fn(stmt, bind_data);

    int cap = ST_INIT_CAP_16;
    int n = 0;
    cbm_edge_t *arr = malloc(cap * sizeof(cbm_edge_t));

    int scan_rc4;
    while ((scan_rc4 = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n >= cap) {
            cap *= ST_GROWTH;
            arr = safe_realloc(arr, cap * sizeof(cbm_edge_t));
        }
        scan_edge(stmt, &arr[n]);
        n++;
    }
    if (scan_rc4 != SQLITE_DONE) { /* SCANCHK:4:stmt */
        store_set_error_sqlite(s, "row scan aborted");
        cbm_store_free_edges(arr, n);
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }

    *out = arr;
    *count = n;
    return CBM_STORE_OK;
}

/* Bind helpers for edge queries */
typedef struct {
    int64_t id;
    const char *type;
} bind_id_type_t;
typedef struct {
    const char *project;
    const char *type;
} bind_proj_type_t;

static void bind_id_and_type(sqlite3_stmt *stmt, const void *data) {
    const bind_id_type_t *b = data;
    sqlite3_bind_int64(stmt, SKIP_ONE, b->id);
    bind_text(stmt, ST_COL_2, b->type);
}

static void bind_proj_and_type(sqlite3_stmt *stmt, const void *data) {
    const bind_proj_type_t *b = data;
    bind_text(stmt, SKIP_ONE, b->project);
    bind_text(stmt, ST_COL_2, b->type);
}

int cbm_store_find_edges_by_source_type(cbm_store_t *s, int64_t source_id, const char *type,
                                        cbm_edge_t **out, int *count) {
    bind_id_type_t b = {source_id, type};
    return find_edges_generic(s, &s->stmt_find_edges_by_source_type,
                              "SELECT id, project, source_id, target_id, type, properties "
                              "FROM edges WHERE source_id = ?1 AND type = ?2;",
                              bind_id_and_type, &b, out, count);
}

int cbm_store_find_edges_by_target_type(cbm_store_t *s, int64_t target_id, const char *type,
                                        cbm_edge_t **out, int *count) {
    bind_id_type_t b = {target_id, type};
    return find_edges_generic(s, &s->stmt_find_edges_by_target_type,
                              "SELECT id, project, source_id, target_id, type, properties "
                              "FROM edges WHERE target_id = ?1 AND type = ?2;",
                              bind_id_and_type, &b, out, count);
}

int cbm_store_find_edges_by_type(cbm_store_t *s, const char *project, const char *type,
                                 cbm_edge_t **out, int *count) {
    bind_proj_type_t b = {project, type};
    return find_edges_generic(s, &s->stmt_find_edges_by_type,
                              "SELECT id, project, source_id, target_id, type, properties "
                              "FROM edges WHERE project = ?1 AND type = ?2;",
                              bind_proj_and_type, &b, out, count);
}

int cbm_store_count_edges(cbm_store_t *s, const char *project) {
    if (!s || !s->db) {
        return 0;
    }
    sqlite3_stmt *stmt =
        prepare_cached(s, &s->stmt_count_edges, "SELECT COUNT(*) FROM edges WHERE project = ?1;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, project);
    /* See cbm_store_count_nodes: a non-row step is a failed read, not zero.
     * index_status reads this alongside the node count and already treats a
     * negative value as degraded. */
    int count = CBM_STORE_ERR;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        count = sqlite3_column_int(stmt, 0);
    }
    sqlite3_reset(stmt);
    return count;
}

int cbm_store_count_edges_by_type(cbm_store_t *s, const char *project, const char *type) {
    sqlite3_stmt *stmt =
        prepare_cached(s, &s->stmt_count_edges_by_type,
                       "SELECT COUNT(*) FROM edges WHERE project = ?1 AND type = ?2;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, project);
    bind_text(stmt, ST_COL_2, type);
    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        count = sqlite3_column_int(stmt, 0);
    }
    sqlite3_reset(stmt);
    return count;
}

/* ── File hash CRUD ─────────────────────────────────────────────── */

int cbm_store_upsert_file_hash(cbm_store_t *s, const char *project, const char *rel_path,
                               const char *sha256, int64_t mtime_ns, int64_t size) {
    sqlite3_stmt *stmt =
        prepare_cached(s, &s->stmt_upsert_file_hash,
                       "INSERT INTO file_hashes (project, rel_path, sha256, mtime_ns, size) "
                       "VALUES (?1, ?2, ?3, ?4, ?5) "
                       "ON CONFLICT(project, rel_path) DO UPDATE SET "
                       "sha256=?3, mtime_ns=?4, size=?5;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, project);
    bind_text(stmt, ST_COL_2, rel_path);
    bind_text(stmt, ST_COL_3, sha256);
    sqlite3_bind_int64(stmt, CBM_SZ_4, mtime_ns);
    sqlite3_bind_int64(stmt, CBM_SZ_5, size);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        store_set_error_sqlite(s, "upsert_file_hash");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

int cbm_store_get_file_hashes(cbm_store_t *s, const char *project, cbm_file_hash_t **out,
                              int *count) {
    sqlite3_stmt *stmt = prepare_cached(s, &s->stmt_get_file_hashes,
                                        "SELECT project, rel_path, sha256, mtime_ns, size "
                                        "FROM file_hashes WHERE project = ?1;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, project);

    int cap = ST_INIT_CAP_16;
    int n = 0;
    cbm_file_hash_t *arr = malloc(cap * sizeof(cbm_file_hash_t));

    int scan_rc5;
    while ((scan_rc5 = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n >= cap) {
            cap *= ST_GROWTH;
            arr = safe_realloc(arr, cap * sizeof(cbm_file_hash_t));
        }
        arr[n].project = heap_strdup((const char *)sqlite3_column_text(stmt, 0));
        arr[n].rel_path = heap_strdup((const char *)sqlite3_column_text(stmt, SKIP_ONE));
        arr[n].sha256 = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_2));
        arr[n].mtime_ns = sqlite3_column_int64(stmt, CBM_SZ_3);
        arr[n].size = sqlite3_column_int64(stmt, CBM_SZ_4);
        n++;
    }
    if (scan_rc5 != SQLITE_DONE) { /* SCANCHK:5:stmt */
        store_set_error_sqlite(s, "row scan aborted");
        cbm_store_free_file_hashes(arr, n);
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }

    *out = arr;
    *count = n;
    return CBM_STORE_OK;
}

void cbm_store_clear_file_hash(cbm_file_hash_t *hash) {
    if (!hash) {
        return;
    }
    free((char *)hash->project);
    free((char *)hash->rel_path);
    free((char *)hash->sha256);
    memset(hash, 0, sizeof(*hash));
}

int cbm_store_get_file_hash(cbm_store_t *s, const char *project, const char *rel_path,
                            cbm_file_hash_t *out) {
    if (!out) {
        return CBM_STORE_ERR;
    }
    memset(out, 0, sizeof(*out));
    if (!s || !s->db || !project || !rel_path) {
        return CBM_STORE_ERR;
    }

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db,
                           "SELECT project, rel_path, sha256, mtime_ns, size "
                           "FROM file_hashes WHERE project = ?1 AND rel_path = ?2;",
                           CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "file hash get exact prepare");
        return CBM_STORE_ERR;
    }
    bind_text(stmt, SKIP_ONE, project);
    bind_text(stmt, ST_COL_2, rel_path);

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        out->project = heap_strdup((const char *)sqlite3_column_text(stmt, 0));
        out->rel_path = heap_strdup((const char *)sqlite3_column_text(stmt, SKIP_ONE));
        out->sha256 = heap_strdup((const char *)sqlite3_column_text(stmt, ST_COL_2));
        out->mtime_ns = sqlite3_column_int64(stmt, ST_COL_3);
        out->size = sqlite3_column_int64(stmt, CBM_SZ_4);
        sqlite3_finalize(stmt);
        if (!out->project || !out->rel_path || !out->sha256) {
            cbm_store_clear_file_hash(out);
            return CBM_STORE_ERR;
        }
        return CBM_STORE_OK;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "file hash get exact");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_NOT_FOUND;
}

int cbm_store_delete_file_hashes(cbm_store_t *s, const char *project) {
    sqlite3_stmt *stmt = prepare_cached(s, &s->stmt_delete_file_hashes,
                                        "DELETE FROM file_hashes WHERE project = ?1;");
    if (!stmt) {
        return CBM_STORE_ERR;
    }

    bind_text(stmt, SKIP_ONE, project);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        store_set_error_sqlite(s, "delete_file_hashes");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

/* ── Index coverage (#963) ──────────────────────────────────────── */

/* Record (or, with no sha, clear) the checkout a project's index was built
 * from. Runs inside the caller's coverage transaction, so a failed replace
 * keeps the previous identity. */
static int index_checkout_write(cbm_store_t *s, const char *project, const char *sha) {
    bool record = sha && sha[0];
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db,
                           record ? "INSERT INTO index_checkout (project, indexed_checkout_sha) "
                                    "VALUES (?1, ?2) ON CONFLICT(project) DO UPDATE SET "
                                    "indexed_checkout_sha=?2;"
                                  : "DELETE FROM index_checkout WHERE project = ?1;",
                           CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "index checkout write prepare");
        return CBM_STORE_ERR;
    }
    bind_text(stmt, SKIP_ONE, project);
    if (record) {
        bind_text(stmt, ST_COL_2, sha);
    }
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "index checkout write");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

/* Materialize once at publication, after replacement and deleted-file pruning.
 * json_each sees a safe marker array for malformed/legacy non-array payloads.
 * The side table cascades with its authoritative coverage rows. */
static int coverage_index_unresolved_candidates(cbm_store_t *s, const char *project) {
    static const char sql[] =
        "INSERT OR IGNORE INTO index_unresolved_candidates(project, candidate, rel_path) "
        "SELECT c.project, CASE WHEN j.type != 'object' OR "
        "json_extract(CASE WHEN j.type = 'object' THEN j.value ELSE '{}' END, '$.truncated') = 1 "
        "THEN '' "
        "ELSE json_extract(CASE WHEN j.type = 'object' THEN j.value ELSE '{}' END, '$.candidate') "
        "END, c.rel_path "
        "FROM index_coverage c, json_each(CASE "
        "WHEN json_valid(c.detail) THEN CASE WHEN json_type(c.detail) = 'array' "
        "THEN c.detail ELSE '[{\"truncated\":true}]' END "
        "ELSE '[{\"truncated\":true}]' END) j "
        "WHERE c.project = ?1 AND c.kind = 'unresolved_calls' AND "
        "(j.type != 'object' OR json_extract(CASE WHEN j.type = 'object' THEN j.value ELSE '{}' "
        "END, '$.truncated') = 1 OR "
        "(json_type(CASE WHEN j.type = 'object' THEN j.value ELSE '{}' END, '$.candidate') = "
        "'text' AND "
        "length(json_extract(CASE WHEN j.type = 'object' THEN j.value ELSE '{}' END, "
        "'$.candidate')) > 0));";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "unresolved candidate index prepare");
        return CBM_STORE_ERR;
    }
    bind_text(stmt, SKIP_ONE, project);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "unresolved candidate index");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

/* The caller owns the coverage transaction and rolls it back on failure. */
static int coverage_write_metadata(cbm_store_t *s, const char *project,
                                   const cbm_coverage_meta_t *meta) {
    enum { COVERAGE_META_INITIAL_VERSION = 1 };
    if (!meta) {
        sqlite3_stmt *del_meta = NULL;
        if (sqlite3_prepare_v2(s->db, "DELETE FROM index_coverage_meta WHERE project = ?1;",
                               CBM_NOT_FOUND, &del_meta, NULL) != SQLITE_OK) {
            store_set_error_sqlite(s, "coverage meta delete prepare");
            return CBM_STORE_ERR;
        }
        bind_text(del_meta, SKIP_ONE, project);
        int meta_rc = sqlite3_step(del_meta);
        sqlite3_finalize(del_meta);
        if (meta_rc != SQLITE_DONE) {
            store_set_error_sqlite(s, "coverage meta delete");
            return CBM_STORE_ERR;
        }
        return index_checkout_write(s, project, NULL);
    }
    char recorded_at[CBM_SZ_64];
    if (meta->recorded_at && meta->recorded_at[0]) {
        (void)snprintf(recorded_at, sizeof(recorded_at), "%s", meta->recorded_at);
    } else {
        iso_now(recorded_at, sizeof(recorded_at));
    }
    const char *generation =
        meta->generation && meta->generation[0] ? meta->generation : recorded_at;
    const char *index_mode = meta->index_mode && meta->index_mode[0] ? meta->index_mode : "unknown";
    const char *recording_status = meta->recording_status && meta->recording_status[0]
                                       ? meta->recording_status
                                       : "unavailable";
    int ignored_stored = meta->ignored_files_stored > 0 ? meta->ignored_files_stored : 0;
    int ignored_total = meta->ignored_files_total > 0 ? meta->ignored_files_total : 0;
    int coverage_version =
        meta->coverage_version > 0 ? meta->coverage_version : COVERAGE_META_INITIAL_VERSION;

    sqlite3_stmt *up_meta = NULL;
    if (sqlite3_prepare_v2(s->db,
                           "INSERT INTO index_coverage_meta "
                           "(project, generation, index_mode, recorded_at, recording_status, "
                           " ignored_files_stored, ignored_files_total, coverage_version, "
                           " hash_records_complete, unresolved_calls_complete) "
                           "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10) "
                           "ON CONFLICT(project) DO UPDATE SET generation=?2, index_mode=?3, "
                           "recorded_at=?4, recording_status=?5, ignored_files_stored=?6, "
                           "ignored_files_total=?7, coverage_version=?8, hash_records_complete=?9, "
                           "unresolved_calls_complete=?10;",
                           CBM_NOT_FOUND, &up_meta, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "coverage meta upsert prepare");
        return CBM_STORE_ERR;
    }
    bind_text(up_meta, SKIP_ONE, project);
    bind_text(up_meta, ST_COL_2, generation);
    bind_text(up_meta, ST_COL_3, index_mode);
    bind_text(up_meta, CBM_SZ_4, recorded_at);
    bind_text(up_meta, CBM_SZ_5, recording_status);
    sqlite3_bind_int(up_meta, ST_COL_6, ignored_stored);
    sqlite3_bind_int(up_meta, ST_COL_7, ignored_total);
    sqlite3_bind_int(up_meta, ST_COL_8, coverage_version);
    sqlite3_bind_int(up_meta, ST_COL_9, meta->hash_records_complete);
    sqlite3_bind_int(up_meta, ST_COL_10, meta->unresolved_calls_complete);
    int meta_rc = sqlite3_step(up_meta);
    sqlite3_finalize(up_meta);
    if (meta_rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "coverage meta upsert");
        return CBM_STORE_ERR;
    }
    return index_checkout_write(s, project, meta->indexed_checkout_sha);
}

int cbm_store_coverage_replace_ex(cbm_store_t *s, const char *project,
                                  const cbm_coverage_row_t *rows, int count,
                                  const cbm_coverage_meta_t *meta) {
    if (!s || !s->db || !project || count < 0 || (count > 0 && !rows)) {
        return CBM_STORE_ERR;
    }
    if (exec_sql(s, "BEGIN;") != CBM_STORE_OK) {
        return CBM_STORE_ERR;
    }
    /* Sub-block timings (publish.timing style): coverage_replace measured 9 s
     * on the TypeScript corpus and the caller-level block could not say WHY —
     * delete, 13k row inserts with large error_ranges payloads, the NOT-IN
     * prune, meta, and COMMIT are very different suspects. */
    struct timespec cov_t0;
    struct timespec cov_t1;
    long cov_ms[5] = {0, 0, 0, 0, 0};
    long long cov_detail_bytes = 0;
    cbm_clock_gettime(CLOCK_MONOTONIC, &cov_t0);
    sqlite3_stmt *del = NULL;
    if (sqlite3_prepare_v2(s->db, "DELETE FROM index_coverage WHERE project = ?1;", CBM_NOT_FOUND,
                           &del, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "coverage delete prepare");
        (void)exec_sql(s, "ROLLBACK;");
        return CBM_STORE_ERR;
    }
    bind_text(del, SKIP_ONE, project);
    int rc = sqlite3_step(del);
    sqlite3_finalize(del);
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "coverage delete");
        (void)exec_sql(s, "ROLLBACK;");
        return CBM_STORE_ERR;
    }
    cbm_clock_gettime(CLOCK_MONOTONIC, &cov_t1);
    cov_ms[0] =
        (cov_t1.tv_sec - cov_t0.tv_sec) * 1000 + (cov_t1.tv_nsec - cov_t0.tv_nsec) / 1000000;
    cov_t0 = cov_t1;
    sqlite3_stmt *ins = NULL;
    if (sqlite3_prepare_v2(
            s->db,
            "INSERT OR REPLACE INTO index_coverage (project, rel_path, kind, detail) "
            "VALUES (?1, ?2, ?3, ?4);",
            CBM_NOT_FOUND, &ins, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "coverage insert prepare");
        (void)exec_sql(s, "ROLLBACK;");
        return CBM_STORE_ERR;
    }
    for (int i = 0; i < count; i++) {
        if (!rows[i].rel_path || !rows[i].kind) {
            continue;
        }
        bind_text(ins, SKIP_ONE, project);
        bind_text(ins, ST_COL_2, rows[i].rel_path);
        bind_text(ins, ST_COL_3, rows[i].kind);
        cov_detail_bytes += rows[i].detail ? (long long)strlen(rows[i].detail) : 0;
        bind_text(ins, CBM_SZ_4, rows[i].detail ? rows[i].detail : "");
        if (sqlite3_step(ins) != SQLITE_DONE) {
            store_set_error_sqlite(s, "coverage insert");
            sqlite3_finalize(ins);
            (void)exec_sql(s, "ROLLBACK;");
            return CBM_STORE_ERR;
        }
        sqlite3_reset(ins);
    }
    sqlite3_finalize(ins);
    cbm_clock_gettime(CLOCK_MONOTONIC, &cov_t1);
    cov_ms[1] =
        (cov_t1.tv_sec - cov_t0.tv_sec) * 1000 + (cov_t1.tv_nsec - cov_t0.tv_nsec) / 1000000;
    cov_t0 = cov_t1;
    /* Prune FAILURE rows for files no longer known to the index (deleted from
     * the repo): file_hashes is the authoritative live-file set after
     * persist. By-design not_indexed_* rows are exempt — deliberately
     * unindexed paths never have hash rows (discovery rewrites them fresh
     * every run instead). */
    sqlite3_stmt *prune = NULL;
    if (sqlite3_prepare_v2(s->db,
                           "DELETE FROM index_coverage WHERE project = ?1 "
                           "AND kind NOT LIKE 'not_indexed%' AND kind NOT IN ('crash', 'hang') "
                           "AND rel_path NOT IN "
                           "(SELECT rel_path FROM file_hashes WHERE project = ?1);",
                           CBM_NOT_FOUND, &prune, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "coverage prune prepare");
        (void)exec_sql(s, "ROLLBACK;");
        return CBM_STORE_ERR;
    }
    bind_text(prune, SKIP_ONE, project);
    int prune_rc = sqlite3_step(prune);
    sqlite3_finalize(prune);
    if (prune_rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "coverage prune");
        (void)exec_sql(s, "ROLLBACK;");
        return CBM_STORE_ERR;
    }
    cbm_clock_gettime(CLOCK_MONOTONIC, &cov_t1);
    cov_ms[2] =
        (cov_t1.tv_sec - cov_t0.tv_sec) * 1000 + (cov_t1.tv_nsec - cov_t0.tv_nsec) / 1000000;
    cov_t0 = cov_t1;

    if (coverage_index_unresolved_candidates(s, project) != CBM_STORE_OK) {
        (void)exec_sql(s, "ROLLBACK;");
        return CBM_STORE_ERR;
    }

    if (coverage_write_metadata(s, project, meta) != CBM_STORE_OK) {
        (void)exec_sql(s, "ROLLBACK;");
        return CBM_STORE_ERR;
    }

    cbm_clock_gettime(CLOCK_MONOTONIC, &cov_t1);
    cov_ms[3] =
        (cov_t1.tv_sec - cov_t0.tv_sec) * 1000 + (cov_t1.tv_nsec - cov_t0.tv_nsec) / 1000000;
    cov_t0 = cov_t1;
    int commit_rc = exec_sql(s, "COMMIT;");
    cbm_clock_gettime(CLOCK_MONOTONIC, &cov_t1);
    cov_ms[4] =
        (cov_t1.tv_sec - cov_t0.tv_sec) * 1000 + (cov_t1.tv_nsec - cov_t0.tv_nsec) / 1000000;
    {
        char b0[ST_BUF_64];
        char b1[ST_BUF_64];
        char b2[ST_BUF_64];
        char b3[ST_BUF_64];
        char b4[ST_BUF_64];
        char bn[ST_BUF_64];
        char bb[ST_BUF_64];
        snprintf(b0, sizeof(b0), "%ld", cov_ms[0]);
        snprintf(b1, sizeof(b1), "%ld", cov_ms[1]);
        snprintf(b2, sizeof(b2), "%ld", cov_ms[2]);
        snprintf(b3, sizeof(b3), "%ld", cov_ms[3]);
        snprintf(b4, sizeof(b4), "%ld", cov_ms[4]);
        snprintf(bn, sizeof(bn), "%d", count);
        snprintf(bb, sizeof(bb), "%lld", cov_detail_bytes);
        cbm_log_info("publish.timing.coverage", "del", b0, "rows", b1, "prune", b2, "meta", b3,
                     "commit", b4, "row_count", bn, "detail_bytes", bb);
    }
    return commit_rc;
}

int cbm_store_coverage_replace(cbm_store_t *s, const char *project, const cbm_coverage_row_t *rows,
                               int count) {
    return cbm_store_coverage_replace_ex(s, project, rows, count, NULL);
}

static int coverage_query_rows(cbm_store_t *s, const char *project, const char *selector,
                               const char *sql, cbm_coverage_row_t **out, int *count) {
    if (!out || !count) {
        return CBM_STORE_ERR;
    }
    *out = NULL;
    *count = 0;
    if (!s || !s->db || !project || !selector || !sql) {
        return CBM_STORE_ERR;
    }

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "coverage targeted prepare");
        return CBM_STORE_ERR;
    }
    bind_text(stmt, SKIP_ONE, project);
    bind_text(stmt, ST_COL_2, selector);

    int cap = ST_INIT_CAP_16;
    int n = 0;
    cbm_coverage_row_t *arr = malloc((size_t)cap * sizeof(*arr));
    if (!arr) {
        sqlite3_finalize(stmt);
        return CBM_STORE_ERR;
    }
    int scan_rc;
    while ((scan_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n >= cap) {
            cap *= ST_GROWTH;
            arr = safe_realloc(arr, (size_t)cap * sizeof(*arr));
        }
        memset(&arr[n], 0, sizeof(arr[n]));
        arr[n].rel_path = heap_strdup((const char *)sqlite3_column_text(stmt, 0));
        arr[n].kind = heap_strdup((const char *)sqlite3_column_text(stmt, SKIP_ONE));
        arr[n].detail = heap_strdup((const char *)sqlite3_column_text(stmt, ST_COL_2));
        if (!arr[n].rel_path || !arr[n].kind || !arr[n].detail) {
            sqlite3_finalize(stmt);
            cbm_store_free_coverage(arr, n + 1);
            return CBM_STORE_ERR;
        }
        n++;
    }
    sqlite3_finalize(stmt);
    if (scan_rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "coverage targeted scan");
        cbm_store_free_coverage(arr, n);
        return CBM_STORE_ERR;
    }
    *out = arr;
    *count = n;
    return CBM_STORE_OK;
}

int cbm_store_coverage_get_path(cbm_store_t *s, const char *project, const char *rel_path,
                                cbm_coverage_row_t **out, int *count) {
    static const char sql[] = "SELECT rel_path, kind, detail FROM index_coverage "
                              "WHERE project = ?1 AND (rel_path = ?2 OR "
                              " (kind = 'not_indexed_dir' AND length(rel_path) < length(?2) "
                              "  AND substr(?2, 1, length(rel_path)) = rel_path "
                              "  AND substr(?2, length(rel_path) + 1, 1) = '/')) "
                              "ORDER BY length(rel_path) DESC, rel_path, kind;";
    return coverage_query_rows(s, project, rel_path, sql, out, count);
}

int cbm_store_coverage_get_scope(cbm_store_t *s, const char *project, const char *scope,
                                 cbm_coverage_row_t **out, int *count) {
    static const char sql[] = "SELECT rel_path, kind, detail FROM index_coverage "
                              "WHERE project = ?1 AND (length(?2) = 0 OR rel_path = ?2 OR "
                              " (length(rel_path) > length(?2) "
                              "  AND substr(rel_path, 1, length(?2)) = ?2 "
                              "  AND substr(rel_path, length(?2) + 1, 1) = '/') OR "
                              " (kind = 'not_indexed_dir' AND length(rel_path) < length(?2) "
                              "  AND substr(?2, 1, length(rel_path)) = rel_path "
                              "  AND substr(?2, length(rel_path) + 1, 1) = '/')) "
                              "ORDER BY rel_path, kind;";
    return coverage_query_rows(s, project, scope, sql, out, count);
}

int cbm_store_coverage_get_unresolved_path(cbm_store_t *s, const char *project,
                                           const char *rel_path, cbm_coverage_row_t **out,
                                           int *count) {
    static const char sql[] = "SELECT rel_path, kind, detail FROM index_coverage "
                              "WHERE project = ?1 AND rel_path = ?2 "
                              "AND kind = 'unresolved_calls';";
    return coverage_query_rows(s, project, rel_path, sql, out, count);
}

int cbm_store_coverage_has_unresolved_candidate(cbm_store_t *s, const char *project,
                                                const char *candidate, bool *out) {
    if (!out) {
        return CBM_STORE_ERR;
    }
    *out = false;
    if (!s || !s->db || !project || !candidate) {
        return CBM_STORE_ERR;
    }
    static const char sql[] = "SELECT 1 FROM index_unresolved_candidates "
                              "WHERE project = ?1 AND candidate IN ('', ?2) LIMIT 1;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "unresolved candidate lookup prepare");
        return CBM_STORE_ERR;
    }
    bind_text(stmt, SKIP_ONE, project);
    bind_text(stmt, ST_COL_2, candidate);
    int rc = sqlite3_step(stmt);
    *out = rc == SQLITE_ROW;
    sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "unresolved candidate lookup");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

void cbm_store_coverage_meta_clear(cbm_coverage_meta_t *meta) {
    if (!meta) {
        return;
    }
    free((char *)meta->project);
    free((char *)meta->generation);
    free((char *)meta->index_mode);
    free((char *)meta->recorded_at);
    free((char *)meta->recording_status);
    cbm_free(CBM_MEM_CLASS_STORE, (char *)meta->indexed_checkout_sha);
    memset(meta, 0, sizeof(*meta));
}

/* Fill out->indexed_checkout_sha from index_checkout. A legacy read-only DB
 * (query opens skip init_schema) may lack the table: no identity, not an
 * error. On failure out is cleared. */
static int index_checkout_read(cbm_store_t *s, const char *project, cbm_coverage_meta_t *out) {
    if (!index_checkout_table_exists(s)) {
        return CBM_STORE_OK;
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db,
                           "SELECT indexed_checkout_sha FROM index_checkout WHERE project = ?1;",
                           CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "index checkout read prepare");
        cbm_store_coverage_meta_clear(out);
        return CBM_STORE_ERR;
    }
    bind_text(stmt, SKIP_ONE, project);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        const char *sha = (const char *)sqlite3_column_text(stmt, 0);
        if (sha && sha[0]) {
            out->indexed_checkout_sha = cbm_mem_strdup(CBM_MEM_CLASS_STORE, sha);
            rc = out->indexed_checkout_sha ? SQLITE_DONE : SQLITE_NOMEM;
        } else {
            rc = SQLITE_DONE;
        }
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "index checkout read");
        cbm_store_coverage_meta_clear(out);
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

int cbm_store_coverage_meta_get(cbm_store_t *s, const char *project, cbm_coverage_meta_t *out) {
    if (!out) {
        return CBM_STORE_ERR;
    }
    memset(out, 0, sizeof(*out));
    if (!s || !s->db || !project) {
        return CBM_STORE_ERR;
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db,
                           "SELECT project, generation, index_mode, recorded_at, recording_status, "
                           "ignored_files_stored, ignored_files_total, coverage_version, "
                           "hash_records_complete, unresolved_calls_complete "
                           "FROM index_coverage_meta WHERE project = ?1;",
                           CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        /* Query opens never migrate a legacy database. Preserve its ordinary
         * report while the absent new signal remains explicitly incomplete. */
        if (sqlite3_prepare_v2(
                s->db,
                "SELECT project, generation, index_mode, recorded_at, recording_status, "
                "ignored_files_stored, ignored_files_total, coverage_version, "
                "hash_records_complete, 0 FROM index_coverage_meta WHERE project = ?1;",
                CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
            store_set_error_sqlite(s, "coverage meta get prepare");
            return CBM_STORE_ERR;
        }
    }
    bind_text(stmt, SKIP_ONE, project);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        out->project = heap_strdup((const char *)sqlite3_column_text(stmt, 0));
        out->generation = heap_strdup((const char *)sqlite3_column_text(stmt, SKIP_ONE));
        out->index_mode = heap_strdup((const char *)sqlite3_column_text(stmt, ST_COL_2));
        out->recorded_at = heap_strdup((const char *)sqlite3_column_text(stmt, ST_COL_3));
        out->recording_status = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_4));
        out->ignored_files_stored = sqlite3_column_int(stmt, CBM_SZ_5);
        out->ignored_files_total = sqlite3_column_int(stmt, 6);
        out->coverage_version = sqlite3_column_int(stmt, 7);
        out->hash_records_complete = sqlite3_column_int(stmt, 8) != 0;
        out->unresolved_calls_complete = sqlite3_column_int(stmt, ST_COL_9) != 0;
        sqlite3_finalize(stmt);
        if (!out->project || !out->generation || !out->index_mode || !out->recorded_at ||
            !out->recording_status) {
            cbm_store_coverage_meta_clear(out);
            return CBM_STORE_ERR;
        }
        return index_checkout_read(s, project, out);
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "coverage meta get");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_NOT_FOUND;
}

int cbm_store_coverage_get(cbm_store_t *s, const char *project, cbm_coverage_row_t **out,
                           int *count) {
    *out = NULL;
    *count = 0;
    if (!s || !s->db || !project) {
        return CBM_STORE_ERR;
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db,
                           "SELECT rel_path, kind, detail FROM index_coverage "
                           "WHERE project = ?1 ORDER BY rel_path, kind;",
                           CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "coverage get prepare");
        return CBM_STORE_ERR;
    }
    bind_text(stmt, SKIP_ONE, project);
    int cap = ST_INIT_CAP_16;
    int n = 0;
    cbm_coverage_row_t *arr = malloc(cap * sizeof(cbm_coverage_row_t));
    int scan_rc6;
    while ((scan_rc6 = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n >= cap) {
            cap *= ST_GROWTH;
            arr = safe_realloc(arr, cap * sizeof(cbm_coverage_row_t));
        }
        arr[n].rel_path = heap_strdup((const char *)sqlite3_column_text(stmt, 0));
        arr[n].kind = heap_strdup((const char *)sqlite3_column_text(stmt, SKIP_ONE));
        arr[n].detail = heap_strdup((const char *)sqlite3_column_text(stmt, CBM_SZ_2));
        n++;
    }
    if (scan_rc6 != SQLITE_DONE) { /* SCANCHK:6:stmt */
        store_set_error_sqlite(s, "row scan aborted");
        sqlite3_finalize(stmt);
        cbm_store_free_coverage(arr, n);
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }
    sqlite3_finalize(stmt);
    *out = arr;
    *count = n;
    return CBM_STORE_OK;
}

void cbm_store_free_coverage(cbm_coverage_row_t *rows, int count) {
    if (!rows) {
        return;
    }
    for (int i = 0; i < count; i++) {
        free((char *)rows[i].rel_path);
        free((char *)rows[i].kind);
        free((char *)rows[i].detail);
    }
    free(rows);
}

/* ── FindNodesByQNSuffix ───────────────────────────────────────── */

/* Row filter on the raw qualified_name + name columns (NULL keeps every row). */
typedef bool (*store_qn_keep_fn)(const char *qn, const char *name, const void *arg);

/* Step `stmt` (columns as scan_node reads them) into a node array, keeping the
 * rows `keep` accepts. Finalizes `stmt`. */
static int store_collect_nodes(cbm_store_t *s, sqlite3_stmt *stmt, store_qn_keep_fn keep,
                               const void *keep_arg, cbm_node_t **out, int *count) {
    int cap = ST_INIT_CAP_8;
    int n = 0;
    cbm_node_t *nodes = malloc(cap * sizeof(cbm_node_t));
    int scan_rc8;
    while ((scan_rc8 = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (keep && !keep((const char *)sqlite3_column_text(stmt, CBM_SZ_4),
                          (const char *)sqlite3_column_text(stmt, CBM_SZ_3), keep_arg)) {
            continue;
        }
        if (n >= cap) {
            cap *= ST_GROWTH;
            nodes = safe_realloc(nodes, cap * sizeof(cbm_node_t));
        }
        memset(&nodes[n], 0, sizeof(cbm_node_t));
        scan_node(stmt, &nodes[n]);
        n++;
    }
    if (scan_rc8 != SQLITE_DONE) { /* SCANCHK:8:stmt */
        store_set_error_sqlite(s, "row scan aborted");
        sqlite3_finalize(stmt);
        cbm_store_free_nodes(nodes, n);
        *out = NULL;
        *count = 0;
        return CBM_STORE_ERR;
    }
    sqlite3_finalize(stmt);
    *out = nodes;
    *count = n;
    return CBM_STORE_OK;
}

/* "%." + text + tail with LIKE's wildcards ('%', '_') and the escape
 * character escaped, for `LIKE ? ESCAPE '\'`. Heap-owned. The caller's text
 * is matched literally at any length: a fixed 512-byte buffer used to
 * truncate a long suffix into a pattern that matched nothing, and an
 * unescaped '_' in `my_func` also matched `myXfunc`. */
static char *store_like_dot_suffix(const char *text, const char *tail) {
    size_t n = strlen(text);
    size_t tail_len = strlen(tail);
    char *pat = cbm_alloc(CBM_MEM_CLASS_STORE, (2 * n) + tail_len + ST_COL_3); /* "%." + NUL */
    if (!pat) {
        return NULL;
    }
    size_t k = 0;
    pat[k++] = '%';
    pat[k++] = '.';
    for (size_t i = 0; i < n; i++) {
        if (text[i] == '%' || text[i] == '_' || text[i] == '\\') {
            pat[k++] = '\\';
        }
        pat[k++] = text[i];
    }
    memcpy(pat + k, tail, tail_len + SKIP_ONE);
    return pat;
}

int cbm_store_find_nodes_by_qn_suffix(cbm_store_t *s, const char *project, const char *suffix,
                                      cbm_node_t **out, int *count) {
    *out = NULL;
    *count = 0;
    if (!s || !s->db || !suffix) {
        return CBM_STORE_ERR;
    }
    /* Match QNs ending with ".suffix" or exactly equal to suffix */
    char *like_pattern = store_like_dot_suffix(suffix, "");
    if (!like_pattern) {
        return CBM_STORE_ERR;
    }

    const char *sql_with_project =
        "SELECT id, project, label, name, qualified_name, file_path, "
        "start_line, end_line, properties FROM nodes "
        "WHERE project = ?1 AND (REPLACE(qualified_name, '::', '.') LIKE REPLACE(?2, '::', '.') "
        "ESCAPE '\\' OR REPLACE(qualified_name, '::', '.') = REPLACE(?3, '::', '.'))";
    const char *sql_any =
        "SELECT id, project, label, name, qualified_name, file_path, "
        "start_line, end_line, properties FROM nodes "
        "WHERE (REPLACE(qualified_name, '::', '.') LIKE REPLACE(?1, '::', '.') "
        "ESCAPE '\\' OR REPLACE(qualified_name, '::', '.') = REPLACE(?2, '::', '.'))";

    sqlite3_stmt *stmt = NULL;
    int rc =
        sqlite3_prepare_v2(s->db, project ? sql_with_project : sql_any, CBM_NOT_FOUND, &stmt, NULL);
    if (rc != SQLITE_OK) {
        cbm_free(CBM_MEM_CLASS_STORE, like_pattern);
        store_set_error_sqlite(s, "qn_suffix prepare");
        return CBM_STORE_ERR;
    }

    if (project) {
        bind_text(stmt, SKIP_ONE, project);
        bind_text(stmt, ST_COL_2, like_pattern);
        bind_text(stmt, ST_COL_3, suffix);
    } else {
        bind_text(stmt, SKIP_ONE, like_pattern);
        bind_text(stmt, ST_COL_2, suffix);
    }
    rc = store_collect_nodes(s, stmt, NULL, NULL, out, count);
    cbm_free(CBM_MEM_CLASS_STORE, like_pattern);
    return rc;
}

/* ── FindNodesByQNBase ─────────────────────────────────────────── */

typedef struct {
    const char *base;
    size_t len;
    bool suffix;
} store_qn_base_arg_t;

/* ASCII case-insensitive equality: SQLite's LIKE folds exactly ASCII. */
static bool store_ascii_ieq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char x = (unsigned char)a[i];
        unsigned char y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z') {
            x = (unsigned char)(x - 'A' + 'a');
        }
        if (y >= 'A' && y <= 'Z') {
            y = (unsigned char)(y - 'A' + 'a');
        }
        if (x != y) {
            return false;
        }
    }
    return true;
}

/* Keep a row whose QN carries a callable identity suffix (#2061) over `base`:
 * its base QN equals `base` (exact) or ends with "." + `base` (suffix mode,
 * ASCII case-insensitive like the LIKE suffix tier). An unsuffixed QN never
 * qualifies, so this tier finds nothing until a language mints suffixes. */
static bool store_qn_base_keep(const char *qn, const char *name, const void *argp) {
    const store_qn_base_arg_t *arg = argp;
    if (!qn || !name) {
        return false;
    }
    size_t base_len = cbm_qn_callable_base_len_named(qn, name);
    if (qn[base_len] == '\0') {
        return false;
    }
    if (!arg->suffix) {
        return base_len == arg->len && memcmp(qn, arg->base, arg->len) == 0;
    }
    return base_len > arg->len && qn[base_len - arg->len - SKIP_ONE] == '.' &&
           store_ascii_ieq(qn + base_len - arg->len, arg->base, arg->len);
}

/* Exact mode reads the qualified_name index range [base "(", base "="): a
 * suffix starts with '(' (0x28) or '<' (0x3C). Suffix mode needs the leading
 * wildcard, like the suffix tier it follows. Both bounds are heap-owned. */
static bool store_qn_base_bounds(const char *base, bool suffix_match, char **lo, char **hi) {
    if (suffix_match) {
        *lo = store_like_dot_suffix(base, "(%");
        *hi = store_like_dot_suffix(base, "<%");
    } else {
        size_t n = strlen(base);
        *lo = cbm_alloc(CBM_MEM_CLASS_STORE, n + ST_COL_2);
        *hi = cbm_alloc(CBM_MEM_CLASS_STORE, n + ST_COL_2);
        if (*lo && *hi) {
            memcpy(*lo, base, n);
            memcpy(*hi, base, n);
            (*lo)[n] = '(';
            (*hi)[n] = '=';
            (*lo)[n + SKIP_ONE] = '\0';
            (*hi)[n + SKIP_ONE] = '\0';
        }
    }
    if (*lo && *hi) {
        return true;
    }
    cbm_free(CBM_MEM_CLASS_STORE, *lo);
    cbm_free(CBM_MEM_CLASS_STORE, *hi);
    return false;
}

int cbm_store_find_nodes_by_qn_base(cbm_store_t *s, const char *project, const char *base,
                                    bool suffix_match, cbm_node_t **out, int *count) {
    *out = NULL;
    *count = 0;
    if (!s || !s->db || !base || !base[0]) {
        return CBM_STORE_ERR;
    }
    static const char *const sql[2][2] = {
        /* [suffix_match][has project] */
        {"SELECT id, project, label, name, qualified_name, file_path, start_line, end_line, "
         "properties FROM nodes WHERE qualified_name >= ?1 AND qualified_name < ?2",
         "SELECT id, project, label, name, qualified_name, file_path, start_line, end_line, "
         "properties FROM nodes WHERE project = ?1 AND qualified_name >= ?2 AND "
         "qualified_name < ?3"},
        {"SELECT id, project, label, name, qualified_name, file_path, start_line, end_line, "
         "properties FROM nodes WHERE (qualified_name LIKE ?1 ESCAPE '\\' OR "
         "qualified_name LIKE ?2 ESCAPE '\\')",
         "SELECT id, project, label, name, qualified_name, file_path, start_line, end_line, "
         "properties FROM nodes WHERE project = ?1 AND (qualified_name LIKE ?2 ESCAPE '\\' OR "
         "qualified_name LIKE ?3 ESCAPE '\\')"},
    };
    char *lo = NULL;
    char *hi = NULL;
    if (!store_qn_base_bounds(base, suffix_match, &lo, &hi)) {
        return CBM_STORE_ERR;
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql[suffix_match ? 1 : 0][project ? 1 : 0], CBM_NOT_FOUND, &stmt,
                           NULL) != SQLITE_OK) {
        cbm_free(CBM_MEM_CLASS_STORE, lo);
        cbm_free(CBM_MEM_CLASS_STORE, hi);
        store_set_error_sqlite(s, "qn_base prepare");
        return CBM_STORE_ERR;
    }
    int col = SKIP_ONE;
    if (project) {
        bind_text(stmt, col++, project);
    }
    bind_text(stmt, col++, lo);
    bind_text(stmt, col, hi);
    store_qn_base_arg_t arg = {base, strlen(base), suffix_match};
    int rc = store_collect_nodes(s, stmt, store_qn_base_keep, &arg, out, count);
    cbm_free(CBM_MEM_CLASS_STORE, lo);
    cbm_free(CBM_MEM_CLASS_STORE, hi);
    return rc;
}

/* ── NodeDegree ────────────────────────────────────────────────── */

void cbm_store_node_degree(cbm_store_t *s, int64_t node_id, int *in_deg, int *out_deg) {
    if (!s) {
        if (in_deg)
            *in_deg = 0;
        if (out_deg)
            *out_deg = 0;
        return;
    }
    *in_deg = 0;
    *out_deg = 0;

    const char *in_sql = "SELECT COUNT(*) FROM edges WHERE target_id = ?1 AND type = 'CALLS'";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, in_sql, CBM_NOT_FOUND, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, SKIP_ONE, node_id);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            *in_deg = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }

    const char *out_sql = "SELECT COUNT(*) FROM edges WHERE source_id = ?1 AND type = 'CALLS'";
    if (sqlite3_prepare_v2(s->db, out_sql, CBM_NOT_FOUND, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, SKIP_ONE, node_id);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            *out_deg = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }
}

/* ── Index format version (PRAGMA user_version) ─────────────────── */

int cbm_store_get_format_version(cbm_store_t *s, int *out) {
    if (!s || !s->db || !out) {
        return CBM_STORE_ERR;
    }
    *out = 0;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, "PRAGMA user_version;", CBM_NOT_FOUND, &stmt, NULL) !=
        SQLITE_OK) {
        return CBM_STORE_ERR;
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        *out = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return CBM_STORE_OK;
}

/* PRAGMA values cannot be bound; format the integer constant in. Writes, so
 * only call on a read-write connection (never from configure_pragmas). */
int cbm_store_set_format_version(cbm_store_t *s, int version) {
    if (!s || !s->db) {
        return CBM_STORE_ERR;
    }
    char sql[ST_BUF_64];
    snprintf(sql, sizeof(sql), "PRAGMA user_version = %d;", version);
    return exec_sql(s, sql);
}

/* ── Node neighbor names ──────────────────────────────────────── */

static int query_neighbor_names(sqlite3 *db, const char *sql, int64_t node_id, int limit,
                                char ***out, int *out_count) {
    *out = NULL;
    *out_count = 0;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        return CBM_NOT_FOUND;
    }
    sqlite3_bind_int64(stmt, SKIP_ONE, node_id);
    sqlite3_bind_int(stmt, ST_COL_2, limit);

    int cap = ST_INIT_CAP_8;
    char **names = malloc((size_t)cap * sizeof(char *));
    int count = 0;
    int scan_rc10;
    while ((scan_rc10 = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        if (!name) {
            continue;
        }
        if (count >= cap) {
            cap *= ST_GROWTH;
            names = safe_realloc(names, (size_t)cap * sizeof(char *));
        }
        names[count++] = strdup(name);
    }
    if (scan_rc10 != SQLITE_DONE) { /* SCANCHK:10:stmt */
        /* No store handle here; neighbor names are include_connected
         * enrichment — fail the call, primary surfaces report loudly. */
        sqlite3_finalize(stmt);
        for (int ni = 0; ni < count; ni++) {
            free(names[ni]);
        }
        free(names);
        *out = NULL;
        *out_count = 0;
        return CBM_NOT_FOUND;
    }
    sqlite3_finalize(stmt);
    *out = names;
    *out_count = count;
    return 0;
}

int cbm_store_node_neighbor_names(cbm_store_t *s, int64_t node_id, int limit, char ***out_callers,
                                  int *caller_count, char ***out_callees, int *callee_count) {
    if (!s) {
        return CBM_NOT_FOUND;
    }
    *out_callers = NULL;
    *caller_count = 0;
    *out_callees = NULL;
    *callee_count = 0;

    query_neighbor_names(s->db,
                         "SELECT DISTINCT n.name FROM edges e JOIN nodes n ON e.source_id = n.id "
                         "WHERE e.target_id = ?1 AND e.type = 'CALLS' "
                         "ORDER BY n.name LIMIT ?2",
                         node_id, limit, out_callers, caller_count);

    query_neighbor_names(s->db,
                         "SELECT DISTINCT n.name FROM edges e JOIN nodes n ON e.target_id = n.id "
                         "WHERE e.source_id = ?1 AND e.type = 'CALLS' "
                         "ORDER BY n.name LIMIT ?2",
                         node_id, limit, out_callees, callee_count);

    return 0;
}

/* ── UpsertFileHashBatch ───────────────────────────────────────── */

int cbm_store_upsert_file_hash_batch(cbm_store_t *s, const cbm_file_hash_t *hashes, int count) {
    if (count == 0) {
        return CBM_STORE_OK;
    }

    int rc = cbm_store_begin(s);
    if (rc != CBM_STORE_OK) {
        return rc;
    }

    for (int i = 0; i < count; i++) {
        rc = cbm_store_upsert_file_hash(s, hashes[i].project, hashes[i].rel_path, hashes[i].sha256,
                                        hashes[i].mtime_ns, hashes[i].size);
        if (rc != CBM_STORE_OK) {
            cbm_store_rollback(s);
            return rc;
        }
    }

    return cbm_store_commit(s);
}

/* ── LSP surface rows (closure-repair incremental) ─────────────── */

static int upsert_lsp_surface_row(cbm_store_t *s, const cbm_lsp_surface_row_t *row) {
    const char *sql =
        "INSERT INTO lsp_surface (project, rel_path, surface_sha, defs_json, ref_bloom, config_ctx,"
        " included_files) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)"
        " ON CONFLICT(project, rel_path) DO UPDATE SET surface_sha = excluded.surface_sha,"
        " defs_json = excluded.defs_json, ref_bloom = excluded.ref_bloom,"
        " config_ctx = excluded.config_ctx, included_files = excluded.included_files";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "lsp_surface upsert prepare");
        return CBM_STORE_ERR;
    }
    bind_text(stmt, ST_COL_1, row->project);
    bind_text(stmt, ST_COL_2, row->rel_path);
    bind_text(stmt, ST_COL_3, row->surface_sha ? row->surface_sha : "");
    bind_text(stmt, ST_COL_4, row->defs_json ? row->defs_json : "[]");
    if (row->ref_bloom && row->ref_bloom_len > 0) {
        sqlite3_bind_blob(stmt, ST_COL_5, row->ref_bloom, row->ref_bloom_len, BIND_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, ST_COL_5);
    }
    bind_text(stmt, ST_COL_6, row->config_ctx ? row->config_ctx : "");
    bind_text(stmt, ST_COL_7, row->included_files ? row->included_files : "");
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "lsp_surface upsert step");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

int cbm_store_upsert_lsp_surface_batch(cbm_store_t *s, const cbm_lsp_surface_row_t *rows,
                                       int count) {
    if (count == 0) {
        return CBM_STORE_OK;
    }
    if (!s || !rows || count < 0) {
        return CBM_STORE_ERR;
    }
    int rc = cbm_store_begin(s);
    if (rc != CBM_STORE_OK) {
        return rc;
    }
    for (int i = 0; i < count; i++) {
        rc = upsert_lsp_surface_row(s, &rows[i]);
        if (rc != CBM_STORE_OK) {
            cbm_store_rollback(s);
            return rc;
        }
    }
    return cbm_store_commit(s);
}

int cbm_store_get_lsp_surfaces(cbm_store_t *s, const char *project, cbm_lsp_surface_row_t **out,
                               int *count) {
    *out = NULL;
    *count = 0;
    const char *sql = "SELECT project, rel_path, surface_sha, defs_json, ref_bloom, config_ctx,"
                      " included_files FROM lsp_surface WHERE project = ?1 ORDER BY rel_path";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "lsp_surface get prepare");
        return CBM_STORE_ERR;
    }
    bind_text(stmt, ST_COL_1, project);

    int cap = ST_INIT_CAP_8;
    int n = 0;
    cbm_lsp_surface_row_t *rows = calloc((size_t)cap, sizeof(*rows));
    if (!rows) {
        sqlite3_finalize(stmt);
        return CBM_STORE_ERR;
    }
    int step_rc;
    bool oom = false;
    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n >= cap) {
            cap *= ST_GROWTH;
            cbm_lsp_surface_row_t *grown = realloc(rows, (size_t)cap * sizeof(*rows));
            if (!grown) {
                oom = true;
                break;
            }
            rows = grown;
            memset(rows + n, 0, (size_t)(cap - n) * sizeof(*rows));
        }
        cbm_lsp_surface_row_t *r = &rows[n];
        memset(r, 0, sizeof(*r));
        const char *proj = (const char *)sqlite3_column_text(stmt, 0);
        const char *rel = (const char *)sqlite3_column_text(stmt, ST_COL_1);
        const char *sha = (const char *)sqlite3_column_text(stmt, ST_COL_2);
        const char *defs = (const char *)sqlite3_column_text(stmt, ST_COL_3);
        const void *bloom = sqlite3_column_blob(stmt, ST_COL_4);
        int bloom_len = sqlite3_column_bytes(stmt, ST_COL_4);
        const char *cfg = (const char *)sqlite3_column_text(stmt, ST_COL_5);
        const char *inc = (const char *)sqlite3_column_text(stmt, ST_COL_6);
        r->project = strdup(proj ? proj : "");
        r->rel_path = strdup(rel ? rel : "");
        r->surface_sha = strdup(sha ? sha : "");
        r->defs_json = strdup(defs ? defs : "[]");
        r->config_ctx = strdup(cfg ? cfg : "");
        r->included_files = strdup(inc ? inc : "");
        if (bloom && bloom_len > 0) {
            void *copy = malloc((size_t)bloom_len);
            if (copy) {
                memcpy(copy, bloom, (size_t)bloom_len);
                r->ref_bloom = copy;
                r->ref_bloom_len = bloom_len;
            }
        }
        if (!r->project || !r->rel_path || !r->surface_sha || !r->defs_json || !r->config_ctx ||
            !r->included_files || (bloom && bloom_len > 0 && !r->ref_bloom)) {
            n++; /* count the partial row so the free below releases it */
            oom = true;
            break;
        }
        n++;
    }
    sqlite3_finalize(stmt);
    if (oom || step_rc != SQLITE_DONE) {
        cbm_store_free_lsp_surfaces(rows, n);
        if (oom) {
            return CBM_STORE_ERR;
        }
        store_set_error_sqlite(s, "lsp_surface get step");
        return CBM_STORE_ERR;
    }
    *out = rows;
    *count = n;
    return CBM_STORE_OK;
}

int cbm_store_delete_lsp_surfaces(cbm_store_t *s, const char *project) {
    const char *sql = "DELETE FROM lsp_surface WHERE project = ?1";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "lsp_surface delete prepare");
        return CBM_STORE_ERR;
    }
    bind_text(stmt, ST_COL_1, project);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        store_set_error_sqlite(s, "lsp_surface delete step");
        return CBM_STORE_ERR;
    }
    return CBM_STORE_OK;
}

void cbm_store_free_lsp_surfaces(cbm_lsp_surface_row_t *rows, int count) {
    if (!rows) {
        return;
    }
    for (int i = 0; i < count; i++) {
        free((void *)rows[i].project);
        free((void *)rows[i].rel_path);
        free((void *)rows[i].surface_sha);
        free((void *)rows[i].defs_json);
        free((void *)rows[i].ref_bloom);
        free((void *)rows[i].config_ctx);
        free((void *)rows[i].included_files);
    }
    free(rows);
}

/* One chunk of a file-path query over a list of files. Binding an IN list
 * needs one placeholder per element, so the SQL is assembled per chunk from
 * `parts`, with the placeholder list ?2..?n+1 between consecutive parts (a
 * query may name the list more than once); ?1 is the project. The chunk cap
 * keeps it bounded. Dedup across chunks happens in the caller's hash set. */
enum { DEPFILE_CHUNK = 200 };

static int file_query_chunk(cbm_store_t *s, const char *const *parts, int nparts, const char *what,
                            const char *project, const char *const *target_files, int chunk_count,
                            CBMHashTable *seen, char ***out, int *out_count, int *out_cap) {
    char sql[CBM_SZ_8K];
    sql[0] = '\0';
    if (nparts < 1) {
        return CBM_STORE_ERR;
    }
    int pos = 0;
    for (int part = 0; part < nparts; part++) {
        if (part > 0) {
            for (int i = 0; i < chunk_count; i++) {
                pos += snprintf(sql + pos, sizeof(sql) - (size_t)pos, "%s?%d", i ? "," : "",
                                i + ST_COL_2);
                if ((size_t)pos >= sizeof(sql)) {
                    return CBM_STORE_ERR;
                }
            }
        }
        pos += snprintf(sql + pos, sizeof(sql) - (size_t)pos, "%s", parts[part]);
        if ((size_t)pos >= sizeof(sql)) {
            return CBM_STORE_ERR;
        }
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, what);
        return CBM_STORE_ERR;
    }
    bind_text(stmt, ST_COL_1, project);
    for (int i = 0; i < chunk_count; i++) {
        bind_text(stmt, i + ST_COL_2, target_files[i]);
    }
    int step_rc;
    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *path = (const char *)sqlite3_column_text(stmt, 0);
        if (!path || !path[0] || cbm_ht_get(seen, path)) {
            continue;
        }
        if (*out_count >= *out_cap) {
            int ncap = *out_cap ? *out_cap * ST_GROWTH : ST_INIT_CAP_8;
            char **grown = realloc(*out, (size_t)ncap * sizeof(char *));
            if (!grown) {
                sqlite3_finalize(stmt);
                return CBM_STORE_ERR;
            }
            *out = grown;
            *out_cap = ncap;
        }
        char *copy = strdup(path);
        if (!copy) {
            sqlite3_finalize(stmt);
            return CBM_STORE_ERR;
        }
        (*out)[(*out_count)++] = copy;
        cbm_ht_set(seen, copy, copy);
    }
    sqlite3_finalize(stmt);
    return step_rc == SQLITE_DONE ? CBM_STORE_OK : CBM_STORE_ERR;
}

/* Run `parts` over every chunk of target_files; the targets themselves are
 * excluded from the result. */
static int file_query(cbm_store_t *s, const char *const *parts, int nparts, const char *what,
                      const char *project, const char *const *target_files, int target_count,
                      char ***out, int *out_count) {
    *out = NULL;
    *out_count = 0;
    if (!s || !project || target_count <= 0) {
        return target_count == 0 ? CBM_STORE_OK : CBM_STORE_ERR;
    }
    /* Exclude the targets themselves up front: an edge between two files of
     * the closure adds nothing, and the caller wants "who ELSE". */
    CBMHashTable *seen = cbm_ht_create((size_t)target_count * PAIR_LEN);
    if (!seen) {
        return CBM_STORE_ERR;
    }
    for (int i = 0; i < target_count; i++) {
        cbm_ht_set(seen, target_files[i], (void *)target_files[i]);
    }
    char **files = NULL;
    int count = 0;
    int cap = 0;
    int rc = CBM_STORE_OK;
    for (int off = 0; off < target_count && rc == CBM_STORE_OK; off += DEPFILE_CHUNK) {
        int chunk = target_count - off;
        if (chunk > DEPFILE_CHUNK) {
            chunk = DEPFILE_CHUNK;
        }
        rc = file_query_chunk(s, parts, nparts, what, project, target_files + off, chunk, seen,
                              &files, &count, &cap);
    }
    cbm_ht_free(seen);
    if (rc != CBM_STORE_OK) {
        cbm_store_free_dependent_files(files, count);
        return rc;
    }
    *out = files;
    *out_count = count;
    return CBM_STORE_OK;
}

int cbm_store_get_dependent_files(cbm_store_t *s, const char *project,
                                  const char *const *target_files, int target_count, char ***out,
                                  int *out_count) {
    static const char *const parts[] = {
        /* CROSS JOIN pins nodes-first (see the delta snapshot query: the
         * free planner walks every project edge instead). */
        "SELECT DISTINCT src.file_path FROM nodes tgt"
        " CROSS JOIN edges e ON e.target_id = tgt.id"
        " CROSS JOIN nodes src ON e.source_id = src.id"
        " WHERE tgt.project = ?1 AND tgt.file_path IN (",
        /* Structural containment is not resolution: a Folder/Project
         * container (whose file_path is a properties placeholder, not a real
         * file) or a CONTAINS_* edge says nothing about who consumed the
         * target's definitions, and the closure planner would otherwise
         * decline on a "dependent" no discovery can ever produce. */
        ") AND src.file_path <> '' AND src.file_path IS NOT NULL"
        " AND src.label NOT IN ('Folder','Project')"
        " AND e.type NOT IN ('CONTAINS_FILE','CONTAINS_FOLDER')"};
    return file_query(s, parts, 2, "dependent_files prepare", project, target_files, target_count,
                      out, out_count);
}

int cbm_store_get_variant_partner_files(cbm_store_t *s, const char *project,
                                        const char *const *files, int count, char ***out,
                                        int *out_count) {
    static const char *const parts[] = {
        /* A file that writes a variant of a node whose file_path is
         * another file. */
        "SELECT tgt.file_path FROM nodes src"
        " CROSS JOIN edges e ON e.source_id = src.id"
        " CROSS JOIN nodes tgt ON e.target_id = tgt.id"
        " WHERE src.project = ?1 AND src.label IN ('File','Module') AND e.type = 'DEFINES'"
        " AND tgt.file_path <> src.file_path AND tgt.file_path <> ''"
        " AND json_array_length(tgt.properties, '$.variants') > 1"
        " AND src.file_path IN (",
        /* The other files that write a variant of a node in the file. */
        ") UNION SELECT src.file_path FROM nodes tgt"
        " CROSS JOIN edges e ON e.target_id = tgt.id"
        " CROSS JOIN nodes src ON e.source_id = src.id"
        " WHERE tgt.project = ?1 AND e.type = 'DEFINES' AND src.label IN ('File','Module')"
        " AND src.file_path <> tgt.file_path AND src.file_path <> ''"
        " AND json_array_length(tgt.properties, '$.variants') > 1"
        " AND tgt.file_path IN (",
        ")"};
    return file_query(s, parts, 3, "variant_partner_files prepare", project, files, count, out,
                      out_count);
}

void cbm_store_free_dependent_files(char **files, int count) {
    if (!files) {
        return;
    }
    for (int i = 0; i < count; i++) {
        free(files[i]);
    }
    free(files);
}

/* ── In-memory adjacency ─────────────────────────────────────────── */

/* The edge types search_graph's in_deg/out_deg count (cbm_store_search). */
static const char *const st_degree_types[] = {"CALLS", "USAGE", "CALL_REFERENCE", "INHERITS",
                                              "IMPLEMENTS"};

/* cbm_adj_degree(id, inbound): the in-memory twin of search's two
 * correlated COUNT(*) subqueries over st_degree_types. */
static void sqlite_graph_mem_degree(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    const cbm_store_t *s = sqlite3_user_data(ctx);
    sqlite3_result_int(ctx, cbm_graph_mem_degree(s->graph_mem, sqlite3_value_int64(argv[0]),
                                                 sqlite3_value_int(argv[SKIP_ONE]) != 0,
                                                 s->graph_mem_degree_mask));
}

static uint32_t st_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << ST_BE_SHIFT_24) | ((uint32_t)p[SKIP_ONE] << ST_BE_SHIFT_16) |
           ((uint32_t)p[ST_COL_2] << ST_BE_SHIFT_8) | (uint32_t)p[ST_COL_3];
}

/* The committed state of a rollback-journal DB: its header's change counter
 * and page count, read through SQLite's own file handle while this
 * connection's read transaction holds the SHARED lock, so no commit can land
 * mid-read. Every rollback-mode commit bumps the counter (it is how SQLite
 * tells other connections their page cache is stale), and switching into or
 * out of WAL is itself such a commit. That makes the state exact where the
 * store generation is not: an in-place writer can change a published DB
 * without stamping a generation. A WAL-mode file is refused — a WAL commit
 * need not touch the header — which is the state of a published DB after any
 * in-place writer switched it to WAL; it keeps the SQL path until the next
 * publish seals it again. */
static bool store_rollback_file_state(cbm_store_t *s, char *out, size_t out_sz) {
    sqlite3_file *file = NULL;
    unsigned char hdr[ST_DB_HEADER_LEN];
    if (sqlite3_file_control(s->db, "main", SQLITE_FCNTL_FILE_POINTER, (void *)&file) !=
            SQLITE_OK ||
        !file || !file->pMethods ||
        file->pMethods->xRead(file, hdr, (int)sizeof(hdr), 0) != SQLITE_OK) {
        return false;
    }
    if (hdr[ST_HDR_WRITE_VERSION] != ST_HDR_ROLLBACK ||
        hdr[ST_HDR_READ_VERSION] != ST_HDR_ROLLBACK) {
        return false;
    }
    snprintf(out, out_sz, "c%u.p%u", st_be32(hdr + ST_HDR_CHANGE_COUNTER),
             st_be32(hdr + ST_HDR_PAGE_COUNT));
    return true;
}

/* This store's adjacency layer, or NULL for the SQL path; tried once per
 * store. The layer's version is the store generation plus the file state, and
 * both — like a miss's edge scan — are read inside one read transaction, so a
 * layer holds exactly the edges of the version it is keyed to. */
static cbm_graph_mem_t *store_graph_mem(cbm_store_t *s) {
    if (s->graph_mem_tried) {
        return s->graph_mem;
    }
    s->graph_mem_tried = true;
    if (!s->query_store || !s->db || !s->db_path) {
        return NULL;
    }
    bool own_txn = sqlite3_get_autocommit(s->db) != 0;
    if (own_txn && sqlite3_exec(s->db, "BEGIN DEFERRED;", NULL, NULL, NULL) != SQLITE_OK) {
        return NULL;
    }
    char generation[CBM_SZ_128];
    char state[CBM_SZ_64];
    char version[CBM_SZ_256];
    /* The generation read is the transaction's first read: the SHARED lock
     * the file-state read relies on is held from here on. */
    if (cbm_store_generation(s, generation, sizeof(generation)) == CBM_STORE_OK &&
        strcmp(generation, "legacy") != 0 && store_rollback_file_state(s, state, sizeof(state))) {
        snprintf(version, sizeof(version), "%s/%s", generation, state);
        s->graph_mem = cbm_graph_mem_acquire(s->db, s->db_path, version);
    }
    if (own_txn) {
        (void)sqlite3_exec(s->db, "COMMIT;", NULL, NULL, NULL);
    }
    if (s->graph_mem &&
        sqlite3_create_function(s->db, "cbm_adj_degree", ST_COL_2,
                                SQLITE_UTF8 | SQLITE_DETERMINISTIC | SQLITE_DIRECTONLY, s,
                                sqlite_graph_mem_degree, NULL, NULL) != SQLITE_OK) {
        cbm_graph_mem_release(s->graph_mem);
        s->graph_mem = NULL;
    }
    if (s->graph_mem) {
        s->graph_mem_degree_mask =
            cbm_graph_mem_type_mask(s->graph_mem, st_degree_types,
                                    (int)(sizeof(st_degree_types) / sizeof(st_degree_types[0])));
    }
    return s->graph_mem;
}

/* ── Search ─────────────────────────────────────────────────────── */

/* Convert a glob pattern to SQL LIKE pattern. */
char *cbm_glob_to_like(const char *pattern) {
    if (!pattern) {
        return NULL;
    }
    size_t len = strlen(pattern);
    char *out = malloc((len * ST_GROWTH) + SKIP_ONE);
    size_t j = 0;

    for (size_t i = 0; i < len; i++) {
        if (pattern[i] == '*' && i + SKIP_ONE < len && pattern[i + SKIP_ONE] == '*') {
            /* Remove leading / from output if present (handles glob dir-star) */
            if (j > 0 && out[j - SKIP_ONE] == '/') {
                j--;
            }
            out[j++] = '%';
            i++; /* skip second * */
            if (i + SKIP_ONE < len && pattern[i + SKIP_ONE] == '/') {
                i++; /* skip trailing / */
            }
        } else if (pattern[i] == '*') {
            out[j++] = '%';
        } else if (pattern[i] == '?') {
            out[j++] = '_';
        } else {
            out[j++] = pattern[i];
        }
    }
    out[j] = '\0';
    return out;
}

/* ── extractLikeHints ─────────────────────────────────────────── */

int cbm_extract_like_hints(const char *pattern, char **out, int max_out) {
    if (!pattern || !out || max_out <= 0) {
        return 0;
    }

    /* Bail on alternation — can't convert OR regex to AND LIKE */
    for (const char *p = pattern; *p; p++) {
        if (*p == '|') {
            return 0;
        }
    }

    int count = 0;
    char buf[CBM_SZ_256];
    int blen = 0;

    int i = 0;
    while (pattern[i]) {
        char ch = pattern[i];
        switch (ch) {
        case '\\':
            /* Escaped char — the next char is literal */
            if (pattern[i + SKIP_ONE]) {
                if (blen < (int)sizeof(buf) - SKIP_ONE) {
                    buf[blen++] = pattern[i + SKIP_ONE];
                }
                i += ST_GLOB_SKIP;
            } else {
                i++;
            }
            break;
        case '.':
        case '*':
        case '+':
        case '?':
        case '^':
        case '$':
        case '(':
        case ')':
        case '[':
        case ']':
        case '{':
        case '}':
            /* Meta character — flush current literal segment */
            if (blen >= ST_GLOB_MIN_LEN && count < max_out) {
                buf[blen] = '\0';
                out[count++] = strdup(buf);
            }
            blen = 0;
            i++;
            break;
        default:
            if (blen < (int)sizeof(buf) - SKIP_ONE) {
                buf[blen++] = ch;
            }
            i++;
            break;
        }
    }
    /* Flush trailing segment */
    if (blen >= ST_GLOB_MIN_LEN && count < max_out) {
        buf[blen] = '\0';
        out[count++] = strdup(buf);
    }
    return count;
}

/* Patterns run as POSIX ERE without REG_NEWLINE, so '^' anchors at the start of
 * the name only, and a pattern without '|' is one concatenation: every match
 * begins with the literal run after the '^'. A following '*', '?', '{' may
 * repeat the run's last character zero times and '+' may be combined with them
 * (glibc reads "a+?" as "(a+)?"), so that character is dropped; so is the one
 * before a backslash, which no rule here needs to interpret. */
int cbm_regex_anchored_prefix(const char *pattern, char *out, int out_sz) {
    if (!pattern || !out || out_sz <= 1 || pattern[0] != '^' || strchr(pattern, '|')) {
        if (out && out_sz > 0) {
            out[0] = '\0';
        }
        return 0;
    }
    int len = 0;
    const char *p = pattern + SKIP_ONE;
    while (*p && len < out_sz - SKIP_ONE) {
        unsigned char c = (unsigned char)*p;
        if (c < ' ' || c > '~' || strchr(".[]()*+?{}|^$\\", c)) {
            break;
        }
        out[len++] = (char)c;
        p++;
    }
    if (len > 0 && *p && strchr("*+?{\\", *p)) {
        len--;
    }
    out[len] = '\0';
    return len;
}

/* ── ensureCaseInsensitive / stripCaseFlag ────────────────────── */

/* Bind value tracker for dynamic query building */
typedef struct {
    const char *text;
} search_bind_t;

/* Pool of malloc'd strings that must outlive statement execution.
 * Freed in one shot after both statements are finalized. */
typedef struct {
    char *ptrs[ST_LIKE_POOL_MAX];
    int count;
} search_like_pool_t;

static void like_pool_add(search_like_pool_t *pool, char *ptr) {
    if (ptr && pool->count < ST_LIKE_POOL_MAX) {
        pool->ptrs[pool->count++] = ptr;
    } else {
        free(ptr); /* pool full — don't leak */
    }
}

static void like_pool_free(search_like_pool_t *pool) {
    for (int i = 0; i < pool->count; i++) {
        free(pool->ptrs[i]);
    }
    pool->count = 0;
}

/* Wrap a literal string in % for use as a LIKE pattern (%literal%). */
static char *make_like_hint(const char *literal) {
    size_t len = strlen(literal);
    char *buf = malloc(len + 3); /* % + literal + % + NUL */
    if (buf) {
        buf[0] = '%';
        memcpy(buf + SKIP_ONE, literal, len);
        buf[len + SKIP_ONE] = '%';
        buf[len + 2] = '\0';
    }
    return buf;
}

static void search_apply_degree_filter(char *sql, size_t sql_sz, const cbm_search_params_t *p) {
    bool has_degree_filter = (p->min_degree >= 0 || p->max_degree >= 0);
    if (!has_degree_filter) {
        return;
    }
    char inner_sql[CBM_SZ_4K];
    snprintf(inner_sql, sizeof(inner_sql), "%s", sql);
    if (p->min_degree >= 0 && p->max_degree >= 0) {
        snprintf(sql, sql_sz,
                 "SELECT * FROM (%s) WHERE (in_deg + out_deg) >= %d AND (in_deg + out_deg) <= %d",
                 inner_sql, p->min_degree, p->max_degree);
    } else if (p->min_degree >= 0) {
        snprintf(sql, sql_sz, "SELECT * FROM (%s) WHERE (in_deg + out_deg) >= %d", inner_sql,
                 p->min_degree);
    } else {
        snprintf(sql, sql_sz, "SELECT * FROM (%s) WHERE (in_deg + out_deg) <= %d", inner_sql,
                 p->max_degree);
    }
}

/* Append a WHERE clause fragment, joining with AND if not the first. */
static int where_append(char *where, int where_sz, int wlen, int *nparams, const char *cond) {
    if (*nparams > 0) {
        wlen += snprintf(where + wlen, where_sz - wlen, " AND ");
    }
    wlen += snprintf(where + wlen, where_sz - wlen, "%s", cond);
    (*nparams)++;
    return wlen;
}

/* Bind a text parameter and increment the bind index. */
static void where_bind_text(search_bind_t *binds, int *bind_idx, const char *val) {
    binds[*bind_idx].text = val;
    (*bind_idx)++;
}

/* Build exclude-labels NOT IN clause with bind placeholders. */
static void search_build_exclude_labels(const char **labels, search_bind_t *binds, int *bind_idx,
                                        char *clause, int clause_sz) {
    int elen = snprintf(clause, clause_sz, "n.label NOT IN (");
    for (int i = 0; labels[i]; i++) {
        if (i > 0) {
            elen += snprintf(clause + elen, clause_sz - elen, ",");
            if (elen >= clause_sz) {
                elen = clause_sz - SKIP_ONE;
            }
        }
        elen += snprintf(clause + elen, clause_sz - elen, "?%d", *bind_idx + SKIP_ONE);
        if (elen >= clause_sz) {
            elen = clause_sz - SKIP_ONE;
        }
        where_bind_text(binds, bind_idx, labels[i]);
    }
    snprintf(clause + elen, clause_sz - elen, ")");
}

/* Append a regex WHERE clause for a column (case-sensitive or insensitive). */
static void where_add_regex(char *where, int where_sz, int *wlen, int *nparams,
                            search_bind_t *binds, int *bind_idx, const char *column,
                            const char *pattern, bool case_sensitive) {
    char buf[CBM_SZ_128];
    if (case_sensitive) {
        snprintf(buf, sizeof(buf), "%s REGEXP ?%d", column, *bind_idx + SKIP_ONE);
    } else {
        snprintf(buf, sizeof(buf), "iregexp(?%d, %s)", *bind_idx + SKIP_ONE, column);
    }
    *wlen = where_append(where, where_sz, *wlen, nparams, buf);
    where_bind_text(binds, bind_idx, pattern);
}

/* Prepend LIKE pre-filter conditions for literal segments of a regex pattern.
 * The idx_nodes_name index satisfies LIKE '%literal%', cutting the rows that
 * reach the (more expensive) iregexp call to only those containing the literal.
 * cbm_extract_like_hints bails on alternation, so no false negatives. */
static void where_add_like_hints(const char *column, const char *pattern, char *where, int where_sz,
                                 int *wlen, int *nparams, search_bind_t *binds, int *bind_idx,
                                 search_like_pool_t *pool) {
    char *hints[ST_LIKE_HINT_MAX];
    int nhints = cbm_extract_like_hints(pattern, hints, ST_LIKE_HINT_MAX);
    char bind_buf[CBM_SZ_64];
    for (int i = 0; i < nhints; i++) {
        char *lp = make_like_hint(hints[i]);
        free(hints[i]);
        if (!lp)
            continue;
        int pool_was_full = (pool->count >= ST_LIKE_POOL_MAX);
        like_pool_add(pool, lp);
        if (pool_was_full)
            continue; /* lp was freed — skip bind */
        snprintf(bind_buf, sizeof(bind_buf), "%s LIKE ?%d", column, *bind_idx + SKIP_ONE);
        *wlen = where_append(where, where_sz, *wlen, nparams, bind_buf);
        where_bind_text(binds, bind_idx, lp);
    }
}

/* Build basic WHERE clauses: project, label, name, file, qn patterns. */
static int search_where_basic(const cbm_search_params_t *params, char *where, int where_sz,
                              int *wlen, int *nparams, search_bind_t *binds, int *bind_idx,
                              search_like_pool_t *pool) {
    char bind_buf[CBM_SZ_64];

    if (params->project) {
        snprintf(bind_buf, sizeof(bind_buf), "n.project = ?%d", *bind_idx + SKIP_ONE);
        *wlen = where_append(where, where_sz, *wlen, nparams, bind_buf);
        where_bind_text(binds, bind_idx, params->project);
    }
    /* Ignore an empty-string label: it is non-NULL but should behave like an
     * omitted label (no filter), matching the BM25 query path. Without the
     * params->label[0] guard, name_pattern/qn_pattern searches that pass
     * label="" append `n.label = ''`, which matches no node and silently
     * returns zero results (issue #481). */
    if (params->label && params->label[0]) {
        snprintf(bind_buf, sizeof(bind_buf), "n.label = ?%d", *bind_idx + SKIP_ONE);
        *wlen = where_append(where, where_sz, *wlen, nparams, bind_buf);
        where_bind_text(binds, bind_idx, params->label);
    }
    if (params->name_pattern) {
        where_add_like_hints("n.name", params->name_pattern, where, where_sz, wlen, nparams, binds,
                             bind_idx, pool);
        where_add_regex(where, where_sz, wlen, nparams, binds, bind_idx, "n.name",
                        params->name_pattern, params->case_sensitive);
    }
    if (params->qn_pattern) {
        where_add_like_hints("n.qualified_name", params->qn_pattern, where, where_sz, wlen, nparams,
                             binds, bind_idx, pool);
        where_add_regex(where, where_sz, wlen, nparams, binds, bind_idx, "n.qualified_name",
                        params->qn_pattern, params->case_sensitive);
    }
    if (params->file_pattern) {
        char *lp = cbm_glob_to_like(params->file_pattern);
        /* A file_pattern with no glob wildcards is treated as a path-substring
         * match (issue #200): file_pattern="offer-server" should match
         * "src/offer-server/x.js", not only a path equal to "offer-server".
         * Patterns that DO contain * / ? keep their explicit glob semantics. */
        if (lp && !strchr(params->file_pattern, '*') && !strchr(params->file_pattern, '?')) {
            size_t lplen = strlen(lp);
            char *contains = malloc(lplen + 3);
            if (contains) {
                contains[0] = '%';
                memcpy(contains + 1, lp, lplen);
                contains[lplen + 1] = '%';
                contains[lplen + 2] = '\0';
                free(lp);
                lp = contains;
            }
        }
        int pool_was_full = (pool->count >= ST_LIKE_POOL_MAX);
        like_pool_add(pool, lp);
        if (!pool_was_full && lp) {
            snprintf(bind_buf, sizeof(bind_buf), "n.file_path LIKE ?%d", *bind_idx + SKIP_ONE);
            *wlen = where_append(where, where_sz, *wlen, nparams, bind_buf);
            where_bind_text(binds, bind_idx, lp);
        }
    }
    return *nparams;
}

/* Build advanced WHERE clauses: relationship, entry points, exclude labels. */
static void search_where_advanced(const cbm_search_params_t *params, char *where, int where_sz,
                                  int *wlen, int *nparams, search_bind_t *binds, int *bind_idx) {
    if (params->relationship) {
        char rel_clause[CBM_SZ_256];
        snprintf(rel_clause, sizeof(rel_clause),
                 "EXISTS(SELECT 1 FROM edges e WHERE "
                 "(e.source_id = n.id OR e.target_id = n.id) AND e.type = ?%d)",
                 *bind_idx + SKIP_ONE);
        *wlen = where_append(where, where_sz, *wlen, nparams, rel_clause);
        where_bind_text(binds, bind_idx, params->relationship);
    }
    if (params->exclude_entry_points) {
        /* Exclude nodes with no inbound CALLS but at least one outbound CALLS.
         * Dead code (degree=0) is NOT excluded — only true entry points. */
        *wlen = where_append(where, where_sz, *wlen, nparams,
                             "NOT (NOT EXISTS(SELECT 1 FROM edges e WHERE e.target_id = n.id "
                             "AND e.type = 'CALLS') "
                             "AND EXISTS(SELECT 1 FROM edges e2 WHERE e2.source_id = n.id "
                             "AND e2.type = 'CALLS'))");
    }
    if (params->exclude_labels) {
        char excl_clause[CBM_SZ_512];
        search_build_exclude_labels(params->exclude_labels, binds, bind_idx, excl_clause,
                                    (int)sizeof(excl_clause));
        (void)where_append(where, where_sz, *wlen, nparams, excl_clause);
    }
}

static int search_build_where(const cbm_search_params_t *params, char *where, int where_sz,
                              search_bind_t *binds, int *bind_idx, search_like_pool_t *pool) {
    int wlen = 0;
    int nparams = 0;

    search_where_basic(params, where, where_sz, &wlen, &nparams, binds, bind_idx, pool);
    search_where_advanced(params, where, where_sz, &wlen, &nparams, binds, bind_idx);

    return nparams;
}

/* Anchored name patterns ("^schedule$", "^kmalloc"): every matching name begins
 * with the pattern's literal prefix (cbm_regex_anchored_prefix), so it lies in a
 * half-open idx_nodes_name range [prefix, prefix with its last byte + 1). Under
 * iregexp the prefix matches in any letter case: the process never calls
 * setlocale, so the regex runs in the C locale and folds ASCII letters only, and
 * each of the first ST_NAME_RANGE_LETTERS letters doubles the ranges. The ranges
 * are ADDED to the full WHERE (LIKE hints and regex stay), so the rows are those
 * of the plain query — which instead scans every name of the project. */
typedef struct {
    char lo[ST_NAME_RANGE_MAX][ST_NAME_RANGE_PREFIX];
    char hi[ST_NAME_RANGE_MAX][ST_NAME_RANGE_PREFIX];
    int count;
} search_name_ranges_t;

static bool name_range_letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static char name_range_case(char c, bool lower) {
    if (lower && c >= 'A' && c <= 'Z') {
        return (char)(c - 'A' + 'a');
    }
    if (!lower && c >= 'a' && c <= 'z') {
        return (char)(c - 'a' + 'A');
    }
    return c;
}

static int search_name_ranges(const cbm_search_params_t *p, search_name_ranges_t *r) {
    r->count = 0;
    /* Without the project the index cannot seek the name; degree filters wrap
     * the query in a subselect this rewrite leaves alone. */
    if (!p->project || !p->name_pattern || p->min_degree >= 0 || p->max_degree >= 0) {
        return 0;
    }
    char prefix[ST_NAME_RANGE_PREFIX];
    int len = cbm_regex_anchored_prefix(p->name_pattern, prefix, (int)sizeof(prefix));
    if (len == 0) {
        return 0;
    }
    /* A pattern the regex function rejects fails the plain query once a row
     * reaches the regex; fewer rows reach it here, so it keeps the plain query. */
    int flags = CBM_REG_EXTENDED | CBM_REG_NOSUB | (p->case_sensitive ? 0 : CBM_REG_ICASE);
    cbm_regex_t re;
    if (cbm_regcomp(&re, p->name_pattern, flags) != 0) {
        return 0;
    }
    cbm_regfree(&re);
    int letters = 0;
    if (!p->case_sensitive) {
        int k = 0;
        for (; k < len; k++) {
            if (name_range_letter(prefix[k])) {
                if (letters == ST_NAME_RANGE_LETTERS) {
                    break;
                }
                letters++;
            }
        }
        len = k;
    }
    int variants = SKIP_ONE << letters;
    for (int v = 0; v < variants; v++) {
        int bit = letters - SKIP_ONE;
        for (int i = 0; i < len; i++) {
            char c = prefix[i];
            if (!p->case_sensitive && name_range_letter(c)) {
                /* Variant 0 is all upper case: ranges in ascending byte order. */
                c = name_range_case(c, ((v >> bit) & SKIP_ONE) != 0);
                bit--;
            }
            r->lo[v][i] = c;
            r->hi[v][i] = c;
        }
        r->lo[v][len] = '\0';
        r->hi[v][len] = '\0';
        r->hi[v][len - SKIP_ONE]++; /* printable ASCII: never wraps */
    }
    r->count = variants;
    return variants;
}

/* Append to buf[0..cap) at *len; false (nothing written past cap) when it
 * does not fit. */
static bool search_sql_append(char *buf, size_t cap, size_t *len, const char *fmt, ...) {
    if (*len >= cap) {
        return false;
    }
    va_list args;
    va_start(args, fmt);
    int wrote = vsnprintf(buf + *len, cap - *len, fmt, args);
    va_end(args);
    if (wrote < 0 || (size_t)wrote >= cap - *len) {
        return false;
    }
    *len += (size_t)wrote;
    return true;
}

/* The disjoint ranges retain the full regex WHERE and sum counts per range.
 * The plain page merges by (name, id); the ranked page orders only ids by
 * (tier, name, id). On failure no extra bindings are retained. */
static bool search_build_ranged_sql(const char *select_cols, const char *where,
                                    const search_name_ranges_t *r, int limit, int offset,
                                    search_bind_t *binds, int *bind_idx, char **out_sql,
                                    char **out_count_sql, bool rank_ids) {
    if (*bind_idx + (r->count * ST_COL_2) > ST_SEARCH_MAX_BINDS) {
        return false;
    }
    const char *from_nodes = rank_ids ? "nodes n INDEXED BY idx_nodes_name" : "nodes n";
    size_t cap = (strlen(select_cols) + strlen(where) + ST_NAME_RANGE_ARM_SQL) * (size_t)r->count +
                 ST_NAME_RANGE_ARM_SQL;
    char *sql = cbm_alloc(CBM_MEM_CLASS_STORE, cap);
    char *cnt = cbm_alloc(CBM_MEM_CLASS_STORE, cap);
    int first_bind = *bind_idx;
    size_t sl = 0;
    size_t cl = 0;
    bool ok = sql && cnt && search_sql_append(cnt, cap, &cl, "SELECT ");
    for (int i = 0; ok && i < r->count; i++) {
        int lo = *bind_idx + SKIP_ONE;
        where_bind_text(binds, bind_idx, r->lo[i]);
        where_bind_text(binds, bind_idx, r->hi[i]);
        ok = search_sql_append(
                 sql, cap, &sl, "%s%s FROM %s WHERE (%s) AND n.name >= ?%d AND n.name < ?%d",
                 i > 0 ? " UNION ALL " : "", select_cols, from_nodes, where, lo, lo + SKIP_ONE) &&
             search_sql_append(cnt, cap, &cl,
                               "%s(SELECT COUNT(*) FROM %s WHERE (%s) AND n.name >= ?%d AND "
                               "n.name < ?%d)",
                               i > 0 ? " + " : "", from_nodes, where, lo, lo + SKIP_ONE);
    }
    ok = ok && search_sql_append(sql, cap, &sl, " ORDER BY %s LIMIT %d OFFSET %d",
                                 rank_ids ? "3, 2, 1" : "4, 1", limit, offset);
    if (!ok) {
        /* Nothing is bound: the caller runs the plain query. */
        *bind_idx = first_bind;
        cbm_free(CBM_MEM_CLASS_STORE, sql);
        cbm_free(CBM_MEM_CLASS_STORE, cnt);
        return false;
    }
    *out_sql = sql;
    *out_count_sql = cnt;
    return true;
}

enum { ST_TIER_PAGE_MIN_MULTIPLE = 3, ST_RANK_PREFIX_MAX_LIMIT = 16 };

/* Keep this order identical in the prefix, inline, and name-range paths. */
#define ST_SEARCH_TIER_SQL(label) \
    "CASE WHEN " label " IN (" CBM_SQL_CALLABLE_OR_TYPE_LABELS ") THEN 0 ELSE 1 END"

typedef struct {
    int64_t ids[ST_RANK_PREFIX_MAX_LIMIT];
    int count;
    int total;
    bool complete;
} search_rank_prefix_t;

/* An unanchored, project/name-only search has no table predicates.
 * Keep its count index-only, and leave other filters/patterns on their existing
 * paths (which may use a different index). */
static bool search_rank_prefix_eligible(const cbm_search_params_t *p, int limit, int offset) {
    return limit <= ST_RANK_PREFIX_MAX_LIMIT && offset <= 0 && p->project && p->project[0] &&
           p->name_pattern && strncmp(p->name_pattern, ".*", 2) == 0 &&
           (!p->label || !p->label[0]) && !p->qn_pattern && !p->file_pattern && !p->relationship &&
           !p->exclude_entry_points && !p->exclude_labels;
}

/* Count the exact match set and rank a small prefix in a single read snapshot.
 * The prefix seeks in (name,id) order. If it fills, count only the suffix:
 * names greater than its last name, plus greater ids with that same name.
 * Separate predicates let both counts seek the covering project/name index.
 * The prefix is sufficient if it contains all matches or fills the page with
 * definitions; otherwise the caller still uses the full ranked page query.
 * No definitions beyond the prefix can precede its definitions. */
static bool search_rank_prefix(cbm_store_t *s, const char *where, const search_bind_t *binds,
                               int bind_idx, int limit, search_rank_prefix_t *out) {
    int sample = ST_TIER_PAGE_MIN_MULTIPLE * limit;
    char sql[CBM_SZ_4K];
    int written = snprintf(
        sql, sizeof(sql),
        "WITH prefix AS MATERIALIZED ("
        "SELECT n.id,n.name FROM nodes n INDEXED BY idx_nodes_name WHERE (%s)"
        " ORDER BY n.name,n.id LIMIT %d),"
        " prefix_stats AS MATERIALIZED (SELECT COUNT(*) AS n FROM prefix),"
        " last AS MATERIALIZED (SELECT name,id FROM prefix ORDER BY name DESC,id DESC LIMIT 1),"
        " tail AS MATERIALIZED (SELECT CASE WHEN (SELECT n FROM prefix_stats) = %d THEN"
        " (SELECT COUNT(*) FROM nodes n INDEXED BY idx_nodes_name WHERE (%s)"
        " AND n.name > (SELECT name FROM last)) +"
        " (SELECT COUNT(*) FROM nodes n INDEXED BY idx_nodes_name WHERE (%s)"
        " AND n.name = (SELECT name FROM last) AND n.id > (SELECT id FROM last))"
        " ELSE 0 END AS n),"
        " top_ids AS MATERIALIZED (SELECT p.id,p.name," ST_SEARCH_TIER_SQL(
            "n.label") " AS tier FROM prefix p JOIN nodes n ON p.id=n.id"
                       " ORDER BY tier,p.name,p.id LIMIT %d)"
                       " SELECT prefix_stats.n+tail.n,top_ids.id,top_ids.tier FROM prefix_stats"
                       " CROSS JOIN tail LEFT JOIN top_ids ON 1 ORDER BY "
                       "top_ids.tier,top_ids.name,top_ids.id",
        where, sample, sample, where, where, limit);
    if (written <= 0 || (size_t)written >= sizeof(sql)) {
        return false;
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        return false; /* including a missing idx_nodes_name: use the ordinary queries */
    }
    for (int i = 0; i < bind_idx; i++) {
        bind_text(stmt, i + SKIP_ONE, binds[i].text);
    }
    int rc;
    int total = CBM_NOT_FOUND;
    int count = 0;
    int last_tier = 1;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        total = sqlite3_column_int(stmt, 0);
        if (sqlite3_column_type(stmt, SKIP_ONE) != SQLITE_NULL && count < limit) {
            out->ids[count++] = sqlite3_column_int64(stmt, SKIP_ONE);
            last_tier = sqlite3_column_int(stmt, ST_COL_2);
        }
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE || total < 0) {
        return false;
    }
    out->total = total;
    out->count = count;
    out->complete = total <= sample || (count == limit && last_tier == 0);
    return true;
}

int cbm_store_search(cbm_store_t *s, const cbm_search_params_t *params, cbm_search_output_t *out) {
    memset(out, 0, sizeof(*out));
    if (!s || !s->db) {
        return CBM_STORE_ERR;
    }

    char sql[CBM_SZ_4K];
    char count_sql[CBM_SZ_4K];
    int bind_idx = 0;

    const char *select_cols = "SELECT n.id, n.project, n.label, n.name, n.qualified_name, "
                              "n.file_path, n.start_line, n.end_line, n.properties, "
                              "(SELECT COUNT(*) FROM edges e WHERE e.target_id = n.id AND "
                              "e.type IN ('CALLS', 'USAGE', 'CALL_REFERENCE', 'INHERITS', "
                              "'IMPLEMENTS')) AS in_deg, "
                              "(SELECT COUNT(*) FROM edges e WHERE e.source_id = n.id AND "
                              "e.type IN ('CALLS', 'USAGE', 'CALL_REFERENCE', 'INHERITS', "
                              "'IMPLEMENTS')) AS out_deg ";
    /* A degree filter evaluates both counts for EVERY candidate row (787k
     * Functions on the kernel: two B-tree seeks each, 1.9 s per pass). The
     * adjacency layer answers them from RAM; the query is otherwise the same,
     * so filter, order, page and total are unchanged. */
    bool has_degree_filter = (params->min_degree >= 0 || params->max_degree >= 0);
    if (has_degree_filter && store_graph_mem(s)) {
        select_cols = "SELECT n.id, n.project, n.label, n.name, n.qualified_name, "
                      "n.file_path, n.start_line, n.end_line, n.properties, "
                      "cbm_adj_degree(n.id, 1) AS in_deg, cbm_adj_degree(n.id, 0) AS out_deg ";
    }

    char where[CBM_SZ_2K] = "";
    search_bind_t binds[ST_SEARCH_MAX_BINDS];
    search_like_pool_t like_pool = {0};

    int nparams =
        search_build_where(params, where, (int)sizeof(where), binds, &bind_idx, &like_pool);

    /* Build full SQL */
    if (nparams > 0) {
        snprintf(sql, sizeof(sql), "%s FROM nodes n WHERE %s", select_cols, where);
    } else {
        snprintf(sql, sizeof(sql), "%s FROM nodes n", select_cols);
    }

    /* Degree filters */
    search_apply_degree_filter(sql, sizeof(sql), params);

    /* Count query — stripped of per-row edge subqueries for the common (no-degree-filter)
     * case, since we only need the row count, not in_deg/out_deg.  The degree-filter
     * case must wrap the full query because the filter references those columns. */
    if (has_degree_filter) {
        snprintf(count_sql, sizeof(count_sql), "SELECT COUNT(*) FROM (%s)", sql);
    } else if (nparams > 0) {
        snprintf(count_sql, sizeof(count_sql), "SELECT COUNT(*) FROM nodes n WHERE %s", where);
    } else {
        snprintf(count_sql, sizeof(count_sql), "SELECT COUNT(*) FROM nodes n");
    }

    /* Add ORDER BY + LIMIT */
    int limit = params->limit > 0 ? params->limit : CBM_DEFAULT_SEARCH_LIMIT;
    int offset = params->offset;
    const char *name_col = has_degree_filter ? "name" : "n.name";
    const char *id_col = has_degree_filter ? "id" : "n.id";
    const char *tier_sql =
        has_degree_filter ? ST_SEARCH_TIER_SQL("label") : ST_SEARCH_TIER_SQL("n.label");
    char page_sql[CBM_SZ_4K];
    bool prefer_rows = false;
    if (params->prefer_definitions && !has_degree_filter && nparams > 0) {
        /* #3062: a caller that shows only a handful of rows must not fill them
         * with the alphabetically first Variable/Module rows a broad pattern
         * matches. The tier is a primary sort key ahead of (name, id):
         * callables and types first, the remaining labels last. Stable name
         * order inside each tier keeps pages reproducible.
         *
         * One scan ranks only ids/labels/names; the page rows (and their degree
         * subqueries) are then fetched by primary key, so ranking costs one scan
         * of the match set while the page pays only for its own rows. The buffer
         * covers the 2 KB WHERE plus the ORDER BY, so the ranked SQL always
         * fits; the degree-filtered shape below stays on the inline order. */
        int written = snprintf(page_sql, sizeof(page_sql),
                               "SELECT n.id FROM nodes n WHERE %s"
                               " ORDER BY %s, n.name, n.id LIMIT %d OFFSET %d",
                               where, tier_sql, limit, offset);
        prefer_rows = written > 0 && (size_t)written < sizeof(page_sql);
    }
    if (!prefer_rows) {
        char order_limit[CBM_SZ_512];
        if (params->prefer_definitions) {
            /* Degree-filtered calls (the query is already wrapped) rank
             * inline: the outer query built above is reused, only ORDER BY is
             * appended. */
            snprintf(order_limit, sizeof(order_limit), " ORDER BY %s, %s, %s LIMIT %d OFFSET %d",
                     tier_sql, name_col, id_col, limit, offset);
        } else {
            /* (name, id) is a unique total order — names are non-unique, and
             * without the tie-break offset pages are not contractually stable
             * across calls. */
            snprintf(order_limit, sizeof(order_limit), " ORDER BY %s, %s LIMIT %d OFFSET %d",
                     name_col, id_col, limit, offset);
        }
        strncat(sql, order_limit, sizeof(sql) - strlen(sql) - 1);
    }

    /* Anchored name patterns restrict both the count and the page to disjoint
     * name ranges. The ranked variant sorts only the matching range rows and
     * still defers edge-degree work until the final page is known. */
    search_name_ranges_t name_ranges;
    char *ranged_sql = NULL;
    char *ranged_count_sql = NULL;
    const int plain_bind_idx = bind_idx;
    const char *ranked_id_cols = "SELECT n.id, n.name, " ST_SEARCH_TIER_SQL("n.label") " AS tier";
    if ((!params->prefer_definitions || prefer_rows) && nparams > 0 &&
        search_name_ranges(params, &name_ranges) > 0) {
        (void)search_build_ranged_sql(prefer_rows ? ranked_id_cols : select_cols, where,
                                      &name_ranges, limit, offset, binds, &bind_idx, &ranged_sql,
                                      &ranged_count_sql, prefer_rows);
    }

    search_rank_prefix_t prefix = {0};
    bool have_prefix = prefer_rows && !ranged_sql &&
                       search_rank_prefix_eligible(params, limit, offset) &&
                       search_rank_prefix(s, where, binds, bind_idx, limit, &prefix);
    int rc = SQLITE_OK;
    bool range_fallback = false;
    if (have_prefix) {
        out->total = prefix.total;
    } else {
        const char *total_sql = ranged_count_sql ? ranged_count_sql : count_sql;
        /* Execute count query */
        sqlite3_stmt *cnt_stmt = NULL;
        rc = sqlite3_prepare_v2(s->db, total_sql, CBM_NOT_FOUND, &cnt_stmt, NULL);
        /* INDEXED BY is optional for correctness (e.g. bulk writes drop indexes).
         * If the ranked range cannot be prepared, use the unhinted count and page
         * and discard the extra range bindings. */
        range_fallback = prefer_rows && ranged_sql && rc != SQLITE_OK;
        if (range_fallback) {
            cbm_free(CBM_MEM_CLASS_STORE, ranged_sql);
            ranged_sql = NULL;
            bind_idx = plain_bind_idx;
            rc = sqlite3_prepare_v2(s->db, count_sql, CBM_NOT_FOUND, &cnt_stmt, NULL);
        }
        if (rc == SQLITE_OK) {
            for (int i = 0; i < bind_idx; i++) {
                bind_text(cnt_stmt, i + SKIP_ONE, binds[i].text);
            }
            if (sqlite3_step(cnt_stmt) == SQLITE_ROW) {
                out->total = sqlite3_column_int(cnt_stmt, 0);
            }
            sqlite3_finalize(cnt_stmt);
        }
    }
    cbm_free(CBM_MEM_CLASS_STORE, ranged_count_sql);

    /* One results buffer serves both page shapes: the generic query grows it
     * row by row, the ranked page sizes it once for the page. */
    int cap = ST_INIT_CAP_16;
    int n = 0;
    cbm_search_result_t *results = malloc(cap * sizeof(cbm_search_result_t));

    /* Fetch only the ranked page rows by primary key so off-page rows do not
     * pay for the degree subqueries in select_cols. */
    if (prefer_rows) {
        /* Fill the first page by tier in (name, id) order; LIMIT 0 skips the
         * lower tier when the page is already full. The exact, unranked total
         * is known. For sparse matches and nonzero offsets use the generic
         * pagination. */
        bool prefix_complete = have_prefix && prefix.complete;
        sqlite3_stmt *ids_stmt = NULL;
        if (!prefix_complete) {
            char first_page_sql[CBM_SZ_8K];
            const char *ids_sql = ranged_sql ? ranged_sql : page_sql;
            if (!ranged_sql && !range_fallback && params->project && params->project[0] &&
                offset <= 0 && out->total / limit >= ST_TIER_PAGE_MIN_MULTIPLE) {
                int written = snprintf(
                    first_page_sql, sizeof(first_page_sql),
                    "WITH preferred AS MATERIALIZED ("
                    "SELECT n.id,n.name FROM nodes n INDEXED BY idx_nodes_name WHERE (%s)"
                    " AND n.label IN (" CBM_SQL_CALLABLE_OR_TYPE_LABELS
                    ") ORDER BY n.name,n.id LIMIT %d),"
                    " remaining AS ("
                    "SELECT n.id,n.name FROM nodes n INDEXED BY idx_nodes_name WHERE (%s)"
                    " AND n.label NOT IN (" CBM_SQL_CALLABLE_OR_TYPE_LABELS ") ORDER BY n.name,n.id"
                    " LIMIT (%d - (SELECT COUNT(*) FROM preferred)))"
                    " SELECT id FROM (SELECT id,name,0 AS tier FROM preferred"
                    " UNION ALL SELECT id,name,1 FROM remaining) ORDER BY tier,name,id",
                    where, limit, where, limit);
                if (written > 0 && (size_t)written < sizeof(first_page_sql)) {
                    ids_sql = first_page_sql;
                }
            }
            rc = sqlite3_prepare_v2(s->db, ids_sql, CBM_NOT_FOUND, &ids_stmt, NULL);
            if (rc != SQLITE_OK && ids_sql != page_sql) {
                /* Either optimized page may require an index that is absent.
                 * The generic ranked page uses the same order and plain binds. */
                bind_idx = plain_bind_idx;
                rc = sqlite3_prepare_v2(s->db, page_sql, CBM_NOT_FOUND, &ids_stmt, NULL);
            }
        }
        cbm_free(CBM_MEM_CLASS_STORE, ranged_sql);
        if (rc != SQLITE_OK) {
            store_set_error_sqlite(s, "search page prepare");
            out->results = results;
            out->count = 0;
            cbm_store_search_free(out);
            like_pool_free(&like_pool);
            return CBM_STORE_ERR;
        }
        for (int i = 0; i < bind_idx; i++) {
            bind_text(ids_stmt, i + SKIP_ONE, binds[i].text);
        }
        int64_t *page_ids = cbm_alloc(CBM_MEM_CLASS_STORE, (size_t)limit * sizeof(int64_t));
        int page_count = 0;
        int step_rc = SQLITE_DONE;
        if (page_ids) {
            if (prefix_complete) {
                page_count = prefix.count;
                memcpy(page_ids, prefix.ids, (size_t)page_count * sizeof(int64_t));
            } else {
                while (page_count < limit && (step_rc = sqlite3_step(ids_stmt)) == SQLITE_ROW) {
                    page_ids[page_count++] = sqlite3_column_int64(ids_stmt, 0);
                }
            }
        }
        sqlite3_finalize(ids_stmt);
        if (!page_ids) {
            out->results = results;
            out->count = 0;
            cbm_store_search_free(out);
            like_pool_free(&like_pool);
            return CBM_STORE_ERR;
        }
        if (step_rc != SQLITE_ROW && step_rc != SQLITE_DONE) {
            store_set_error_sqlite(s, "search page scan aborted");
            cbm_free(CBM_MEM_CLASS_STORE, page_ids);
            out->results = results;
            out->count = 0;
            cbm_store_search_free(out);
            like_pool_free(&like_pool);
            return CBM_STORE_ERR;
        }

        char row_sql[CBM_SZ_4K];
        snprintf(row_sql, sizeof(row_sql), "%s FROM nodes n WHERE n.id = ?1", select_cols);
        sqlite3_stmt *row_stmt = NULL;
        rc = sqlite3_prepare_v2(s->db, row_sql, CBM_NOT_FOUND, &row_stmt, NULL);
        if (rc != SQLITE_OK) {
            store_set_error_sqlite(s, "search page row prepare");
            cbm_free(CBM_MEM_CLASS_STORE, page_ids);
            out->results = results;
            out->count = 0;
            cbm_store_search_free(out);
            like_pool_free(&like_pool);
            return CBM_STORE_ERR;
        }
        if (page_count > cap) {
            cap = page_count;
            results = safe_realloc(results, (size_t)cap * sizeof(cbm_search_result_t));
        }
        if (results) {
            for (int i = 0; i < page_count; i++) {
                sqlite3_reset(row_stmt);
                sqlite3_bind_int64(row_stmt, SKIP_ONE, page_ids[i]);
                if (sqlite3_step(row_stmt) != SQLITE_ROW) {
                    continue; /* row vanished between the two statements */
                }
                memset(&results[n], 0, sizeof(cbm_search_result_t));
                scan_node(row_stmt, &results[n].node);
                results[n].in_degree = sqlite3_column_int(row_stmt, ST_COL_9);
                results[n].out_degree = sqlite3_column_int(row_stmt, CBM_DECIMAL_BASE);
                n++;
            }
        }
        sqlite3_finalize(row_stmt);
        cbm_free(CBM_MEM_CLASS_STORE, page_ids);
        if (!results) {
            like_pool_free(&like_pool);
            return CBM_STORE_ERR;
        }
        like_pool_free(&like_pool);
        out->results = results;
        out->count = n;
        return CBM_STORE_OK;
    }

    /* Execute main query */
    const char *main_sql = ranged_sql ? ranged_sql : sql;
    sqlite3_stmt *main_stmt = NULL;
    rc = sqlite3_prepare_v2(s->db, main_sql, CBM_NOT_FOUND, &main_stmt, NULL);
    cbm_free(CBM_MEM_CLASS_STORE, ranged_sql);
    if (rc != SQLITE_OK) {
        store_set_error_sqlite(s, "search prepare");
        out->results = results;
        out->count = 0;
        cbm_store_search_free(out);
        like_pool_free(&like_pool);
        return CBM_STORE_ERR;
    }

    for (int i = 0; i < bind_idx; i++) {
        bind_text(main_stmt, i + SKIP_ONE, binds[i].text);
    }

    int scan_rc13;
    while ((scan_rc13 = sqlite3_step(main_stmt)) == SQLITE_ROW) {
        if (n >= cap) {
            cap *= ST_GROWTH;
            results = safe_realloc(results, cap * sizeof(cbm_search_result_t));
        }
        memset(&results[n], 0, sizeof(cbm_search_result_t));
        scan_node(main_stmt, &results[n].node);
        results[n].in_degree = sqlite3_column_int(main_stmt, ST_COL_9);
        results[n].out_degree = sqlite3_column_int(main_stmt, CBM_DECIMAL_BASE);
        n++;
    }
    if (scan_rc13 != SQLITE_DONE) { /* SCANCHK:13:main_stmt */
        store_set_error_sqlite(s, "row scan aborted");
        sqlite3_finalize(main_stmt);
        like_pool_free(&like_pool);
        out->results = results;
        out->count = n;
        return CBM_STORE_ERR;
    }

    sqlite3_finalize(main_stmt);
    like_pool_free(&like_pool);

    out->results = results;
    out->count = n;
    return CBM_STORE_OK;
}

void cbm_store_search_free(cbm_search_output_t *out) {
    if (!out) {
        return;
    }
    for (int i = 0; i < out->count; i++) {
        cbm_search_result_t *r = &out->results[i];
        safe_str_free(&r->node.project);
        safe_str_free(&r->node.label);
        safe_str_free(&r->node.name);
        safe_str_free(&r->node.qualified_name);
        safe_str_free(&r->node.file_path);
        safe_str_free(&r->node.properties_json);
        for (int j = 0; j < r->connected_count; j++) {
            safe_str_free(&r->connected_names[j]);
        }
        free(r->connected_names);
    }
    free(out->results);
    memset(out, 0, sizeof(*out));
}

/* ── BFS Traversal ──────────────────────────────────────────────── */

static int bfs_collect_edges(cbm_store_t *s, int64_t start_id, const cbm_node_hop_t *visited,
                             int visited_count, const char *types_clause, const char **edge_types,
                             int edge_type_count, int max_edges, cbm_edge_info_t **out_edges,
                             int *out_edge_count, bool *out_truncated) {
    *out_edges = NULL;
    *out_edge_count = 0;
    *out_truncated = false;
    if (max_edges == 0) {
        return CBM_STORE_OK;
    }

    /* Visited-ID set via a per-connection TEMP table. The previous approach
     * interpolated the ids into a fixed 4KB SQL string: past ~1000 visited
     * nodes the list was cut MID-NUMBER, the SQL failed to prepare, and every
     * trace edge silently vanished (and a luckier cut could match an
     * unrelated node). TEMP tables live in the connection's temp db, so this
     * works on read-only query connections too. */
    if (sqlite3_exec(s->db,
                     "CREATE TEMP TABLE IF NOT EXISTS bfs_ids (id INTEGER PRIMARY KEY);"
                     "DELETE FROM bfs_ids;",
                     NULL, NULL, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "bfs edge ids");
        return CBM_STORE_ERR;
    }
    sqlite3_stmt *ins = NULL;
    if (sqlite3_prepare_v2(s->db, "INSERT OR IGNORE INTO bfs_ids(id) VALUES (?1)", CBM_NOT_FOUND,
                           &ins, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "bfs edge ids prepare");
        return CBM_STORE_ERR;
    }
    sqlite3_bind_int64(ins, SKIP_ONE, start_id);
    if (sqlite3_step(ins) != SQLITE_DONE) {
        store_set_error_sqlite(s, "bfs edge root id");
        sqlite3_finalize(ins);
        return CBM_STORE_ERR;
    }
    for (int i = 0; i < visited_count; i++) {
        sqlite3_reset(ins);
        sqlite3_bind_int64(ins, SKIP_ONE, visited[i].node.id);
        if (sqlite3_step(ins) != SQLITE_DONE) {
            store_set_error_sqlite(s, "bfs edge visited id");
            sqlite3_finalize(ins);
            return CBM_STORE_ERR;
        }
    }
    sqlite3_finalize(ins);

    char limit_clause[ST_BUF_64] = "";
    if (max_edges > 0) {
        snprintf(limit_clause, sizeof(limit_clause), " LIMIT %d",
                 max_edges < INT_MAX ? max_edges + SKIP_ONE : max_edges);
    }
    char edge_sql[ST_SQL_BUF];
    snprintf(edge_sql, sizeof(edge_sql),
             "SELECT n1.name, n2.name, e.type, e.source_id, e.target_id, e.properties "
             "FROM edges e "
             "JOIN nodes n1 ON n1.id = e.source_id "
             "JOIN nodes n2 ON n2.id = e.target_id "
             "WHERE e.source_id IN (SELECT id FROM bfs_ids) "
             "AND e.target_id IN (SELECT id FROM bfs_ids) "
             "AND e.type IN (%s) "
             "ORDER BY e.source_id, e.target_id, e.type%s",
             types_clause, limit_clause);

    sqlite3_stmt *estmt = NULL;
    int rc = sqlite3_prepare_v2(s->db, edge_sql, CBM_NOT_FOUND, &estmt, NULL);
    if (rc != SQLITE_OK) {
        store_set_error_sqlite(s, "bfs edges prepare");
        return CBM_STORE_ERR;
    }

    if (edge_type_count > 0) {
        for (int i = 0; i < edge_type_count; i++) {
            bind_text(estmt, i + SKIP_ONE, edge_types[i]);
        }
    } else {
        bind_text(estmt, SKIP_ONE, "CALLS");
    }

    int ecap = ST_INIT_CAP_8;
    int en = 0;
    cbm_edge_info_t *edges = malloc(ecap * sizeof(cbm_edge_info_t));

    int scan_rc14;
    while ((scan_rc14 = sqlite3_step(estmt)) == SQLITE_ROW) {
        if (en >= ecap) {
            ecap *= ST_GROWTH;
            edges = safe_realloc(edges, ecap * sizeof(cbm_edge_info_t));
        }
        edges[en].from_name = heap_strdup((const char *)sqlite3_column_text(estmt, 0));
        edges[en].to_name = heap_strdup((const char *)sqlite3_column_text(estmt, SKIP_ONE));
        edges[en].type = heap_strdup((const char *)sqlite3_column_text(estmt, CBM_SZ_2));
        edges[en].confidence = (double)SKIP_ONE;
        edges[en].source_id = sqlite3_column_int64(estmt, ST_COL_3);
        edges[en].target_id = sqlite3_column_int64(estmt, ST_COL_4);
        edges[en].properties_json = heap_strdup((const char *)sqlite3_column_text(estmt, CBM_SZ_5));
        en++;
    }
    if (scan_rc14 != SQLITE_DONE) { /* SCANCHK:14:estmt */
        store_set_error_sqlite(s, "row scan aborted");
        sqlite3_finalize(estmt);
        *out_edges = edges;
        *out_edge_count = en;
        return CBM_STORE_ERR;
    }
    sqlite3_finalize(estmt);

    if (max_edges > 0 && en > max_edges) {
        en = max_edges;
        safe_str_free(&edges[en].from_name);
        safe_str_free(&edges[en].to_name);
        safe_str_free(&edges[en].type);
        safe_str_free(&edges[en].properties_json);
        *out_truncated = true;
    }

    *out_edges = edges;
    *out_edge_count = en;
    return CBM_STORE_OK;
}

/* Build parameterized placeholder list "?1,?2,?3" for N edge types. */
static void bfs_build_types_clause(int edge_type_count, char *buf, int buf_sz) {
    if (edge_type_count <= 0) {
        snprintf(buf, buf_sz, "?1");
        return;
    }
    int tlen = 0;
    for (int i = 0; i < edge_type_count; i++) {
        if (i > 0) {
            tlen += snprintf(buf + tlen, buf_sz - tlen, ",");
            if (tlen >= buf_sz) {
                tlen = buf_sz - SKIP_ONE;
            }
        }
        tlen += snprintf(buf + tlen, buf_sz - tlen, "?%d", i + SKIP_ONE);
        if (tlen >= buf_sz) {
            tlen = buf_sz - SKIP_ONE;
        }
    }
}

/* One store_bfs walk, shared by its SQL and in-memory paths. */
typedef struct {
    int64_t start_id;
    bool inbound;
    const char *types_clause;
    const char **edge_types;
    int edge_type_count;
    int max_depth;
    int probe_limit; /* max_results + 1: saturation stays observable */
} bfs_query_t;

typedef struct {
    cbm_node_hop_t *visited;
    int count;
    int cap;
} bfs_rows_t;

static void bfs_rows_init(bfs_rows_t *rows) {
    rows->cap = ST_INIT_CAP_16;
    rows->count = 0;
    rows->visited = malloc(rows->cap * sizeof(cbm_node_hop_t));
}

static cbm_node_hop_t *bfs_rows_next(bfs_rows_t *rows) {
    if (rows->count >= rows->cap) {
        rows->cap *= ST_GROWTH;
        rows->visited = safe_realloc(rows->visited, rows->cap * sizeof(cbm_node_hop_t));
    }
    return &rows->visited[rows->count++];
}

/* The shortest-path recursive CTE. */
static int bfs_visit_sql(cbm_store_t *s, const bfs_query_t *q, bfs_rows_t *rows) {
    char sql[CBM_SZ_4K];
    const char *join_cond = q->inbound ? "e.target_id = bfs.node_id" : "e.source_id = bfs.node_id";
    const char *next_id = q->inbound ? "e.source_id" : "e.target_id";
    snprintf(sql, sizeof(sql),
             /* SHORTEST-PATH semantics: the UNION dedupes (node, hop) pairs.
              * MIN(hop) GROUP BY node returns each node once at its minimal
              * distance. */
             "WITH RECURSIVE bfs(node_id, hop) AS ("
             "  SELECT %lld, 0"
             "  UNION"
             "  SELECT %s, bfs.hop + 1"
             "  FROM bfs"
             "  JOIN edges e ON %s"
             "  WHERE e.type IN (%s) AND bfs.hop < %d"
             ")"
             "SELECT n.id, n.project, n.label, n.name, n.qualified_name, "
             "n.file_path, n.start_line, n.end_line, n.properties, MIN(bfs.hop) AS hop "
             "FROM bfs "
             "JOIN nodes n ON n.id = bfs.node_id "
             "WHERE bfs.hop > 0 "
             "GROUP BY n.id "
             "ORDER BY hop, n.id "
             "LIMIT %d;",
             (long long)q->start_id, next_id, join_cond, q->types_clause, q->max_depth,
             q->probe_limit);

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s->db, sql, CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        store_set_error_sqlite(s, "bfs prepare");
        return CBM_STORE_ERR;
    }

    /* Bind edge type parameters */
    if (q->edge_type_count > 0) {
        for (int i = 0; i < q->edge_type_count; i++) {
            bind_text(stmt, i + SKIP_ONE, q->edge_types[i]);
        }
    } else {
        bind_text(stmt, SKIP_ONE, "CALLS");
    }

    bfs_rows_init(rows);
    int scan_rc15;
    while ((scan_rc15 = sqlite3_step(stmt)) == SQLITE_ROW) {
        cbm_node_hop_t *row = bfs_rows_next(rows);
        scan_node(stmt, &row->node);
        row->hop = sqlite3_column_int(stmt, ST_COL_9);
    }
    if (scan_rc15 != SQLITE_DONE) { /* SCANCHK:15:stmt */
        store_set_error_sqlite(s, "row scan aborted");
        sqlite3_finalize(stmt);
        return CBM_STORE_ERR;
    }
    sqlite3_finalize(stmt);
    return CBM_STORE_OK;
}

/* The shortest-path walk from the adjacency layer: the same rows as the CTE's
 * JOIN nodes + ORDER BY hop, n.id + LIMIT, because cbm_graph_mem_bfs yields
 * every reached id at its minimal hop in (hop, id) order and the node rows are
 * read here in that order. An id with no node row is skipped, as the JOIN
 * skips it. */
static int bfs_visit_mem(cbm_store_t *s, const cbm_graph_mem_t *gm, const bfs_query_t *q,
                         bfs_rows_t *rows) {
    static const char *const calls_only[] = {"CALLS"};
    bool typed = q->edge_type_count > 0;
    cbm_graph_mem_types_t mask = cbm_graph_mem_type_mask(gm, typed ? q->edge_types : calls_only,
                                                         typed ? q->edge_type_count : SKIP_ONE);
    cbm_graph_mem_hop_t *hops = NULL;
    int hop_count = 0;
    if (!cbm_graph_mem_bfs(gm, q->start_id, q->inbound, mask, q->max_depth, &hops, &hop_count)) {
        store_set_error(s, "bfs: adjacency walk out of memory");
        return CBM_STORE_ERR;
    }
    bfs_rows_init(rows);
    int rc = CBM_STORE_OK;
    for (int i = 0; i < hop_count && rows->count < q->probe_limit && rc == CBM_STORE_OK; i++) {
        sqlite3_stmt *stmt = prepare_cached(s, &s->stmt_find_node_by_id, st_find_node_by_id_sql);
        if (!stmt) {
            rc = CBM_STORE_ERR;
            break;
        }
        sqlite3_bind_int64(stmt, SKIP_ONE, hops[i].id);
        int step = sqlite3_step(stmt);
        if (step == SQLITE_ROW) {
            cbm_node_hop_t *row = bfs_rows_next(rows);
            scan_node(stmt, &row->node);
            row->hop = hops[i].hop;
        } else if (step != SQLITE_DONE) {
            store_set_error_sqlite(s, "bfs node row");
            rc = CBM_STORE_ERR;
        }
        sqlite3_reset(stmt);
    }
    cbm_graph_mem_hops_free(hops);
    return rc;
}

static int store_bfs(cbm_store_t *s, int64_t start_id, const char *direction,
                     const char **edge_types, int edge_type_count, int max_depth, int max_results,
                     int max_edges, cbm_traverse_result_t *out) {
    memset(out, 0, sizeof(*out));
    if (max_results < 0) {
        max_results = 0;
    }

    cbm_node_t root = {0};
    int rc = cbm_store_find_node_by_id(s, start_id, &root);
    if (rc != CBM_STORE_OK) {
        return rc;
    }
    out->root = root;

    char types_clause[CBM_SZ_512];
    bfs_build_types_clause(edge_type_count, types_clause, (int)sizeof(types_clause));

    bfs_query_t q = {
        .start_id = start_id,
        .inbound = (direction != NULL) && (strcmp(direction, "inbound") == 0),
        .types_clause = types_clause,
        .edge_types = edge_types,
        .edge_type_count = edge_type_count,
        .max_depth = max_depth,
        /* One extra row makes max_results saturation observable. */
        .probe_limit = max_results < INT_MAX ? max_results + SKIP_ONE : max_results,
    };
    bfs_rows_t rows = {0};
    /* The walk is answered from the adjacency layer when this store has one. */
    cbm_graph_mem_t *gm = store_graph_mem(s);
    rc = gm ? bfs_visit_mem(s, gm, &q, &rows) : bfs_visit_sql(s, &q, &rows);
    cbm_node_hop_t *visited = rows.visited;
    int n = rows.count;
    if (rc != CBM_STORE_OK) {
        out->visited = visited;
        out->visited_count = n;
        return rc;
    }

    if (n > max_results) {
        /* The extra probe row fired: drop it and report the ceiling honestly. */
        n = max_results;
        cbm_node_free_fields(&visited[n].node);
        out->truncated = true;
    }

    out->visited = visited;
    out->visited_count = n;

    /* Edge properties are a secondary, potentially dense all-pairs lookup.
     * Lean callers pass max_edges=0 and avoid it entirely; diagnostics callers
     * pass an explicit ceiling and receive an honest saturation bit. */
    if (n > 0 && max_edges != 0) {
        rc = bfs_collect_edges(s, start_id, out->visited, n, types_clause, edge_types,
                               edge_type_count, max_edges, &out->edges, &out->edge_count,
                               &out->edges_truncated);
        if (rc != CBM_STORE_OK) {
            return rc;
        }
    } else {
        out->edges = NULL;
        out->edge_count = 0;
    }

    return CBM_STORE_OK;
}

int cbm_store_bfs(cbm_store_t *s, int64_t start_id, const char *direction, const char **edge_types,
                  int edge_type_count, int max_depth, int max_results, cbm_traverse_result_t *out) {
    return store_bfs(s, start_id, direction, edge_types, edge_type_count, max_depth, max_results,
                     -1, out);
}

int cbm_store_bfs_with_edge_limit(cbm_store_t *s, int64_t start_id, const char *direction,
                                  const char **edge_types, int edge_type_count, int max_depth,
                                  int max_results, int max_edges, cbm_traverse_result_t *out) {
    /* Bounded edge-data variant for lean callers: node traversal is the plain
     * shortest-path BFS; max_edges=0 skips the all-pairs edge lookup entirely. */
    return store_bfs(s, start_id, direction, edge_types, edge_type_count, max_depth, max_results,
                     max_edges, out);
}

void cbm_store_traverse_free(cbm_traverse_result_t *out) {
    if (!out) {
        return;
    }
    /* Free root */
    safe_str_free(&out->root.project);
    safe_str_free(&out->root.label);
    safe_str_free(&out->root.name);
    safe_str_free(&out->root.qualified_name);
    safe_str_free(&out->root.file_path);
    safe_str_free(&out->root.properties_json);

    /* Free visited */
    for (int i = 0; i < out->visited_count; i++) {
        cbm_node_hop_t *h = &out->visited[i];
        safe_str_free(&h->node.project);
        safe_str_free(&h->node.label);
        safe_str_free(&h->node.name);
        safe_str_free(&h->node.qualified_name);
        safe_str_free(&h->node.file_path);
        safe_str_free(&h->node.properties_json);
    }
    free(out->visited);

    /* Free edges */
    for (int i = 0; i < out->edge_count; i++) {
        safe_str_free(&out->edges[i].from_name);
        safe_str_free(&out->edges[i].to_name);
        safe_str_free(&out->edges[i].type);
        safe_str_free(&out->edges[i].properties_json);
    }
    free(out->edges);

    memset(out, 0, sizeof(*out));
}

/* ── Impact analysis ────────────────────────────────────────────── */

cbm_risk_level_t cbm_hop_to_risk(int hop) {
    switch (hop) {
    case SKIP_ONE:
        return CBM_RISK_CRITICAL;
    case ST_COL_2:
        return CBM_RISK_HIGH;
    case ST_COL_3:
        return CBM_RISK_MEDIUM;
    default:
        return CBM_RISK_LOW;
    }
}

const char *cbm_risk_label(cbm_risk_level_t level) {
    switch (level) {
    case CBM_RISK_CRITICAL:
        return "CRITICAL";
    case CBM_RISK_HIGH:
        return "HIGH";
    case CBM_RISK_MEDIUM:
        return "MEDIUM";
    case CBM_RISK_LOW:
    default:
        return "LOW";
    }
}

/* ── Memory management ──────────────────────────────────────────── */

void cbm_node_free_fields(cbm_node_t *n) {
    safe_str_free(&n->project);
    safe_str_free(&n->label);
    safe_str_free(&n->name);
    safe_str_free(&n->qualified_name);
    safe_str_free(&n->file_path);
    safe_str_free(&n->properties_json);
}

void cbm_store_free_nodes(cbm_node_t *nodes, int count) {
    if (!nodes) {
        return;
    }
    for (int i = 0; i < count; i++) {
        cbm_node_free_fields(&nodes[i]);
    }
    free(nodes);
}

void cbm_store_free_edges(cbm_edge_t *edges, int count) {
    if (!edges) {
        return;
    }
    for (int i = 0; i < count; i++) {
        safe_str_free(&edges[i].project);
        safe_str_free(&edges[i].type);
        safe_str_free(&edges[i].properties_json);
    }
    free(edges);
}

void cbm_project_free_fields(cbm_project_t *p) {
    safe_str_free(&p->name);
    safe_str_free(&p->indexed_at);
    safe_str_free(&p->root_path);
}

void cbm_store_free_projects(cbm_project_t *projects, int count) {
    if (!projects) {
        return;
    }
    for (int i = 0; i < count; i++) {
        cbm_project_free_fields(&projects[i]);
    }
    free(projects);
}

void cbm_store_free_file_hashes(cbm_file_hash_t *hashes, int count) {
    if (!hashes) {
        return;
    }
    for (int i = 0; i < count; i++) {
        safe_str_free(&hashes[i].project);
        safe_str_free(&hashes[i].rel_path);
        safe_str_free(&hashes[i].sha256);
    }
    free(hashes);
}
