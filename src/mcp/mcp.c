/*
 * mcp.c — MCP server: JSON-RPC 2.0 over stdio with graph tools.
 *
 * Uses yyjson for fast JSON parsing/building.
 * Single-threaded event loop: read line → parse → dispatch → respond.
 */

// operations

#include "foundation/constants.h"

enum {
    MCP_COL_16 = 16,
    MCP_DB_EXT = 3,    /* strlen(".db") */
    MCP_SEPARATOR = 2, /* space for separator chars */
    MCP_DEFAULT_DEPTH = 3,
    MCP_DEFAULT_LIMIT = 10,
    MCP_BFS_LIMIT = 100,         /* default per-direction trace budget (limit param raises) */
    MCP_BFS_LIMIT_MAX = 5000,    /* hard ceiling for the limit param (context-bomb guard) */
    MCP_SNIPPET_MAX_LINES = 500, /* get_code_snippet line cap (whole-file Module guard) */
    MCP_CONTENT_PREFIX = 15,     /* strlen("Content-Length:") */
    MCP_TOOLS_PAGE_SIZE = 8,
    MCP_HELP_TOOLS_WRAP_COL = 74, /* --help tool list stays readable on 80-col terminals */
    /* max_output_tokens is model-neutral sizing guidance, not a tokenizer
     * promise. The actual contract is this deterministic UTF-8 byte ceiling,
     * applied only at whole-row boundaries. */
    MCP_OUTPUT_BYTES_PER_TOKEN_ESTIMATE = 4,
    MCP_STATUS_SAMPLE_MAX = 16, /* per-class path samples in verbose freshness */
    MCP_REASONS_MAX = 8,        /* freshness reasons array ceiling (see below) */
};
#define MCP_MS_TO_US 1000LL
#define MCP_S_TO_US 1000000LL

#define SLEN(s) (sizeof(s) - 1)
#include "mcp/mcp.h"
#include "mcp/mcp_internal.h"
#include "mcp/editor.h"
#include "mcp/mcp_code.h"
#include "mcp/mcp_same_name.h"
#include "mcp/mcp_names.h"
#include "mcp/mcp_update.h"
#include "mcp/folder_watch.h"
#include "store/graph_mem.h"
#include "store/store.h"
#include <sqlite3.h>
#include "discover/discover.h"
#include "pipeline/pipeline.h"
#include "callable_sig.h" /* cbm_qn_callable_base_len */
#include "git/git_context.h"
#include "cli/cli.h"
#include "watcher/watcher.h"
#include "foundation/mem.h"
#include "foundation/mem_core.h"
#include "foundation/hash_table.h"
#include "foundation/dyn_array.h"
#include "foundation/json_writer.h"
#include "foundation/platform.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h"
#include "foundation/log.h"
#include "foundation/limits.h"
#include "foundation/subprocess.h"
#include "foundation/sha256.h"
#include "mcp/index_supervisor.h"
#include "mcp/compact_out.h"
#include "foundation/str_util.h"
#include "foundation/workspace.h"
#include "foundation/win_utf8.h"
#include <windows.h>
#include <yyjson/yyjson.h>
#include <ctype.h>
#include <limits.h>
#include <stdarg.h> // va_list, for the bounded help-list appender
#include <stdint.h> // int64_t
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <stdatomic.h>

/* ── Constants ────────────────────────────────────────────────── */

/* Default snippet fallback line count */
#define SNIPPET_DEFAULT_LINES 50

/* JSON-RPC 2.0 standard error codes */
#define JSONRPC_PARSE_ERROR (-32700)
#define JSONRPC_METHOD_NOT_FOUND (-32601)
#define JSONRPC_INTERNAL_ERROR (-32603)

/* MCP stdio framing limits. Headers stay deliberately small to prevent a peer from
 * growing line buffers without bound through ignored extension headers. */
#define MCP_MAX_MESSAGE_SIZE ((size_t)10U * 1024U * 1024U)
#define MCP_MAX_HEADER_SIZE ((size_t)8U * 1024U)
#define MCP_FILE_OUTLINE_OUTPUT_MAX ((size_t)2U * 1024U * 1024U)

/* ── Helpers ────────────────────────────────────────────────────── */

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

/* Replace non-UTF-8 strings inside a mutable document before standard JSON
 * serialization. Payload documents also escape literal reserved prefixes;
 * final JSON-RPC envelopes preserve already-normalized payload strings so
 * structuredContent does not acquire a second @utf8: layer. */
static bool yy_mut_normalize_output_text(yyjson_mut_doc *doc, yyjson_mut_val *value,
                                         bool escape_reserved) {
    if (yyjson_mut_is_str(value)) {
        char *encoded = NULL;
        size_t encoded_len = 0;
        if (!cbm_output_encode_text(yyjson_mut_get_str(value), yyjson_mut_get_len(value), &encoded,
                                    &encoded_len)) {
            return false;
        }
        if (!encoded) {
            return true;
        }
        if (!escape_reserved && strncmp(encoded, "@utf8:", 6) == 0) {
            free(encoded);
            return true;
        }
        yyjson_mut_val *owned = yyjson_mut_strncpy(doc, encoded, encoded_len);
        free(encoded);
        return owned && yyjson_mut_set_strn(value, yyjson_mut_get_str(owned), encoded_len);
    }
    if (yyjson_mut_is_arr(value)) {
        size_t index;
        size_t maximum;
        yyjson_mut_val *item;
        yyjson_mut_arr_foreach(value, index, maximum, item) {
            if (!yy_mut_normalize_output_text(doc, item, escape_reserved)) {
                return false;
            }
        }
    } else if (yyjson_mut_is_obj(value)) {
        size_t index;
        size_t maximum;
        yyjson_mut_val *key;
        yyjson_mut_val *item;
        yyjson_mut_obj_foreach(value, index, maximum, key, item) {
            if (!yy_mut_normalize_output_text(doc, key, escape_reserved) ||
                !yy_mut_normalize_output_text(doc, item, escape_reserved)) {
                return false;
            }
        }
    }
    return true;
}

static char *yy_doc_write_output(yyjson_mut_doc *doc, bool escape_reserved) {
    yyjson_mut_val *root = doc ? yyjson_mut_doc_get_root(doc) : NULL;
    if (!root || !yy_mut_normalize_output_text(doc, root, escape_reserved)) {
        return NULL;
    }
    return yyjson_mut_write(doc, 0, NULL);
}

/* Tool payloads are the first encoding boundary. */
static char *yy_doc_to_str(yyjson_mut_doc *doc) {
    return yy_doc_write_output(doc, true);
}

char *cbm_mcp_doc_to_str(yyjson_mut_doc *doc) {
    return yy_doc_to_str(doc);
}

/* Payloads embedded in a JSON-RPC envelope have already crossed that boundary. */
static char *yy_final_doc_to_str(yyjson_mut_doc *doc) {
    return yy_doc_write_output(doc, false);
}

/* ══════════════════════════════════════════════════════════════════
 *  JSON-RPC PARSING
 * ══════════════════════════════════════════════════════════════════ */

int cbm_jsonrpc_parse(const char *line, cbm_jsonrpc_request_t *out) {
    memset(out, 0, sizeof(*out));
    out->id = CBM_NOT_FOUND;

    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    if (!doc) {
        return CBM_NOT_FOUND;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return CBM_NOT_FOUND;
    }

    yyjson_val *v_jsonrpc = yyjson_obj_get(root, "jsonrpc");
    yyjson_val *v_method = yyjson_obj_get(root, "method");
    yyjson_val *v_id = yyjson_obj_get(root, "id");
    yyjson_val *v_params = yyjson_obj_get(root, "params");

    if (!v_method || !yyjson_is_str(v_method)) {
        yyjson_doc_free(doc);
        return CBM_NOT_FOUND;
    }

    out->jsonrpc =
        heap_strdup(v_jsonrpc && yyjson_is_str(v_jsonrpc) ? yyjson_get_str(v_jsonrpc) : "2.0");
    out->method = heap_strdup(yyjson_get_str(v_method));

    if (v_id) {
        out->has_id = true;
        if (yyjson_is_int(v_id)) {
            out->id = yyjson_get_int(v_id);
        } else if (yyjson_is_str(v_id)) {
            /* JSON-RPC 2.0 §4 permits string ids (Claude Desktop uses them).
             * Preserve verbatim instead of coercing via strtol (issue #253). */
            out->id_str = heap_strdup(yyjson_get_str(v_id));
        }
    }

    if (v_params) {
        out->params_raw = yyjson_val_write(v_params, 0, NULL);
    }

    yyjson_doc_free(doc);
    return 0;
}

void cbm_jsonrpc_request_free(cbm_jsonrpc_request_t *r) {
    if (!r) {
        return;
    }
    safe_str_free(&r->jsonrpc);
    safe_str_free(&r->method);
    safe_str_free(&r->id_str);
    safe_str_free(&r->params_raw);
    memset(r, 0, sizeof(*r));
}

/* ══════════════════════════════════════════════════════════════════
 *  JSON-RPC FORMATTING
 * ══════════════════════════════════════════════════════════════════ */

char *cbm_jsonrpc_format_response(const cbm_jsonrpc_response_t *resp) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    if (resp->id_str) {
        yyjson_mut_obj_add_str(doc, root, "id", resp->id_str);
    } else {
        yyjson_mut_obj_add_int(doc, root, "id", resp->id);
    }

    if (resp->error_json) {
        /* Parse the error JSON and embed */
        yyjson_doc *err_doc = yyjson_read(resp->error_json, strlen(resp->error_json), 0);
        if (err_doc) {
            yyjson_mut_val *err_val = yyjson_val_mut_copy(doc, yyjson_doc_get_root(err_doc));
            yyjson_mut_obj_add_val(doc, root, "error", err_val);
            yyjson_doc_free(err_doc);
        }
    } else if (resp->result_json) {
        /* Parse the result JSON and embed */
        yyjson_doc *res_doc = yyjson_read(resp->result_json, strlen(resp->result_json), 0);
        if (res_doc) {
            yyjson_mut_val *res_val = yyjson_val_mut_copy(doc, yyjson_doc_get_root(res_doc));
            yyjson_mut_obj_add_val(doc, root, "result", res_val);
            yyjson_doc_free(res_doc);
        }
    } else {
        /* JSON-RPC 2.0 spec: response MUST contain "result" or "error" */
        yyjson_mut_obj_add_null(doc, root, "result");
    }

    char *out = yy_final_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    return out;
}

char *cbm_jsonrpc_format_error(int64_t id, int code, const char *message) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", id);

    char *encoded_message = NULL;
    size_t encoded_message_len = 0;
    const char *raw_message = message ? message : "";
    if (!cbm_output_encode_text(raw_message, strlen(raw_message), &encoded_message,
                                &encoded_message_len)) {
        yyjson_mut_doc_free(doc);
        return NULL;
    }

    yyjson_mut_val *err = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_int(doc, err, "code", code);
    yyjson_mut_obj_add_str(doc, err, "message", encoded_message ? encoded_message : raw_message);
    yyjson_mut_obj_add_val(doc, root, "error", err);

    char *out = yy_final_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    free(encoded_message);
    return out;
}

/* ══════════════════════════════════════════════════════════════════
 *  MCP PROTOCOL HELPERS
 * ══════════════════════════════════════════════════════════════════ */

char *cbm_mcp_text_result(const char *text, bool is_error) {
    yyjson_doc *structured_doc = text ? yyjson_read(text, strlen(text), 0) : NULL;
    yyjson_val *structured_root = structured_doc ? yyjson_doc_get_root(structured_doc) : NULL;
    bool structured_object = structured_root && yyjson_is_obj(structured_root);
    char *encoded_text = NULL;
    size_t encoded_text_len = 0;
    const char *raw_text = text ? text : "";
    if (!structured_object &&
        !cbm_output_encode_text(raw_text, strlen(raw_text), &encoded_text, &encoded_text_len)) {
        yyjson_doc_free(structured_doc);
        return NULL;
    }
    const char *wire_text = encoded_text ? encoded_text : raw_text;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_val *content = yyjson_mut_arr(doc);
    yyjson_mut_val *item = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, item, "type", "text");
    yyjson_mut_obj_add_str(doc, item, "text", wire_text);
    yyjson_mut_arr_add_val(content, item);
    yyjson_mut_obj_add_val(doc, root, "content", content);

    bool has_structured_content = false;
    if (structured_object) {
        yyjson_mut_val *structured = yyjson_val_mut_copy(doc, structured_root);
        if (structured) {
            yyjson_mut_obj_add_val(doc, root, "structuredContent", structured);
            has_structured_content = true;
        }
    }
    if (!has_structured_content && is_error) {
        /* structuredContent has now been wrong in both directions, so the rule
         * is spelled out here in full:
         *
         *   - JSON-object payload  -> structuredContent = the PARSED object
         *     (the branch above; the spec's structured+serialized pattern).
         *   - error                -> structuredContent = {"error": <text>} —
         *     bounded, small, and the only machine-readable failure form.
         *   - anything else       -> NO structuredContent key at all.
         *
         * Pre-#1488 the "anything else" case duplicated the payload verbatim
         * ({"text": <payload>} beside an identical content[0].text — 2.05x the
         * bytes on a large result, #1375). #1488 replaced that with an
         * EMPTY object on the theory that it "still satisfies outputSchema" —
         * but clients that honor a declared outputSchema treat structuredContent
         * as THE authoritative result, so every tree-format reply rendered as
         * literally "{}" in Claude Code and friends (#1522). An empty object
         * beside a non-empty payload is not conservative; it is a wrong answer.
         *
         * The key is therefore OMITTED for text-shaped payloads, and no tool
         * declares an outputSchema anymore (see mcp_add_tool_def): output is
         * format-parameter-polymorphic, so a static schema was never truthful.
         * tests/test_mcp.c binds all three branches. */
        yyjson_mut_val *structured = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, structured, "error", wire_text);
        yyjson_mut_obj_add_val(doc, root, "structuredContent", structured);
    }
    yyjson_mut_obj_add_bool(doc, root, "isError", is_error);

    char *out = yy_final_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    yyjson_doc_free(structured_doc);
    free(encoded_text);
    return out;
}

bool cbm_mcp_cancel_request_matches(const char *params_json, int64_t active_id,
                                    const char *active_id_str) {
    if (!params_json) {
        return false;
    }

    yyjson_doc *doc = yyjson_read(params_json, strlen(params_json), 0);
    if (!doc) {
        return false;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *request_id = yyjson_obj_get(root, "requestId");
    bool matches = false;
    if (request_id) {
        if (active_id_str) {
            matches =
                yyjson_is_str(request_id) && strcmp(yyjson_get_str(request_id), active_id_str) == 0;
        } else {
            matches = yyjson_is_int(request_id) && yyjson_get_int(request_id) == active_id;
        }
    }

    yyjson_doc_free(doc);
    return matches;
}

/* ── Tool definitions ─────────────────────────────────────────── */

typedef struct {
    const char *name;
    const char *description;
    const char *input_schema; /* JSON string */
} tool_def_t;

static const tool_def_t TOOLS[] = {
    {"index_repository",
     "Index a repository: needed once, later changes of C and C++ files are picked up by the next "
     "question. Returns when C and C++ are ready (seconds); the graph of C# and Rust follows in "
     "the background: poll with status:true (same repo_path) until state is succeeded, failed or "
     "cancelled. async:true returns at once. Jobs end with the server.",
     "{\"type\":\"object\",\"properties\":{\"repo_path\":{\"type\":\"string\",\"description\":"
     "\"Repository path\"},"
     "\"mode\":{\"type\":\"string\","
     "\"enum\":[\"full\",\"moderate\",\"fast\",\"symbols\"],"
     "\"default\":\"full\",\"description\":\"C and C++ are always indexed completely. full: also a "
     "graph of all C# and Rust files; moderate, fast: a graph without tests, samples, docs and the "
     "like; symbols: no graph.\"},"
     "\"uproject\":{\"type\":\"string\",\"description\":\"Unreal Engine: path of the .uproject "
     "whose "
     "plugins are indexed, auto (the only game project below repo_path) or none (all plugins). "
     "Remembered.\"},"
     "\"third_party\":{\"type\":\"string\",\"enum\":[\"used\",\"all\",\"none\"],\"description\":"
     "\"Third-party code: used (by the project), all or none. Remembered.\"},"
     "\"rescan\":{\"type\":\"boolean\",\"default\":false,\"description\":"
     "\"Scan all C and C++ files again, not only those with a new size or time.\"},"
     "\"name\":{\"type\":\"string\",\"description\":"
     "\"Name of the project, else made from the path. Non-ASCII bytes are encoded.\"},"
     "\"index_worktree\":{\"type\":\"boolean\",\"default\":false,\"description\":"
     "\"Index a linked git worktree although the config key ignore_worktrees is on.\"},"
     "\"async\":{\"type\":\"boolean\",\"default\":false,\"description\":"
     "\"Do all in the background. Not with status, not in a one-shot cli call.\"},"
     "\"status\":{\"type\":\"boolean\",\"default\":false,\"description\":"
     "\"Report the running or last job instead of indexing.\"}"
     "},\"required\":[\"repo_path\"]}"},

    {"find_symbol",
     "Find a class, function, field, enum or macro in milliseconds from any part of its name, best "
     "match first, as path:line. Use it first for every 'where is X' and for half-remembered "
     "names, "
     "instead of grep or search_graph. C and C++. Who uses it: find_references.",
     "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\",\"description\":"
     "\"Fragment (TaskGr), abbreviation (gtwrld = GetWorld), scoped (UWorld::Tick; UWorld:: lists "
     "its "
     "members) or words (static mesh component). Any case; prefixes like U, F may be omitted.\"},"
     "\"kind\":{\"type\":\"string\",\"description\":\"type, class, struct, enum, enum_member, "
     "alias, "
     "delegate, function, field, variable, macro or namespace; several with commas.\"},"
     "\"path\":{\"type\":\"string\",\"description\":\"Only below this folder, e.g. "
     "Engine/Source/Runtime/.\"},"
     "\"lang\":{\"type\":\"string\"},"
     "\"limit\":{\"type\":\"integer\",\"default\":20,\"minimum\":1,\"maximum\":200},"
     "\"project\":{\"type\":\"string\",\"description\":\"May be omitted in the project's folder or "
     "when "
     "there is only one.\"},"
     "\"format\":{\"type\":\"string\",\"enum\":[\"tree\",\"json\"],\"default\":\"tree\"}},"
     "\"required\":[\"name\"]}"},

    {"find_references",
     "Who calls or uses a C or C++ function, field, type, macro or enum member, what a function "
     "calls, what overrides it: every place as file and line, by function. Resolved from the code, "
     "not by text: use it instead of grep for usages. Tells exact places from likely ones, calls "
     "through a base class and unresolved ones, and gives the total and what cannot be seen.",
     "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\",\"description\":"
     "\"UWorld::Tick, a bare name, ::Name (file level), or file:line of the declaration "
     "(World.cpp:8177).\"},"
     "\"relation\":{\"type\":\"string\",\"enum\":[\"uses\",\"writes\",\"callers\",\"callees\","
     "\"overrides\",\"overridden\"],\"default\":\"uses\",\"description\":\"uses: all places; "
     "writes: only those that assign a field or variable; callers: calls only; callees: what it calls; overrides: functions of derived classes, that "
     "is, "
     "what may run behind a virtual call; overridden: those of base classes.\"},"
     "\"depth\":{\"type\":\"integer\",\"default\":1,\"minimum\":1,\"maximum\":3,"
     "\"description\":\"Levels of callers or callees.\"},"
     "\"kind\":{\"type\":\"string\",\"description\":\"If several symbols have the name: function, "
     "class, field, macro, enum_member ...\"},"
     "\"path\":{\"type\":\"string\",\"description\":\"Only places below this folder or in this file.\"},"
     "\"code\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Add the line of code.\"},"
     "\"unresolved\":{\"type\":\"boolean\",\"default\":false,\"description\":\"List the "
     "unresolved places instead, also those of a name that nothing declares.\"},"
     "\"limit\":{\"type\":\"integer\",\"default\":100,\"minimum\":1,\"maximum\":1000},"
     "\"offset\":{\"type\":\"integer\",\"default\":0,\"minimum\":0},"
     "\"project\":{\"type\":\"string\",\"description\":\"May be omitted in the project's folder or "
     "when there is only one.\"},"
     "\"format\":{\"type\":\"string\",\"enum\":[\"tree\",\"json\"],\"default\":\"tree\"}},"
     "\"required\":[\"name\"]}"},

    {"search_graph",
     "Lists of symbols by label, file glob or regular expression of the name; C and C++, C# and "
     "Rust. To find a name use find_symbol. The qn is what get_code_snippet and find_references "
     "take. Relationship, degree and in/out counts (CALLS/USAGE/CALL_REFERENCE/INHERITS/"
     "IMPLEMENTS): C# and Rust only.",
     "{\"type\":\"object\",\"properties\":{\"project\":{\"type\":\"string\",\"description\":\"As "
     "for find_symbol.\"},"
     "\"query\":{\"type\":\"string\",\"description\":\"Words. C# and Rust: BM25 "
     "full-text over whole words; without label, Variable, File, Folder, Project are "
     "excluded.\"},"
     "\"label\":{\"type\":\"string\"},"
     "\"name_pattern\":{\"type\":\"string\",\"description\":\"Symbol name regex; any label. "
     "Anchor and escape literals: ^Name$.\"},"
     "\"qn_pattern\":{\"type\":\"string\",\"description\":\"Qualified name regex.\"},"
     "\"file_pattern\":{\"type\":\"string\",\"description\":\"Path glob: * and ? match "
     "across /; without wildcards, matches a path substring. ASCII case-insensitive.\"},"
     "\"relationship\":{\"type\":\"string\"},\"min_degree\":{\"type\":\"integer\"},"
     "\"max_degree\":{\"type\":\"integer\"},\"exclude_entry_points\":{\"type\":\"boolean\"},"
     "\"include_connected\":{\"type\":\"boolean\"},"
     "\"limit\":{\"type\":"
     "\"integer\",\"default\":50,\"minimum\":1,\"maximum\":500},"
     "\"offset\":{\"type\":\"integer\",\"default\":0,\"minimum\":0},"
     "\"max_output_tokens\":{\"type\":\"integer\",\"default\":3200,\"minimum\":128,"
     "\"maximum\":1000000},"
     "\"format\":{\"type\":\"string\",\"enum\":[\"tree\",\"json\"],\"default\":\"tree\"},"
     "\"fields\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
     "\"detail\":{\"type\":\"string\",\"enum\":[\"ids\",\"default\"],\"default\":\"default\"}},"
     "\"required\":[]}"},

    {"trace_path",
     "C# and Rust: callers, callees and data flow in the graph. C and C++: find_references (which "
     "also answers if such a function is given here).",
     "{\"type\":\"object\",\"properties\":{\"function_name\":{\"type\":\"string\"},\"project\":{"
     "\"type\":\"string\",\"description\":\"As for find_symbol.\"},\"direction\":{\"type\":\"string\",\"enum\":[\"inbound\",\"outbound\","
     "\"both\"],\"default\":\"both\"},\"depth\":{\"type\":\"integer\",\"default\":3,"
     "\"minimum\":1,\"maximum\":15},"
     "\"limit\":{\"type\":\"integer\",\"default\":100,\"minimum\":1,\"maximum\":5000},"
     "\"max_output_tokens\":{\"type\":\"integer\",\"default\":3200,\"minimum\":128,"
     "\"maximum\":1000000},"
     "\"cursor\":{\"type\":\"string\",\"description\":\"next_cursor of the last page; other "
     "arguments unchanged.\"},"
     "\"mode\":{\"type\":\"string\",\"enum\":[\"calls\",\"data_flow\"],\"default\":\"calls\"},"
     "\"include_overrides\":{\"type\":\"boolean\",\"default\":false,"
     "\"description\":\"Also overriding methods as possible callees.\"},"
     "\"parameter_name\":{\"type\":\"string\",\"description\":\"For data_flow.\"},"
     "\"edge_types\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
     "\"risk_labels\":{\"type\":\"boolean\",\"default\":false},"
     "\"include_tests\":{\"type\":\"boolean\",\"default\":false},"
     "\"format\":{\"type\":\"string\",\"enum\":[\"tree\",\"json\"],\"default\":\"tree\"},"
     "\"include_evidence\":{\"type\":\"boolean\",\"default\":false}},"
     "\"required\":[\"function_name\"]}"},

    {"get_code_snippet",
     "Read the code of a symbol. auto bounds source and outlines large containers; full "
     "restores up to 500 lines. Source/outline pages continue; coverage_note marks gaps.",
     "{\"type\":\"object\",\"properties\":{\"qualified_name\":{\"type\":\"string\",\"description\":"
     "\"UWorld::Tick, file:line, a short name, or a search_graph qn.\"},\"project\":{"
     "\"type\":\"string\",\"description\":\"As for find_symbol.\"},\"include_neighbors\":{"
     "\"type\":\"boolean\",\"default\":false},"
     "\"source_mode\":{\"type\":\"string\",\"enum\":[\"auto\",\"full\",\"outline\"],"
     "\"default\":\"auto\",\"description\":\"auto outlines 200+ line containers; full returns "
     "source; "
     "outline lists members.\"},"
     "\"member_limit\":{\"type\":\"integer\",\"default\":50,\"minimum\":1,\"maximum\":500},"
     "\"member_offset\":{\"type\":\"integer\",\"default\":0,\"minimum\":0},"
     "\"start_line\":{\"type\":\"integer\",\"minimum\":1},"
     "\"max_lines\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":500},"
     "\"max_output_tokens\":{\"type\":\"integer\",\"minimum\":128,"
     "\"maximum\":1000000,\"description\":\"auto/outline sizing hint (default 2500), hard "
     "ceiling 4 UTF-8 bytes/token. Lines stay whole; explicit full is uncapped unless set.\"},"
     "\"format\":{\"type\":\"string\",\"enum\":[\"tree\",\"json\"],\"default\":\"tree\"}},"
     "\"required\":[\"qualified_name\"]}"},

    {"get_file_outline",
     "Declaration outline of one exact repository-relative file: optional exact label filter, "
     "source order, exact total/offset/limit paging; file/folder/container nodes excluded.",
     "{\"type\":\"object\",\"properties\":{\"project\":{\"type\":\"string\",\"description\":\"As "
     "for find_symbol.\"},"
     "\"file_path\":{\"type\":\"string\",\"description\":\"Exact repository-relative "
     "file path\"},\"labels\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},"
     "\"maxItems\":16,\"description\":\"Optional exact node-label filter\"},"
     "\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":200,\"default\":100},"
     "\"offset\":{\"type\":\"integer\",\"minimum\":0,\"default\":0},"
     "\"format\":{\"type\":\"string\",\"enum\":[\"tree\",\"json\"],"
     "\"default\":\"tree\"}},\"additionalProperties\":false,"
     "\"required\":[\"file_path\"]}"},

    {"list_projects", "List projects with stable paging. Identity is lean; stats adds sizes.",
     "{\"type\":\"object\",\"properties\":{"
     "\"format\":{\"type\":\"string\",\"enum\":[\"tree\",\"json\"],\"default\":\"tree\"},"
     "\"detail\":{\"type\":\"string\",\"enum\":[\"identity\",\"stats\"],"
     "\"default\":\"identity\",\"description\":\"stats adds nodes and edges of the graph of C# and "
     "Rust, symbols of C and C++, and the size.\"},"
     "\"include_details\":{\"type\":\"boolean\",\"default\":false,"
     "\"description\":\"Alias for detail=stats: include branch, node/edge counts and database "
     "size. Slower.\"},"
     "\"limit\":{\"type\":\"integer\",\"default\":50,\"minimum\":1,\"maximum\":500},"
     "\"offset\":{\"type\":\"integer\",\"default\":0,\"minimum\":0},"
     "\"metadata_only\":{\"type\":\"boolean\",\"default\":false,"
     "\"description\":\"Compatibility: omit counts, size, and branch.\"}}}"},
    {"delete_project", "Delete a project from the index",
     "{\"type\":\"object\",\"properties\":{\"project\":{\"type\":\"string\"}},\"required\":["
     "\"project\"]}"},

    {"index_status",
     "Project readiness, counts, root, watch state and coverage gaps; names and update are the "
     "state of C and C++, the rest that of the graph of C# and Rust. diagnostics adds coverage "
     "rows; verbose adds Git paths. Best-effort only; verify cited paths with "
     "check_index_coverage.",
     "{\"type\":\"object\",\"properties\":{\"project\":{\"type\":\"string\"},"
     "\"verbose\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Add worktree/"
     "shadow Git paths for index-location debugging.\"},"
     "\"diagnostics\":{\"type\":\"string\",\"enum\":[\"none\",\"summary\",\"full\"],"
     "\"default\":\"none\",\"description\":\"Coverage rows: counts, five samples, or up to "
     "500.\"},"
     "\"format\":{\"type\":\"string\",\"enum\":[\"tree\",\"json\"],\"default\":\"tree\"}},"
     "\"required\":["
     "\"project\"]}"},

    {"check_index_coverage",
     "Best-effort exact-path/scope coverage and freshness; needs paths/scopes. full diagnostics "
     "adds raw detail. Clean is not proof of completeness.",
     "{\"type\":\"object\",\"properties\":{"
     "\"project\":{\"type\":\"string\"},"
     "\"paths\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"maxItems\":128},"
     "\"path_limit\":{\"type\":\"integer\",\"default\":20,\"minimum\":1,\"maximum\":128},"
     "\"path_offset\":{\"type\":\"integer\",\"default\":0,\"minimum\":0},"
     "\"scopes\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"maxItems\":32},"
     "\"scope_limit\":{\"type\":\"integer\",\"default\":20,\"minimum\":1,\"maximum\":1000},"
     "\"scope_offset\":{\"type\":\"integer\",\"default\":0,\"minimum\":0},"
     "\"diagnostics\":{\"type\":\"string\",\"enum\":[\"none\",\"full\"],\"default\":\"none\"},"
     "\"format\":{\"type\":\"string\",\"enum\":[\"tree\",\"json\"],\"default\":\"tree\"}},"
     "\"required\":[\"project\"]"
     "}"},

};

static const int TOOL_COUNT = sizeof(TOOLS) / sizeof(TOOLS[0]);

typedef struct {
    const char *name;
    bool read_only;
    bool destructive;
    bool idempotent;
    bool open_world;
    bool load_upfront;
} tool_annotation_def_t;

/* Tool annotations are deliberately explicit. All tools operate on the local
 * repository/index domain, so none cross an open-world trust boundary.
 *
 * The query tools resolve their store through resolve_store(), whose
 * path is strictly non-mutating: a corrupt database is reported and
 * left in place, never moved or rebuilt. That is what
 * makes readOnlyHint=true honest for them and lets plan-mode clients expose
 * them (the "read-only analysis tools" surface described in #1100).
 * Only handlers that write user-visible state -- index_repository,
 * delete_project -- may clear readOnlyHint.
 *
 * load_upfront marks the structural discovery path (find_symbol ->
 * find_references -> get_code_snippet). Claude Code defers every MCP tool behind
 * ToolSearch by default, so an agent deciding how to answer sees Grep and Read
 * but not the graph; `_meta["anthropic/alwaysLoad"]` asks it to load these
 * three schemas upfront (about 6K characters) while the rest stay deferred.
 * Clients that do not know the key ignore it, as MCP reserves `_meta`. */
static const tool_annotation_def_t TOOL_ANNOTATIONS[] = {
    {"index_repository", false, false, true, false, false},
    {"find_symbol", true, false, true, false, true},
    {"find_references", true, false, true, false, true},
    {"search_graph", true, false, true, false, false},
    {"trace_path", true, false, true, false, false},
    {"get_code_snippet", true, false, true, false, true},
    {"get_file_outline", true, false, true, false, false},
    {"list_projects", true, false, true, false, false},
    {"delete_project", false, true, true, false, false},
    {"index_status", true, false, true, false, false},
    {"check_index_coverage", true, false, true, false, false},
};

static const tool_annotation_def_t *mcp_tool_annotations(const char *name) {
    size_t count = sizeof(TOOL_ANNOTATIONS) / sizeof(TOOL_ANNOTATIONS[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(TOOL_ANNOTATIONS[i].name, name) == 0) {
            return &TOOL_ANNOTATIONS[i];
        }
    }
    return NULL;
}

static void mcp_add_json_schema(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                                const char *schema_json) {
    yyjson_doc *schema_doc = yyjson_read(schema_json, strlen(schema_json), 0);
    if (schema_doc) {
        yyjson_mut_val *schema = yyjson_val_mut_copy(doc, yyjson_doc_get_root(schema_doc));
        if (schema) {
            yyjson_mut_obj_add_val(doc, obj, key, schema);
        }
        yyjson_doc_free(schema_doc);
    }
}

static void mcp_add_tool_def(yyjson_mut_doc *doc, yyjson_mut_val *tools, int i) {
    yyjson_mut_val *tool = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, tool, "name", TOOLS[i].name);
    /* MCP title is optional and clients fall back to name. These titles only
     * repeated the snake_case name with spaces, so omit their recurring
     * discovery cost and retain the behavioral description instead. */
    yyjson_mut_obj_add_str(doc, tool, "description", TOOLS[i].description);

    mcp_add_json_schema(doc, tool, "inputSchema", TOOLS[i].input_schema);
    /* Deliberately NO outputSchema. Tool output is format-parameter-polymorphic
     * (tree text by default, a JSON object under format:"json"), so no static
     * schema is truthful — and a declared schema makes spec-honoring clients
     * read structuredContent as the authoritative result, which is exactly how
     * the empty-object regression rendered every tree reply as "{}" (#1522).
     * The blanket {"type":"object","additionalProperties":true} it replaced
     * validated anything and informed nobody. */

    const tool_annotation_def_t *def = mcp_tool_annotations(TOOLS[i].name);
    yyjson_mut_val *annotations = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, annotations, "readOnlyHint", def ? def->read_only : false);
    yyjson_mut_obj_add_bool(doc, annotations, "destructiveHint", def ? def->destructive : true);
    yyjson_mut_obj_add_bool(doc, annotations, "idempotentHint", def ? def->idempotent : false);
    yyjson_mut_obj_add_bool(doc, annotations, "openWorldHint", def ? def->open_world : true);
    yyjson_mut_obj_add_val(doc, tool, "annotations", annotations);

    if (def && def->load_upfront) {
        yyjson_mut_val *meta = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_bool(doc, meta, "anthropic/alwaysLoad", true);
        yyjson_mut_obj_add_val(doc, tool, "_meta", meta);
    }

    yyjson_mut_arr_add_val(tools, tool);
}

static char *cbm_mcp_tools_list_range(int offset, int limit, bool include_next_cursor) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_val *tools = yyjson_mut_arr(doc);

    if (offset < 0) {
        offset = 0;
    }
    if (offset > TOOL_COUNT) {
        offset = TOOL_COUNT;
    }
    if (limit < 0 || limit > TOOL_COUNT) {
        limit = TOOL_COUNT;
    }

    int end = offset + limit;
    if (end > TOOL_COUNT) {
        end = TOOL_COUNT;
    }

    for (int i = offset; i < end; i++) {
        mcp_add_tool_def(doc, tools, i);
    }

    yyjson_mut_obj_add_val(doc, root, "tools", tools);
    if (include_next_cursor && end < TOOL_COUNT) {
        char cursor[32];
        snprintf(cursor, sizeof(cursor), "%d", end);
        yyjson_mut_obj_add_strcpy(doc, root, "nextCursor", cursor);
    }

    char *out = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    return out;
}

char *cbm_mcp_tools_list(void) {
    return cbm_mcp_tools_list_range(0, TOOL_COUNT, false);
}

/* Return the JSON input_schema string for a tool by name, or NULL if unknown.
 * Used by the CLI to build --flag arguments and per-tool --help from the same
 * source of truth the MCP tools/list advertises. Static lifetime; do not free. */
const char *cbm_mcp_tool_input_schema(const char *tool_name) {
    if (!tool_name) {
        return NULL;
    }
    for (int i = 0; i < TOOL_COUNT; i++) {
        if (strcmp(TOOLS[i].name, tool_name) == 0) {
            return TOOLS[i].input_schema;
        }
    }
    return NULL;
}

int cbm_mcp_tool_count(void) {
    return TOOL_COUNT;
}

const char *cbm_mcp_tool_name(int index) {
    if (index < 0 || index >= TOOL_COUNT) {
        return NULL;
    }
    return TOOLS[index].name;
}

/* Append at out[len] and return the bytes ACTUALLY written: snprintf returns the
 * length it WOULD have written, so accumulating that value would let len run
 * past cap. Clamping makes `len <= cap - 1` a local invariant. */
static size_t help_append(char *out, size_t cap, size_t len, const char *fmt, ...) {
    if (len + 1 >= cap) {
        return 0;
    }
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(out + len, cap - len, fmt, args);
    va_end(args);
    if (written <= 0) {
        return 0;
    }
    size_t room = cap - len - 1;
    return (size_t)written > room ? room : (size_t)written;
}

/* Render the top-level --help "Tools:" block from the registry tools/list
 * serves, so the two cannot diverge (#1361). Heap-allocated; caller frees. */
char *cbm_mcp_tools_help_list(void) {
    size_t cap = SLEN("Tools:") + 2; /* trailing newline + NUL */
    for (int i = 0; i < TOOL_COUNT; i++) {
        cap += strlen(TOOLS[i].name) + SLEN(" ,\n "); /* per-tool worst case incl. a wrap */
    }
    char *out = malloc(cap);
    if (!out) {
        return NULL;
    }
    size_t len = help_append(out, cap, 0, "Tools:");
    size_t col = len;
    for (int i = 0; i < TOOL_COUNT; i++) {
        const char *sep = (i + 1 < TOOL_COUNT) ? "," : "";
        size_t item = SLEN(" ") + strlen(TOOLS[i].name) + strlen(sep);
        if (i > 0 && col + item > MCP_HELP_TOOLS_WRAP_COL) {
            len += help_append(out, cap, len, "\n ");
            col = 1;
        }
        size_t wrote = help_append(out, cap, len, " %s%s", TOOLS[i].name, sep);
        len += wrote;
        col += wrote;
    }
    len += help_append(out, cap, len, "\n");
    (void)len; /* final length is not needed; the buffer is NUL-terminated */
    return out;
}

static int mcp_tools_cursor_offset(const char *params_json, bool *has_cursor_out) {
    if (has_cursor_out) {
        *has_cursor_out = false;
    }
    if (!params_json) {
        return 0;
    }

    yyjson_doc *doc = yyjson_read(params_json, strlen(params_json), 0);
    if (!doc) {
        return 0;
    }

    int offset = 0;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *cursor = root ? yyjson_obj_get(root, "cursor") : NULL;
    if (cursor) {
        if (has_cursor_out) {
            *has_cursor_out = true;
        }
        offset = TOOL_COUNT;
        if (yyjson_is_str(cursor)) {
            const char *cursor_str = yyjson_get_str(cursor);
            if (cursor_str && *cursor_str != '\0') {
                char *endptr = NULL;
                errno = 0;
                long parsed = strtol(cursor_str, &endptr, 10);
                if (endptr && *endptr == '\0' && errno == 0 && parsed >= 0) {
                    offset = parsed > TOOL_COUNT ? TOOL_COUNT : (int)parsed;
                }
            }
        }
    }

    yyjson_doc_free(doc);
    return offset;
}

static char *cbm_mcp_tools_list_page(const char *params_json) {
    bool has_cursor = false;
    int offset = mcp_tools_cursor_offset(params_json, &has_cursor);
    if (!has_cursor) {
        return cbm_mcp_tools_list_range(0, TOOL_COUNT, false);
    }
    return cbm_mcp_tools_list_range(offset, MCP_TOOLS_PAGE_SIZE, true);
}

/* ── Initialize ───────────────────────────────────────────────── */

/* Supported protocol versions, newest first. The server picks the newest
 * version that it shares with the client (per MCP spec version negotiation). */
static const char *SUPPORTED_PROTOCOL_VERSIONS[] = {
    "2025-11-25",
    "2025-06-18",
    "2025-03-26",
    "2024-11-05",
};
static const int SUPPORTED_VERSION_COUNT =
    (int)(sizeof(SUPPORTED_PROTOCOL_VERSIONS) / sizeof(SUPPORTED_PROTOCOL_VERSIONS[0]));

/* With tool search (Claude Code's default, Codex's too) the model sees only tool
 * names plus these instructions until it searches, and Codex shows them as the
 * server's namespace description. So they state, keywords first, which
 * questions the graph answers; facts, not commands. Claude Code cuts them at
 * 4,096 characters. */
static const char MCP_SERVER_INSTRUCTIONS[] =
    "codebase-memory-mcp is a code index of the repository (C, C++, C#, Rust): functions, classes, "
    "methods, fields, macros, who calls and uses them, overrides, inheritance. It answers "
    "structural code questions: where a symbol is defined, who calls a function, where a field, "
    "type or macro is used, what runs behind a virtual call, what a function calls, call chains. "
    "find_symbol finds any C/C++ symbol from a fragment of its name in milliseconds: use it first; "
    "find_references lists the callers, uses, callees and overrides of a C/C++ symbol with file "
    "and "
    "line and says what it cannot know; get_code_snippet returns a symbol's exact source; "
    "get_file_outline lists the declarations of one file; search_graph lists symbols by pattern; "
    "trace_path follows calls and data flow in C# and Rust. Answers about C and C++ are as new as "
    "the files on disk. Grep and file reads fit literal text, config values, comments and non-code "
    "files better. check_index_coverage tells whether a cited file was fully indexed. "
    "Results are paginated.";

char *cbm_mcp_initialize_response(const char *params_json) {
    /* Determine protocol version: if client requests a version we support,
     * echo it back; otherwise respond with our latest. */
    const char *version = SUPPORTED_PROTOCOL_VERSIONS[0]; /* default: latest */
    if (params_json) {
        yyjson_doc *pdoc = yyjson_read(params_json, strlen(params_json), 0);
        if (pdoc) {
            yyjson_val *pv = yyjson_obj_get(yyjson_doc_get_root(pdoc), "protocolVersion");
            if (pv && yyjson_is_str(pv)) {
                const char *requested = yyjson_get_str(pv);
                for (int i = 0; i < SUPPORTED_VERSION_COUNT; i++) {
                    if (strcmp(requested, SUPPORTED_PROTOCOL_VERSIONS[i]) == 0) {
                        version = SUPPORTED_PROTOCOL_VERSIONS[i];
                        break;
                    }
                }
            }
            yyjson_doc_free(pdoc);
        }
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "protocolVersion", version);

    yyjson_mut_val *impl = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, impl, "name", "codebase-memory-mcp");
    yyjson_mut_obj_add_str(doc, impl, "version", cbm_cli_get_version());
    yyjson_mut_obj_add_val(doc, root, "serverInfo", impl);

    yyjson_mut_val *caps = yyjson_mut_obj(doc);
    yyjson_mut_val *tools_cap = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, tools_cap, "listChanged", false);
    yyjson_mut_obj_add_val(doc, caps, "tools", tools_cap);
    yyjson_mut_obj_add_val(doc, root, "capabilities", caps);
    yyjson_mut_obj_add_str(doc, root, "instructions", MCP_SERVER_INSTRUCTIONS);

    char *out = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    return out;
}

/* ══════════════════════════════════════════════════════════════════
 *  ARGUMENT EXTRACTION
 * ══════════════════════════════════════════════════════════════════ */

char *cbm_mcp_get_tool_name(const char *params_json) {
    yyjson_doc *doc = yyjson_read(params_json, strlen(params_json), 0);
    if (!doc) {
        return NULL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *name = yyjson_obj_get(root, "name");
    char *result = NULL;
    if (name && yyjson_is_str(name)) {
        result = heap_strdup(yyjson_get_str(name));
    }
    yyjson_doc_free(doc);
    return result;
}

char *cbm_mcp_get_arguments(const char *params_json) {
    yyjson_doc *doc = yyjson_read(params_json, strlen(params_json), 0);
    if (!doc) {
        return NULL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *args = yyjson_obj_get(root, "arguments");
    char *result = NULL;
    if (args) {
        result = yyjson_val_write(args, 0, NULL);
    }
    yyjson_doc_free(doc);
    return result ? result : heap_strdup("{}");
}

char *cbm_mcp_get_string_arg(const char *args_json, const char *key) {
    yyjson_doc *doc = yyjson_read(args_json, strlen(args_json), 0);
    if (!doc) {
        return NULL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *val = yyjson_obj_get(root, key);
    char *result = NULL;
    if (val && yyjson_is_str(val)) {
        result = heap_strdup(yyjson_get_str(val));
    }
    yyjson_doc_free(doc);
    return result;
}

static char *canonicalize_repo_path_if_exists(char *repo_path) {
    if (!repo_path) {
        return NULL;
    }
    bool root_syntax = true;
    for (const char *p = repo_path; *p; p++) {
        if (*p != '/' && *p != '\\' && *p != ':') {
            root_syntax = false;
            break;
        }
    }
    if (root_syntax) {
        return repo_path;
    }

    char real[CBM_SZ_4K];
    /* Wide-path canonicalization: the old _access/_fullpath pair decoded the
     * UTF-8 repo_path through the ANSI codepage and corrupted CJK paths on
     * CJK-locale systems (#973). */
    if (cbm_canonical_path(repo_path, real, sizeof(real))) {
        cbm_normalize_path_sep(real);
        char *canonical = heap_strdup(real);
        if (canonical) {
            free(repo_path);
            return canonical;
        }
    }

    return repo_path;
}

bool cbm_validate_project_name(const char *project);

static bool has_non_ascii_byte(const char *s) {
    for (; *s; s++) {
        if ((unsigned char)*s >= 0x80) {
            return true;
        }
    }
    return false;
}

/* #1827: a bare non-ASCII selector, typically the real folder name of a repo
 * under a CJK path, is encoded exactly like the path segment it came from
 * (non-ASCII bytes -> hex, #571), so the exact/tail lookup matches the stored
 * identity. Stored names never change; ASCII selectors keep their existing
 * validation; a selector that collapses to the "root" fallback is left alone
 * so it never selects the root project. */
static bool bare_project_encoding_usable(const char *encoded) {
    return strcmp(encoded, "root") != 0 && cbm_validate_project_name(encoded);
}

static char *resolve_path_owner(const char *path, char *derived); /* #1690, defined below */

static char *normalize_project_arg(char *project) {
    if (!project) {
        return project;
    }
    char *normalized = NULL;
    bool bare = !strchr(project, '/') && !strchr(project, '\\');
    if (bare) {
        if (has_non_ascii_byte(project)) {
            normalized = cbm_project_name_sanitize(project);
        }
    } else {
        project = canonicalize_repo_path_if_exists(project);
        normalized = cbm_project_name_from_path(project);
        if (normalized) {
            normalized = resolve_path_owner(project, normalized);
        }
    }
    /* Keep exactly one of the two strings and release the other. */
    bool use_normalized = normalized && (!bare || bare_project_encoding_usable(normalized));
    free(use_normalized ? project : normalized);
    return use_normalized ? normalized : project;
}

/* Forward decls — defined below alongside store resolution. */
static const char *cache_dir(char *buf, size_t bufsz);
static bool project_is_known(const char *project);
static bool project_entry_stem(const char *file, char *out, size_t cap);
static bool is_project_entry(const char *file);

/* #1025: agents naturally pass the repo FOLDER name ("codebase-memory-mcp"),
 * but indexed project names derive from the full path
 * (E:\project\graph\x -> "E-project-graph-x"), so the exact lookup fails
 * while list_projects clearly shows the project. When no <project>.db exists,
 * scan cache-dir FILENAMES for a segment-aligned tail match ("-<project>.db"):
 * exactly one match adopts the full name; zero or several keep the original so
 * the existing not-found error (which lists all candidates) fires. Filename-
 * level only — internal-name drift stays #704's fallback in resolve_store. */
static char *resolve_project_tail(char *project) {
    if (!project || !cbm_validate_project_name(project)) {
        return project;
    }
    char dir[CBM_SZ_1K];
    cache_dir(dir, sizeof(dir));
    if (project_is_known(project)) {
        return project; /* exact name — untouched fast path */
    }
    size_t plen = strlen(project);
    char match[CBM_SZ_1K] = "";
    int matches = 0;
    cbm_dir_t *d = cbm_opendir(dir);
    if (!d) {
        return project;
    }
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(d)) != NULL) {
        char n[CBM_SZ_1K];
        if (!project_entry_stem(entry->name, n, sizeof(n))) {
            continue;
        }
        size_t stem_len = strlen(n);
        if (stem_len <= plen + 1 || stem_len >= sizeof(match)) {
            continue;
        }
        if (n[stem_len - plen - 1] != '-' || strncmp(n + stem_len - plen, project, plen) != 0) {
            continue;
        }
        matches++;
        if (matches > 1) {
            break; /* ambiguous — keep the original name */
        }
        memcpy(match, n, stem_len);
        match[stem_len] = '\0';
    }
    cbm_closedir(d);
    if (matches == 1) {
        cbm_log_info("mcp.project_tail_resolved", "passed", project, "resolved", match);
        free(project);
        return heap_strdup(match);
    }
    return project;
}

/* Resolve the project argument, accepting the canonical "project" key plus the
 * aliases a caller naturally reaches for (#640): list_projects surfaces the
 * field as "name" and the not-found hint says "pass the project name", so
 * "project_name" is the usual guess; "project_id" / "projectName" are accepted
 * too. NOT bare "name" — index_repository uses "name" for an explicit
 * project-name override. Caller must free() the result. */
static char *get_project_arg(const char *args_json) {
    char *p = cbm_mcp_get_string_arg(args_json, "project");
    if (!p) {
        p = cbm_mcp_get_string_arg(args_json, "project_name");
    }
    if (!p) {
        p = cbm_mcp_get_string_arg(args_json, "project_id");
    }
    if (!p) {
        p = cbm_mcp_get_string_arg(args_json, "projectName");
    }
    return resolve_project_tail(normalize_project_arg(p));
}

int cbm_mcp_get_int_arg(const char *args_json, const char *key, int default_val) {
    yyjson_doc *doc = yyjson_read(args_json, strlen(args_json), 0);
    if (!doc) {
        return default_val;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *val = yyjson_obj_get(root, key);
    int result = default_val;
    /* yyjson_get_int truncates 64-bit integers to int (2^32 + 1 became 1);
     * read the full width and treat anything outside int range like a
     * non-integer, i.e. fall back to the caller's default. */
    if (val && yyjson_is_sint(val)) {
        int64_t parsed = yyjson_get_sint(val);
        if (parsed >= INT_MIN && parsed <= INT_MAX) {
            result = (int)parsed;
        }
    } else if (val && yyjson_is_uint(val)) {
        uint64_t parsed = yyjson_get_uint(val);
        if (parsed <= (uint64_t)INT_MAX) {
            result = (int)parsed;
        }
    }
    yyjson_doc_free(doc);
    return result;
}

bool cbm_mcp_get_bool_arg(const char *args_json, const char *key) {
    yyjson_doc *doc = yyjson_read(args_json, strlen(args_json), 0);
    if (!doc) {
        return false;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *val = yyjson_obj_get(root, key);
    bool result = false;
    if (val && yyjson_is_bool(val)) {
        result = yyjson_get_bool(val);
    }
    yyjson_doc_free(doc);
    return result;
}

/* Read tools use a compact tree for the model-facing default. Machine callers
 * can request format:"json", which preserves the structuredContent fallback
 * in cbm_mcp_text_result. Keeping this conversion at the final transport edge
 * avoids maintaining a second semantic response model in each handler. */
static bool mcp_wants_json(const char *args_json) {
    char *format = cbm_mcp_get_string_arg(args_json ? args_json : "{}", "format");
    bool wants_json = format && strcmp(format, "json") == 0;
    free(format);
    return wants_json;
}

static char *mcp_result_from_json(const char *args_json, const char *json) {
    if (!json) {
        return cbm_mcp_text_result("out of memory", true);
    }
    if (mcp_wants_json(args_json)) {
        return cbm_mcp_text_result(json, false);
    }
    char *tree = cbm_json_to_tree(json);
    if (!tree) {
        return cbm_mcp_text_result("failed to render compact output", true);
    }
    char *result = cbm_mcp_text_result(tree, false);
    free(tree);
    return result;
}

/* ══════════════════════════════════════════════════════════════════
 *  MCP SERVER
 * ══════════════════════════════════════════════════════════════════ */

typedef enum {
    INDEX_JOB_NONE = 0,
    INDEX_JOB_RUNNING,
    INDEX_JOB_SUCCEEDED,
    INDEX_JOB_FAILED,
    INDEX_JOB_CANCELLED,
} index_job_state_t;

/* The server's one background index job (index_repository async: true, #2144)
 * and, once it ended, its outcome. The request thread owns every field; the job
 * thread writes finished_at and error, then publishes the terminal state. */
typedef struct {
    cbm_thread_t thread;
    bool joinable;
    atomic_int state; /* index_job_state_t */
    atomic_int cancel_requested;
    char *project;
    char *root_path;
    char *args_json;
    bool automatic; /* nobody asked for it: makes room for a job that somebody wants */
    uint64_t started_ms;
    char started_at[CBM_SZ_32];
    char finished_at[CBM_SZ_32];
    char error[CBM_SZ_512];
    struct cbm_watcher *watcher; /* registers the project after a success */
} index_job_t;

struct cbm_mcp_server {
    cbm_store_t *store;    /* currently open project store (or NULL) */
    bool owns_store;       /* true if we opened the store */
    char *current_project; /* which project store is open for (heap) */
    /* Set by a resolve that hit a confirmed-corrupt database and left it in
     * place. Error builders read this so the tool reply names the corruption
     * instead of a misleading "project not found". */
    bool readonly_resolve_hit_corrupt;
    char readonly_corrupt_project[CBM_SZ_1K];

    /* Session + auto-index state */
    char session_root[CBM_SZ_1K];     /* detected project root path */
    char session_project[CBM_SZ_256]; /* derived project name */
    bool session_detected;            /* true after first detection attempt */
    bool background_tasks;            /* auto-index and async index jobs enabled */
    struct cbm_watcher *watcher;      /* external watcher ref (not owned) */
    struct cbm_config *config;        /* external config ref (not owned) */
    cbm_proc_log_cb index_log_callback;
    void *index_log_context;
    bool read_batch_tool; /* this request's store reads run in a read batch */
    cbm_thread_t autoindex_tid;
    bool autoindex_active; /* true if auto-index thread was started */
    index_job_t index_job;
    cbm_name_cache_t *names;    /* the index of C and C++ that was asked last */
    cbm_refs_choices_t choices; /* of find_references */
    cbm_editor_t *editor;       /* NULL until an editor asks */
    bool leave_memory;          /* see cbm_mcp_server_leave_memory() */
    cbm_index_updates_t
        *updates; /* keeps it as new as the files; NULL: config auto_update is off */
    atomic_int shutdown_requested; /* stops the auto-index worker in server_free */

    /* Request-scoped cancellation. The flag is shared by every cancellable
     * operation reached during one tool dispatch. */
    cbm_mutex_t request_scope_mutex;
    unsigned int request_scope_depth;
    atomic_int pipeline_cancel_requested;
    int64_t active_request_id;   /* JSON-RPC id of the in-progress tool call */
    char *active_request_id_str; /* string JSON-RPC id of the in-progress tool call */
};

cbm_mcp_server_t *cbm_mcp_server_new(const char *store_path) {
    cbm_mcp_server_t *srv = calloc(CBM_ALLOC_ONE, sizeof(*srv));
    if (!srv) {
        return NULL;
    }
    cbm_mutex_init(&srv->request_scope_mutex);
    atomic_init(&srv->pipeline_cancel_requested, 0);

    /* If a store_path is given, open that project directly.
     * Otherwise, create an in-memory store for test/embedded use. */
    if (store_path) {
        srv->store = cbm_store_open(store_path);
        srv->current_project = heap_strdup(store_path);
    } else {
        srv->store = cbm_store_open_memory();
    }
    srv->owns_store = true;
    srv->background_tasks = true;
    srv->names = cbm_name_cache_new();
    srv->updates = cbm_index_worker_active() ? NULL : cbm_index_updates_new();

    return srv;
}

cbm_store_t *cbm_mcp_server_store(cbm_mcp_server_t *srv) {
    return srv ? srv->store : NULL;
}

void cbm_mcp_server_set_project(cbm_mcp_server_t *srv, const char *project) {
    if (!srv) {
        return;
    }
    free(srv->current_project);
    srv->current_project = project ? heap_strdup(project) : NULL;
}

void cbm_mcp_server_set_watcher(cbm_mcp_server_t *srv, struct cbm_watcher *w) {
    if (srv) {
        srv->watcher = w;
    }
}

void cbm_mcp_server_set_config(cbm_mcp_server_t *srv, struct cbm_config *cfg) {
    if (srv) {
        srv->config = cfg;
        if (cfg && !cbm_config_get_bool(cfg, CBM_CONFIG_AUTO_UPDATE, true)) {
            cbm_index_updates_free(srv->updates);
            srv->updates = NULL;
        }
    }
}

void cbm_mcp_server_set_background_tasks(cbm_mcp_server_t *srv, bool enabled) {
    if (srv) {
        srv->background_tasks = enabled;
    }
}

void cbm_mcp_server_set_index_log_callback(cbm_mcp_server_t *srv, cbm_proc_log_cb callback,
                                           void *context) {
    if (srv) {
        srv->index_log_callback = callback;
        srv->index_log_context = callback ? context : NULL;
    }
}

void cbm_mcp_server_leave_memory(cbm_mcp_server_t *srv) {
    srv->leave_memory = true;
}

static void index_job_release(index_job_t *job);

void cbm_mcp_server_free(cbm_mcp_server_t *srv) {
    if (!srv) {
        return;
    }
    atomic_store_explicit(&srv->shutdown_requested, 1, memory_order_release);
    cbm_index_updates_free(srv->updates);
    index_job_release(&srv->index_job);
    if (srv->autoindex_active) {
        cbm_thread_join(&srv->autoindex_tid);
    }
    if (srv->owns_store && srv->store) {
        cbm_store_close(srv->store);
    }
    if (!srv->leave_memory) {
        cbm_name_cache_free(srv->names);
    }
    cbm_refs_choices_free(&srv->choices);
    cbm_editor_free(srv->editor);
    free(srv->current_project);
    free(srv->active_request_id_str);
    cbm_mutex_destroy(&srv->request_scope_mutex);
    free(srv);
}

bool cbm_mcp_server_cancel_active(cbm_mcp_server_t *srv) {
    if (!srv) {
        return false;
    }
    cbm_mutex_lock(&srv->request_scope_mutex);
    bool active = srv->request_scope_depth != 0;
    if (active) {
        atomic_store_explicit(&srv->pipeline_cancel_requested, 1, memory_order_release);
    }
    cbm_mutex_unlock(&srv->request_scope_mutex);
    return active;
}

bool cbm_mcp_server_request_scope_begin(cbm_mcp_server_t *srv) {
    if (!srv) {
        return false;
    }
    cbm_mutex_lock(&srv->request_scope_mutex);
    bool available = srv->request_scope_depth < UINT_MAX;
    if (available) {
        if (srv->request_scope_depth == 0) {
            atomic_store_explicit(&srv->pipeline_cancel_requested, 0, memory_order_release);
        }
        srv->request_scope_depth++;
    }
    cbm_mutex_unlock(&srv->request_scope_mutex);
    return available;
}

void cbm_mcp_server_request_scope_end(cbm_mcp_server_t *srv) {
    if (!srv) {
        return;
    }
    cbm_mutex_lock(&srv->request_scope_mutex);
    if (srv->request_scope_depth > 0) {
        srv->request_scope_depth--;
        if (srv->request_scope_depth == 0) {
            atomic_store_explicit(&srv->pipeline_cancel_requested, 0, memory_order_release);
        }
    }
    cbm_mutex_unlock(&srv->request_scope_mutex);
}

static bool mcp_request_cancelled(const cbm_mcp_server_t *srv) {
    return srv && atomic_load_explicit(&srv->pipeline_cancel_requested, memory_order_acquire) != 0;
}

/* ── Cache dir + project DB path helpers ───────────────────────── */

/* Returns the cache directory. Writes to buf, returns buf for convenience. */
static const char *cache_dir(char *buf, size_t bufsz) {
    const char *dir = cbm_resolve_cache_dir();
    if (!dir) {
        dir = cbm_tmpdir();
    }
    snprintf(buf, bufsz, "%s", dir);
    return buf;
}

/* Returns full .db path for a project: <cache_dir>/<project>.db */
static const char *project_db_path(const char *project, char *buf, size_t bufsz) {
    if (!cbm_validate_project_name(project)) {
        buf[0] = '\0';
        return buf;
    }
    char dir[CBM_SZ_1K];
    cache_dir(dir, sizeof(dir));
    snprintf(buf, bufsz, "%s/%s.db", dir, project);
    return buf;
}

/* A project has a graph database, a name index or both. Its cache entry is the database, or the
 * description of the name index as long as there is no database. */
#define NAMES_ENTRY_TAIL ".names.json"

static bool project_is_known(const char *project) {
    char path[CBM_SZ_1K];
    project_db_path(project, path, sizeof(path));
    return (path[0] && cbm_file_exists(path)) || cbm_name_project_exists(project);
}

/* The project name in the file name of a cache entry; false if it is none. */
static bool project_entry_stem(const char *file, char *out, size_t cap) {
    size_t len = strlen(file);
    size_t tail = 0;
    if (cbm_is_project_index_db(file)) {
        tail = MCP_DB_EXT;
    } else if (len > SLEN(NAMES_ENTRY_TAIL) &&
               strcmp(file + len - SLEN(NAMES_ENTRY_TAIL), NAMES_ENTRY_TAIL) == 0) {
        tail = SLEN(NAMES_ENTRY_TAIL);
    }
    if (!tail || len - tail >= cap) {
        return false;
    }
    memcpy(out, file, len - tail);
    out[len - tail] = '\0';
    if (tail == MCP_DB_EXT) {
        return true;
    }
    char db_path[CBM_SZ_1K];
    project_db_path(out, db_path, sizeof(db_path));
    return db_path[0] && !cbm_file_exists(db_path);
}

static bool is_project_entry(const char *file) {
    char stem[CBM_SZ_1K];
    return project_entry_stem(file, stem, sizeof(stem));
}

/* ── Per-project write lock ────────────────────────────────────── */

#define PROJECT_BUSY_REASON "already_indexing"

static char *project_busy_result(const char *project);
static bool has_code_index(const char *project);
static void refresh_graph_later(cbm_mcp_server_t *srv, const char *project);
static bool index_job_is_running(const cbm_mcp_server_t *srv);
static void index_job_release(index_job_t *job);
static void locks_release(HANDLE write_lock, HANDLE names_lock); /* each may be NULL */

/* Only one process at a time replaces or deletes a project's database. The lock
 * is a named mutex, so Windows releases it when its holder dies. The name hashes
 * the cache directory, the project (both case-insensitive, like the files
 * they name) and `part`. NULL when another holder is active. Release on the same thread. */
static void project_write_lock_name(const char *project, const char *part, char name[CBM_SZ_64]) {
    char dir[CBM_SZ_1K];
    char key[CBM_SZ_2K];
    snprintf(key, sizeof(key), "%s|%s%s", cache_dir(dir, sizeof(dir)), project, part);
    uint64_t hash = 1469598103934665603ULL; /* FNV-1a */
    for (const char *p = key; *p; p++) {
        unsigned char ch = *p == '\\' ? '/' : (unsigned char)tolower((unsigned char)*p);
        hash = (hash ^ ch) * 1099511628211ULL;
    }
    snprintf(name, CBM_SZ_64, "Local\\codebase-memory-mcp-%016llx", (unsigned long long)hash);
}

/* Is the project being indexed or deleted right now? The mutex exists only as long as somebody has
 * it; it is not taken here, or a writer that starts at this moment would be turned away. */
static bool project_is_locked(const char *project) {
    char name[CBM_SZ_64];
    project_write_lock_name(project, "", name);
    HANDLE mutex = OpenMutexA(SYNCHRONIZE, FALSE, name);
    if (mutex) {
        CloseHandle(mutex);
    }
    return mutex != NULL;
}

static HANDLE project_lock_acquire(const char *project, const char *part, DWORD wait_ms) {
    char name[CBM_SZ_64];
    project_write_lock_name(project, part, name);
    HANDLE mutex = CreateMutexA(NULL, FALSE, name);
    if (!mutex) {
        return NULL;
    }
    DWORD status = WaitForSingleObject(mutex, wait_ms);
    if (status != WAIT_OBJECT_0 && status != WAIT_ABANDONED) {
        CloseHandle(mutex);
        return NULL;
    }
    return mutex;
}

static HANDLE project_write_lock_acquire(const char *project) {
    return project_lock_acquire(project, "", 0);
}

/* The index of C and C++ has a lock of its own, so that it can be brought up to date while the
 * graph is built. It is held for seconds, so waiting for it is better than giving up. Who needs
 * both locks takes this one last. */
static HANDLE names_lock_acquire(const char *project) {
    enum { WAIT_MS = 60000 };
    return project_lock_acquire(project, "|names", WAIT_MS);
}

static void project_write_lock_release(HANDLE mutex) {
    (void)ReleaseMutex(mutex);
    CloseHandle(mutex);
}

/* The locks that the watcher holds while it deletes a project; it works on one at a time. */
static HANDLE g_watcher_names_lock;

bool cbm_mcp_watcher_lock_project(void *slot, const char *project) {
    HANDLE mutex = project_write_lock_acquire(project);
    g_watcher_names_lock = mutex ? project_lock_acquire(project, "|names", 0) : NULL;
    if (mutex && !g_watcher_names_lock) {
        project_write_lock_release(mutex);
        mutex = NULL;
    }
    *(void **)slot = mutex;
    return mutex != NULL;
}

void cbm_mcp_watcher_unlock_project(void *slot, const char *project) {
    (void)project;
    project_write_lock_release(g_watcher_names_lock);
    g_watcher_names_lock = NULL;
    project_write_lock_release(*(void **)slot);
    *(void **)slot = NULL;
}

/* ── Store resolution ──────────────────────────────────────────── */

/* Read the sole INTERNAL project name from a .db file at full_path.
 * Opens the file query-mode (no create) and succeeds ONLY when the db holds
 * exactly one project row with a non-empty name — this filters ghost/empty
 * /corrupt dbs (0-byte file, missing `projects` table, or >1 row). On success
 * the internal name is copied into name_out; if out_store is non-NULL the open
 * handle is transferred to the caller (who must cbm_store_close it). On failure
 * the store is always closed. Defined below. */
static bool db_internal_project_name(const char *full_path, char *name_out, size_t name_sz,
                                     cbm_store_t **out_store);

/* #704 fallback: scan the cache dir for the db whose sole internal project name
 * equals `project`, returning an open store handle (caller owns it) or NULL.
 * Used only when <project>.db is absent or its internal name differs from the
 * passed name (drifted filename). Defined below. */
static cbm_store_t *resolve_store_fallback_scan(cbm_mcp_server_t *srv, const char *project);

/* Open the right project's .db file for query tools.
 * Caches the connection — reopens only when project changes. */
static cbm_store_t *resolve_store_internal(cbm_mcp_server_t *srv, const char *project) {
    srv->readonly_resolve_hit_corrupt = false;
    srv->readonly_corrupt_project[0] = '\0';
    if (!project) {
        return NULL; /* project is required — no implicit fallback */
    }

    /* Already open for this project? */
    if (srv->current_project && strcmp(srv->current_project, project) == 0 && srv->store) {
        return srv->store;
    }

    /* Close old store */
    if (srv->owns_store && srv->store) {
        cbm_store_close(srv->store);
        srv->store = NULL;
    }

    /* Open project's .db file — query-only open (no SQLITE_OPEN_CREATE) to
     * prevent ghost .db file creation for unknown/unindexed projects.
     * #1425: an invalid project name yields an empty path, which SQLite would
     * open as an anonymous temp db. Skip the direct open entirely; the fallback
     * scan below still resolves legacy dbs whose internal name predates
     * validation. */
    char path[CBM_SZ_1K];
    project_db_path(project, path, sizeof(path));
    srv->store = path[0] ? cbm_store_open_path_query(path) : NULL;
    if (srv->store) {
        /* Classify a failed integrity check without any mutation. A corrupt
         * database is reported and left in place for index_repository to
         * rebuild; that is what keeps the read-only tools' readOnlyHint=true
         * honest. A transient failure (lock, IO, or the shallow check's own
         * prepare-error-as-corrupt blind spot) is retried by the next resolve. */
        if (!cbm_store_check_integrity(srv->store)) {
            cbm_store_close(srv->store);
            srv->store = NULL;
            srv->store = cbm_store_open_path_query(path);
            cbm_integrity_verdict_t verdict = srv->store
                                                  ? cbm_store_check_integrity_verdict(srv->store)
                                                  : CBM_INTEGRITY_TRANSIENT;
            if (srv->store) {
                cbm_store_close(srv->store);
                srv->store = NULL;
            }
            if (verdict == CBM_INTEGRITY_CORRUPT) {
                srv->readonly_resolve_hit_corrupt = true;
                snprintf(srv->readonly_corrupt_project, sizeof(srv->readonly_corrupt_project), "%s",
                         project);
                cbm_log_warn("store.corrupt_readonly", "project", project, "path", path, "action",
                             "left in place for a rebuild");
            }
            return NULL;
        }
        /* Verify the project actually exists in this database.
         * A .db file may exist but be empty. Opening such a store without
         * closing it leaks the SQLite connection. */
        cbm_project_t proj_verify = {0};
        if (cbm_store_get_project(srv->store, project, &proj_verify) == CBM_STORE_OK) {
            cbm_project_free_fields(&proj_verify);
            srv->owns_store = true;
            free(srv->current_project);
            srv->current_project = heap_strdup(project);
            return srv->store; /* fast path: filename == internal name */
        }
        /* #704: <project>.db exists but its INTERNAL project name differs from
         * the passed name (a copied/renamed db, or a legacy '.'-vs-'-' username
         * twin). Close it and fall through to the cache-dir scan below. */
        cbm_store_close(srv->store);
        srv->store = NULL;
    }

    /* #704 fallback: either <project>.db is absent or its internal name drifted
     * from its filename. Node rows are keyed on the INTERNAL name (== the passed
     * name, since list_projects now advertises internal names), so scan the
     * cache dir for the db whose sole internal project name equals `project` and
     * adopt it. Runs ONLY on the fallback — the common fast path is unchanged.
     * No match → NULL (a genuine typo stays not-found). */
    cbm_store_t *scanned = resolve_store_fallback_scan(srv, project);
    if (scanned) {
        srv->store = scanned;
        srv->owns_store = true;
        free(srv->current_project);
        srv->current_project = heap_strdup(project);
    }

    return srv->store;
}

static cbm_store_t *resolve_store(cbm_mcp_server_t *srv, const char *project) {
    cbm_store_t *store = resolve_store_internal(srv, project);
    if (store && srv->read_batch_tool) {
        (void)cbm_store_read_batch_begin(store);
    }
    return store;
}

/* Forward decl — definition lives below in handle_trace_call_path's helpers. */
static void free_node_contents(cbm_node_t *n);

/* Scan cache dir for .db files, writing comma-separated quoted names into out.
 * Returns the number of projects found. It opens every project database, so
 * it stops like the other cache scans once the request is cancelled and sets
 * *cancelled (#2796). srv may be NULL (no request scope). */
static int collect_db_project_names(cbm_mcp_server_t *srv, const char *dir_path, char *out,
                                    size_t out_sz, bool *cancelled) {
    int count = 0;
    int offset = 0;
    cbm_dir_t *d = cbm_opendir(dir_path);
    if (!d) {
        return 0;
    }
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(d)) != NULL) {
        const char *n = entry->name;
        if (!is_project_entry(n)) {
            continue;
        }
        if (mcp_request_cancelled(srv)) {
            *cancelled = true;
            break;
        }
        /* #704: advertise the db's INTERNAL project name, not its filename, and
         * skip ghost/empty/corrupt dbs — so the hint lists names the user can
         * actually pass to resolve a store. */
        char full_path[CBM_SZ_2K];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, n);
        char iname[CBM_SZ_1K];
        bool named = cbm_is_project_index_db(n)
                         ? db_internal_project_name(full_path, iname, sizeof(iname), NULL)
                         : project_entry_stem(n, iname, sizeof(iname));
        if (!named) {
            continue;
        }
        /* Element-boundary write: only emit this name if the WHOLE element —
         * optional leading comma + "iname" — plus the NUL fits in what remains.
         * Never truncate mid-token; a partial name would corrupt the JSON array
         * (issue #235). Stop cleanly at the last name that fits: the array then
         * always holds complete names and `count` == its length. */
        size_t off = (size_t)offset;
        size_t need = strlen(iname) + 2 /* quotes */ + (count > 0 ? 1u : 0u) /* comma */;
        if (off + need + 1 > out_sz) {
            break; /* would not fit entirely — stop at this element boundary */
        }
        if (count > 0) {
            out[offset++] = ',';
        }
        int wrote = snprintf(out + offset, out_sz - (size_t)offset, "\"%s\"", iname);
        if (wrote > 0) {
            offset += wrote; /* guaranteed to fit (checked above) — no truncation */
        }
        count++;
    }
    cbm_closedir(d);
    return count;
}

static void add_git_context_string(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                                   const char *value) {
    if (value) {
        yyjson_mut_obj_add_strcpy(doc, obj, key, value);
    } else {
        yyjson_mut_obj_add_null(doc, obj, key);
    }
}

static void add_git_context_json(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *root_path) {
    cbm_git_context_t ctx = {0};
    (void)cbm_git_context_resolve(root_path, &ctx);

    yyjson_mut_val *git = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, git, "is_git", ctx.is_git);
    yyjson_mut_obj_add_bool(doc, git, "is_worktree", ctx.is_worktree);
    yyjson_mut_obj_add_bool(doc, git, "is_detached", ctx.is_detached);
    yyjson_mut_obj_add_bool(doc, git, "root_exists", ctx.root_exists);
    add_git_context_string(doc, git, "worktree_root", ctx.worktree_root);
    add_git_context_string(doc, git, "git_dir", ctx.git_dir);
    add_git_context_string(doc, git, "git_common_dir", ctx.git_common_dir);
    add_git_context_string(doc, git, "canonical_root", ctx.canonical_root);
    add_git_context_string(doc, git, "branch", ctx.branch);
    add_git_context_string(doc, git, "branch_slug", ctx.branch_slug);
    add_git_context_string(doc, git, "head_sha", ctx.head_sha);
    add_git_context_string(doc, git, "base_sha", ctx.base_sha);
    yyjson_mut_obj_add_val(doc, obj, "git", git);

    cbm_git_context_free(&ctx);
}

/* #822: project paths are resolved on the host. An agent inside a Dev
 * Container naturally passes its in-container workspace path, which can never
 * resolve; both no-store hints must name the host-path requirement. */
static const char *const host_path_requirement_hint =
    "An absolute path is accepted only when it is a host filesystem path "
    "visible to this server: a path that exists only inside a Dev Container "
    "cannot be resolved, so pass the corresponding host path or an indexed "
    "project name.";

/* Build a helpful error listing available projects. Caller must free() result.
 * srv may be NULL (no request scope). A cancelled request gets the bare reason:
 * a partial list would mislead, and nobody is waiting for it (#2796). */
static char *build_project_list_error(cbm_mcp_server_t *srv, const char *reason) {
    char dir_path[CBM_SZ_1K];
    cache_dir(dir_path, sizeof(dir_path));

    char projects[CBM_SZ_4K] = "";
    bool cancelled = false;
    int count = collect_db_project_names(srv, dir_path, projects, sizeof(projects), &cancelled);

    enum { ERR_BUF_SZ = 5120 };
    char buf[ERR_BUF_SZ];
    if (cancelled) {
        snprintf(buf, sizeof(buf), "{\"error\":\"%s\"}", reason);
    } else if (count > 0) {
        /* #1690: say how to pick the project, so an agent that guessed a repo
         * or folder name can recover instead of dropping the graph. */
        snprintf(buf, sizeof(buf),
                 "{\"error\":\"%s\",\"hint\":\"Use list_projects and pass the name whose "
                 "root_path contains your working directory as "
                 "the \\\"project\\\" argument; never a repo or folder "
                 "name. %s\",\"available_projects\":[%s],\"count\":%d}",
                 reason, host_path_requirement_hint, projects, count);
    } else {
        snprintf(buf, sizeof(buf),
                 "{\"error\":\"%s\",\"hint\":\"No projects indexed yet. "
                 "Call index_repository first. %s\"}",
                 reason, host_path_requirement_hint);
    }
    return heap_strdup(buf);
}

/* Distinct from "unknown project": the caller omitted the project argument
 * entirely (no recognized key). Name the literal "project" key so the fix is
 * obvious (#640). Caller must free() result. */
static char *build_missing_project_error(void) {
    return heap_strdup("{\"error\":\"missing required argument: project\",\"hint\":\"Pass "
                       "the project as the \\\"project\\\" argument, e.g. "
                       "{\\\"project\\\":\\\"<name from list_projects>\\\"}. Run "
                       "list_projects to see indexed projects.\"}");
}

/* Pick the right no-store error: a NULL project means the argument was missing
 * (clearer message); a non-NULL project that didn't resolve means it's
 * unknown/unindexed (list the available ones). */
static char *build_no_store_error(cbm_mcp_server_t *srv, const char *project) {
    return project ? build_project_list_error(srv, "project not found or not indexed")
                   : build_missing_project_error();
}

/* "running" while this server's background job indexes `project`, else NULL. */
static const char *project_pending_index_state(cbm_mcp_server_t *srv, const char *project) {
    if (!srv || !project || !srv->index_job.project ||
        strcmp(srv->index_job.project, project) != 0 ||
        atomic_load_explicit(&srv->index_job.state, memory_order_acquire) != INDEX_JOB_RUNNING) {
        return NULL;
    }
    return "running";
}

/* Same contract as build_no_store_error, but when the resolve
 * confirmed a corrupt database and left it in place, name that instead of a
 * misleading "project not found". */
static char *build_no_store_error_checked(cbm_mcp_server_t *srv, const char *project) {
    if (srv->readonly_resolve_hit_corrupt && project &&
        strcmp(project, srv->readonly_corrupt_project) == 0) {
        return build_project_list_error(
            srv, "project store is corrupt (left untouched); run index_repository to rebuild it");
    }
    /* #3132: an index job still building the store is not "no projects
     * indexed": point the caller at the poll instead of a second index call. */
    const char *pending = project_pending_index_state(srv, project);
    if (!pending && project && cbm_name_project_exists(project)) {
        return heap_strdup(
            "{\"error\":\"this project has no graph of C# and Rust, only the index of C and C++\","
            "\"hint\":\"find_symbol, find_references, search_graph, get_code_snippet and "
            "get_file_outline answer for C and C++. For the graph run index_repository with mode "
            "full, moderate or fast.\"}");
    }
    if (pending) {
        char buf[CBM_SZ_1K];
        snprintf(buf, sizeof(buf),
                 "{\"error\":\"project is still being indexed\",\"state\":\"%s\",\"hint\":\"An "
                 "index job for this project is %s. Call index_repository with the same "
                 "repo_path (or name) and status: true until state is succeeded, failed or "
                 "cancelled, then retry.\"}",
                 pending, pending);
        return heap_strdup(buf);
    }
    return build_no_store_error(srv, project);
}

/* Bail with the right error when no store is available. */
#define REQUIRE_STORE(store, project)                                \
    do {                                                             \
        if (!(store)) {                                              \
            char *_err = build_no_store_error_checked(srv, project); \
            char *_res = cbm_mcp_text_result(_err, true);            \
            free(_err);                                              \
            free(project);                                           \
            return _res;                                             \
        }                                                            \
    } while (0)

/* ── Tool handler implementations ─────────────────────────────── */

/* db_internal_project_name — see forward declaration above resolve_store. */
static bool db_internal_project_name(const char *full_path, char *name_out, size_t name_sz,
                                     cbm_store_t **out_store) {
    if (out_store) {
        *out_store = NULL;
    }
    cbm_store_t *st = cbm_store_open_path_query(full_path);
    if (!st) {
        return false; /* nonexistent / unreadable */
    }
    cbm_project_t *projs = NULL;
    int n = 0;
    bool ok = false;
    if (cbm_store_list_projects(st, &projs, &n) == CBM_STORE_OK) {
        /* Ignore internal shadow projects ("<name>::missed" miss-graph rows):
         * they share the db with the primary project and must not make it
         * unresolvable — requiring n == 1 over ALL rows made every project
         * with a miss graph vanish from list_projects (#1044). */
        int primary = -1;
        int primary_count = 0;
        for (int i = 0; i < n; i++) {
            if (projs[i].name && projs[i].name[0] && !strstr(projs[i].name, "::")) {
                primary = i;
                primary_count++;
            }
        }
        if (primary_count == 1) {
            snprintf(name_out, name_sz, "%s", projs[primary].name);
            ok = true;
        }
    }
    cbm_store_free_projects(projs, n);
    if (ok && out_store) {
        *out_store = st; /* transfer ownership to caller */
    } else {
        cbm_store_close(st);
    }
    return ok;
}

/* resolve_store_fallback_scan — see forward declaration above resolve_store. */
static cbm_store_t *resolve_store_fallback_scan(cbm_mcp_server_t *srv, const char *project) {
    char dir_path[CBM_SZ_1K];
    cache_dir(dir_path, sizeof(dir_path));
    cbm_dir_t *d = cbm_opendir(dir_path);
    if (!d) {
        return NULL;
    }
    cbm_store_t *found = NULL;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(d)) != NULL) {
        const char *n = entry->name;
        if (!cbm_is_project_index_db(n)) {
            continue;
        }
        if (mcp_request_cancelled(srv)) {
            break; /* cancelled: not-found is the answer the caller discards */
        }
        char full_path[CBM_SZ_2K];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, n);
        char iname[CBM_SZ_1K];
        cbm_store_t *st = NULL;
        if (db_internal_project_name(full_path, iname, sizeof(iname), &st)) {
            if (strcmp(iname, project) == 0) {
                found = st; /* adopt — caller takes ownership */
                break;
            }
            cbm_store_close(st);
        }
    }
    cbm_closedir(d);
    return found;
}

typedef struct {
    char *name;
    char *root_path;
    char *db_file;
    char *branch;
    int nodes;
    int edges;
    int64_t size_bytes; /* of the graph and the index of C and C++ */
    int64_t symbols;    /* of C and C++ */
    bool populated;
} mcp_project_record_t;

static void project_record_clear(mcp_project_record_t *record) {
    if (!record) {
        return;
    }
    free(record->name);
    free(record->root_path);
    free(record->db_file);
    free(record->branch);
    memset(record, 0, sizeof(*record));
}

/* strcmp that orders NULL like "". */
static int nullable_strcmp(const char *a, const char *b) {
    return strcmp(a ? a : "", b ? b : "");
}

static int project_record_compare(const void *left, const void *right) {
    const mcp_project_record_t *a = left;
    const mcp_project_record_t *b = right;
    int by_name = nullable_strcmp(a->name, b->name);
    if (by_name != 0) {
        return by_name;
    }
    int by_root = nullable_strcmp(a->root_path, b->root_path);
    if (by_root != 0) {
        return by_root;
    }
    return nullable_strcmp(a->db_file, b->db_file);
}

typedef enum {
    PROJECT_RECORD_SKIP = 0,
    PROJECT_RECORD_OK = 1,
    PROJECT_RECORD_OOM = -1,
} project_record_status_t;

/* Open a .db file briefly and collect sortable identity only. Counts and Git
 * context are populated after paging so a 50-row response does not repeat
 * heavyweight work for every database in the cache. */
static project_record_status_t read_project_record_identity(const char *dir_path, const char *name,
                                                            int64_t size_bytes,
                                                            mcp_project_record_t *record) {
    memset(record, 0, sizeof(*record));

    char full_path[CBM_SZ_2K];
    snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, name);

    if (!cbm_is_project_index_db(name)) {
        char stem[CBM_SZ_1K];
        cbm_name_project_t project;
        if (!project_entry_stem(name, stem, sizeof(stem)) ||
            !cbm_name_project_load(stem, &project)) {
            return PROJECT_RECORD_SKIP;
        }
        record->name = heap_strdup(project.name);
        record->root_path = heap_strdup(project.root);
        record->db_file = heap_strdup(name);
        record->size_bytes = size_bytes;
        cbm_name_project_free(&project);
        if (!record->name || !record->root_path || !record->db_file) {
            project_record_clear(record);
            return PROJECT_RECORD_OOM;
        }
        return PROJECT_RECORD_OK;
    }

    /* #704: key on the db's INTERNAL project name, not its filename. Node/edge
     * rows are tagged with the internal name, so a drifted filename (copied or
     * renamed db, legacy '.'-vs-'-' username twin) would otherwise report 0
     * nodes/edges and be unresolvable. Skip ghost/empty/corrupt dbs entirely so
     * they don't appear as resolvable projects. */
    char project_name[CBM_SZ_1K];
    cbm_store_t *pstore = NULL;
    if (!db_internal_project_name(full_path, project_name, sizeof(project_name), &pstore)) {
        return PROJECT_RECORD_SKIP; /* ghost / unreadable — not resolvable */
    }

    record->name = heap_strdup(project_name);
    record->db_file = heap_strdup(name);
    record->size_bytes = size_bytes;
    cbm_project_t proj = {0};
    if (cbm_store_get_project(pstore, project_name, &proj) == CBM_STORE_OK) {
        /* root_path is NOT NULL in the store schema, so a missing copy here is
         * allocation failure rather than an empty identity. */
        if (!proj.root_path) {
            cbm_project_free_fields(&proj);
            cbm_store_close(pstore);
            project_record_clear(record);
            return PROJECT_RECORD_OOM;
        }
        /* Store project fields are heap-owned by the caller. Transfer the root
         * identity intact: it is the value used for sorting, output, and branch
         * lookup, so routing it through a fixed buffer would silently change
         * all three for long roots. */
        record->root_path = (char *)proj.root_path;
        proj.root_path = NULL;
        cbm_project_free_fields(&proj);
    }
    cbm_store_close(pstore);
    if (!record->root_path) {
        record->root_path = heap_strdup("");
    }
    if (!record->name || !record->root_path || !record->db_file) {
        project_record_clear(record);
        return PROJECT_RECORD_OOM;
    }
    return PROJECT_RECORD_OK;
}

static bool populate_project_record(const char *dir_path, bool include_stats,
                                    mcp_project_record_t *record) {
    if (record->populated) {
        record->populated = true;
        return true;
    }
    char names_path[CBM_SZ_4K];
    if (include_stats && cbm_name_project_exists(record->name) &&
        cbm_name_project_index_path(record->name, names_path, sizeof(names_path))) {
        cbm_name_project_t names;
        bool only =
            !cbm_is_project_index_db(record->db_file); /* then size_bytes is its description */
        record->size_bytes = cbm_file_size(names_path) + (only ? 0 : record->size_bytes);
        if (cbm_name_project_load(record->name, &names)) {
            record->symbols = names.symbols;
            cbm_name_project_free(&names);
        }
    }
    if (include_stats && cbm_is_project_index_db(record->db_file)) {
        char full_path[CBM_SZ_2K];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, record->db_file);
        cbm_store_t *pstore = cbm_store_open_path_query(full_path);
        if (!pstore) {
            return false;
        }
        record->nodes = cbm_store_count_nodes(pstore, record->name);
        record->edges = cbm_store_count_edges(pstore, record->name);
        cbm_store_close(pstore);
    }
    /* Listing stays lean: only the branch (the one git fact that
     * disambiguates same-repo projects). The 12-field git block — mostly
     * null for non-git roots — cost ~10KB across a full cache and is one
     * index_status call away for the project you actually care about. */
    if (record->root_path[0]) {
        bool is_git = false;
        char branch[CBM_GIT_BRANCH_MAX];
        (void)cbm_git_branch_resolve(record->root_path, &is_git, branch, sizeof(branch));
        if (is_git && branch[0]) {
            record->branch = heap_strdup(branch);
            if (!record->branch) {
                return false;
            }
        }
    }
    record->populated = true;
    return true;
}

static void add_project_record_json(yyjson_mut_doc *doc, yyjson_mut_val *arr,
                                    const mcp_project_record_t *record, bool include_stats) {
    yyjson_mut_val *p = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, p, "name", record->name);
    yyjson_mut_obj_add_strcpy(doc, p, "root_path", record->root_path);
    if (record->branch) {
        yyjson_mut_obj_add_strcpy(doc, p, "branch", record->branch);
    }
    if (include_stats) {
        yyjson_mut_obj_add_int(doc, p, "nodes", record->nodes);
        yyjson_mut_obj_add_int(doc, p, "edges", record->edges);
        yyjson_mut_obj_add_int(doc, p, "size_bytes", record->size_bytes);
        yyjson_mut_obj_add_int(doc, p, "c_cpp_symbols", record->symbols);
    }
    yyjson_mut_arr_add_val(arr, p);
}

/* list_projects: scan cache directory for .db files.
 * Each project is a single .db file — no central registry needed. */
static char *handle_list_projects(cbm_mcp_server_t *srv, const char *args) {
    bool metadata_only = false;
    yyjson_doc *args_doc = args ? yyjson_read(args, strlen(args), 0) : NULL;
    yyjson_val *args_root = args_doc ? yyjson_doc_get_root(args_doc) : NULL;
    yyjson_val *metadata_value =
        args_root && yyjson_is_obj(args_root) ? yyjson_obj_get(args_root, "metadata_only") : NULL;
    metadata_only = metadata_value && yyjson_is_true(metadata_value);
    char *detail = cbm_mcp_get_string_arg(args, "detail");
    /* `include_details` is the boolean spelling main shipped for the same
     * request; both select the stats projection. */
    bool include_stats = !metadata_only && ((detail && strcmp(detail, "stats") == 0) ||
                                            cbm_mcp_get_bool_arg(args, "include_details"));
    free(detail);
    if (args_doc) {
        yyjson_doc_free(args_doc);
    }

    char dir_path[CBM_SZ_1K];
    cache_dir(dir_path, sizeof(dir_path));

    cbm_dir_t *d = cbm_opendir(dir_path);

    if (!d) {
        char msg[CBM_SZ_1K];
        snprintf(msg, sizeof(msg),
                 "{\"error\":\"cannot read cache directory: %s\",\"hint\":"
                 "\"Check directory permissions or run index_repository first.\"}",
                 dir_path);
        return cbm_mcp_text_result(msg, true);
    }

    mcp_project_record_t *records = NULL;
    int record_count = 0;
    int record_cap = 0;
    bool oom = false;
    bool cancelled = false;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(d)) != NULL) {
        const char *name = entry->name;
        if (!is_project_entry(name)) {
            continue;
        }
        if (mcp_request_cancelled(srv)) {
            cancelled = true;
            break;
        }
        char full_path[CBM_SZ_2K];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, name);
        int64_t size_bytes = cbm_file_size(full_path);
        if (size_bytes < 0) {
            continue;
        }
        mcp_project_record_t record = {0};
        project_record_status_t read_status =
            read_project_record_identity(dir_path, name, size_bytes, &record);
        if (read_status == PROJECT_RECORD_OOM) {
            oom = true;
            break;
        }
        if (read_status != PROJECT_RECORD_OK) {
            continue;
        }
        if (record_count == record_cap) {
            int new_cap = record_cap ? record_cap * 2 : 16;
            void *grown = realloc(records, (size_t)new_cap * sizeof(*records));
            if (!grown) {
                project_record_clear(&record);
                oom = true;
                break;
            }
            records = grown;
            record_cap = new_cap;
        }
        records[record_count++] = record;
    }
    cbm_closedir(d);

    if (oom || cancelled) {
        for (int i = 0; i < record_count; i++) {
            project_record_clear(&records[i]);
        }
        free(records);
        return cbm_mcp_text_result(cancelled ? "list_projects cancelled for this request"
                                             : "out of memory while listing projects",
                                   true);
    }
    /* An empty cache never allocates the record array, and qsort's base is
     * declared nonnull (glibc): skip the sort when there is nothing to order. */
    if (record_count > 1) {
        qsort(records, (size_t)record_count, sizeof(*records), project_record_compare);
    }

    int limit = cbm_mcp_get_int_arg(args, "limit", 50);
    int offset = cbm_mcp_get_int_arg(args, "offset", 0);
    if (limit < 1) {
        limit = 1;
    } else if (limit > 500) {
        limit = 500;
    }
    if (offset < 0) {
        offset = 0;
    }
    int start = offset < record_count ? offset : record_count;
    int end = start + limit < record_count ? start + limit : record_count;
    if (!metadata_only) {
        for (int i = start; i < end; i++) {
            /* Populating a row reopens its database and asks git for the
             * branch, so the page is polled like the scan above. */
            if (mcp_request_cancelled(srv)) {
                cancelled = true;
                break;
            }
            if (!populate_project_record(dir_path, include_stats, &records[i])) {
                oom = true;
                break;
            }
        }
    }
    if (oom || cancelled) {
        for (int i = 0; i < record_count; i++) {
            project_record_clear(&records[i]);
        }
        free(records);
        return cbm_mcp_text_result(cancelled ? "list_projects cancelled for this request"
                                             : "failed to populate project page",
                                   true);
    }

    bool wants_json = mcp_wants_json(args);
    char *payload = NULL;
    if (wants_json) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        for (int i = start; i < end; i++) {
            add_project_record_json(doc, arr, &records[i], include_stats);
        }

        yyjson_mut_obj_add_val(doc, root, "projects", arr);
        yyjson_mut_obj_add_int(doc, root, "total", record_count);
        yyjson_mut_obj_add_int(doc, root, "offset", offset);
        yyjson_mut_obj_add_int(doc, root, "limit", limit);
        yyjson_mut_obj_add_int(doc, root, "returned", end - start);
        yyjson_mut_obj_add_bool(doc, root, "has_more", end < record_count);
        if (end < record_count) {
            yyjson_mut_obj_add_int(doc, root, "next_offset", end);
        }
        if (record_count == 0) {
            yyjson_mut_obj_add_str(
                doc, root, "hint",
                "No projects indexed. Call index_repository(repo_path=...) first.");
        }
        payload = yy_doc_to_str(doc);
        yyjson_mut_doc_free(doc);
    } else {
        /* Stable union schema: branch is an explicit empty marker instead of
         * changing each object's shape and forcing the generic tree emitter
         * to repeat every key. Values and row order remain direct/copyable. */
        cbm_sb_t sb;
        cbm_sb_init(&sb);
        const char *metadata_cols[] = {"name", "root_path"};
        const char *identity_cols[] = {"name", "root_path", "branch"};
        const char *stats_cols[] = {"name",  "root_path",  "branch",       "nodes",
                                    "edges", "size_bytes", "c_cpp_symbols"};
        const char *const *cols = metadata_only   ? metadata_cols
                                  : include_stats ? stats_cols
                                                  : identity_cols;
        int column_count = metadata_only ? 2 : include_stats ? 7 : 3;
        int page_count = end - start;
        size_t cell_count = (size_t)page_count * (size_t)column_count;
        const char **cells = cell_count > 0 && cell_count <= SIZE_MAX / sizeof(*cells)
                                 ? malloc(cell_count * sizeof(*cells))
                                 : NULL;
        char (*numbers)[32] = include_stats && page_count > 0
                                  ? malloc((size_t)page_count * 4U * sizeof(*numbers))
                                  : NULL;
        if (cells && (!include_stats || numbers)) {
            for (int row = 0; row < page_count; row++) {
                const mcp_project_record_t *record = &records[start + row];
                size_t base = (size_t)row * (size_t)column_count;
                cells[base] = record->name;
                cells[base + 1U] = record->root_path;
                if (!metadata_only) {
                    cells[base + 2U] = record->branch ? record->branch : "";
                }
                if (include_stats) {
                    size_t number_base = (size_t)row * 4U;
                    snprintf(numbers[number_base], sizeof(numbers[number_base]), "%d",
                             record->nodes);
                    snprintf(numbers[number_base + 1U], sizeof(numbers[number_base + 1U]), "%d",
                             record->edges);
                    snprintf(numbers[number_base + 2U], sizeof(numbers[number_base + 2U]), "%lld",
                             (long long)record->size_bytes);
                    cells[base + 3U] = numbers[number_base];
                    cells[base + 4U] = numbers[number_base + 1U];
                    cells[base + 5U] = numbers[number_base + 2U];
                    snprintf(numbers[number_base + 3U], sizeof(numbers[number_base + 3U]), "%lld",
                             (long long)record->symbols);
                    cells[base + 6U] = numbers[number_base + 3U];
                }
            }
            const bool string_cols[] = {true, true, true, false, false, false, false};
            const bool prefix_cols[] = {false, true, false, false, false, false, false};
            cbm_tree_table_rows_profiled(&sb, "projects", page_count, cols, column_count, cells,
                                         string_cols, prefix_cols);
        } else {
            cbm_tree_table_header(&sb, "projects", page_count, cols, column_count);
            for (int i = start; i < end; i++) {
                cbm_tree_row_begin(&sb);
                cbm_tree_cell_str(&sb, records[i].name, true);
                cbm_tree_cell_str(&sb, records[i].root_path, false);
                if (!metadata_only) {
                    cbm_tree_cell_str(&sb, records[i].branch ? records[i].branch : "", false);
                }
                if (include_stats) {
                    cbm_tree_cell_int(&sb, records[i].nodes, false);
                    cbm_tree_cell_int(&sb, records[i].edges, false);
                    cbm_tree_cell_int(&sb, (long long)records[i].size_bytes, false);
                    cbm_tree_cell_int(&sb, (long long)records[i].symbols, false);
                }
                cbm_tree_row_end(&sb);
            }
        }
        free(numbers);
        free(cells);
        cbm_tree_scalar_int(&sb, "total", record_count);
        cbm_tree_scalar_int(&sb, "returned", end - start);
        cbm_tree_scalar_bool(&sb, "has_more", end < record_count);
        if (end < record_count) {
            cbm_tree_scalar_int(&sb, "next_offset", end);
        }
        if (record_count == 0) {
            cbm_tree_scalar_str(&sb, "hint",
                                "No projects indexed. Call index_repository(repo_path=...) first.");
        }
        payload = cbm_sb_finish(&sb);
    }

    for (int i = 0; i < record_count; i++) {
        project_record_clear(&records[i]);
    }
    free(records);

    char *result = cbm_mcp_text_result(payload ? payload : "out of memory", payload == NULL);
    free(payload);
    return result;
}

/* verify_project_indexed — returns a heap-allocated error JSON string when the
 * named project has not been indexed yet, or NULL when the project exists.
 * resolve_store uses cbm_store_open_path_query (no SQLITE_OPEN_CREATE), so
 * store is NULL for missing .db files (REQUIRE_STORE fires first). This
 * function catches the remaining case: a .db file exists but has no indexed
 * nodes (e.g., an empty or half-initialised project).
 * Callers that receive a non-NULL return value must free(project) themselves
 * before returning the error string. */
static char *verify_project_indexed(cbm_store_t *store, const char *project) {
    cbm_project_t proj_check = {0};
    if (cbm_store_get_project(store, project, &proj_check) != CBM_STORE_OK) {
        char *err =
            build_project_list_error(NULL, "project not indexed — run index_repository first");
        char *res = cbm_mcp_text_result(err, true);
        free(err);
        return res;
    }
    cbm_project_free_fields(&proj_check);
    return NULL;
}

static char *sanitize_utf8_lossy(const char *s);

/* Validate edge type: uppercase letters + underscore only, max 64 chars. */
static bool validate_edge_type(const char *s) {
    if (!s || strlen(s) > CBM_SZ_64) {
        return false;
    }
    for (const char *c = s; *c; c++) {
        if (!(*c >= 'A' && *c <= 'Z') && *c != '_') {
            return false;
        }
    }
    return true;
}

/* Enrich search result with 1-hop connected node names. */
/* Add BFS results to a yyjson array (deduped by name). */
static void enrich_add_bfs(yyjson_mut_doc *doc, yyjson_mut_val *arr, cbm_traverse_result_t *tr) {
    for (int j = 0; j < tr->visited_count; j++) {
        if (tr->visited[j].node.name) {
            yyjson_mut_arr_add_strcpy(doc, arr, tr->visited[j].node.name);
        }
    }
}

/* Enrich search result with 1-hop connected node names (inbound + outbound). */
/* Build the connected-names array (1-hop callers + callees) for a node.
 * Returns a (possibly empty) yyjson array owned by doc. */
static yyjson_mut_val *enrich_connected(yyjson_mut_doc *doc, cbm_store_t *store, int64_t node_id,
                                        const char *relationship) {
    const char *et[] = {relationship ? relationship : "CALLS"};
    yyjson_mut_val *conn = yyjson_mut_arr(doc);

    /* BFS doesn't support "both" — run inbound + outbound separately. */
    cbm_traverse_result_t tr_in = {0};
    cbm_store_bfs(store, node_id, "inbound", et, SKIP_ONE, SKIP_ONE, MCP_DEFAULT_LIMIT, &tr_in);
    enrich_add_bfs(doc, conn, &tr_in);
    cbm_store_traverse_free(&tr_in);

    cbm_traverse_result_t tr_out = {0};
    cbm_store_bfs(store, node_id, "outbound", et, SKIP_ONE, SKIP_ONE, MCP_DEFAULT_LIMIT, &tr_out);
    enrich_add_bfs(doc, conn, &tr_out);
    cbm_store_traverse_free(&tr_out);

    return conn;
}

/* Text-tree variant: the same 1-hop neighbor names joined without a fixed
 * staging buffer. Identifiers are semantic atoms: emit each in full or omit
 * the entire connected column at the response-budget layer. */
static char *enrich_connected_joined(cbm_store_t *store, int64_t node_id,
                                     const char *relationship) {
    const char *et[] = {relationship ? relationship : "CALLS"};
    cbm_sb_t sb;
    cbm_sb_init(&sb);
    bool any = false;
    const char *dirs[2] = {"inbound", "outbound"};
    for (int d = 0; d < 2; d++) {
        cbm_traverse_result_t tr = {0};
        cbm_store_bfs(store, node_id, dirs[d], et, SKIP_ONE, SKIP_ONE, MCP_DEFAULT_LIMIT, &tr);
        for (int j = 0; j < tr.visited_count; j++) {
            if (!tr.visited[j].node.name) {
                continue;
            }
            if (any) {
                cbm_sb_append(&sb, ";");
            }
            cbm_sb_append(&sb, tr.visited[j].node.name);
            any = true;
        }
        cbm_store_traverse_free(&tr);
    }
    return cbm_sb_finish(&sb);
}

/* Build an FTS5 MATCH expression from a free-form query string by splitting
 * on whitespace and joining the terms with OR.  Each token is also sanitized:
 * anything that isn't alnum or underscore is dropped, so the caller can't
 * inject FTS5 operators or double-quoted phrases.  Returns the number of
 * tokens emitted (0 if the query contained no usable terms). */
enum {
    BM25_MIN_BUF = 2, /* minimum buffer size: at least NUL + one char */
    BM25_SEP_RESERVE = 1,
    BM25_QUERY_BUF = 1024,
    BM25_DEFAULT_LIMIT = 50,
    BM25_COL_LABEL = 1,
    BM25_COL_QN = 3,
    BM25_COL_FILE = 4,
    BM25_COL_START = 5,
    BM25_COL_END = 6,
    BM25_COL_RANK = 7,
    BM25_BIND_QUERY = 1,
    BM25_BIND_PROJECT = 2,
    BM25_BIND_LIMIT = 3,
    BM25_BIND_OFFSET = 4,
    BM25_BIND_INNER = 5,
    BM25_BIND_FILE = 6,
    BM25_BIND_LABEL = 7,
    BM25_BIND_EXACT = 8,
    BM25_BIND_LABEL_WEIGHT = 9,
    BM25_SQL_AUTO_LEN = -1,
    /* Inner FTS5 candidate cap.  SQLite can early-terminate a plain FTS5 query
     * (no JOIN/WHERE on outer table) of the form:
     *   SELECT rowid, bm25() FROM nodes_fts WHERE MATCH ? ORDER BY bm25() LIMIT N
     * By fetching only the top BM25_INNER_LIMIT candidates from the FTS5 index
     * and then joining/filtering/re-ranking those, we bound all work to O(N) where
     * N = BM25_INNER_LIMIT rather than the full match set size. */
    BM25_INNER_LIMIT = 2000,
    /* SQLite reads a negative LIMIT as "no limit": rank every candidate. */
    BM25_INNER_ALL = -1,
    /* Longest label spliced into the MATCH pre-filter; real labels are short
     * identifiers, so anything longer simply skips the pre-filter. */
    BM25_LABEL_MAX = 64,
    /* Room for "(<tokens>) AND label : \"<label>\"" around the token list. */
    BM25_MATCH_BUF = BM25_QUERY_BUF + BM25_LABEL_MAX + 32,
};

/* Column weights for nodes_fts (name, qualified_name, label, file_path, body).
 * The four identifier columns stay at parity; prose sits well below them.
 * FTS5 applies these to per-column term frequency BEFORE the tf-saturation
 * term, which is what makes the weighting BM25F-correct rather than a post-hoc
 * rescale. 0.3 is the findability-favouring end of the field weighting the IR
 * literature settles on for body text (typical title:body ratios run 3:1 to
 * 10:1): a prose-only hit still surfaces, but never outranks a node whose
 * IDENTIFIER matches.
 *
 * Defined once and used by BOTH the ranked query and the count query — they
 * share an inner candidate window, so different weights would silently
 * desynchronise the reported total from the rows returned.
 *
 * Safe against a legacy four-column nodes_fts: FTS5's bm25() reads a weight
 * only when an instance actually lands in that column (`nVal > ic`), so the
 * fifth weight is simply never consulted on a table that has no fifth
 * column.
 *
 * The label weight is bound (?9): 1.0 normally, 0.0 when the MATCH is scoped
 * to a label (#2386). Every candidate then carries that label, so a label hit
 * cannot tell them apart, and a zero weight keeps the added `label : "..."`
 * phrase from shifting BM25 order by row length. */
#define BM25_WEIGHTS "bm25(nodes_fts, 1.0, 1.0, ?9, 1.0, 0.3)"
static const double BM25_LABEL_WEIGHT = 1.0;
static const double BM25_LABEL_WEIGHT_SCOPED = 0.0;

/* Labels an UNLABELLED query never ranks: path-shaped File/Folder nodes, the
 * Project node and Variables match almost any token through their qualified
 * name and file path, and would crowd definitions out of the result. They are
 * still in nodes_fts, so an explicit `label` that names one of them is served
 * from its own label-scoped window like any other label (?7 is the caller's
 * label, NULL when none was given). Excluding them there too returned 0 rows
 * -- often with an exact "eq" total -- although such nodes match. Section and
 * Module are NOT excluded (#518/#519): they carry the prose the body column
 * indexes. Shared by the ranked and the count query, so the two cannot
 * desynchronise. */
#define BM25_UNLABELLED_EXCLUSION \
    "(?7 IS NOT NULL OR n.label NOT IN ('File','Folder','Variable','Project'))"

static int bm25_build_match(const char *query, char *out, size_t out_size) {
    if (!query || !out || out_size < BM25_MIN_BUF) {
        return 0;
    }
    size_t pos = 0;
    int tokens = 0;
    const char *p = query;
    while (*p) {
        while (*p && !((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                       (*p >= '0' && *p <= '9') || *p == '_')) {
            p++;
        }
        if (!*p) {
            break;
        }
        const char *tok_start = p;
        while (*p && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                      (*p >= '0' && *p <= '9') || *p == '_')) {
            p++;
        }
        size_t tok_len = (size_t)(p - tok_start);
        if (tok_len == 0) {
            continue;
        }
        const char *sep = (tokens > 0) ? " OR " : "";
        size_t sep_len = strlen(sep);
        if (pos + sep_len + tok_len + BM25_SEP_RESERVE >= out_size) {
            break; /* out of room — stop cleanly, keep what we have */
        }
        memcpy(out + pos, sep, sep_len);
        pos += sep_len;
        memcpy(out + pos, tok_start, tok_len);
        pos += tok_len;
        tokens++;
    }
    out[pos] = '\0';
    return tokens;
}

/* Scope an FTS5 MATCH expression to one node label (#2386). The label filter
 * must choose the BM25_INNER_LIMIT candidate window, not trim it afterwards:
 * otherwise a label that is rare among a common token's matches falls outside
 * the window and the search returns 0 rows although matching nodes exist.
 * FTS5 matching is case-insensitive, so this is a superset pre-filter; the
 * caller keeps the exact `n.label = ?` check. Only a plain identifier is
 * spliced in, as a quoted FTS5 string; any other label leaves `tokens`
 * unscoped, which is the pre-#2386 behaviour. Returns the label-column weight
 * to bind for the resulting MATCH. */
static double bm25_scope_match_to_label(const char *tokens, const char *label, char *out,
                                        size_t out_size) {
    snprintf(out, out_size, "%s", tokens);
    if (!label || !label[0]) {
        return BM25_LABEL_WEIGHT;
    }
    size_t len = 0;
    for (; label[len]; len++) {
        char ch = label[len];
        bool ident = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                     (ch >= '0' && ch <= '9') || ch == '_';
        if (!ident || len >= BM25_LABEL_MAX) {
            return BM25_LABEL_WEIGHT;
        }
    }
    char scoped[BM25_MATCH_BUF];
    int n = snprintf(scoped, sizeof(scoped), "(%s) AND label : \"%s\"", tokens, label);
    if (n <= 0 || (size_t)n >= sizeof(scoped) || (size_t)n >= out_size) {
        return BM25_LABEL_WEIGHT;
    }
    memcpy(out, scoped, (size_t)n + 1);
    return BM25_LABEL_WEIGHT_SCOPED;
}

/* A BM25 result is empty although nodes match when the label is spelled in a
 * case no node carries: labels are case-sensitive, so `label=class` finds
 * nothing while Class nodes match the query. Returns a hint (memory core,
 * CBM_MEM_CLASS_OTHER) naming the label this project actually holds, or NULL
 * when the label exists exactly (a true zero). The exact probe is an index
 * seek on (project, label); the case-insensitive scan runs only when it
 * misses. The caller's label is never echoed back, only the stored spelling. */
static char *bm25_label_zero_hint(sqlite3 *db, const char *project, const char *label) {
    enum { HINT_BIND_PROJECT = 1, HINT_BIND_LABEL = 2, HINT_COL_LABEL = 0, HINT_PROBE_EXACT = 0 };
    if (!db || !label || !label[0]) {
        return NULL;
    }
    static const char *const probes[] = {
        "SELECT label FROM nodes WHERE project = ?1 AND label = ?2 LIMIT 1",
        "SELECT label FROM nodes WHERE project = ?1 AND label = ?2 COLLATE NOCASE LIMIT 1",
    };
    char found[CBM_SZ_256] = "";
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]) && !found[0]; i++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, probes[i], BM25_SQL_AUTO_LEN, &st, NULL) != SQLITE_OK) {
            return NULL;
        }
        sqlite3_bind_text(st, HINT_BIND_PROJECT, project, BM25_SQL_AUTO_LEN, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, HINT_BIND_LABEL, label, BM25_SQL_AUTO_LEN, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *stored = (const char *)sqlite3_column_text(st, HINT_COL_LABEL);
            snprintf(found, sizeof(found), "%s", stored ? stored : "");
        }
        sqlite3_finalize(st);
        if (found[0] && i == HINT_PROBE_EXACT) {
            return NULL;
        }
    }
    if (!found[0]) {
        return cbm_mem_strdup(CBM_MEM_CLASS_OTHER,
                              "no node in this project carries this label; search_graph "
                              "without a label shows the labels this index holds");
    }
    char hint[CBM_SZ_512];
    snprintf(hint, sizeof(hint),
             "no node carries this label as spelled; labels are case-sensitive -- retry with "
             "label=\"%s\"",
             found);
    return cbm_mem_strdup(CBM_MEM_CLASS_OTHER, hint);
}

static char *bm25_file_pattern_like(const char *file_pattern) {
    if (!file_pattern) {
        return NULL;
    }
    char *like = cbm_glob_to_like(file_pattern);
    if (like && !strchr(file_pattern, '*') && !strchr(file_pattern, '?')) {
        size_t len = strlen(like);
        char *contains = malloc(len + MCP_SEPARATOR + SKIP_ONE);
        if (contains) {
            contains[0] = '%';
            memcpy(contains + SKIP_ONE, like, len);
            contains[len + SKIP_ONE] = '%';
            contains[len + MCP_SEPARATOR] = '\0';
            free(like);
            like = contains;
        }
    }
    return like;
}

typedef struct {
    char *qualified_name;
    char *label;
    char *file_path;
    int start_line;
    int end_line;
    double rank;
} bm25_output_row_t;

static void bm25_output_rows_free(bm25_output_row_t *rows, int count) {
    if (!rows) {
        return;
    }
    for (int i = 0; i < count; i++) {
        free(rows[i].qualified_name);
        free(rows[i].label);
        free(rows[i].file_path);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, rows);
}

static void bm25_lines_str(char *out, size_t size, int start, int end) {
    if (start > 0) {
        snprintf(out, size, "%d-%d", start, end > start ? end : start);
    } else {
        out[0] = '\0';
    }
}

static void bm25_emit_metadata_tree(cbm_sb_t *sb, int total, int offset, int returned,
                                    bool candidate_window_saturated, bool budget_hit,
                                    bool floor_exceeded, size_t max_output_bytes,
                                    const char *zero_hint) {
    bool has_more = total > offset + returned;
    cbm_tree_scalar_int(sb, "total", total);
    cbm_tree_scalar_str(sb, "total_relation", candidate_window_saturated ? "gte" : "eq");
    if (candidate_window_saturated) {
        cbm_tree_scalar_bool(sb, "candidate_window_saturated", true);
    }
    cbm_tree_scalar_str(sb, "search_mode", "bm25");
    cbm_tree_scalar_int(sb, "returned", returned);
    cbm_tree_scalar_bool(sb, "has_more", has_more);
    if (has_more && returned > 0) {
        cbm_tree_scalar_int(sb, "next_offset", offset + returned);
    } else if (has_more) {
        cbm_tree_scalar_bool(sb, "continuation_requires_higher_budget", true);
    }
    bool truncated = has_more || candidate_window_saturated || budget_hit;
    cbm_tree_scalar_bool(sb, "truncated", truncated);
    if (truncated) {
        const char *reason = budget_hit ? "output_budget"
                             : has_more ? "page_limit"
                                        : "candidate_window";
        cbm_tree_scalar_str(sb, "truncation_reason", reason);
    }
    if (budget_hit) {
        cbm_tree_scalar_int(sb, "max_output_bytes", (long long)max_output_bytes);
    }
    if (floor_exceeded) {
        cbm_tree_scalar_bool(sb, "output_budget_floor_exceeded", true);
        cbm_tree_scalar_str(sb, "hint",
                            "first identity row exceeds max_output_bytes; raise "
                            "max_output_tokens");
    } else if (zero_hint) {
        cbm_tree_scalar_str(sb, "hint", zero_hint);
    }
}

static void bm25_emit_metadata_json(yyjson_mut_doc *doc, yyjson_mut_val *root, int total,
                                    int offset, int returned, bool candidate_window_saturated,
                                    bool budget_hit, bool floor_exceeded, size_t max_output_bytes,
                                    const char *zero_hint) {
    bool has_more = total > offset + returned;
    yyjson_mut_obj_add_int(doc, root, "total", total);
    yyjson_mut_obj_add_str(doc, root, "total_relation", candidate_window_saturated ? "gte" : "eq");
    if (candidate_window_saturated) {
        yyjson_mut_obj_add_bool(doc, root, "candidate_window_saturated", true);
    }
    yyjson_mut_obj_add_str(doc, root, "search_mode", "bm25");
    yyjson_mut_obj_add_int(doc, root, "returned", returned);
    yyjson_mut_obj_add_int(doc, root, "count", returned);
    yyjson_mut_obj_add_bool(doc, root, "has_more", has_more);
    if (has_more && returned > 0) {
        yyjson_mut_obj_add_int(doc, root, "next_offset", offset + returned);
    } else if (has_more) {
        yyjson_mut_obj_add_bool(doc, root, "continuation_requires_higher_budget", true);
    }
    bool truncated = has_more || candidate_window_saturated || budget_hit;
    yyjson_mut_obj_add_bool(doc, root, "truncated", truncated);
    if (truncated) {
        const char *reason = budget_hit ? "output_budget"
                             : has_more ? "page_limit"
                                        : "candidate_window";
        yyjson_mut_obj_add_str(doc, root, "truncation_reason", reason);
    }
    if (budget_hit) {
        yyjson_mut_obj_add_uint(doc, root, "max_output_bytes", max_output_bytes);
    }
    if (floor_exceeded) {
        yyjson_mut_obj_add_bool(doc, root, "output_budget_floor_exceeded", true);
        yyjson_mut_obj_add_str(doc, root, "hint",
                               "first identity row exceeds max_output_bytes; raise "
                               "max_output_tokens");
    } else if (zero_hint) {
        yyjson_mut_obj_add_strcpy(doc, root, "hint", zero_hint);
    }
}

static char *bm25_render(const bm25_output_row_t *rows, int returned, int total, int offset,
                         bool candidate_window_saturated, bool tree_format, bool budget_hit,
                         bool floor_exceeded, size_t max_output_bytes, const char *zero_hint) {
    if (tree_format) {
        cbm_sb_t sb;
        cbm_sb_init(&sb);
        static const char *const cols[] = {"qn", "label", "file", "lines", "rank"};
        cbm_tree_table_header(&sb, "results", returned, cols, 5);
        for (int i = 0; i < returned; i++) {
            char lines[CBM_SZ_32];
            bm25_lines_str(lines, sizeof(lines), rows[i].start_line, rows[i].end_line);
            cbm_tree_row_begin(&sb);
            cbm_tree_cell_str(&sb, rows[i].qualified_name, true);
            cbm_tree_cell_str(&sb, rows[i].label, false);
            cbm_tree_cell_str(&sb, rows[i].file_path, false);
            cbm_tree_cell_str(&sb, lines, false);
            cbm_tree_cell_real(&sb, rows[i].rank, false);
            cbm_tree_row_end(&sb);
        }
        bm25_emit_metadata_tree(&sb, total, offset, returned, candidate_window_saturated,
                                budget_hit, floor_exceeded, max_output_bytes, zero_hint);
        return cbm_sb_finish(&sb);
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *cols = yyjson_mut_arr(doc);
    static const char *const col_names[] = {"qn", "label", "file", "lines", "rank"};
    for (size_t i = 0; i < sizeof(col_names) / sizeof(col_names[0]); i++) {
        yyjson_mut_arr_add_str(doc, cols, col_names[i]);
    }
    yyjson_mut_obj_add_val(doc, root, "cols", cols);
    yyjson_mut_val *result_rows = yyjson_mut_arr(doc);
    for (int i = 0; i < returned; i++) {
        char lines[CBM_SZ_32];
        bm25_lines_str(lines, sizeof(lines), rows[i].start_line, rows[i].end_line);
        yyjson_mut_val *row = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_strcpy(doc, row, rows[i].qualified_name);
        yyjson_mut_arr_add_strcpy(doc, row, rows[i].label);
        yyjson_mut_arr_add_strcpy(doc, row, rows[i].file_path);
        yyjson_mut_arr_add_strcpy(doc, row, lines);
        yyjson_mut_arr_add_real(doc, row, rows[i].rank);
        yyjson_mut_arr_add_val(result_rows, row);
    }
    yyjson_mut_obj_add_val(doc, root, "rows", result_rows);
    bm25_emit_metadata_json(doc, root, total, offset, returned, candidate_window_saturated,
                            budget_hit, floor_exceeded, max_output_bytes, zero_hint);
    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    return json;
}

/* The MATCH expression and the filters the ranked and the count query share.
 * One binder for both keeps them on identical parameters. */
typedef struct {
    const char *fts_query;
    const char *project;
    const char *file_like;
    const char *label;
    double label_weight;
} bm25_filters_t;

static void bm25_bind_opt_text(sqlite3_stmt *st, int idx, const char *value) {
    if (value && value[0]) {
        sqlite3_bind_text(st, idx, value, BM25_SQL_AUTO_LEN, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(st, idx);
    }
}

static void bm25_bind_filters(sqlite3_stmt *st, const bm25_filters_t *f) {
    sqlite3_bind_text(st, BM25_BIND_QUERY, f->fts_query, BM25_SQL_AUTO_LEN, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, BM25_BIND_PROJECT, f->project, BM25_SQL_AUTO_LEN, SQLITE_TRANSIENT);
    bm25_bind_opt_text(st, BM25_BIND_FILE, f->file_like);
    bm25_bind_opt_text(st, BM25_BIND_LABEL, f->label);
    sqlite3_bind_double(st, BM25_BIND_LABEL_WEIGHT, f->label_weight);
}

/* The top-candidate window is a performance ceiling, not an exact-total
 * boundary. Probe one candidate beyond it so a broad query never presents a
 * window-local count as the complete match count. The probe shares the
 * label-scoped MATCH but is otherwise global to the FTS table; saturation is
 * therefore conservatively reported even when later project/path filters
 * might discard the hidden candidates. */
static bool bm25_window_saturated(sqlite3 *db, const char *fts_query) {
    enum { PROBE_BIND_OFFSET = 2 };
    const char *probe_sql = "SELECT rowid FROM nodes_fts WHERE nodes_fts MATCH ?1 "
                            "ORDER BY bm25(nodes_fts), rowid LIMIT 1 OFFSET ?2";
    sqlite3_stmt *probe = NULL;
    if (sqlite3_prepare_v2(db, probe_sql, BM25_SQL_AUTO_LEN, &probe, NULL) != SQLITE_OK) {
        return true;
    }
    sqlite3_bind_text(probe, BM25_BIND_QUERY, fts_query, BM25_SQL_AUTO_LEN, SQLITE_TRANSIENT);
    sqlite3_bind_int(probe, PROBE_BIND_OFFSET, BM25_INNER_LIMIT);
    bool saturated = sqlite3_step(probe) != SQLITE_DONE;
    sqlite3_finalize(probe);
    return saturated;
}

/* Count the candidates that pass the filters among the top `inner_limit`
 * (BM25_INNER_ALL: among all of them), with the ranked query's subquery shape
 * so FTS5 drives the scan here too. */
static int bm25_count_candidates(sqlite3 *db, const bm25_filters_t *f, int inner_limit) {
    const char *count_sql = "SELECT COUNT(*) FROM ("
                            "    SELECT fts.rowid FROM ("
                            "        SELECT rowid FROM nodes_fts WHERE nodes_fts MATCH ?1"
                            "        ORDER BY " BM25_WEIGHTS " LIMIT ?3"
                            "    ) fts "
                            "    JOIN nodes n ON n.id = fts.rowid "
                            "    WHERE n.project = ?2 "
                            /* MIRRORS the ranked query's filter verbatim — same weights, same
                             * label exclusions. Changing one alone reports a total that does
                             * not describe the rows returned. */
                            "      AND " BM25_UNLABELLED_EXCLUSION " "
                            "      AND (?6 IS NULL OR n.file_path LIKE ?6)"
                            "      AND (?7 IS NULL OR n.label = ?7)"
                            ")";
    int total = 0;
    sqlite3_stmt *cs = NULL;
    if (sqlite3_prepare_v2(db, count_sql, BM25_SQL_AUTO_LEN, &cs, NULL) != SQLITE_OK) {
        return 0;
    }
    bm25_bind_filters(cs, f);
    sqlite3_bind_int(cs, BM25_BIND_LIMIT, inner_limit);
    if (sqlite3_step(cs) == SQLITE_ROW) {
        total = sqlite3_column_int(cs, 0);
    }
    sqlite3_finalize(cs);
    return total;
}

/* Run the BM25 full-text search path and return the JSON result string.
 * Returns NULL if FTS5 is unavailable or the query produced no usable tokens,
 * in which case the caller falls back to the regex-based search path. */
static char *bm25_search(cbm_store_t *store, const char *project, const char *query,
                         const char *file_pattern, const char *label, int limit, int offset,
                         bool tree_format, size_t max_output_bytes) {
    sqlite3 *db = cbm_store_get_db(store);
    if (!db) {
        return NULL;
    }
    char fts_tokens[BM25_QUERY_BUF];
    int tok_count = bm25_build_match(query, fts_tokens, sizeof(fts_tokens));
    if (tok_count == 0) {
        return NULL;
    }
    /* One MATCH string for the ranked query, the count and the saturation
     * probe, so all three describe the same label-scoped window. */
    char fts_query[BM25_MATCH_BUF];
    double label_weight =
        bm25_scope_match_to_label(fts_tokens, label, fts_query, sizeof(fts_query));
    char *file_like = bm25_file_pattern_like(file_pattern);

    /* BM25 ranked query using a two-step approach to enable FTS5 early termination.
     *
     * Flat queries of the form:
     *   SELECT ... FROM nodes_fts JOIN nodes WHERE MATCH ? AND n.project=? ORDER BY rank LIMIT N
     * block FTS5's WAND/MaxScore early-exit because the outer JOIN+WHERE conditions
     * are invisible to the FTS5 planner — it must score every matching document before
     * the project/label filter can discard any of them.  On a large codebase with 100K+
     * matches, this causes multi-minute queries.
     *
     * The fix: let FTS5 drive the inner subquery alone.  SQLite CAN early-terminate
     *   SELECT rowid, bm25(nodes_fts,...) FROM nodes_fts WHERE MATCH ? ORDER BY bm25() LIMIT N
     * because no outer predicate blocks it.  We fetch BM25_INNER_LIMIT top candidates
     * from the FTS5 index, then join/filter/boost only those rows.  bm25() returns a
     * NEGATIVE score (lower = more relevant). */
    /* Exact-name tier (2026-09-16 probe): a definition whose NAME is the query
     * outranks every partial hit. BM25 term frequency otherwise rewards a long
     * test-method name that repeats the token — `table references table with
     * same name` — over the `Table` class itself, and the label tiers below
     * then push the class's own methods above it (Method 10 > Class 5). The
     * definition the reader asked for by name comes first; case-insensitive
     * exact spelling comes next; everything else keeps its BM25 order. */
    const char *sql =
        "SELECT n.id, n.label, n.name, n.qualified_name, n.file_path, n.start_line, n.end_line, "
        "       (fts.base_rank "
        "        - CASE WHEN n.name = ?8 THEN 30.0 "
        "               WHEN lower(n.name) = lower(?8) THEN 20.0 ELSE 0.0 END "
        "        - CASE WHEN n.label IN ('Function','Method') THEN 10.0 "
        "               WHEN n.label IN (" CBM_SQL_TYPE_LIKE_LABELS ") THEN 5.0 "
        "               ELSE 0.0 END) AS rank "
        "FROM ("
        "    SELECT rowid, " BM25_WEIGHTS " AS base_rank"
        "    FROM nodes_fts WHERE nodes_fts MATCH ?1"
        "    ORDER BY base_rank, rowid LIMIT ?5"
        ") fts "
        "JOIN nodes n ON n.id = fts.rowid "
        "WHERE n.project = ?2 "
        "  AND " BM25_UNLABELLED_EXCLUSION " "
        "  AND (?6 IS NULL OR n.file_path LIKE ?6) "
        /* The caller's label filter applies in query mode exactly as it does
         * in the structural mode (2026-09-16 probe: `label=Class` was ignored
         * here and five Methods came back). MIRRORED in the count query. */
        "  AND (?7 IS NULL OR n.label = ?7) "
        /* rank ties are common (boosted floats) — the id tie-break makes
         * offset pages contractually stable across calls. */
        "ORDER BY rank, n.id "
        "LIMIT ?3 OFFSET ?4";

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, BM25_SQL_AUTO_LEN, &stmt, NULL) != SQLITE_OK) {
        free(file_like);
        return NULL;
    }
    const bm25_filters_t filters = {.fts_query = fts_query,
                                    .project = project,
                                    .file_like = file_like,
                                    .label = label,
                                    .label_weight = label_weight};
    bm25_bind_filters(stmt, &filters);
    sqlite3_bind_int(stmt, BM25_BIND_LIMIT, limit > 0 ? limit : BM25_DEFAULT_LIMIT);
    sqlite3_bind_int(stmt, BM25_BIND_OFFSET, offset > 0 ? offset : 0);
    sqlite3_bind_text(stmt, BM25_BIND_EXACT, query, BM25_SQL_AUTO_LEN, SQLITE_TRANSIENT);

    /* file_pattern cannot be put into the MATCH the way the label is, so it
     * filters AFTER the candidate window. When more candidates exist beyond it,
     * a narrow filter can find none of its rows in
     * the top BM25_INNER_LIMIT and the search answered 0 rows although
     * matching nodes exist. A saturated window under such a filter -- or one
     * that held no row passing the filters at all -- is therefore ranked over
     * every candidate instead: the FTS-first subquery plan stays, the extra
     * work is linear in the token's match count (the saturation probe already
     * orders every match), and the total becomes exact. The decision depends
     * only on the query, never on the page, so offset pages stay consistent.
     * Unfiltered and label-only queries that find rows keep the window. */
    bool saturated = bm25_window_saturated(db, fts_query);
    int inner_limit = saturated && file_like ? BM25_INNER_ALL : BM25_INNER_LIMIT;
    int total = bm25_count_candidates(db, &filters, inner_limit);
    if (saturated && total == 0 && inner_limit != BM25_INNER_ALL) {
        inner_limit = BM25_INNER_ALL;
        total = bm25_count_candidates(db, &filters, inner_limit);
    }
    bool candidate_window_saturated = saturated && inner_limit != BM25_INNER_ALL;
    sqlite3_bind_int(stmt, BM25_BIND_INNER, inner_limit);

    int row_cap = limit > 0 ? limit : BM25_DEFAULT_LIMIT;
    bm25_output_row_t *rows =
        (bm25_output_row_t *)cbm_calloc(CBM_MEM_CLASS_OTHER, (size_t)row_cap * sizeof(*rows));
    int row_count = 0;
    while (rows && row_count < row_cap && sqlite3_step(stmt) == SQLITE_ROW) {
        const char *qn = (const char *)sqlite3_column_text(stmt, BM25_COL_QN);
        const char *row_label = (const char *)sqlite3_column_text(stmt, BM25_COL_LABEL);
        const char *file = (const char *)sqlite3_column_text(stmt, BM25_COL_FILE);
        rows[row_count].qualified_name = heap_strdup(qn ? qn : "");
        rows[row_count].label = heap_strdup(row_label ? row_label : "");
        rows[row_count].file_path = heap_strdup(file ? file : "");
        rows[row_count].start_line = sqlite3_column_int(stmt, BM25_COL_START);
        rows[row_count].end_line = sqlite3_column_int(stmt, BM25_COL_END);
        rows[row_count].rank = sqlite3_column_double(stmt, BM25_COL_RANK);
        row_count++;
    }
    sqlite3_finalize(stmt);
    free(file_like);

    if (!rows) {
        return heap_strdup("out of memory");
    }
    /* Never a silent zero for a label the index spells differently. */
    char *zero_hint = total == 0 ? bm25_label_zero_hint(db, project, label) : NULL;

    int returned = row_count;
    bool budget_hit = false;
    char *payload = NULL;
    for (;;) {
        payload = bm25_render(rows, returned, total, offset, candidate_window_saturated,
                              tree_format, budget_hit, false, max_output_bytes, zero_hint);
        if (!payload || strlen(payload) <= max_output_bytes || returned == 0) {
            break;
        }
        free(payload);
        payload = NULL;
        budget_hit = true;
        returned--;
    }

    if (!payload || strlen(payload) > max_output_bytes || (row_count > 0 && returned == 0)) {
        free(payload);
        payload = bm25_render(rows, 0, total, offset, candidate_window_saturated, tree_format, true,
                              row_count > 0, max_output_bytes, zero_hint);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, zero_hint);
    bm25_output_rows_free(rows, row_count);
    return payload;
}

/* ── Tree output for search_graph ───────────────────────────────────
 * Default response encoding chooses the smaller complete direct/grouped tree
 * (compact_out.h). format:"json" keeps a stable grouped model;
 * include_connected adds a `connected` column in both encodings. */

enum { SG_MAX_EXTRA_FIELDS = 12 };

/* Core row columns every search result already carries. Requesting one as an
 * extra `fields` entry used to emit a silent empty column (core values are
 * node columns, never in the properties JSON) — field-eval agents burned a
 * round-trip on exactly that. Drop them and teach instead. */
static bool sg_field_is_core(const char *f) {
    return strcmp(f, "qn") == 0 || strcmp(f, "qualified_name") == 0 || strcmp(f, "name") == 0 ||
           strcmp(f, "label") == 0 || strcmp(f, "file") == 0 || strcmp(f, "file_path") == 0 ||
           strcmp(f, "path") == 0 || strcmp(f, "lines") == 0 || strcmp(f, "in") == 0 ||
           strcmp(f, "out") == 0;
}

/* Parse the `fields` argument (array of property names) into out[] as
 * pointers owned by the returned doc (caller frees the doc after emission).
 * Core-column requests are dropped and reported via *core_requested so the emitter can hint. */
static int sg_parse_fields(const char *args, const char *out[], int max_out, yyjson_doc **out_owner,
                           bool *core_requested) {
    *out_owner = NULL;
    if (core_requested) {
        *core_requested = false;
    }
    yyjson_doc *args_doc = yyjson_read(args, strlen(args), 0);
    yyjson_val *args_root = args_doc ? yyjson_doc_get_root(args_doc) : NULL;
    yyjson_val *fv = args_root ? yyjson_obj_get(args_root, "fields") : NULL;
    if (!fv || !yyjson_is_arr(fv)) {
        if (args_doc) {
            yyjson_doc_free(args_doc);
        }
        return 0;
    }
    int n = 0;
    size_t idx = 0;
    size_t max = 0;
    yyjson_val *item;
    yyjson_arr_foreach(fv, idx, max, item) {
        const char *s = yyjson_get_str(item);
        if (!s || !s[0]) {
            continue;
        }
        if (sg_field_is_core(s)) {
            if (core_requested) {
                *core_requested = true;
            }
            continue;
        }
        if (n < max_out) {
            out[n++] = s;
        }
    }
    if (n == 0) {
        yyjson_doc_free(args_doc);
        return 0;
    }
    *out_owner = args_doc;
    return n;
}

/* Append a property as one compact-output cell. Compound values stay one
 * column by using their compact JSON representation; the cell emitter quotes
 * and escapes that representation as needed. */
static void sg_toon_property_cell(cbm_sb_t *sb, yyjson_val *v) {
    if (v && yyjson_is_str(v)) {
        cbm_tree_cell_str(sb, yyjson_get_str(v), false);
    } else if (v && yyjson_is_bool(v)) {
        cbm_tree_cell_bool(sb, yyjson_get_bool(v), false);
    } else if (v && yyjson_is_int(v)) {
        cbm_tree_cell_int(sb, yyjson_get_int(v), false);
    } else if (v && yyjson_is_real(v)) {
        cbm_tree_cell_real(sb, yyjson_get_real(v), false);
    } else if (v && !yyjson_is_null(v)) {
        char *json = yyjson_val_write(v, 0, NULL);
        cbm_tree_cell_str(sb, json ? json : "", false);
        free(json);
    } else {
        cbm_tree_cell_str(sb, "", false);
    }
}

/* "start-end" line range, or empty when the node carries no line info. */
static void sg_lines_str(char *out, size_t sz, int start, int end) {
    if (start > 0) {
        snprintf(out, sz, "%d-%d", start, end > start ? end : start);
    } else {
        out[0] = '\0';
    }
}

/* ── Tree format ────────────────────────────────────────────────────
 * Prefix-factored, file-grouped output: the shared (qn-prefix, file) pair is
 * printed ONCE per group, rows beneath carry only the short name + data
 * cells. The reconstruction rule accounts for dotless qualified names and is
 * stated once in the header so agents can copy exact join keys into follow-up
 * calls. Research basis: HDT front-coding (prefix factoring), LocAgent tree
 * ablation (tree > flat/DOT for LLM comprehension), Lost-in-Distance
 * (related rows adjacent — grouping by module does exactly that). */

/* qn-prefix = qualified_name minus its last '.'-segment. Returns length.
 * The segment is found in the base QN: a callable identity suffix (#2061)
 * stays on the row's short name, so prefix + "." + name still rebuilds it. */
static size_t sg_qn_prefix_len(const char *qn, const char *name) {
    size_t last = 0;
    size_t base_len = cbm_qn_callable_base_len_named(qn, name);
    for (size_t i = 0; i < base_len; i++) {
        if (qn[i] == '.') {
            last = i;
        }
    }
    return last;
}

typedef struct {
    int returned;
    int fields_returned;
    bool connected_returned;
    bool core_hint_returned;
    bool budget_hit;
    bool floor_exceeded;
} sg_render_plan_t;

static bool sg_page_has_more(int total, int offset, int returned) {
    return (long long)total > (long long)offset + returned;
}

static void sg_emit_paging_tree(cbm_sb_t *sb, int total, int offset, const sg_render_plan_t *plan,
                                int requested_fields, bool connected_requested,
                                size_t max_output_bytes) {
    bool has_more = sg_page_has_more(total, offset, plan->returned);
    cbm_tree_scalar_int(sb, "total", total);
    cbm_tree_scalar_int(sb, "returned", plan->returned);
    cbm_tree_scalar_bool(sb, "has_more", has_more);
    if (has_more && plan->returned > 0) {
        cbm_tree_scalar_int(sb, "next_offset", offset + plan->returned);
    } else if (has_more) {
        cbm_tree_scalar_bool(sb, "continuation_requires_higher_budget", true);
    }
    bool truncated = has_more || plan->budget_hit;
    cbm_tree_scalar_bool(sb, "truncated", truncated);
    if (truncated) {
        cbm_tree_scalar_str(sb, "truncation_reason",
                            plan->budget_hit ? "output_budget" : "page_limit");
    }
    if (plan->budget_hit) {
        cbm_tree_scalar_int(sb, "max_output_bytes", (long long)max_output_bytes);
    }
    if (requested_fields > plan->fields_returned) {
        cbm_tree_scalar_int(sb, "fields_omitted", requested_fields - plan->fields_returned);
    }
    if (connected_requested && !plan->connected_returned) {
        cbm_tree_scalar_bool(sb, "connected_omitted", true);
    }
    if (plan->floor_exceeded) {
        cbm_tree_scalar_bool(sb, "output_budget_floor_exceeded", true);
        cbm_tree_scalar_str(sb, "hint",
                            "first identity row exceeds max_output_bytes; raise "
                            "max_output_tokens");
    }
}

static void sg_emit_paging_json(yyjson_mut_doc *doc, yyjson_mut_val *root, int total, int offset,
                                const sg_render_plan_t *plan, int requested_fields,
                                bool connected_requested, size_t max_output_bytes) {
    bool has_more = sg_page_has_more(total, offset, plan->returned);
    yyjson_mut_obj_add_int(doc, root, "total", total);
    yyjson_mut_obj_add_int(doc, root, "returned", plan->returned);
    yyjson_mut_obj_add_int(doc, root, "count", plan->returned);
    yyjson_mut_obj_add_bool(doc, root, "has_more", has_more);
    if (has_more && plan->returned > 0) {
        yyjson_mut_obj_add_int(doc, root, "next_offset", offset + plan->returned);
    } else if (has_more) {
        yyjson_mut_obj_add_bool(doc, root, "continuation_requires_higher_budget", true);
    }
    bool truncated = has_more || plan->budget_hit;
    yyjson_mut_obj_add_bool(doc, root, "truncated", truncated);
    if (truncated) {
        yyjson_mut_obj_add_str(doc, root, "truncation_reason",
                               plan->budget_hit ? "output_budget" : "page_limit");
    }
    if (plan->budget_hit) {
        yyjson_mut_obj_add_uint(doc, root, "max_output_bytes", max_output_bytes);
    }
    if (requested_fields > plan->fields_returned) {
        yyjson_mut_obj_add_int(doc, root, "fields_omitted",
                               requested_fields - plan->fields_returned);
    }
    if (connected_requested && !plan->connected_returned) {
        yyjson_mut_obj_add_bool(doc, root, "connected_omitted", true);
    }
    if (plan->floor_exceeded) {
        yyjson_mut_obj_add_bool(doc, root, "output_budget_floor_exceeded", true);
        yyjson_mut_obj_add_str(doc, root, "hint",
                               "first identity row exceeds max_output_bytes; raise "
                               "max_output_tokens");
    }
}

static void emit_search_results_ids_tree(cbm_sb_t *sb, const cbm_search_output_t *out,
                                         int returned) {
    static const char *const id_cols[] = {"qn"};
    cbm_tree_table_header(sb, "results", returned, id_cols, 1);
    for (int i = 0; i < returned; i++) {
        cbm_tree_row_begin(sb);
        cbm_tree_cell_str(sb, out->results[i].node.qualified_name, true);
        cbm_tree_row_end(sb);
    }
}

static void emit_search_results_ids_json(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                         const cbm_search_output_t *out, int returned) {
    yyjson_mut_val *cols = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_str(doc, cols, "qn");
    yyjson_mut_obj_add_val(doc, root, "cols", cols);
    yyjson_mut_val *rows = yyjson_mut_arr(doc);
    for (int i = 0; i < returned; i++) {
        yyjson_mut_val *row = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_strcpy(
            doc, row,
            out->results[i].node.qualified_name ? out->results[i].node.qualified_name : "");
        yyjson_mut_arr_add_val(rows, row);
    }
    yyjson_mut_obj_add_val(doc, root, "rows", rows);
}

static void emit_search_results_grouped_tree(cbm_sb_t *sb, const cbm_search_output_t *out,
                                             const char *const *fields, int nfields,
                                             cbm_store_t *store, const char *relationship,
                                             bool include_connected, int returned) {
    cbm_sb_append(sb, "results: ");
    char count_buf[CBM_SZ_32];
    snprintf(count_buf, sizeof(count_buf), "%d", returned);
    cbm_sb_append(sb, count_buf);
    cbm_sb_append(sb, "  (rows: name label lines in out");
    for (int f = 0; f < nfields; f++) {
        cbm_sb_append(sb, " ");
        cbm_sb_append(sb, fields[f]);
    }
    if (include_connected) {
        cbm_sb_append(sb, " connected");
    }
    cbm_sb_append(sb, "; group prefix \"-\" means empty; "
                      "qn = prefix empty ? name : prefix + \".\" + name)\n");

    char *previous_prefix = NULL;
    char *previous_file = NULL;
    for (int i = 0; i < returned; i++) {
        const cbm_search_result_t *sr = &out->results[i];
        const char *qn = sr->node.qualified_name ? sr->node.qualified_name : "";
        const char *file = sr->node.file_path ? sr->node.file_path : "";
        size_t plen = sg_qn_prefix_len(qn, sr->node.name);
        bool same_group = previous_prefix && strlen(previous_prefix) == plen &&
                          memcmp(previous_prefix, qn, plen) == 0 && previous_file &&
                          strcmp(previous_file, file) == 0;
        if (!same_group) {
            free(previous_prefix);
            free(previous_file);
            previous_prefix = cbm_strndup(qn, plen);
            previous_file = heap_strdup(file);
            cbm_tree_cell_str(sb, previous_prefix ? previous_prefix : "", true);
            cbm_sb_append(sb, " (");
            cbm_tree_cell_str(sb, previous_file ? previous_file : "", true);
            cbm_sb_append(sb, "):\n");
        }
        const char *shortname = plen ? qn + plen + 1 : qn;
        char lines[CBM_SZ_32];
        sg_lines_str(lines, sizeof(lines), sr->node.start_line, sr->node.end_line);
        cbm_sb_append(sb, "  ");
        cbm_tree_cell_str(sb, shortname, true);
        cbm_tree_cell_str(sb, sr->node.label ? sr->node.label : "", false);
        cbm_tree_cell_str(sb, lines, false);
        cbm_tree_cell_int(sb, sr->in_degree, false);
        cbm_tree_cell_int(sb, sr->out_degree, false);
        /* Extra property columns (fields param). Routed through the shared
         * cell emitters so values with spaces (signatures, docstrings) are
         * QUOTED — a raw append would shift every following column. Missing
         * values emit as "-" (the emitter's empty-cell placeholder). */
        if (nfields > 0) {
            yyjson_doc *pd =
                (sr->node.properties_json && sr->node.properties_json[0])
                    ? yyjson_read(sr->node.properties_json, strlen(sr->node.properties_json), 0)
                    : NULL;
            yyjson_val *pr = pd ? yyjson_doc_get_root(pd) : NULL;
            for (int f = 0; f < nfields; f++) {
                yyjson_val *v = (pr && yyjson_is_obj(pr)) ? yyjson_obj_get(pr, fields[f]) : NULL;
                sg_toon_property_cell(sb, v);
            }
            if (pd) {
                yyjson_doc_free(pd);
            }
        }
        if (include_connected && sr->node.id > 0) {
            char *joined = enrich_connected_joined(store, sr->node.id, relationship);
            cbm_tree_cell_str(sb, joined ? joined : "", false); /* empty emits "-" */
            free(joined);
        }
        cbm_sb_append(sb, "\n");
    }
    free(previous_prefix);
    free(previous_file);
}

/* The grouped search shape is excellent when rows share a module/file, but its
 * reconstruction rule and group headers are pure overhead for a singleton or
 * a scatter of unrelated rows. The common, no-extra-fields path can be
 * represented as a regular table, so render both byte-for-byte and keep the
 * smaller lossless form. Extra property/connected columns retain the grouped
 * emitter because their cells are dynamically typed. */
static char *render_search_results_flat_tree(const cbm_search_output_t *out, int returned) {
    static const char *const cols[] = {"qn", "label", "file", "lines", "in", "out"};
    static const bool string_cols[] = {true, true, true, true, false, false};
    static const bool prefix_cols[] = {true, false, true, false, false, false};
    enum { COLS = 6, CELL_TEXTS = 3 };
    if (returned == 0) {
        cbm_sb_t empty;
        cbm_sb_init(&empty);
        cbm_tree_table_header(&empty, "results", 0, cols, COLS);
        return cbm_sb_finish(&empty);
    }
    if (returned < 0 || (size_t)returned > (size_t)-1 / (COLS * sizeof(char *)) ||
        (size_t)returned > (size_t)-1 / (CELL_TEXTS * CBM_SZ_32)) {
        return NULL;
    }
    const char **cells = calloc((size_t)returned * COLS, sizeof(*cells));
    char *text = calloc((size_t)returned * CELL_TEXTS, CBM_SZ_32);
    if (!cells || !text) {
        free(cells);
        free(text);
        return NULL;
    }
    for (int i = 0; i < returned; i++) {
        const cbm_search_result_t *sr = &out->results[i];
        char *lines = text + (size_t)(i * CELL_TEXTS) * CBM_SZ_32;
        char *in_degree = lines + CBM_SZ_32;
        char *out_degree = in_degree + CBM_SZ_32;
        sg_lines_str(lines, CBM_SZ_32, sr->node.start_line, sr->node.end_line);
        snprintf(in_degree, CBM_SZ_32, "%d", sr->in_degree);
        snprintf(out_degree, CBM_SZ_32, "%d", sr->out_degree);
        cells[(size_t)i * COLS] = sr->node.qualified_name ? sr->node.qualified_name : "";
        cells[(size_t)i * COLS + 1U] = sr->node.label ? sr->node.label : "";
        cells[(size_t)i * COLS + 2U] = sr->node.file_path ? sr->node.file_path : "";
        cells[(size_t)i * COLS + 3U] = lines;
        cells[(size_t)i * COLS + 4U] = in_degree;
        cells[(size_t)i * COLS + 5U] = out_degree;
    }
    cbm_sb_t flat;
    cbm_sb_init(&flat);
    cbm_tree_table_rows_profiled(&flat, "results", returned, cols, COLS, cells, string_cols,
                                 prefix_cols);
    char *rendered = cbm_sb_finish(&flat);
    free(cells);
    free(text);
    return rendered;
}

static void emit_search_results_tree(cbm_sb_t *sb, const cbm_search_output_t *out,
                                     const char *const *fields, int nfields, cbm_store_t *store,
                                     const char *relationship, bool include_connected,
                                     int returned) {
    cbm_sb_t grouped;
    cbm_sb_init(&grouped);
    emit_search_results_grouped_tree(&grouped, out, fields, nfields, store, relationship,
                                     include_connected, returned);
    char *grouped_text = cbm_sb_finish(&grouped);
    char *flat_text =
        nfields == 0 && !include_connected ? render_search_results_flat_tree(out, returned) : NULL;
    if (flat_text && (!grouped_text || strlen(flat_text) < strlen(grouped_text))) {
        cbm_sb_append(sb, flat_text);
    } else if (grouped_text) {
        cbm_sb_append(sb, grouped_text);
    }
    free(flat_text);
    free(grouped_text);
}

/* json-stringified tree: the SAME grouped model as the text tree, serialized
 * as JSON for agents that need structured parsing — groups with a shared
 * (qn_prefix, file) and column-ordered row ARRAYS (never per-row key
 * envelopes; that legacy shape was 84% key overhead). */
static void emit_search_results_tree_json(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                          const cbm_search_output_t *out, const char *const *fields,
                                          int nfields, cbm_store_t *store, const char *relationship,
                                          bool include_connected, int returned) {
    yyjson_mut_obj_add_str(doc, root, "qn_rule",
                           "qn = qn_prefix == \"\" ? name : qn_prefix + \".\" + name");
    yyjson_mut_val *cols = yyjson_mut_arr(doc);
    static const char *const col_names[] = {"name", "label", "lines", "in", "out"};
    for (size_t i = 0; i < sizeof(col_names) / sizeof(col_names[0]); i++) {
        yyjson_mut_arr_add_str(doc, cols, col_names[i]);
    }
    for (int f = 0; f < nfields; f++) {
        yyjson_mut_arr_add_strcpy(doc, cols, fields[f]);
    }
    if (include_connected) {
        yyjson_mut_arr_add_str(doc, cols, "connected");
    }
    yyjson_mut_obj_add_val(doc, root, "cols", cols);
    yyjson_mut_val *groups = yyjson_mut_arr(doc);
    yyjson_mut_val *cur = NULL;
    yyjson_mut_val *cur_rows = NULL;
    char *previous_prefix = NULL;
    char *previous_file = NULL;
    for (int i = 0; i < returned; i++) {
        const cbm_search_result_t *sr = &out->results[i];
        const char *qn = sr->node.qualified_name ? sr->node.qualified_name : "";
        const char *file = sr->node.file_path ? sr->node.file_path : "";
        size_t plen = sg_qn_prefix_len(qn, sr->node.name);
        bool same_group = previous_prefix && strlen(previous_prefix) == plen &&
                          memcmp(previous_prefix, qn, plen) == 0 && previous_file &&
                          strcmp(previous_file, file) == 0;
        if (!same_group) {
            free(previous_prefix);
            free(previous_file);
            previous_prefix = cbm_strndup(qn, plen);
            previous_file = heap_strdup(file);
            cur = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strncpy(doc, cur, "qn_prefix", qn, plen);
            yyjson_mut_obj_add_strcpy(doc, cur, "file", file);
            cur_rows = yyjson_mut_arr(doc);
            yyjson_mut_obj_add_val(doc, cur, "rows", cur_rows);
            yyjson_mut_arr_add_val(groups, cur);
        }
        char lines[CBM_SZ_32];
        sg_lines_str(lines, sizeof(lines), sr->node.start_line, sr->node.end_line);
        yyjson_mut_val *row = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_strcpy(doc, row, plen ? qn + plen + 1 : qn);
        yyjson_mut_arr_add_strcpy(doc, row, sr->node.label ? sr->node.label : "");
        yyjson_mut_arr_add_strcpy(doc, row, lines);
        yyjson_mut_arr_add_int(doc, row, sr->in_degree);
        yyjson_mut_arr_add_int(doc, row, sr->out_degree);
        if (nfields > 0) {
            yyjson_doc *pd =
                (sr->node.properties_json && sr->node.properties_json[0])
                    ? yyjson_read(sr->node.properties_json, strlen(sr->node.properties_json), 0)
                    : NULL;
            yyjson_val *pr = pd ? yyjson_doc_get_root(pd) : NULL;
            for (int f = 0; f < nfields; f++) {
                yyjson_val *v = (pr && yyjson_is_obj(pr)) ? yyjson_obj_get(pr, fields[f]) : NULL;
                yyjson_mut_val *copy =
                    (v && !yyjson_is_null(v)) ? yyjson_val_mut_copy(doc, v) : NULL;
                if (copy) {
                    yyjson_mut_arr_add_val(row, copy);
                } else {
                    yyjson_mut_arr_add_null(doc, row);
                }
            }
            if (pd) {
                yyjson_doc_free(pd);
            }
        }
        if (include_connected && sr->node.id > 0) {
            yyjson_mut_arr_add_val(row, enrich_connected(doc, store, sr->node.id, relationship));
        }
        yyjson_mut_arr_add_val(cur_rows, row);
    }
    free(previous_prefix);
    free(previous_file);
    yyjson_mut_obj_add_val(doc, root, "groups", groups);
}

static char *sg_render_payload(bool json_format, const cbm_search_output_t *out, int offset,
                               const char *const *fields, int requested_fields, cbm_store_t *store,
                               const char *relationship, bool connected_requested, bool detail_ids,
                               const char *diagnostic_hint, const sg_render_plan_t *plan,
                               size_t max_output_bytes) {
    if (!json_format) {
        cbm_sb_t sb;
        cbm_sb_init(&sb);
        if (detail_ids) {
            emit_search_results_ids_tree(&sb, out, plan->returned);
        } else {
            emit_search_results_tree(&sb, out, fields, plan->fields_returned, store, relationship,
                                     plan->connected_returned, plan->returned);
        }
        if (plan->core_hint_returned && diagnostic_hint) {
            cbm_tree_scalar_str(&sb, "hint", diagnostic_hint);
        }
        sg_emit_paging_tree(&sb, out->total, offset, plan, requested_fields, connected_requested,
                            max_output_bytes);
        return cbm_sb_finish(&sb);
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    if (detail_ids) {
        emit_search_results_ids_json(doc, root, out, plan->returned);
    } else {
        emit_search_results_tree_json(doc, root, out, fields, plan->fields_returned, store,
                                      relationship, plan->connected_returned, plan->returned);
    }
    if (plan->core_hint_returned && diagnostic_hint) {
        yyjson_mut_obj_add_strcpy(doc, root, "hint", diagnostic_hint);
    }
    sg_emit_paging_json(doc, root, out->total, offset, plan, requested_fields, connected_requested,
                        max_output_bytes);
    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    return json;
}

static char *sg_budget_floor(bool json_format, int total, int offset, size_t max_output_bytes) {
    sg_render_plan_t floor = {
        .returned = 0,
        .fields_returned = 0,
        .connected_returned = false,
        .core_hint_returned = false,
        .budget_hit = true,
        .floor_exceeded = true,
    };
    if (!json_format) {
        cbm_sb_t sb;
        cbm_sb_init(&sb);
        sg_emit_paging_tree(&sb, total, offset, &floor, 0, false, max_output_bytes);
        return cbm_sb_finish(&sb);
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    sg_emit_paging_json(doc, root, total, offset, &floor, 0, false, max_output_bytes);
    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    return json;
}

static char *search_stored_graph(cbm_mcp_server_t *srv, const char *args) {
    char *project = get_project_arg(args);
    cbm_store_t *store = resolve_store(srv, project);
    REQUIRE_STORE(store, project);

    char *not_indexed = verify_project_indexed(store, project);
    if (not_indexed) {
        free(project);
        return not_indexed;
    }

    /* Response encoding: the default tree chooses direct/grouped by serialized
     * size; format:"json" keeps the stable grouped model. The token argument
     * becomes a deterministic byte ceiling: tokenizers differ, bytes do not. */
    char *format_arg = cbm_mcp_get_string_arg(args, "format");
    bool json_format = format_arg && strcmp(format_arg, "json") == 0;
    free(format_arg);
    int limit = cbm_mcp_get_int_arg(args, "limit", CBM_DEFAULT_SEARCH_LIMIT);
    if (limit < 1) {
        limit = 1;
    } else if (limit > 500) {
        limit = 500;
    }
    int offset = cbm_mcp_get_int_arg(args, "offset", 0);
    if (offset < 0) {
        offset = 0;
    }
    int max_output_tokens = cbm_mcp_get_int_arg(args, "max_output_tokens", 3200);
    if (max_output_tokens < 128) {
        max_output_tokens = 128;
    } else if (max_output_tokens > 1000000) {
        max_output_tokens = 1000000;
    }
    size_t max_output_bytes =
        (size_t)max_output_tokens * (size_t)MCP_OUTPUT_BYTES_PER_TOKEN_ESTIMATE;

    /* BM25 path: if `query` is set, run FTS5 full-text search with ranking
     * and return early. If FTS5 is unavailable or the query is empty after
     * tokenization, fall through to the regex path. */
    char *query = cbm_mcp_get_string_arg(args, "query");
    if (query && query[0]) {
        char *q_file_pattern = cbm_mcp_get_string_arg(args, "file_pattern");
        char *q_label = cbm_mcp_get_string_arg(args, "label");
        char *bm25_json = bm25_search(store, project, query, q_file_pattern, q_label, limit, offset,
                                      !json_format, max_output_bytes);
        free(q_file_pattern);
        free(q_label);
        if (bm25_json) {
            free(query);
            free(project);
            char *result = cbm_mcp_text_result(bm25_json, false);
            free(bm25_json);
            return result;
        }
    }
    free(query);

    char *label = cbm_mcp_get_string_arg(args, "label");
    char *name_pattern = cbm_mcp_get_string_arg(args, "name_pattern");
    char *qn_pattern = cbm_mcp_get_string_arg(args, "qn_pattern");
    char *file_pattern = cbm_mcp_get_string_arg(args, "file_pattern");
    char *relationship = cbm_mcp_get_string_arg(args, "relationship");
    bool exclude_entry_points = cbm_mcp_get_bool_arg(args, "exclude_entry_points");
    bool include_connected = cbm_mcp_get_bool_arg(args, "include_connected");
    int min_degree = cbm_mcp_get_int_arg(args, "min_degree", CBM_NOT_FOUND);
    int max_degree = cbm_mcp_get_int_arg(args, "max_degree", CBM_NOT_FOUND);

    if (relationship && !validate_edge_type(relationship)) {
        free(project);
        free(label);
        free(name_pattern);
        free(qn_pattern);
        free(file_pattern);
        free(relationship);
        return cbm_mcp_text_result("relationship must be uppercase letters and underscores", true);
    }

    cbm_search_params_t params = {
        .project = project,
        .label = label,
        .name_pattern = name_pattern,
        .qn_pattern = qn_pattern,
        .file_pattern = file_pattern,
        .relationship = relationship,
        .exclude_entry_points = exclude_entry_points,
        .limit = limit,
        .offset = offset,
        .min_degree = min_degree,
        .max_degree = max_degree,
    };
    const char *fields[SG_MAX_EXTRA_FIELDS];
    yyjson_doc *fields_owner = NULL;
    bool core_fields_requested = false;
    int nfields =
        sg_parse_fields(args, fields, SG_MAX_EXTRA_FIELDS, &fields_owner, &core_fields_requested);
    char *detail_arg = cbm_mcp_get_string_arg(args, "detail");
    bool detail_ids = detail_arg && strcmp(detail_arg, "ids") == 0;
    free(detail_arg);

    bool has_filters = label || name_pattern || qn_pattern || file_pattern || relationship ||
                       exclude_entry_points || min_degree != CBM_NOT_FOUND ||
                       max_degree != CBM_NOT_FOUND;
    cbm_search_output_t out = {0};
    char search_error[CBM_SZ_512] = "";
    if (cbm_store_search(store, &params, &out) != CBM_STORE_OK) {
        /* A refused or invalid regex aborts the row scan inside SQLite; the
         * store's reason is the caller's only hint about the pattern. */
        snprintf(search_error, sizeof(search_error), "search_graph: %s", cbm_store_error(store));
    }

    const char *diagnostic_hint = NULL;
    if (out.total == 0) {
        if (file_pattern && strpbrk(file_pattern, "^$|()")) {
            /* file_pattern is a glob; regex metacharacters match literally. */
            diagnostic_hint = "No results; file_pattern is a glob (* ? **), not a regex, so ^ $ | "
                              "( ) are literal characters (e.g. src/ui/* instead of ^src/ui/).";
        } else if (has_filters) {
            diagnostic_hint =
                "No results match the current filters; broaden or remove filters and retry.";
        }
    } else if (core_fields_requested) {
        diagnostic_hint = "Core qn/name/label/file/lines fields are already present.";
    }

    int requested_fields = detail_ids ? 0 : nfields;
    sg_render_plan_t plan = {
        .returned = out.count,
        .fields_returned = requested_fields,
        .connected_returned = !detail_ids && include_connected,
        .core_hint_returned = diagnostic_hint != NULL,
        .budget_hit = false,
        .floor_exceeded = false,
    };

    char *payload = NULL;
    for (;;) {
        payload = sg_render_payload(json_format, &out, offset, fields, requested_fields, store,
                                    relationship, !detail_ids && include_connected, detail_ids,
                                    diagnostic_hint, &plan, max_output_bytes);
        if (!payload || strlen(payload) <= max_output_bytes) {
            break;
        }
        free(payload);
        payload = NULL;
        plan.budget_hit = true;

        /* Preserve core graph answers in their stable ranked/name order.
         * Diagnostics and opt-in enrichment yield first, then whole lower-
         * ranked rows. No identifier, path, or field value is byte-sliced. */
        if (plan.core_hint_returned) {
            plan.core_hint_returned = false;
        } else if (plan.connected_returned) {
            plan.connected_returned = false;
        } else if (plan.fields_returned > 0) {
            plan.fields_returned--;
        } else if (plan.returned > 0) {
            plan.returned--;
        } else {
            break;
        }
    }

    if (!payload || strlen(payload) > max_output_bytes ||
        (out.count > 0 && plan.budget_hit && plan.returned == 0)) {
        free(payload);
        payload = sg_budget_floor(json_format, out.total, offset, max_output_bytes);
    }

    if (fields_owner) {
        yyjson_doc_free(fields_owner);
    }
    cbm_store_search_free(&out);
    free(project);
    free(label);
    free(name_pattern);
    free(qn_pattern);
    free(file_pattern);
    free(relationship);

    char *result = search_error[0]
                       ? cbm_mcp_text_result(search_error, true)
                       : cbm_mcp_text_result(payload ? payload : "out of memory", payload == NULL);
    free(payload);
    return result;
}

static cbm_code_request_t code_request(cbm_mcp_server_t *srv, const char *project,
                                       const char *args);

enum { STORE_GENERATION_CAP = 96 };

/* Indexing-coverage report (#963), attached to index_status: the best-effort
 * signal from the separate index_coverage table (coverage is metadata ABOUT
 * the graph, stored outside it). Full per-project list, capped generously. */
enum { COVERAGE_FILE_CAP = 500 };

static void add_coverage_report(yyjson_mut_doc *doc, yyjson_mut_val *root, cbm_store_t *store,
                                const char *project, const char *indexed_at, int sample_limit) {
    cbm_coverage_row_t *rows = NULL;
    int count = 0;
    (void)cbm_store_coverage_get(store, project, &rows, &count);
    cbm_coverage_meta_t meta = {0};
    bool have_meta = cbm_store_coverage_meta_get(store, project, &meta) == CBM_STORE_OK;

    yyjson_mut_val *pp_files = yyjson_mut_arr(doc);
    yyjson_mut_val *pu_files = yyjson_mut_arr(doc);
    yyjson_mut_val *unresolved_files = yyjson_mut_arr(doc);
    yyjson_mut_val *sk_files = yyjson_mut_arr(doc);
    yyjson_mut_val *ni_dirs = yyjson_mut_arr(doc);
    yyjson_mut_val *ni_files = yyjson_mut_arr(doc);
    int pp_n = 0;
    int pu_n = 0;
    int unresolved_n = 0;
    int sk_n = 0;
    int ni_dir_n = 0;
    int ni_file_n = 0;
    for (int i = 0; i < count; i++) {
        const char *kind = rows[i].kind ? rows[i].kind : "";
        if (strcmp(kind, "parse_partial") == 0) {
            if (pp_n < sample_limit) {
                yyjson_mut_val *fe = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, fe, "path", rows[i].rel_path);
                yyjson_mut_obj_add_strcpy(doc, fe, "error_ranges",
                                          rows[i].detail ? rows[i].detail : "");
                yyjson_mut_arr_add_val(pp_files, fe);
            }
            pp_n++;
        } else if (strcmp(kind, "parse_unusable") == 0) {
            /* Needs its own branch. The catch-all below builds skipped[], and
             * a reader who finds a file there believes it was never indexed. */
            if (pu_n < COVERAGE_FILE_CAP) {
                yyjson_mut_val *fe = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, fe, "path", rows[i].rel_path);
                yyjson_mut_obj_add_bool(doc, fe, "whole_file", true);
                /* The end of the range, not the length of the file. A grammar
                 * can end an error node past the last line, so this number can
                 * be larger than the file. See range_end_is_not_file_length. */
                const char *dash = rows[i].detail ? strchr(rows[i].detail, '-') : NULL;
                yyjson_mut_obj_add_int(doc, fe, "range_end", dash ? atoi(dash + 1) : 0);
                yyjson_mut_arr_add_val(pu_files, fe);
            }
            pu_n++;
        } else if (strcmp(kind, "unresolved_calls") == 0) {
            if (unresolved_n < sample_limit) {
                yyjson_mut_arr_add_strcpy(doc, unresolved_files, rows[i].rel_path);
            }
            unresolved_n++;
        } else if (strcmp(kind, "not_indexed_dir") == 0) {
            if (ni_dir_n < sample_limit) {
                yyjson_mut_arr_add_strcpy(doc, ni_dirs, rows[i].rel_path);
            }
            ni_dir_n++;
        } else if (strcmp(kind, "not_indexed_file") == 0) {
            if (ni_file_n < sample_limit) {
                yyjson_mut_val *fe = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, fe, "path", rows[i].rel_path);
                yyjson_mut_obj_add_strcpy(doc, fe, "reason", rows[i].detail ? rows[i].detail : "");
                yyjson_mut_arr_add_val(ni_files, fe);
            }
            ni_file_n++;
        } else {
            if (sk_n < sample_limit) {
                yyjson_mut_val *fe = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, fe, "path", rows[i].rel_path);
                yyjson_mut_obj_add_strcpy(doc, fe, "reason", rows[i].detail ? rows[i].detail : "");
                yyjson_mut_obj_add_strcpy(doc, fe, "phase", rows[i].kind ? rows[i].kind : "");
                yyjson_mut_arr_add_val(sk_files, fe);
            }
            sk_n++;
        }
    }
    cbm_store_free_coverage(rows, count);

    /* Discovery retains a bounded sample of ignored files but records the
     * exact uncapped total atomically beside it. Counts-only status must use
     * that authoritative total: reporting only the stored rows makes a lean
     * response look complete precisely when the discovery cap was hit. */
    bool generation_matches =
        have_meta && indexed_at && meta.generation && strcmp(indexed_at, meta.generation) == 0;
    bool ignored_total_authoritative = generation_matches && meta.ignored_files_total >= ni_file_n;
    int ni_file_total = ni_file_n;
    if (ignored_total_authoritative) {
        ni_file_total = meta.ignored_files_total;
    }
    cbm_store_coverage_meta_clear(&meta);
    int ni_files_shown = ni_file_n < sample_limit ? ni_file_n : sample_limit;

    yyjson_mut_val *pp = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_val(doc, pp, "files", pp_files);
    yyjson_mut_obj_add_int(doc, pp, "count", pp_n);
    yyjson_mut_obj_add_bool(doc, pp, "truncated", pp_n > sample_limit);
    if (pp_n > sample_limit) {
        yyjson_mut_obj_add_int(doc, pp, "omitted", pp_n - sample_limit);
    }
    yyjson_mut_obj_add_val(doc, root, "parse_partial", pp);

    /* Indexed, but the parse failed across nearly the whole file, so naming
     * line ranges helps nobody — read the source instead. */
    yyjson_mut_val *pu = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_val(doc, pu, "files", pu_files);
    yyjson_mut_obj_add_int(doc, pu, "count", pu_n);
    yyjson_mut_obj_add_bool(doc, pu, "truncated", pu_n > COVERAGE_FILE_CAP);
    yyjson_mut_obj_add_val(doc, root, "parse_unusable", pu);

    yyjson_mut_val *unresolved = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_val(doc, unresolved, "files", unresolved_files);
    yyjson_mut_obj_add_int(doc, unresolved, "count", unresolved_n);
    yyjson_mut_obj_add_bool(doc, unresolved, "truncated", unresolved_n > sample_limit);
    yyjson_mut_obj_add_val(doc, root, "unresolved_calls", unresolved);

    yyjson_mut_val *sk = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_val(doc, sk, "files", sk_files);
    yyjson_mut_obj_add_int(doc, sk, "count", sk_n);
    yyjson_mut_obj_add_bool(doc, sk, "truncated", sk_n > sample_limit);
    if (sk_n > sample_limit) {
        yyjson_mut_obj_add_int(doc, sk, "omitted", sk_n - sample_limit);
    }
    yyjson_mut_obj_add_val(doc, root, "skipped", sk);

    /* By-design exclusions (#963 "purposely not indexed"): a deliberate,
     * deterministic class — NOT a failure and NOT best-effort. Dirs are
     * exhaustive; per-file entries are capped in discovery (2000) with the
     * truncation explicit. */
    yyjson_mut_val *ni = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_val(doc, ni, "dirs", ni_dirs);
    yyjson_mut_obj_add_int(doc, ni, "dirs_count", ni_dir_n);
    yyjson_mut_obj_add_val(doc, ni, "files", ni_files);
    yyjson_mut_obj_add_int(doc, ni, "files_count", ni_file_total);
    if (!ignored_total_authoritative) {
        yyjson_mut_obj_add_str(doc, ni, "files_count_relation", "gte");
    }
    yyjson_mut_obj_add_bool(doc, ni, "truncated",
                            ni_dir_n > sample_limit || ni_file_total > ni_files_shown);
    if (ni_dir_n > sample_limit) {
        yyjson_mut_obj_add_int(doc, ni, "dirs_omitted", ni_dir_n - sample_limit);
    }
    if (ni_file_total > ni_files_shown) {
        yyjson_mut_obj_add_int(doc, ni, "files_omitted", ni_file_total - ni_files_shown);
    }
    if (sample_limit > 0 && (ni_dir_n > 0 || ni_file_total > 0)) {
        yyjson_mut_obj_add_str(doc, ni, "note",
                               "Purposely not indexed — excluded BY DESIGN via "
                               "gitignore/.cbmignore/skip-lists (see each file's reason). Not an "
                               "error: change the ignore rules and re-index to include them.");
    }
    yyjson_mut_obj_add_val(doc, root, "not_indexed", ni);

    if (sample_limit > 0 && (pp_n > 0 || sk_n > 0 || unresolved_n > 0)) {
        yyjson_mut_obj_add_str(
            doc, root, "coverage_note",
            "Best-effort signal, not a completeness guarantee: parse_partial files WERE indexed, "
            "but constructs inside the listed line ranges (1-based) MAY be missing from the graph "
            "(tree-sitter error recovery still salvages some). skipped files were not indexed at "
            "all. Prefer text search (grep) for flagged files/ranges. Files absent from this list "
            "are NOT guaranteed to be fully indexed. (not_indexed entries are a separate, "
            "BY-DESIGN class — deliberate ignore rules, not failures.) "
            "Unresolved callsites need source verification because CALLS totals may be "
            "incomplete.");
    }
}

enum {
    COVERAGE_PATH_MAX = 128,
    COVERAGE_SCOPE_MAX = 32,
    COVERAGE_SCOPE_MAX_LIMIT = 1000,
    COVERAGE_RANGE_MAX = 256, /* matches CBM_MAX_ERROR_REGIONS — a lower value here
                                 would just move the silent clip downstream */
};

bool cbm_path_within_root(const char *root_path, const char *abs_path); /* defined below */

typedef enum {
    COVERAGE_PATH_OK = 0,
    COVERAGE_PATH_OUTSIDE,
    COVERAGE_PATH_INVALID,
} coverage_path_result_t;

/* Normalize an untrusted repository-relative path without touching the
 * filesystem. Absolute paths, drive/UNC paths, control bytes, and any `..`
 * component are rejected. A root scope (`.`) normalizes to the empty prefix. */
static coverage_path_result_t coverage_normalize_rel(const char *input, bool allow_root, char *out,
                                                     size_t out_size) {
    if (!input || !out || out_size == 0U) {
        return COVERAGE_PATH_INVALID;
    }
    out[0] = '\0';
    size_t len = strlen(input);
    if (len == 0U || len >= out_size || input[0] == '/' || input[0] == '\\' ||
        (len >= 2U && isalpha((unsigned char)input[0]) && input[1] == ':')) {
        return COVERAGE_PATH_OUTSIDE;
    }

    size_t in = 0U;
    size_t written = 0U;
    while (in < len) {
        while (in < len && (input[in] == '/' || input[in] == '\\')) {
            in++;
        }
        if (in >= len) {
            break;
        }
        size_t start = in;
        while (in < len && input[in] != '/' && input[in] != '\\') {
            unsigned char c = (unsigned char)input[in];
            if (c < 0x20U) {
                return COVERAGE_PATH_INVALID;
            }
            in++;
        }
        size_t part_len = in - start;
        if (part_len == 1U && input[start] == '.') {
            continue;
        }
        if (part_len == 2U && input[start] == '.' && input[start + 1U] == '.') {
            return COVERAGE_PATH_OUTSIDE;
        }
        if (written > 0U) {
            if (written + 1U >= out_size) {
                return COVERAGE_PATH_INVALID;
            }
            out[written++] = '/';
        }
        if (written + part_len >= out_size) {
            return COVERAGE_PATH_INVALID;
        }
        memcpy(out + written, input + start, part_len);
        written += part_len;
    }
    out[written] = '\0';
    return written > 0U || allow_root ? COVERAGE_PATH_OK : COVERAGE_PATH_INVALID;
}

/* #2585: the store generation ("u<db_uid>g<mutation_gen>") advances on every
 * index run, incremental ones included, and on every publication. It is read
 * when the response is built and names the publication current then; it does
 * not make the response one atomic read of that publication.
 * metadata.generation names the coverage-recording run and stays fixed across
 * incremental re-indexes. Empty when unreadable. */
static void mcp_add_store_generation(yyjson_mut_doc *doc, yyjson_mut_val *obj, cbm_store_t *store) {
    char generation[STORE_GENERATION_CAP] = "";
    if (!store || cbm_store_generation(store, generation, sizeof(generation)) != CBM_STORE_OK) {
        generation[0] = '\0';
    }
    yyjson_mut_obj_add_strcpy(doc, obj, "store_generation", generation);
}

/* #2585: file_hashes.sha256 is the SHA-256 of the raw bytes the indexer read
 * (pipeline_incremental.c semantic_manifest_hash_file). Recomputing it is the
 * only way to say the bytes on disk are the bytes that were indexed: mtime and
 * size miss a same-size edit whose timestamp was preserved (cp -p, rsync -t,
 * archive extraction), and go stale when identical bytes are rewritten. */
static bool mcp_file_sha256_hex(const char *abs_path, char out[CBM_SHA256_HEX_LEN + 1]) {
    FILE *file = cbm_fopen(abs_path, "rb");
    if (!file) {
        return false;
    }
    cbm_sha256_ctx sha;
    cbm_sha256_init(&sha);
    unsigned char buf[CBM_SZ_4K];
    size_t len;
    while ((len = fread(buf, 1, sizeof(buf), file)) > 0) {
        cbm_sha256_update(&sha, buf, len);
    }
    bool valid = !ferror(file);
    if (fclose(file) != 0) {
        valid = false;
    }
    if (!valid) {
        return false;
    }
    uint8_t digest[CBM_SHA256_DIGEST_LEN];
    cbm_sha256_final(&sha, digest);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < CBM_SHA256_DIGEST_LEN; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[CBM_SHA256_HEX_LEN] = '\0';
    return true;
}

/* True when the recorded content hash is a well-formed SHA-256 the current
 * bytes can be compared against. */
static bool mcp_recorded_sha256(const char *sha) {
    if (!sha || strlen(sha) != CBM_SHA256_HEX_LEN) {
        return false;
    }
    for (int i = 0; i < CBM_SHA256_HEX_LEN; i++) {
        if (!((sha[i] >= '0' && sha[i] <= '9') || (sha[i] >= 'a' && sha[i] <= 'f'))) {
            return false;
        }
    }
    return true;
}

/* #2585: read a whole file into *bytes (released with cbm_sb_free), so that
 * the bytes a response serves are the bytes whose hash was checked. */
static bool mcp_read_file_bytes(const char *abs_path, cbm_sb_t *bytes) {
    cbm_sb_init(bytes);
    FILE *file = cbm_fopen(abs_path, "rb");
    if (!file) {
        return false;
    }
    char buf[CBM_SZ_4K];
    size_t len;
    while ((len = fread(buf, 1, sizeof(buf), file)) > 0) {
        cbm_sb_append_n(bytes, buf, len);
    }
    bool valid = !ferror(file) && !bytes->oom;
    if (fclose(file) != 0) {
        valid = false;
    }
    if (!valid) {
        cbm_sb_free(bytes);
    }
    return valid;
}

/* Lines [start, end] of an in-memory file, with read_file_lines' semantics
 * (text-mode line endings, NULL when the range is empty). */
static char *mcp_slice_lines(cbm_sb_t *bytes, int start, int end) {
    size_t begin = bytes->len;
    size_t stop = bytes->len;
    int lineno = 1;
    for (size_t i = 0; i < bytes->len; i++) {
        if (lineno >= start && begin == bytes->len) {
            begin = i;
        }
        if (bytes->buf[i] == '\n') {
            if (lineno >= end) {
                stop = i + 1;
                break;
            }
            lineno++;
        }
    }
    if (begin >= stop) {
        return NULL;
    }
    char saved = bytes->buf[stop];
    bytes->buf[stop] = '\0';
    char *slice = heap_strdup(bytes->buf + begin);
    bytes->buf[stop] = saved;
    /* read_file_lines opens in text mode. */
    if (slice) {
        char *out = slice;
        for (const char *in = slice; *in; in++) {
            if (!(in[0] == '\r' && in[1] == '\n')) {
                *out++ = *in;
            }
        }
        *out = '\0';
    }
    return slice;
}

/* A path is current when its bytes were verified to be the indexed bytes,
 * whatever its recorded metadata says. A metadata match whose content could not
 * be verified is not: it is the verdict the hash check exists to replace. */
static bool coverage_freshness_current(const char *freshness, bool content_verified) {
    return content_verified && freshness &&
           (strcmp(freshness, "metadata_match") == 0 || strcmp(freshness, "content_match") == 0);
}

/* Freshness of one tracked path. With a recorded content hash the verdict is
 * by content: "metadata_match" (metadata and bytes agree), "content_changed"
 * (metadata agrees, bytes differ), "content_match" (metadata is stale, bytes
 * are identical) or "metadata_changed" (both differ). Without one it falls
 * back to metadata alone and *content_verified stays false.
 *
 * When captured is non-NULL, the file is read once into it (released with
 * cbm_sb_free) and the verdict is about exactly those bytes, so a caller
 * serving them cannot race a concurrent write. *captured_ok stays false when
 * the path never reached the file (missing, outside, not tracked,
 * unreadable). */
static const char *coverage_path_freshness_capture(cbm_store_t *store, const char *project,
                                                   const char *root_path, const char *rel_path,
                                                   bool *outside, bool *content_verified,
                                                   cbm_sb_t *captured, bool *captured_ok) {
    *outside = false;
    *content_verified = false;
    if (captured) {
        cbm_sb_init(captured);
        *captured_ok = false;
    }
    if (!root_path || !root_path[0]) {
        return "unavailable";
    }
    char abs_path[CBM_SZ_4K];
    int n = snprintf(abs_path, sizeof(abs_path), "%s%s%s", root_path,
                     root_path[strlen(root_path) - 1U] == '/' ? "" : "/", rel_path);
    if (n < 0 || (size_t)n >= sizeof(abs_path)) {
        return "unavailable";
    }
    /* #1714: mtime_ns must come from the SAME source the indexer recorded it
     * with — cbm_path_info_utf8. Recomputing from struct stat truncates to
     * seconds on Windows (st_mtime), while the file_hashes record carries
     * FILETIME-resolution nanoseconds, so a byte-identical file never matched
     * and every path was reported metadata_changed. */
    cbm_path_info_t info;
    if (cbm_path_info_utf8(abs_path, &info) != 0) {
        return "missing";
    }
    if (!cbm_path_within_root(root_path, abs_path)) {
        *outside = true;
        return "outside_project";
    }

    cbm_file_hash_t hash = {0};
    int rc = cbm_store_get_file_hash(store, project, rel_path, &hash);
    if (rc == CBM_STORE_NOT_FOUND) {
        return "not_tracked";
    }
    if (rc != CBM_STORE_OK) {
        return "unavailable";
    }
    bool matches = hash.mtime_ns == info.mtime_ns && hash.size == info.size;
    char current[CBM_SHA256_HEX_LEN + 1] = "";
    bool hashed = false;
    if (captured) {
        *captured_ok = mcp_read_file_bytes(abs_path, captured);
        if (*captured_ok) {
            cbm_sha256_hex(captured->buf ? captured->buf : "", captured->len, current);
            hashed = true;
        }
    } else {
        hashed = mcp_recorded_sha256(hash.sha256) && mcp_file_sha256_hex(abs_path, current);
    }
    bool verifiable = mcp_recorded_sha256(hash.sha256) && hashed;
    bool same_bytes = verifiable && strcmp(current, hash.sha256) == 0;
    cbm_store_clear_file_hash(&hash);
    if (!verifiable) {
        return matches ? "metadata_match" : "metadata_changed";
    }
    *content_verified = true;
    if (matches) {
        return same_bytes ? "metadata_match" : "content_changed";
    }
    return same_bytes ? "content_match" : "metadata_changed";
}

static const char *coverage_path_freshness(cbm_store_t *store, const char *project,
                                           const char *root_path, const char *rel_path,
                                           bool *outside, bool *content_verified) {
    return coverage_path_freshness_capture(store, project, root_path, rel_path, outside,
                                           content_verified, NULL, NULL);
}

/* Read an "start-end,start-end,...[,+<N>]" string into a JSON ranges array.
 *
 * The optional trailing "+<N>" says the producer's own cap threw N ranges away.
 * Without reading it, a clipped list arrives here looking complete: the loop
 * below stops at the '+' with no error and no leftover, so the row would claim
 * a short, tidy set of ranges that is in fact missing entries. Set
 * "ranges_truncated": true whenever ranges were lost — either by that marker,
 * or by COVERAGE_RANGE_MAX stopping this loop. */
static bool coverage_add_ranges(yyjson_mut_doc *doc, yyjson_mut_val *row, const char *detail) {
    if (!detail || !detail[0]) {
        return false;
    }
    yyjson_mut_val *ranges = yyjson_mut_arr(doc);
    const char *p = detail;
    int emitted = 0;
    bool truncated = false;
    while (*p && emitted < COVERAGE_RANGE_MAX) {
        while (*p == ' ' || *p == ',') {
            p++;
        }
        if (*p == '+') {
            truncated = true; /* the producer's cap dropped ranges we never saw */
            break;
        }
        if (!isdigit((unsigned char)*p)) {
            break;
        }
        char *endptr = NULL;
        long start = strtol(p, &endptr, 10);
        if (endptr == p || start <= 0 || start > INT32_MAX) {
            break;
        }
        p = endptr;
        long end = start;
        if (*p == '-') {
            p++;
            long parsed = strtol(p, &endptr, 10);
            if (endptr == p || parsed < start || parsed > INT32_MAX) {
                break;
            }
            end = parsed;
            p = endptr;
        }
        yyjson_mut_val *range = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_int(doc, range, "start", start);
        yyjson_mut_obj_add_int(doc, range, "end", end);
        yyjson_mut_arr_add_val(ranges, range);
        emitted++;
        while (*p == ' ') {
            p++;
        }
        if (*p && *p != ',') {
            break;
        }
    }
    if (emitted >= COVERAGE_RANGE_MAX && *p) {
        truncated = true; /* our own limit stopped the loop with input left over */
    }
    if (emitted > 0) {
        yyjson_mut_obj_add_val(doc, row, "ranges", ranges);
    }
    /* Losing ranges to the producer's cap and losing them to this reader's cap
     * are the same fact for a caller: the list is short and what is missing is
     * unknown. One flag says so, whether or not any range survived. */
    if (truncated) {
        yyjson_mut_obj_add_bool(doc, row, "ranges_truncated", true);
    }
    return emitted > 0;
}

static void coverage_add_row_json(yyjson_mut_doc *doc, yyjson_mut_val *array,
                                  const cbm_coverage_row_t *row, const char *requested_path,
                                  bool diagnostics_full) {
    yyjson_mut_val *item = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, item, "path", row->rel_path ? row->rel_path : "");
    yyjson_mut_obj_add_strcpy(doc, item, "kind", row->kind ? row->kind : "");
    if (requested_path) {
        yyjson_mut_obj_add_str(
            doc, item, "match",
            row->rel_path && strcmp(row->rel_path, requested_path) == 0 ? "exact" : "ancestor");
    }
    bool ranges_added = false;
    if (row->kind &&
        (strcmp(row->kind, "parse_partial") == 0 || strcmp(row->kind, "parse_unusable") == 0)) {
        ranges_added = coverage_add_ranges(doc, item, row->detail);
    }
    /* A parse_partial detail such as "3-4,9" is byte-for-byte redundant once
     * represented as typed ranges. Preserve raw storage diagnostics on request,
     * and preserve every non-range detail by default because it may explain why
     * a file was skipped or excluded. */
    if (diagnostics_full || !ranges_added) {
        yyjson_mut_obj_add_strcpy(doc, item, "detail", row->detail ? row->detail : "");
    }
    yyjson_mut_arr_add_val(array, item);
}

enum { COVERAGE_EXCLUDED_PREFIX_LENGTH = 11 };

enum {
    COVERAGE_STATUS_PARSE,
    COVERAGE_STATUS_EXCLUDED,
    COVERAGE_STATUS_SKIPPED,
    COVERAGE_STATUS_UNRESOLVED,
    COVERAGE_STATUS_PASSES
};

static const char *coverage_row_status(const char *kind, int pass) {
    kind = kind ? kind : "";
    if (pass == COVERAGE_STATUS_PARSE) {
        if (strcmp(kind, "parse_unusable") == 0) {
            return "unusable";
        }
        if (strcmp(kind, "parse_partial") == 0) {
            return "partial";
        }
    }
    if (pass == COVERAGE_STATUS_EXCLUDED &&
        strncmp(kind, "not_indexed", COVERAGE_EXCLUDED_PREFIX_LENGTH) == 0) {
        return "excluded";
    }
    if (pass == COVERAGE_STATUS_SKIPPED && kind[0] && strcmp(kind, "unresolved_calls") != 0) {
        return "skipped";
    }
    if (pass == COVERAGE_STATUS_UNRESOLVED && strcmp(kind, "unresolved_calls") == 0) {
        return "unresolved_calls";
    }
    return NULL;
}

static bool coverage_unresolved_complete(bool have_meta, const cbm_coverage_meta_t *meta) {
    return have_meta && meta->unresolved_calls_complete;
}

static const char *coverage_status(const cbm_coverage_row_t *rows, int count,
                                   const char *requested_path, const char *recording_status,
                                   bool generation_matches, bool lookup_ok,
                                   bool exact_path_verified) {
    if (!lookup_ok) {
        return "coverage_unavailable";
    }
    bool exact = false;
    for (int i = 0; i < count; i++) {
        if (rows[i].rel_path && strcmp(rows[i].rel_path, requested_path) == 0) {
            exact = true;
            break;
        }
    }
    for (int pass = 0; pass < COVERAGE_STATUS_PASSES; pass++) {
        for (int i = 0; i < count; i++) {
            if (exact && (!rows[i].rel_path || strcmp(rows[i].rel_path, requested_path) != 0)) {
                continue;
            }
            const char *status = coverage_row_status(rows[i].kind, pass);
            if (status) {
                return status;
            }
        }
    }
    bool recording_complete = recording_status && strcmp(recording_status, "complete") == 0;
    bool truncated_exact_path_verified =
        exact_path_verified && recording_status && strcmp(recording_status, "truncated") == 0;
    if (!generation_matches || (!recording_complete && !truncated_exact_path_verified)) {
        return "coverage_unavailable";
    }
    return "no_recorded_issue";
}

static const char *coverage_recommended_action(const char *status, const char *freshness,
                                               bool content_verified) {
    if (!coverage_freshness_current(freshness, content_verified)) {
        return "read_source_and_reindex";
    }
    if (strcmp(status, "partial") == 0) {
        return "read_ranges_and_verify_scope";
    }
    if (strcmp(status, "unresolved_calls") == 0) {
        return "read_source_and_verify_calls";
    }
    if (strcmp(status, "unusable") == 0) {
        /* The ranges cover nearly the whole file, so sending a reader to them
         * is the same as sending them to the file. Say the useful thing. */
        return "read_source_directly";
    }
    if (strcmp(status, "skipped") == 0) {
        return "read_source_directly";
    }
    if (strcmp(status, "excluded") == 0) {
        return "read_source_or_change_ignore_rules";
    }
    if (strcmp(status, "no_recorded_issue") == 0) {
        return "use_graph_with_best_effort_caveat";
    }
    return "read_source_and_reindex";
}

static char *handle_check_index_coverage(cbm_mcp_server_t *srv, const char *args) {
    char *project = get_project_arg(args);
    bool has_code = has_code_index(project);
    cbm_code_request_t code = {0};
    if (has_code) {
        code = code_request(srv, project, args);
    }
    cbm_store_t *store = resolve_store(srv, project);
    if (!has_code) {
        REQUIRE_STORE(store, project);
    }

    yyjson_doc *adoc = yyjson_read(args, strlen(args), 0);
    yyjson_val *aroot = adoc ? yyjson_doc_get_root(adoc) : NULL;
    yyjson_val *paths = aroot ? yyjson_obj_get(aroot, "paths") : NULL;
    yyjson_val *scopes = aroot ? yyjson_obj_get(aroot, "scopes") : NULL;
    size_t path_count = paths && yyjson_is_arr(paths) ? yyjson_arr_size(paths) : 0U;
    size_t scope_count = scopes && yyjson_is_arr(scopes) ? yyjson_arr_size(scopes) : 0U;
    if (!aroot || (paths && !yyjson_is_arr(paths)) || (scopes && !yyjson_is_arr(scopes)) ||
        (path_count == 0U && scope_count == 0U) || path_count > COVERAGE_PATH_MAX ||
        scope_count > COVERAGE_SCOPE_MAX) {
        if (adoc) {
            yyjson_doc_free(adoc);
        }
        free(project);
        return cbm_mcp_text_result(
            "paths or scopes is required (arrays; max 128 paths and 32 scopes)", true);
    }

    int path_limit = cbm_mcp_get_int_arg(args, "path_limit", 20);
    int path_offset = cbm_mcp_get_int_arg(args, "path_offset", 0);
    if (path_limit < 1) {
        path_limit = 1;
    } else if (path_limit > COVERAGE_PATH_MAX) {
        path_limit = COVERAGE_PATH_MAX;
    }
    if (path_offset < 0) {
        path_offset = 0;
    }
    char *diagnostics = cbm_mcp_get_string_arg(args, "diagnostics");
    bool diagnostics_full = diagnostics && strcmp(diagnostics, "full") == 0;

    cbm_project_t proj = {0};
    bool have_project = store && cbm_store_get_project(store, project, &proj) == CBM_STORE_OK;
    cbm_coverage_meta_t meta = {0};
    bool have_meta = store && cbm_store_coverage_meta_get(store, project, &meta) == CBM_STORE_OK;
    bool generation_matches = have_project && have_meta && proj.indexed_at && meta.generation &&
                              strcmp(proj.indexed_at, meta.generation) == 0;
    const char *recording_status =
        have_meta && meta.recording_status ? meta.recording_status : "unknown";

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strcpy(doc, root, "project", project);
    yyjson_mut_obj_add_str(doc, root, "signal", "best_effort");
    if (store) {
        yyjson_mut_obj_add_strcpy(doc, root, "indexed_at",
                                  have_project && proj.indexed_at ? proj.indexed_at : "");
    }

    if (has_code) {
        (void)cbm_names_describe_project(project, doc, root);
        if (code.notice) {
            yyjson_mut_obj_add_strcpy(doc, root, "outdated", code.notice);
        }
    }

    /* about the graph */
    yyjson_mut_val *meta_obj = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, meta_obj, "generation",
                              have_meta && meta.generation ? meta.generation : "");
    yyjson_mut_obj_add_strcpy(doc, meta_obj, "index_mode",
                              have_meta && meta.index_mode ? meta.index_mode : "unknown");
    yyjson_mut_obj_add_strcpy(doc, meta_obj, "recorded_at",
                              have_meta && meta.recorded_at ? meta.recorded_at : "");
    yyjson_mut_obj_add_strcpy(doc, meta_obj, "recording_status", recording_status);
    yyjson_mut_obj_add_int(doc, meta_obj, "ignored_files_stored",
                           have_meta ? meta.ignored_files_stored : 0);
    yyjson_mut_obj_add_int(doc, meta_obj, "ignored_files_total",
                           have_meta ? meta.ignored_files_total : 0);
    yyjson_mut_obj_add_bool(doc, meta_obj, "hash_records_complete",
                            have_meta && meta.hash_records_complete);
    yyjson_mut_obj_add_bool(doc, meta_obj, "unresolved_calls_complete",
                            coverage_unresolved_complete(have_meta, &meta));
    yyjson_mut_obj_add_int(doc, meta_obj, "coverage_version",
                           have_meta ? meta.coverage_version : 0);
    yyjson_mut_obj_add_bool(doc, meta_obj, "generation_matches", generation_matches);
    if (store) {
        mcp_add_store_generation(doc, meta_obj, store);
        yyjson_mut_obj_add_val(doc, root, "metadata", meta_obj);
    }

    yyjson_mut_val *path_results = yyjson_mut_arr(doc);
    int path_returned = 0;
    size_t idx;
    size_t max;
    yyjson_val *value;
    if (paths) {
        yyjson_arr_foreach(paths, idx, max, value) {
            if (idx < (size_t)path_offset || idx >= (size_t)path_offset + (size_t)path_limit) {
                continue;
            }
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            const char *input = yyjson_is_str(value) ? yyjson_get_str(value) : NULL;
            yyjson_mut_obj_add_strcpy(doc, item, "requested_path", input ? input : "");
            char rel[CBM_SZ_4K];
            coverage_path_result_t normalized =
                coverage_normalize_rel(input, false, rel, sizeof(rel));
            if (normalized != COVERAGE_PATH_OK) {
                yyjson_mut_obj_add_str(doc, item, "status",
                                       normalized == COVERAGE_PATH_OUTSIDE ? "outside_project"
                                                                           : "invalid_path");
                yyjson_mut_obj_add_str(doc, item, "freshness", "unavailable");
                yyjson_mut_obj_add_str(doc, item, "recommended_action",
                                       "use_project_relative_path");
                yyjson_mut_arr_add_val(path_results, item);
                path_returned++;
                continue;
            }
            yyjson_mut_obj_add_strcpy(doc, item, "path", rel);
            if (has_code && cbm_code_coverage(&code, rel, false, doc, item)) {
                yyjson_mut_arr_add_val(path_results, item);
                path_returned++;
                continue;
            }
            if (!store) {
                yyjson_mut_obj_add_str(doc, item, "status", "not_indexed");
                yyjson_mut_obj_add_str(doc, item, "reason", "no graph of C# and Rust was built");
                yyjson_mut_arr_add_val(path_results, item);
                path_returned++;
                continue;
            }
            cbm_coverage_row_t *rows = NULL;
            int row_count = 0;
            int cov_rc = cbm_store_coverage_get_path(store, project, rel, &rows, &row_count);
            bool lookup_ok = cov_rc == CBM_STORE_OK || cov_rc == CBM_STORE_NOT_FOUND;
            if (!lookup_ok) {
                row_count = 0;
                yyjson_mut_obj_add_str(doc, item, "coverage_lookup", "error");
            }
            bool outside = false;
            bool content_verified = false;
            const char *freshness =
                coverage_path_freshness(store, project, have_project ? proj.root_path : NULL, rel,
                                        &outside, &content_verified);
            bool exact_path_verified = have_meta && meta.hash_records_complete &&
                                       coverage_freshness_current(freshness, content_verified);
            const char *status =
                outside ? "outside_project"
                        : coverage_status(rows, row_count, rel, recording_status,
                                          generation_matches, lookup_ok, exact_path_verified);
            yyjson_mut_obj_add_strcpy(doc, item, "status", status);
            yyjson_mut_obj_add_strcpy(doc, item, "freshness", freshness);
            yyjson_mut_obj_add_bool(doc, item, "content_verified", content_verified);
            yyjson_mut_obj_add_strcpy(
                doc, item, "recommended_action",
                coverage_recommended_action(status, freshness, content_verified));
            yyjson_mut_val *coverage = yyjson_mut_arr(doc);
            for (int i = 0; i < row_count; i++) {
                coverage_add_row_json(doc, coverage, &rows[i], rel, diagnostics_full);
            }
            yyjson_mut_obj_add_val(doc, item, "coverage", coverage);
            cbm_store_free_coverage(rows, row_count);
            yyjson_mut_arr_add_val(path_results, item);
            path_returned++;
        }
    }
    yyjson_mut_obj_add_val(doc, root, "paths", path_results);
    yyjson_mut_obj_add_int(doc, root, "path_total", (int64_t)path_count);
    yyjson_mut_obj_add_int(doc, root, "path_returned", path_returned);
    bool path_has_more = (size_t)path_offset + (size_t)path_returned < path_count;
    yyjson_mut_obj_add_bool(doc, root, "path_has_more", path_has_more);
    if (path_has_more) {
        yyjson_mut_obj_add_int(doc, root, "path_next_offset", path_offset + path_returned);
    }

    int scope_limit = cbm_mcp_get_int_arg(args, "scope_limit", 20);
    int scope_offset = cbm_mcp_get_int_arg(args, "scope_offset", 0);
    if (scope_limit < 1) {
        scope_limit = 1;
    } else if (scope_limit > COVERAGE_SCOPE_MAX_LIMIT) {
        scope_limit = COVERAGE_SCOPE_MAX_LIMIT;
    }
    if (scope_offset < 0) {
        scope_offset = 0;
    }
    yyjson_mut_val *scope_results = yyjson_mut_arr(doc);
    int scope_total = 0;
    int scope_returned = 0;
    if (scopes) {
        yyjson_arr_foreach(scopes, idx, max, value) {
            yyjson_mut_val *item = yyjson_mut_obj(doc);
            const char *input = yyjson_is_str(value) ? yyjson_get_str(value) : NULL;
            yyjson_mut_obj_add_strcpy(doc, item, "requested_scope", input ? input : "");
            char scope[CBM_SZ_4K];
            coverage_path_result_t normalized =
                coverage_normalize_rel(input, true, scope, sizeof(scope));
            if (normalized != COVERAGE_PATH_OK) {
                yyjson_mut_obj_add_str(doc, item, "status",
                                       normalized == COVERAGE_PATH_OUTSIDE ? "outside_project"
                                                                           : "invalid_path");
                yyjson_mut_arr_add_val(scope_results, item);
                continue;
            }
            yyjson_mut_obj_add_strcpy(doc, item, "scope", scope[0] ? scope : ".");
            if (has_code) {
                (void)cbm_code_coverage(&code, scope, true, doc, item);
            }
            if (!store) {
                yyjson_mut_arr_add_val(scope_results, item);
                continue;
            }
            cbm_coverage_row_t *rows = NULL;
            int row_count = 0;
            int cov_rc = cbm_store_coverage_get_scope(store, project, scope, &rows, &row_count);
            bool lookup_ok = cov_rc == CBM_STORE_OK || cov_rc == CBM_STORE_NOT_FOUND;
            if (!lookup_ok) {
                row_count = 0;
                yyjson_mut_obj_add_str(doc, item, "coverage_lookup", "error");
            }
            yyjson_mut_obj_add_int(doc, item, "total", row_count);
            int flat_start = scope_total;
            int flat_end = flat_start + row_count;
            int page_start = scope_offset;
            int page_end = scope_offset + scope_limit;
            int start = page_start > flat_start ? page_start - flat_start : 0;
            int end = page_end < flat_end ? page_end - flat_start : row_count;
            if (start < 0) {
                start = 0;
            } else if (start > row_count) {
                start = row_count;
            }
            if (end < start) {
                end = start;
            } else if (end > row_count) {
                end = row_count;
            }
            int returned = end - start;
            yyjson_mut_obj_add_int(doc, item, "returned", returned);
            yyjson_mut_obj_add_bool(doc, item, "truncated", returned < row_count);
            yyjson_mut_val *entries = yyjson_mut_arr(doc);
            for (int i = start; i < end; i++) {
                coverage_add_row_json(doc, entries, &rows[i], NULL, diagnostics_full);
            }
            yyjson_mut_obj_add_val(doc, item, "entries", entries);
            const char *scope_status = !lookup_ok || !generation_matches ? "coverage_unavailable"
                                       : row_count > 0                   ? "known_gaps"
                                       : strcmp(recording_status, "complete") == 0
                                           ? "no_recorded_issue"
                                           : "coverage_unavailable";
            yyjson_mut_obj_add_str(doc, item, "status", scope_status);
            cbm_store_free_coverage(rows, row_count);
            yyjson_mut_arr_add_val(scope_results, item);
            scope_total += row_count;
            scope_returned += returned;
        }
    }
    yyjson_mut_obj_add_val(doc, root, "scopes", scope_results);
    yyjson_mut_obj_add_int(doc, root, "scope_total", scope_total);
    yyjson_mut_obj_add_int(doc, root, "scope_returned", scope_returned);
    yyjson_mut_obj_add_bool(doc, root, "scope_truncated", scope_returned < scope_total);
    yyjson_mut_obj_add_bool(doc, root, "has_more", scope_offset + scope_returned < scope_total);
    if (scope_offset + scope_returned < scope_total) {
        yyjson_mut_obj_add_int(doc, root, "next_offset", scope_offset + scope_returned);
    }
    yyjson_mut_obj_add_str(
        doc, root, "caveat",
        "Best-effort signal only. No recorded issue does not prove graph or source completeness; "
        "read flagged source and qualify claims when metadata is changed or unavailable.");

    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    yyjson_doc_free(adoc);
    free(diagnostics);
    if (have_meta) {
        cbm_store_coverage_meta_clear(&meta);
    }
    if (have_project) {
        safe_str_free(&proj.name);
        safe_str_free(&proj.indexed_at);
        safe_str_free(&proj.root_path);
    }
    free(project);
    char *result = mcp_result_from_json(args, json);
    free(json);
    return result;
}

static const char *watch_strategy_name(cbm_watcher_strategy_t strategy) {
    switch (strategy) {
    case CBM_WATCHER_STRATEGY_GIT:
        return "git";
    case CBM_WATCHER_STRATEGY_TREE:
        return "tree";
    case CBM_WATCHER_STRATEGY_NONE:
        return "none";
    default:
        return "pending";
    }
}

/* index_status "watch" object (#2167): is this project kept fresh by the
 * background watcher right now, and if not, why. With auto_watch on, the
 * session root and successful explicit index_repository targets are watched. */
static void add_watch_status_json(cbm_mcp_server_t *srv, yyjson_mut_doc *doc, yyjson_mut_val *root,
                                  const char *project) {
    cbm_watcher_project_info_t status = {0};
    bool watched = srv->watcher && cbm_watcher_project_info(srv->watcher, project, &status);
    yyjson_mut_val *watch = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, watch, "watched", watched);
    if (watched) {
        yyjson_mut_obj_add_str(doc, watch, "strategy", watch_strategy_name(status.strategy));
        yyjson_mut_obj_add_int(doc, watch, "poll_interval_ms", status.poll_interval_ms);
        if (status.last_scan_unix_s > 0) {
            char when[CBM_SZ_32];
            time_t t = (time_t)status.last_scan_unix_s;
            struct tm tm;
            cbm_gmtime_r(&t, &tm);
            if (strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &tm) > 0) {
                yyjson_mut_obj_add_strcpy(doc, watch, "last_scan_at", when);
            }
        }
    } else {
        yyjson_mut_obj_add_str(doc, watch, "reason",
                               srv->watcher ? "not_registered" : "no_watcher");
        yyjson_mut_obj_add_str(doc, watch, "hint",
                               "To register this project for auto-sync, successfully "
                               "re-index it from an active MCP session with auto_watch enabled.");
    }
    yyjson_mut_obj_add_val(doc, root, "watch", watch);
}

/* Emit the bounded worktree-status snapshot inside the freshness block.
 * Fail-closed: status_available is false whenever git status could not run
 * clean, in which case the API guarantees zero counts and no samples — a
 * non-git root or missing git is NEVER presented as a clean worktree. Ignored
 * paths are deliberately absent (no --ignored in the underlying query) and
 * must not be confused with tracked/untracked sources. */
static void add_worktree_status_json(yyjson_mut_doc *doc, yyjson_mut_val *freshness,
                                     const cbm_worktree_status_t *st) {
    yyjson_mut_obj_add_bool(doc, freshness, "status_available", st->available);

    yyjson_mut_val *tracked = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_int(doc, tracked, "count", st->tracked_count);
    yyjson_mut_val *tpaths = yyjson_mut_arr(doc);
    for (int i = 0; i < st->tracked_sample_count; i++) {
        yyjson_mut_arr_add_strcpy(doc, tpaths, st->tracked_paths[i]);
    }
    yyjson_mut_obj_add_val(doc, tracked, "paths", tpaths);
    yyjson_mut_obj_add_bool(doc, tracked, "truncated", st->tracked_truncated);
    yyjson_mut_obj_add_val(doc, freshness, "tracked_changes", tracked);

    yyjson_mut_val *untracked = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_int(doc, untracked, "count", st->untracked_count);
    yyjson_mut_val *upaths = yyjson_mut_arr(doc);
    for (int i = 0; i < st->untracked_sample_count; i++) {
        yyjson_mut_arr_add_strcpy(doc, upaths, st->untracked_paths[i]);
    }
    yyjson_mut_obj_add_val(doc, untracked, "paths", upaths);
    yyjson_mut_obj_add_bool(doc, untracked, "truncated", st->untracked_truncated);
    yyjson_mut_obj_add_val(doc, freshness, "untracked_source", untracked);
}

/* BT-240: fail-closed freshness verdict against the indexed-checkout identity
 * recorded with the DB at the successful staged-generation boundary. A live
 * checkout SHA is not proof of the generation that produced graph content, so
 * the verdict comes from that recorded identity, the live git HEAD and the
 * bounded worktree status (tracked/untracked deltas):
 *   - no indexed SHA                                  → unknown / unavailable
 *   - indexed SHA differs from the live git HEAD      → stale / mismatch
 *   - tracked changes present                         → stale / tracked
 *   - untracked sources present                       → prevents current
 *   - equal SHA + status available + no changes       → current
 * Report-only: it never triggers indexing. Verbose-only and read-only; the
 * live checkout is resolved fresh from the project root (never mutated). */
static void add_index_freshness_json(yyjson_mut_doc *doc, yyjson_mut_val *root, cbm_store_t *store,
                                     const char *project, const char *root_path,
                                     const char *indexed_generation) {
    yyjson_mut_val *freshness = yyjson_mut_obj(doc);
    if (indexed_generation && indexed_generation[0]) {
        yyjson_mut_obj_add_strcpy(doc, freshness, "indexed_generation", indexed_generation);
    } else {
        yyjson_mut_obj_add_str(doc, freshness, "indexed_generation", "");
    }

    cbm_coverage_meta_t meta = {0};
    bool have_meta = store && cbm_store_coverage_meta_get(store, project, &meta) == CBM_STORE_OK;
    const char *indexed_sha = NULL;
    if (have_meta && meta.indexed_checkout_sha && meta.indexed_checkout_sha[0]) {
        indexed_sha = meta.indexed_checkout_sha;
    }

    cbm_git_context_t ctx = {0};
    (void)cbm_git_context_resolve(root_path, &ctx);
    const char *checkout_sha = ctx.head_sha && ctx.head_sha[0] ? ctx.head_sha : NULL;

    cbm_worktree_status_t st = {0};
    int status_rc = cbm_git_worktree_status(root_path, MCP_STATUS_SAMPLE_MAX, &st);
    bool status_available = status_rc == 0 && st.available;
    add_worktree_status_json(doc, freshness, &st);

    if (indexed_sha) {
        yyjson_mut_obj_add_strcpy(doc, freshness, "indexed_checkout_sha", indexed_sha);
    } else {
        yyjson_mut_obj_add_null(doc, freshness, "indexed_checkout_sha");
    }
    if (checkout_sha) {
        yyjson_mut_obj_add_strcpy(doc, freshness, "checkout_sha", checkout_sha);
    } else {
        yyjson_mut_obj_add_null(doc, freshness, "checkout_sha");
    }

    /* Verdict/reasons composition. Stale reasons (identity mismatch, tracked
     * changes) win over everything; a missing indexed identity is unknown
     * regardless of live state; status unavailability and untracked sources
     * both prevent "current" but only yield stale when a stale reason is
     * already present. The reasons array keeps every applicable code in a
     * stable order; the singular reason stays as the first (dominant) one for
     * compatibility with consumers that read it directly. */
    bool sha_present = indexed_sha != NULL;
    bool live_present = checkout_sha != NULL;
    bool sha_mismatch = sha_present && live_present && strcmp(indexed_sha, checkout_sha) != 0;
    bool has_tracked = st.tracked_count > 0;
    bool has_untracked = st.untracked_count > 0;
    bool has_stale = sha_mismatch || has_tracked;

    const char *verdict;
    if (!sha_present) {
        verdict = "unknown";
    } else if (has_stale) {
        verdict = "stale";
    } else if (!live_present) {
        verdict = "unknown";
    } else if (!status_available) {
        verdict = "unknown";
    } else if (has_untracked) {
        verdict = "unknown";
    } else {
        verdict = "current";
    }

    const char *reasons[MCP_REASONS_MAX];
    int n_reasons = 0;
    if (!sha_present) {
        reasons[n_reasons++] = "indexed_checkout_unavailable";
    }
    if (sha_mismatch) {
        reasons[n_reasons++] = "indexed_checkout_mismatch";
    }
    if (has_tracked) {
        reasons[n_reasons++] = "tracked_changes_present";
    }
    if (!status_available) {
        reasons[n_reasons++] = "status_unavailable";
    }
    if (has_untracked) {
        reasons[n_reasons++] = "untracked_not_indexed";
    }
    if (n_reasons == 0) {
        reasons[n_reasons++] = "indexed_checkout_current";
    }
    const char *reason = reasons[0];

    const char *recommended_action;
    if (strcmp(verdict, "current") == 0) {
        recommended_action = "use_graph";
    } else if (strcmp(verdict, "stale") == 0) {
        recommended_action = "reindex_to_match_checkout";
    } else {
        recommended_action = "reindex_to_record_indexed_checkout";
    }
    yyjson_mut_obj_add_str(doc, freshness, "verdict", verdict);
    yyjson_mut_obj_add_str(doc, freshness, "reason", reason);
    yyjson_mut_val *reasons_val = yyjson_mut_arr(doc);
    for (int i = 0; i < n_reasons; i++) {
        yyjson_mut_arr_add_str(doc, reasons_val, reasons[i]);
    }
    yyjson_mut_obj_add_val(doc, freshness, "reasons", reasons_val);
    yyjson_mut_obj_add_str(doc, freshness, "recommended_action", recommended_action);
    yyjson_mut_obj_add_val(doc, root, "freshness", freshness);

    if (have_meta) {
        cbm_store_coverage_meta_clear(&meta);
    }
    cbm_git_worktree_status_free(&st);
    cbm_git_context_free(&ctx);
}

/* "graph" of index_status: is it there, is it being built? */
static const char *graph_state(cbm_mcp_server_t *srv, const char *project, bool built) {
    bool running = project_is_locked(project) || project_pending_index_state(srv, project);
    return running && built ? "ready, being updated"
           : running        ? "being built"
           : built          ? "ready"
                            : "none";
}

static char *names_only_status(cbm_mcp_server_t *srv, const char *args, const char *project) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    const char *graph = graph_state(srv, project, false);
    bool building = strcmp(graph, "none") != 0;
    cbm_name_project_t names;
    yyjson_mut_obj_add_strcpy(doc, root, "project", project);
    yyjson_mut_obj_add_str(doc, root, "status", "names_only");
    if (cbm_name_project_load(project, &names)) {
        yyjson_mut_obj_add_strcpy(doc, root, "root_path", names.root);
        cbm_name_project_free(&names);
    }
    yyjson_mut_obj_add_str(doc, root, "graph", graph);
    (void)cbm_names_describe_project(project, doc, root);
    cbm_index_updates_describe(srv->updates, project, doc, root);
    add_watch_status_json(srv, doc, root, project);
    yyjson_mut_obj_add_str(
        doc, root, "hint",
        building ? "All tools answer for C and C++ already; the graph of C# and Rust follows."
                 : "All tools answer for C and C++. For the graph of C# and Rust run "
                   "index_repository with mode full, moderate or fast.");
    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    char *result = mcp_result_from_json(args, json);
    free(json);
    return result;
}

static char *handle_index_status(cbm_mcp_server_t *srv, const char *args) {
    char *project = get_project_arg(args);
    cbm_store_t *store = resolve_store(srv, project);
    if (!store && project && !srv->readonly_resolve_hit_corrupt &&
        cbm_name_project_exists(project)) {
        char *result = names_only_status(srv, args, project);
        free(project);
        return result;
    }
    REQUIRE_STORE(store, project);
    /* The git context block (worktree/shadow path variants) and the freshness
     * verdict only matter when debugging index-location issues — gate them so
     * the common status call stays lean. */
    bool verbose = cbm_mcp_get_bool_arg(args, "verbose");
    char *diagnostics = cbm_mcp_get_string_arg(args, "diagnostics");
    int coverage_samples = 0;
    if (diagnostics && strcmp(diagnostics, "summary") == 0) {
        coverage_samples = 5;
    } else if (diagnostics && strcmp(diagnostics, "full") == 0) {
        coverage_samples = COVERAGE_FILE_CAP;
    }
    free(diagnostics);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
    if (!root) {
        yyjson_mut_doc_free(doc);
        free(project);
        return cbm_mcp_text_result("out of memory", true);
    }
    yyjson_mut_doc_set_root(doc, root);

    if (project) {
        int nodes = cbm_store_count_nodes(store, project);
        int edges = cbm_store_count_edges(store, project);
        /* A negative count is a failed read (CBM_STORE_ERR), not a small
         * project. Reporting it as a count would put a bare -1 in the output,
         * and `nodes > 0 ? "ready" : "empty"` would answer "empty" for an
         * unreadable table — the false all-clear #2012 is about. Say the read
         * failed, and name the table that could not be read. */
        const bool counts_unreadable = nodes < 0 || edges < 0;
        yyjson_mut_obj_add_str(doc, root, "project", project);
        yyjson_mut_obj_add_int(doc, root, "nodes", counts_unreadable ? 0 : nodes);
        yyjson_mut_obj_add_int(doc, root, "edges", counts_unreadable ? 0 : edges);
        yyjson_mut_obj_add_str(doc, root, "status",
                               counts_unreadable ? "error" : (nodes > 0 ? "ready" : "empty"));
        cbm_project_t proj_info = {0};
        bool have_proj_info = cbm_store_get_project(store, project, &proj_info) == CBM_STORE_OK;
        if (have_proj_info) {
            yyjson_mut_obj_add_strcpy(doc, root, "root_path",
                                      proj_info.root_path ? proj_info.root_path : "");
            yyjson_mut_obj_add_strcpy(doc, root, "indexed_at",
                                      proj_info.indexed_at ? proj_info.indexed_at : "");
            if (verbose) {
                add_git_context_json(doc, root, proj_info.root_path);
                add_index_freshness_json(doc, root, store, project, proj_info.root_path,
                                         proj_info.indexed_at);
            }
        }
        add_coverage_report(doc, root, store, project, have_proj_info ? proj_info.indexed_at : NULL,
                            coverage_samples);
        safe_str_free(&proj_info.name);
        safe_str_free(&proj_info.indexed_at);
        safe_str_free(&proj_info.root_path);
        if (counts_unreadable) {
            const char *hint;
            if (nodes < 0 && edges < 0) {
                hint = "The nodes and edges tables could not be read; the database may be "
                       "corrupt. Re-run index_repository(repo_path=...) or remove the project "
                       "cache and re-index.";
            } else if (nodes < 0) {
                hint = "The nodes table could not be read; the database may be corrupt. Re-run "
                       "index_repository(repo_path=...) or remove the project cache and re-index.";
            } else {
                hint = "The edges table could not be read; the database may be corrupt. Re-run "
                       "index_repository(repo_path=...) or remove the project cache and re-index.";
            }
            yyjson_mut_obj_add_str(doc, root, "hint", hint);
        } else if (nodes == 0) {
            yyjson_mut_obj_add_str(
                doc, root, "hint",
                "Project is empty. Re-run index_repository(repo_path=...) to populate.");
        }
        if (!cbm_names_describe_project(project, doc, root)) {
            yyjson_mut_val *names = yyjson_mut_obj_add_obj(doc, root, "names");
            yyjson_mut_obj_add_str(doc, names, "status", "missing");
        }
        if (project_is_locked(project)) {
            yyjson_mut_obj_add_bool(doc, root, "indexing", true);
        }
        yyjson_mut_obj_add_str(doc, root, "graph", graph_state(srv, project, true));
        cbm_index_updates_describe(srv->updates, project, doc, root);
        add_watch_status_json(srv, doc, root, project);
    } else {
        yyjson_mut_obj_add_str(doc, root, "status", "no_project");
    }

    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    free(project);

    char *result = mcp_result_from_json(args, json);
    free(json);
    return result;
}

/* delete_project: erase the .db file (and WAL/SHM). */
static char *handle_delete_project(cbm_mcp_server_t *srv, const char *args) {
    char *name = get_project_arg(args);
    if (!name) {
        return cbm_mcp_text_result("project is required", true);
    }
    if (srv->index_job.project && strcmp(srv->index_job.project, name) == 0) {
        index_job_release(&srv->index_job); /* do not finish what is to be deleted */
    }
    cbm_index_update_forget(srv->updates, name);
    HANDLE write_lock = project_write_lock_acquire(name);
    HANDLE names_lock = write_lock ? names_lock_acquire(name) : NULL;
    if (!names_lock) {
        char *busy = project_busy_result(name);
        locks_release(write_lock, NULL);
        free(name);
        return busy;
    }

    /* Close store if it's the project being deleted */
    if (srv->current_project && strcmp(srv->current_project, name) == 0) {
        if (srv->owns_store && srv->store) {
            cbm_store_close(srv->store);
            srv->store = NULL;
        }
        free(srv->current_project);
        srv->current_project = NULL;
    }

    /* Wait for any in-progress pipeline to finish before deleting */
    cbm_pipeline_lock();

    /* Delete the .db file + WAL/SHM */
    char path[CBM_SZ_1K];
    project_db_path(name, path, sizeof(path));

    char wal[CBM_SZ_1K];
    char shm[CBM_SZ_1K];
    snprintf(wal, sizeof(wal), "%s-wal", path);
    snprintf(shm, sizeof(shm), "%s-shm", path);

    cbm_name_cache_drop(srv->names);
    bool had_names = cbm_name_project_exists(name);
    bool names_gone = cbm_name_project_delete(name);
    bool exists = cbm_file_exists(path);
    const char *status = "not_found";
    const char *error_detail = NULL;
    bool is_error = false;

    if (exists) {
        int rc = cbm_unlink(path);
        (void)cbm_unlink(wal);
        (void)cbm_unlink(shm);
        if (rc == 0) {
            status = "deleted";
        } else {
            status = "delete_failed";
            error_detail = strerror(errno);
            is_error = true;
        }
    } else if (had_names) {
        status = names_gone ? "deleted" : "delete_failed";
        is_error = !names_gone;
    } else {
        is_error = true;
    }

    cbm_pipeline_unlock();

    if (srv->watcher) {
        cbm_watcher_unwatch(srv->watcher, name);
    }

    cbm_mem_collect(); /* return freed pages to OS after closing database */
    locks_release(write_lock, names_lock);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "project", name);
    yyjson_mut_obj_add_str(doc, root, "status", status);
    if (error_detail) {
        yyjson_mut_obj_add_str(doc, root, "error", error_detail);
    }

    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    free(name);

    char *result = cbm_mcp_text_result(json, is_error);
    free(json);
    return result;
}

/* Resolve edge types from args: explicit array > default ("CALLS").
 * Writes types into out_types (max 16). Returns the parsed yyjson_doc if explicit
 * edge_types were found (caller must keep alive until types are consumed), or NULL. */
static yyjson_doc *resolve_trace_edge_types(const char *args, const char **out_types,
                                            int *out_count) {
    *out_count = 0;

    yyjson_doc *et_doc = yyjson_read(args, strlen(args), 0);
    if (et_doc) {
        yyjson_val *et_arr = yyjson_obj_get(yyjson_doc_get_root(et_doc), "edge_types");
        if (et_arr && yyjson_is_arr(et_arr)) {
            size_t idx2;
            size_t max2;
            yyjson_val *val2;
            yyjson_arr_foreach(et_arr, idx2, max2, val2) {
                if (yyjson_is_str(val2) && *out_count < MCP_COL_16) {
                    out_types[(*out_count)++] = yyjson_get_str(val2);
                }
            }
        }
    }

    if (*out_count > 0) {
        return et_doc; /* caller must keep alive — pointers reference doc memory */
    }

    yyjson_doc_free(et_doc); /* no explicit types found, free */

    out_types[0] = "CALLS";
    *out_count = 1;
    return NULL;
}

/* Check if a file path looks like a test file. The substring checks below
 * only catch a tests/ directory nested under another path component
 * (".../tests/foo"); a project-root-relative path like "tests/repro/foo.c"
 * has no leading slash before "tests" and fell through undetected, leaking
 * whole test subtrees into trace_path results with the default
 * include_tests=false (#1294). */
static bool is_test_file(const char *path) {
    if (!path) {
        return false;
    }
    return strstr(path, "/test") != NULL || strstr(path, "test_") != NULL ||
           strstr(path, "_test.") != NULL || strstr(path, "/tests/") != NULL ||
           strstr(path, "/spec/") != NULL || strstr(path, ".test.") != NULL ||
           strncmp(path, "tests/", SLEN("tests/")) == 0 ||
           strncmp(path, "test/", SLEN("test/")) == 0 ||
           strncmp(path, "spec/", SLEN("spec/")) == 0 ||
           strncmp(path, "__tests__/", SLEN("__tests__/")) == 0;
}

/* Filtering belongs before page-window calculation: hidden test rows must not
 * consume the caller's visible limit or become cursor watermarks. Compact the
 * owned traversal array in place while preserving canonical (hop,id) order. */
static void trace_filter_test_rows(cbm_traverse_result_t *tr) {
    int write_index = 0;
    for (int read_index = 0; read_index < tr->visited_count; read_index++) {
        if (is_test_file(tr->visited[read_index].node.file_path)) {
            cbm_node_free_fields(&tr->visited[read_index].node);
            continue;
        }
        if (write_index != read_index) {
            tr->visited[write_index] = tr->visited[read_index];
            memset(&tr->visited[read_index], 0, sizeof(tr->visited[read_index]));
        }
        write_index++;
    }
    tr->visited_count = write_index;
}

typedef struct {
    char **names;
    int *indices;
    int count;
    int cap;
} trace_param_list_t;

typedef struct {
    int64_t node_id;
    const cbm_edge_info_t *pred_edge;
    trace_param_list_t match_params;
} trace_param_row_t;

typedef struct {
    trace_param_row_t *rows;
    int count;
} trace_param_filter_t;

typedef struct {
    const cbm_traverse_result_t *full;
    const cbm_node_t *roots;
    int root_count;
    bool inbound;
    const trace_param_filter_t *param_filter;
} trace_edge_context_t;

static const trace_param_row_t *trace_row_param_filter(const trace_edge_context_t *ctx,
                                                       const cbm_node_hop_t *hop_node) {
    if (!ctx || !ctx->param_filter || !ctx->param_filter->rows || !hop_node) {
        return NULL;
    }
    const trace_param_filter_t *pf = ctx->param_filter;
    if (ctx->full && ctx->full->visited && ctx->full->visited_count == pf->count &&
        hop_node >= ctx->full->visited &&
        hop_node < ctx->full->visited + ctx->full->visited_count) {
        int idx = (int)(hop_node - ctx->full->visited);
        if (pf->rows[idx].node_id == hop_node->node.id) {
            return &pf->rows[idx];
        }
    }
    for (int i = 0; i < pf->count; i++) {
        if (pf->rows[i].node_id == hop_node->node.id) {
            return &pf->rows[i];
        }
    }
    return NULL;
}

static bool trace_root_contains(const trace_edge_context_t *ctx, int64_t node_id) {
    for (int i = 0; ctx && i < ctx->root_count; i++) {
        if (ctx->roots[i].id == node_id) {
            return true;
        }
    }
    return false;
}

static int trace_hop_for_node(const trace_edge_context_t *ctx, int64_t node_id) {
    if (!ctx || !ctx->full) {
        return CBM_NOT_FOUND;
    }
    for (int i = 0; i < ctx->full->visited_count; i++) {
        if (ctx->full->visited[i].node.id == node_id) {
            return ctx->full->visited[i].hop;
        }
    }
    return CBM_NOT_FOUND;
}

/* Edge collection returns the whole induced subgraph, not a predecessor tree.
 * An arbitrary incident edge can therefore point sideways or away from the
 * root. Select a deterministic edge that can actually precede this shortest-
 * path row: it must have the traversal direction and connect hop h to h-1 (or
 * one of the resolved roots for hop 1). */
static const cbm_edge_info_t *trace_predecessor_edge(const trace_edge_context_t *ctx,
                                                     const cbm_node_hop_t *hop_node) {
    if (!ctx || !ctx->full || !hop_node || hop_node->hop <= 0) {
        return NULL;
    }
    const trace_param_row_t *pf_row = trace_row_param_filter(ctx, hop_node);
    if (pf_row && pf_row->pred_edge) {
        return pf_row->pred_edge;
    }
    const cbm_edge_info_t *best = NULL;
    int64_t best_predecessor = INT64_MAX;
    for (int e = 0; e < ctx->full->edge_count; e++) {
        const cbm_edge_info_t *edge = &ctx->full->edges[e];
        if ((ctx->inbound && edge->source_id != hop_node->node.id) ||
            (!ctx->inbound && edge->target_id != hop_node->node.id)) {
            continue;
        }
        int64_t predecessor = ctx->inbound ? edge->target_id : edge->source_id;
        bool previous_hop = hop_node->hop == 1
                                ? trace_root_contains(ctx, predecessor)
                                : trace_hop_for_node(ctx, predecessor) == hop_node->hop - 1;
        if (!previous_hop) {
            continue;
        }
        const char *edge_type = edge->type ? edge->type : "";
        const char *best_type = best && best->type ? best->type : "";
        if (!best || predecessor < best_predecessor ||
            (predecessor == best_predecessor && strcmp(edge_type, best_type) < 0)) {
            best = edge;
            best_predecessor = predecessor;
        }
    }
    return best;
}

/* Return the serialized argument-expression array from the selected canonical
 * predecessor edge. The returned slice is borrowed from properties_json. */
static const char *trace_edge_args(const cbm_edge_info_t *edge, size_t *out_len) {
    const char *pj = edge ? edge->properties_json : NULL;
    const char *args = pj ? strstr(pj, "\"args\"") : NULL;
    const char *open = args ? strchr(args, '[') : NULL;
    if (!open) {
        return NULL;
    }
    int depth = 0;
    const char *p = open;
    for (; *p; p++) {
        if (*p == '[') {
            depth++;
        } else if (*p == ']') {
            depth--;
            if (depth == 0) {
                p++;
                break;
            }
        }
    }
    *out_len = (size_t)(p - open);
    return open;
}

/* Resolve whether `param_name` exists in `param_names` and its 0-based
 * call-site positional index (-1 when it does not). Sets `*has_param_names` when
 * present. */
static bool trace_node_param_info(const cbm_node_t *node, const char *param_name,
                                  bool *has_param_names, int *out_pos_idx) {
    if (has_param_names) {
        *has_param_names = false;
    }
    if (out_pos_idx) {
        *out_pos_idx = -1;
    }
    if (!node || !node->properties_json || !node->properties_json[0]) {
        return false;
    }
    yyjson_doc *doc = yyjson_read(node->properties_json, strlen(node->properties_json), 0);
    if (!doc) {
        return false;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *pnames = yyjson_obj_get(root, "param_names");
    bool exists = false;
    int pos_idx = -1;
    if (yyjson_is_arr(pnames)) {
        if (has_param_names) {
            *has_param_names = true;
        }
        if (param_name && param_name[0]) {
            size_t idx = 0, max = 0;
            yyjson_val *val = NULL;
            yyjson_arr_foreach(pnames, idx, max, val) {
                const char *s = yyjson_get_str(val);
                if (s && strcmp(s, param_name) == 0) {
                    exists = true;
                    pos_idx = (int)idx;
                    break;
                }
            }
        }
    }
    yyjson_doc_free(doc);
    if (out_pos_idx) {
        *out_pos_idx = pos_idx;
    }
    return exists;
}

static char *trace_node_param_name_at(const cbm_node_t *node, int param_idx) {
    if (!node || param_idx < 0 || !node->properties_json || !node->properties_json[0]) {
        return NULL;
    }
    yyjson_doc *doc = yyjson_read(node->properties_json, strlen(node->properties_json), 0);
    if (!doc) {
        return NULL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *pnames = yyjson_obj_get(root, "param_names");
    char *res = NULL;
    if (yyjson_is_arr(pnames)) {
        yyjson_val *val = yyjson_arr_get(pnames, (size_t)param_idx);
        const char *s = yyjson_get_str(val);
        if (s && s[0]) {
            res = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, s);
        }
    }
    yyjson_doc_free(doc);
    return res;
}

static void trace_param_list_free(trace_param_list_t *list) {
    if (!list) {
        return;
    }
    for (int i = 0; i < list->count; i++) {
        cbm_free(CBM_MEM_CLASS_OTHER, list->names[i]);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, list->names);
    cbm_free(CBM_MEM_CLASS_OTHER, list->indices);
    list->names = NULL;
    list->indices = NULL;
    list->count = 0;
    list->cap = 0;
}

static bool trace_param_list_add(trace_param_list_t *list, const char *name, int idx) {
    if (!list || !name || !name[0]) {
        return false;
    }
    for (int i = 0; i < list->count; i++) {
        if (list->indices[i] == idx && strcmp(list->names[i], name) == 0) {
            return true;
        }
    }
    if (list->count >= list->cap) {
        int new_cap = list->cap ? list->cap * 2 : 4;
        char **new_names = (char **)cbm_realloc(CBM_MEM_CLASS_OTHER, list->names,
                                                (size_t)new_cap * sizeof(char *));
        if (!new_names) {
            return false;
        }
        list->names = new_names;
        int *new_indices =
            (int *)cbm_realloc(CBM_MEM_CLASS_OTHER, list->indices, (size_t)new_cap * sizeof(int));
        if (!new_indices) {
            return false;
        }
        list->indices = new_indices;
        list->cap = new_cap;
    }
    char *copy = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, name);
    if (!copy) {
        return false;
    }
    list->names[list->count] = copy;
    list->indices[list->count] = idx;
    list->count++;
    return true;
}

static void trace_param_filter_free(trace_param_filter_t *pf) {
    if (!pf) {
        return;
    }
    for (int i = 0; i < pf->count; i++) {
        trace_param_list_free(&pf->rows[i].match_params);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, pf->rows);
    pf->rows = NULL;
    pf->count = 0;
}

/* Keyword arguments also carry a positional index ("i"); only compare "i" when
 * no keyword ("k") is present so keyword-only calls cannot match a different
 * positional parameter. */
static bool trace_arg_matches_inbound(yyjson_val *arg_obj, const char *param_name, int param_idx) {
    if (!yyjson_is_obj(arg_obj)) {
        return false;
    }
    const char *k = yyjson_get_str(yyjson_obj_get(arg_obj, "k"));
    if (k && k[0]) {
        return param_name && param_name[0] && strcmp(k, param_name) == 0;
    }
    if (param_idx >= 0) {
        yyjson_val *iv = yyjson_obj_get(arg_obj, "i");
        if (yyjson_is_int(iv) && yyjson_get_sint(iv) == (int64_t)param_idx) {
            return true;
        }
    }
    return false;
}

static bool trace_arg_matches_outbound(yyjson_val *arg_obj, const char *param_name) {
    if (!yyjson_is_obj(arg_obj) || !param_name || !param_name[0]) {
        return false;
    }
    const char *e = yyjson_get_str(yyjson_obj_get(arg_obj, "e"));
    return e && e[0] && strcmp(e, param_name) == 0;
}

static bool trace_arg_matches_list(yyjson_val *arg_obj, bool inbound,
                                   const trace_param_list_t *params) {
    if (!params) {
        return false;
    }
    for (int i = 0; i < params->count; i++) {
        bool matched =
            inbound ? trace_arg_matches_inbound(arg_obj, params->names[i], params->indices[i])
                    : trace_arg_matches_outbound(arg_obj, params->names[i]);
        if (matched) {
            return true;
        }
    }
    return false;
}

static bool trace_edge_match_and_propagate(const cbm_edge_info_t *edge, bool inbound,
                                           const trace_param_list_t *pred_params,
                                           const cbm_node_t *row_node,
                                           trace_param_list_t *row_next_params,
                                           trace_param_list_t *edge_matched_params) {
    size_t alen = 0;
    const char *ea = trace_edge_args(edge, &alen);
    if (!ea || alen == 0 || !pred_params || pred_params->count == 0) {
        return false;
    }
    yyjson_doc *doc = yyjson_read(ea, alen, 0);
    if (!doc) {
        return false;
    }
    yyjson_val *arr = yyjson_doc_get_root(doc);
    bool matched = false;
    if (yyjson_is_arr(arr)) {
        size_t idx = 0, max = 0;
        yyjson_val *val = NULL;
        yyjson_arr_foreach(arr, idx, max, val) {
            for (int p = 0; p < pred_params->count; p++) {
                bool arg_ok = inbound ? trace_arg_matches_inbound(val, pred_params->names[p],
                                                                  pred_params->indices[p])
                                      : trace_arg_matches_outbound(val, pred_params->names[p]);
                if (!arg_ok) {
                    continue;
                }
                matched = true;
                if (edge_matched_params) {
                    trace_param_list_add(edge_matched_params, pred_params->names[p],
                                         pred_params->indices[p]);
                }
                if (row_next_params) {
                    if (inbound) {
                        const char *e = yyjson_get_str(yyjson_obj_get(val, "e"));
                        if (e && e[0]) {
                            int caller_idx = -1;
                            if (trace_node_param_info(row_node, e, NULL, &caller_idx)) {
                                trace_param_list_add(row_next_params, e, caller_idx);
                            }
                        }
                    } else {
                        const char *k = yyjson_get_str(yyjson_obj_get(val, "k"));
                        if (k && k[0]) {
                            trace_param_list_add(row_next_params, k, -1);
                        } else {
                            yyjson_val *iv = yyjson_obj_get(val, "i");
                            if (yyjson_is_int(iv)) {
                                char *callee_pname =
                                    trace_node_param_name_at(row_node, (int)yyjson_get_sint(iv));
                                if (callee_pname) {
                                    trace_param_list_add(row_next_params, callee_pname, -1);
                                    cbm_free(CBM_MEM_CLASS_OTHER, callee_pname);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    yyjson_doc_free(doc);
    return matched;
}

/* Return a newly cbm_alloc'd JSON array string containing only the args matching
 * `params`, or NULL if none/invalid. Caller must cbm_free(CBM_MEM_CLASS_OTHER, ...). */
static char *trace_edge_args_filtered_str(const cbm_edge_info_t *edge, bool inbound,
                                          const trace_param_list_t *params) {
    size_t alen = 0;
    const char *ea = trace_edge_args(edge, &alen);
    if (!ea || alen == 0) {
        return NULL;
    }
    yyjson_doc *in_doc = yyjson_read(ea, alen, 0);
    if (!in_doc) {
        return NULL;
    }
    yyjson_val *in_arr = yyjson_doc_get_root(in_doc);
    yyjson_mut_doc *out_doc = yyjson_mut_doc_new(cbm_json_writer_allocator());
    yyjson_mut_val *out_arr = yyjson_mut_arr(out_doc);
    yyjson_mut_doc_set_root(out_doc, out_arr);
    if (yyjson_is_arr(in_arr)) {
        size_t idx = 0, max = 0;
        yyjson_val *val = NULL;
        yyjson_arr_foreach(in_arr, idx, max, val) {
            if (trace_arg_matches_list(val, inbound, params)) {
                yyjson_mut_val *copied = yyjson_val_mut_copy(out_doc, val);
                if (copied) {
                    yyjson_mut_arr_add_val(out_arr, copied);
                }
            }
        }
    }
    size_t out_len = 0;
    char *out_buf = yyjson_mut_write_opts(out_doc, 0, cbm_json_writer_allocator(), &out_len, NULL);
    yyjson_mut_doc_free(out_doc);
    yyjson_doc_free(in_doc);
    if (!out_buf || out_len == 0) {
        cbm_free(CBM_MEM_CLASS_OTHER, out_buf);
        return NULL;
    }
    return out_buf;
}

static yyjson_mut_val *trace_edge_args_filtered_json(yyjson_mut_doc *doc,
                                                     const cbm_edge_info_t *edge, bool inbound,
                                                     const trace_param_list_t *params) {
    size_t alen = 0;
    const char *ea = trace_edge_args(edge, &alen);
    if (!ea || alen == 0) {
        return NULL;
    }
    yyjson_doc *in_doc = yyjson_read(ea, alen, 0);
    if (!in_doc) {
        return NULL;
    }
    yyjson_val *in_arr = yyjson_doc_get_root(in_doc);
    yyjson_mut_val *out_arr = yyjson_mut_arr(doc);
    if (!out_arr) {
        yyjson_doc_free(in_doc);
        return NULL;
    }
    if (yyjson_is_arr(in_arr)) {
        size_t idx = 0, max = 0;
        yyjson_val *val = NULL;
        yyjson_arr_foreach(in_arr, idx, max, val) {
            if (trace_arg_matches_list(val, inbound, params)) {
                yyjson_mut_val *copied = yyjson_val_mut_copy(doc, val);
                if (copied) {
                    yyjson_mut_arr_add_val(out_arr, copied);
                }
            }
        }
    }
    yyjson_doc_free(in_doc);
    if (yyjson_mut_arr_size(out_arr) == 0) {
        return NULL;
    }
    return out_arr;
}

static int trace_find_root_index(const cbm_node_t *roots, int root_count, int64_t node_id) {
    for (int i = 0; roots && i < root_count; i++) {
        if (roots[i].id == node_id) {
            return i;
        }
    }
    return CBM_NOT_FOUND;
}

static int trace_find_visited_in_range(const cbm_traverse_result_t *tr, int start, int end,
                                       int64_t node_id) {
    int lo = start;
    int hi = end - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        int64_t mid_id = tr->visited[mid].node.id;
        if (mid_id == node_id) {
            return mid;
        }
        if (mid_id < node_id) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return CBM_NOT_FOUND;
}

typedef struct {
    bool keep;
    const cbm_edge_info_t *pred_edge;
    trace_param_list_t match_params;
    trace_param_list_t next_params;
} trace_param_state_t;

static void trace_filter_by_param(cbm_traverse_result_t *tr, const cbm_node_t *roots,
                                  int root_count, bool inbound, const char *param_name,
                                  trace_param_filter_t *out_filter) {
    if (out_filter) {
        out_filter->rows = NULL;
        out_filter->count = 0;
    }
    if (!tr || tr->visited_count <= 0) {
        return;
    }
    int orig_count = tr->visited_count;
    trace_param_list_t *root_params =
        root_count > 0 ? (trace_param_list_t *)cbm_calloc(
                             CBM_MEM_CLASS_OTHER, (size_t)root_count * sizeof(trace_param_list_t))
                       : NULL;
    trace_param_state_t *states = (trace_param_state_t *)cbm_calloc(
        CBM_MEM_CLASS_OTHER, (size_t)orig_count * sizeof(trace_param_state_t));
    if (!states || (root_count > 0 && !root_params)) {
        cbm_free(CBM_MEM_CLASS_OTHER, root_params);
        cbm_free(CBM_MEM_CLASS_OTHER, states);
        return;
    }
    for (int r = 0; r < root_count; r++) {
        bool has_pnames = false;
        int idx = -1;
        bool exists = trace_node_param_info(&roots[r], param_name, &has_pnames, &idx);
        if (inbound) {
            trace_param_list_add(&root_params[r], param_name, idx);
        } else if (!has_pnames || exists) {
            trace_param_list_add(&root_params[r], param_name, -1);
        }
    }

    /* Decide keep/prune across all hops before compacting tr->visited so hop-(h-1)
     * predecessor lookups never observe a half-compacted array. */
    int cur_hop = 0;
    int cur_hop_start = 0;
    int prev_hop = -1;
    int prev_hop_start = 0;
    int prev_hop_end = 0;
    for (int i = 0; i < orig_count; i++) {
        int hop = tr->visited[i].hop;
        if (hop <= 0) {
            continue;
        }
        if (hop != cur_hop) {
            if (hop == cur_hop + 1) {
                prev_hop = cur_hop;
                prev_hop_start = cur_hop_start;
                prev_hop_end = i;
            } else {
                prev_hop = -1;
                prev_hop_start = 0;
                prev_hop_end = 0;
            }
            cur_hop = hop;
            cur_hop_start = i;
        }
        if (hop > 1 && prev_hop != hop - 1) {
            continue;
        }

        int64_t row_id = tr->visited[i].node.id;
        const cbm_edge_info_t *best_edge = NULL;
        int64_t best_pred_id = INT64_MAX;
        trace_param_list_t best_match_params = {0};

        for (int e = 0; e < tr->edge_count; e++) {
            const cbm_edge_info_t *edge = &tr->edges[e];
            if ((inbound && edge->source_id != row_id) || (!inbound && edge->target_id != row_id)) {
                continue;
            }
            int64_t pred_id = inbound ? edge->target_id : edge->source_id;
            const trace_param_list_t *pred_params = NULL;
            if (hop == 1) {
                int r = trace_find_root_index(roots, root_count, pred_id);
                if (r < 0) {
                    continue;
                }
                pred_params = &root_params[r];
            } else {
                int p = trace_find_visited_in_range(tr, prev_hop_start, prev_hop_end, pred_id);
                if (p < 0 || !states[p].keep || states[p].next_params.count == 0) {
                    continue;
                }
                pred_params = &states[p].next_params;
            }
            if (!pred_params || pred_params->count == 0) {
                continue;
            }
            trace_param_list_t edge_matched = {0};
            if (!trace_edge_match_and_propagate(edge, inbound, pred_params, &tr->visited[i].node,
                                                &states[i].next_params, &edge_matched)) {
                trace_param_list_free(&edge_matched);
                continue;
            }
            states[i].keep = true;
            const char *edge_type = edge->type ? edge->type : "";
            const char *best_type = best_edge && best_edge->type ? best_edge->type : "";
            if (!best_edge || pred_id < best_pred_id ||
                (pred_id == best_pred_id && strcmp(edge_type, best_type) < 0)) {
                trace_param_list_free(&best_match_params);
                best_edge = edge;
                best_pred_id = pred_id;
                best_match_params = edge_matched;
            } else {
                trace_param_list_free(&edge_matched);
            }
        }
        if (states[i].keep) {
            states[i].pred_edge = best_edge;
            states[i].match_params = best_match_params;
        } else {
            trace_param_list_free(&best_match_params);
        }
    }

    for (int r = 0; r < root_count; r++) {
        trace_param_list_free(&root_params[r]);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, root_params);

    int kept_count = 0;
    for (int i = 0; i < orig_count; i++) {
        if (states[i].keep) {
            kept_count++;
        }
    }
    if (out_filter && kept_count > 0) {
        out_filter->rows = (trace_param_row_t *)cbm_calloc(
            CBM_MEM_CLASS_OTHER, (size_t)kept_count * sizeof(trace_param_row_t));
    }

    int write_idx = 0;
    for (int i = 0; i < orig_count; i++) {
        if (!states[i].keep) {
            cbm_node_free_fields(&tr->visited[i].node);
            trace_param_list_free(&states[i].match_params);
            trace_param_list_free(&states[i].next_params);
            continue;
        }
        if (out_filter && out_filter->rows) {
            out_filter->rows[out_filter->count].node_id = tr->visited[i].node.id;
            out_filter->rows[out_filter->count].pred_edge = states[i].pred_edge;
            out_filter->rows[out_filter->count].match_params = states[i].match_params;
            memset(&states[i].match_params, 0, sizeof(states[i].match_params));
            out_filter->count++;
        } else {
            trace_param_list_free(&states[i].match_params);
        }
        trace_param_list_free(&states[i].next_params);
        if (write_idx != i) {
            tr->visited[write_idx] = tr->visited[i];
            memset(&tr->visited[i], 0, sizeof(tr->visited[i]));
        }
        write_idx++;
    }
    tr->visited_count = write_idx;
    cbm_free(CBM_MEM_CLASS_OTHER, states);
}

/* Classify a resolver strategy into the CLOSED public vocabulary.
 *
 * The indexer records ~20 internal strategy names on CALLS edges
 * (lsp_trait_dispatch, cs_static, callee_suffix, ...) and the set grows
 * with every language. Publishing those verbatim would make each internal
 * resolver name public API by accident, so a rename would silently change a
 * user-visible field. We publish the CLASS instead: adding lsp_foo_dispatch
 * maps automatically, while a genuinely new KIND of resolution needs a
 * deliberate decision here.
 *
 * Returns NULL only for a NULL/empty strategy — every non-empty value lands in
 * a class, so an unmapped strategy can never silently vanish from output. */
const char *cbm_mcp_edge_strategy_class(const char *strategy) {
    if (!strategy || !strategy[0]) {
        return NULL;
    }
    /* Order matters: lsp_unresolved is an LSP strategy that failed, and the
     * caller cares that it did NOT resolve — so it classifies as unresolved. */
    if (strcmp(strategy, "lsp_unresolved") == 0 || strcmp(strategy, "unknown") == 0) {
        return "unresolved";
    }
    if (strncmp(strategy, "lsp_", 4) == 0) {
        return "lsp";
    }
    /* The engine that resolves by its own language's rules: C#. */
    if (strncmp(strategy, "cs_", 3) == 0) {
        return "language_rule";
    }
    /* Everything else is a name/shape heuristic: callee_suffix,
     * field_type_hint, unique_name, ... */
    return "heuristic";
}

/* Read resolution evidence from the already-selected predecessor edge. Returns
 * false when that edge carries no strategy (non-CALLS edges generally do not). */
static bool trace_edge_evidence(const cbm_edge_info_t *edge, const char **class_out,
                                double *confidence_out) {
    const char *pj = edge ? edge->properties_json : NULL;
    if (pj) {
        const char *key = strstr(pj, "\"strategy\"");
        if (!key) {
            return false;
        }
        const char *open = strchr(key + 10, '"');
        if (!open) {
            return false;
        }
        open++;
        const char *close = strchr(open, '"');
        if (!close || close == open) {
            return false;
        }
        char raw[CBM_SZ_64];
        size_t len = (size_t)(close - open);
        if (len >= sizeof(raw)) {
            len = sizeof(raw) - 1;
        }
        memcpy(raw, open, len);
        raw[len] = '\0';
        const char *cls = cbm_mcp_edge_strategy_class(raw);
        if (!cls) {
            return false;
        }
        *class_out = cls;
        /* Confidence rides on the same edge; absent is reported as -1 so a
         * genuine 0.0 stays distinguishable from "not recorded". */
        *confidence_out = -1.0;
        const char *conf = strstr(pj, "\"confidence\"");
        if (conf) {
            const char *colon = strchr(conf, ':');
            if (colon) {
                /* strtod answers 0.0 for text it cannot read, and the caller
                 * publishes any value >= 0 as a recorded confidence. So a
                 * malformed value used to print as 0.00 — the one number the
                 * surrounding code works to keep meaningful. Keep the -1 when
                 * the end pointer never moved: nothing was read. */
                char *end = NULL;
                double parsed = strtod(colon + 1, &end);
                if (end != colon + 1) {
                    *confidence_out = parsed;
                }
            }
        }
        return true;
    }
    return false;
}

/* The rows that hang on a call whose target was only guessed by its name, as
 * "A.B, C.D"; free() it. NULL if there is none. `unseen`: some edges were not
 * read, so there may be more. */
static char *trace_guesses(const cbm_traverse_result_t *view, const trace_edge_context_t *ctx,
                           bool unseen) {
    cbm_sb_t names;
    cbm_sb_init(&names);
    int count = 0;
    for (int e = 0; e < ctx->full->edge_count && !count; e++) {
        const char *properties = ctx->full->edges[e].properties_json;
        count += properties && strstr(properties, "\"uncertain\":true") != NULL;
    }
    int rows = count ? view->visited_count : 0; /* mostly there is none, and the search below is slow */
    count = 0;
    for (int i = 0; i < rows; i++) {
        const cbm_edge_info_t *edge = trace_predecessor_edge(ctx, &view->visited[i]);
        const char *name = view->visited[i].node.qualified_name;
        if (edge && name && edge->properties_json &&
            strstr(edge->properties_json, "\"uncertain\":true")) {
            cbm_sb_append(&names, count++ ? ", " : "");
            cbm_sb_append(&names, name);
        }
    }
    if (count || unseen) {
        cbm_sb_append(&names, count ? ": guessed by the name alone, look at the source" : "");
        cbm_sb_append(&names, unseen ? (count ? "; there may be more guesses" : "not all calls were looked at") : "");
    }
    char *text = cbm_sb_finish(&names);
    if (text && !*text) {
        free(text);
        text = NULL;
    }
    return text;
}

/* TOON table for one trace direction: callees[N]{qn,hop,...} with optional
 * risk / test / args / evidence columns. `name` is omitted (it is the qn's last
 * segment); the per-item JSON key envelope was 84% of the legacy payload. */
static void bfs_to_toon_table(cbm_sb_t *sb, const char *key, cbm_traverse_result_t *tr,
                              bool risk_labels, bool include_tests, bool data_flow,
                              bool include_evidence, const trace_edge_context_t *edge_ctx) {
    int visible = 0;
    for (int i = 0; i < tr->visited_count; i++) {
        if (!include_tests && is_test_file(tr->visited[i].node.file_path)) {
            continue;
        }
        visible++;
    }
    const char *cols[7] = {"qn", "hop"};
    int ncols = 2;
    if (risk_labels) {
        cols[ncols++] = "risk";
    }
    if (include_tests) {
        cols[ncols++] = "test";
    }
    /* Header order is the row order: strategy, confidence, then args (#1542). */
    if (include_evidence) {
        cols[ncols++] = "strategy";
        cols[ncols++] = "confidence";
    }
    if (data_flow) {
        cols[ncols++] = "args";
    }
    cbm_tree_table_header(sb, key, visible, cols, ncols);
    for (int i = 0; i < tr->visited_count; i++) {
        const char *fp = tr->visited[i].node.file_path;
        bool test = is_test_file(fp);
        if (!include_tests && test) {
            continue;
        }
        cbm_tree_row_begin(sb);
        cbm_tree_cell_str(sb, tr->visited[i].node.qualified_name, true);
        cbm_tree_cell_int(sb, tr->visited[i].hop, false);
        if (risk_labels) {
            cbm_tree_cell_str(sb, cbm_risk_label(cbm_hop_to_risk(tr->visited[i].hop)), false);
        }
        if (include_tests) {
            cbm_tree_cell_bool(sb, test, false);
        }
        const cbm_edge_info_t *predecessor = (data_flow || include_evidence)
                                                 ? trace_predecessor_edge(edge_ctx, &tr->visited[i])
                                                 : NULL;
        if (include_evidence) {
            const char *ev_class = NULL;
            double ev_conf = -1.0;
            if (trace_edge_evidence(predecessor, &ev_class, &ev_conf)) {
                cbm_tree_cell_str(sb, ev_class, false);
                if (ev_conf >= 0.0) {
                    cbm_tree_cell_real(sb, ev_conf, false);
                } else {
                    cbm_tree_cell_str(sb, "-", false);
                }
            } else {
                cbm_tree_cell_str(sb, "-", false);
                cbm_tree_cell_str(sb, "-", false);
            }
        }
        if (data_flow) {
            const trace_param_row_t *pf_row = trace_row_param_filter(edge_ctx, &tr->visited[i]);
            if (pf_row) {
                char *filtered = trace_edge_args_filtered_str(predecessor, edge_ctx->inbound,
                                                              &pf_row->match_params);
                cbm_tree_cell_str(sb, filtered ? filtered : "", false);
                cbm_free(CBM_MEM_CLASS_OTHER, filtered);
            } else {
                size_t alen = 0;
                const char *ea = trace_edge_args(predecessor, &alen);
                if (ea && alen > 0) {
                    char *args = cbm_strndup(ea, alen);
                    cbm_tree_cell_str(sb, args ? args : "", false);
                    free(args);
                } else {
                    cbm_tree_cell_str(sb, "", false);
                }
            }
        }
        cbm_tree_row_end(sb);
    }
}

static char *snippet_suggestions(const char *input, cbm_node_t *nodes, int count);

/* Rank a candidate for name resolution. The label tier (callable > class-like >
 * module/file) is the primary key; WITHIN a tier the larger definition by line
 * span wins. In practice the .c-over-.h and C-main-over-shell-main preferences
 * come primarily from span (the real definition has the larger body), since the
 * competing matches usually share a tier — no file extension is hardcoded.
 * Consequence: two same-tier candidates with equal span tie and are reported
 * ambiguous (see pick_resolved_node) rather than guessed. */
enum {
    RES_RANK_CALLABLE = 2,     /* Function / Method */
    RES_RANK_OTHER = 1,        /* Class / Struct / etc. */
    RES_RANK_MODULE = 0,       /* Module / File */
    RES_LABEL_WEIGHT = 1000000 /* label tier dominates span */
};
static long node_resolution_score(const cbm_node_t *n) {
    long label_rank = RES_RANK_MODULE;
    if (n->label) {
        if (strcmp(n->label, "Function") == 0 || strcmp(n->label, "Method") == 0) {
            label_rank = RES_RANK_CALLABLE;
        } else if (strcmp(n->label, "Module") != 0 && strcmp(n->label, "File") != 0) {
            label_rank = RES_RANK_OTHER;
        }
    }
    /* Tie rule (CBM_MACRO_QN_SUFFIX): a name that is both a definition and a C
     * macro -- a typedef or enumerator next to its rename macro -- resolves to
     * the definition. The macro scores just under every other definition, and
     * still above Module/File; without this a one-line typedef and its macro
     * tie on span and the name reads as ambiguous. */
    size_t qn_len = n->qualified_name ? strlen(n->qualified_name) : 0;
    size_t fence_len = sizeof(CBM_MACRO_QN_SUFFIX) - SKIP_ONE;
    if (label_rank == RES_RANK_OTHER && qn_len > fence_len &&
        strcmp(n->qualified_name + qn_len - fence_len, CBM_MACRO_QN_SUFFIX) == 0) {
        return RES_RANK_OTHER * (long)RES_LABEL_WEIGHT - SKIP_ONE;
    }
    long span = (long)n->end_line - (long)n->start_line;
    if (span < 0) {
        span = 0;
    }
    return label_rank * (long)RES_LABEL_WEIGHT + span;
}

/* A "real" callable definition: a Function/Method node with a non-empty body
 * span (end_line > start_line). A body-less node (start_line == end_line) is a
 * declaration / signature stub, which is a *fragment* of one logical symbol, not
 * a distinct definition. The
 * distinction lets pick_resolved_node union a stub with its real implementation
 * (#546) while still treating two genuinely-different same-named functions as
 * ambiguous rather than conflating their caller sets. */
static bool node_is_real_callable_def(const cbm_node_t *n) {
    if (!n->label) {
        return false;
    }
    if (strcmp(n->label, "Function") != 0 && strcmp(n->label, "Method") != 0) {
        return false;
    }
    return (long)n->end_line - (long)n->start_line > 0;
}

/* Pick the best-resolving node among name matches. Sets *ambiguous when the
 * matches can't be reduced to one logical symbol, so resolution never silently
 * traces (or conflates) the wrong same-named node:
 *   1. the top score is shared by >1 candidate (a genuine rank/span tie), or
 *   2. two or more *real* callable definitions share the name — distinct
 *      implementations, not a definition plus its body-less stub(s).
 * Rule 2 completes rule 1: without it, two same-named functions whose bodies
 * differ in length score differently, dodge the tie, and get their caller sets
 * unioned by bfs_union_same_name (#546) into one confidently-conflated answer.
 * Body-less stubs still union with their implementation (#650). */
static int pick_resolved_node(const cbm_node_t *nodes, int count, bool *ambiguous) {
    *ambiguous = false;
    if (count <= 1) {
        return 0;
    }
    int best = 0;
    long best_score = node_resolution_score(&nodes[0]);
    for (int i = 1; i < count; i++) {
        long s = node_resolution_score(&nodes[i]);
        if (s > best_score) {
            best_score = s;
            best = i;
        }
    }
    int top_count = 0;
    int real_def_count = 0;
    for (int i = 0; i < count; i++) {
        if (node_resolution_score(&nodes[i]) == best_score) {
            top_count++;
        }
        if (node_is_real_callable_def(&nodes[i])) {
            real_def_count++;
        }
    }
    if (real_def_count > 1) {
        *ambiguous = true;
    }
    if (top_count > 1) {
        *ambiguous = true;
    }
    return best;
}

static int node_hop_cmp_hop_id(const void *pa, const void *pb) {
    const cbm_node_hop_t *a = (const cbm_node_hop_t *)pa;
    const cbm_node_hop_t *b = (const cbm_node_hop_t *)pb;
    if (a->hop != b->hop) {
        return a->hop < b->hop ? -1 : 1;
    }
    if (a->node.id != b->node.id) {
        return a->node.id < b->node.id ? -1 : 1;
    }
    return 0;
}

/* BFS from EVERY node sharing the resolved name and merge the results, so the
 * caller/callee set is complete even when one logical symbol is represented by
 * more than one graph node — e.g. a definition plus its declaration, whose
 * inbound CALLS edges are otherwise split across the two nodes and silently
 * truncated by tracing only one (#546). visited hops are
 * deduped by node id. Edge properties are skipped for lean traces or merged
 * under an explicit edge_limit for data-flow/evidence output. Ownership of all
 * heap fields transfers into *out, freed by cbm_store_traverse_free. */
static int bfs_union_same_name(cbm_store_t *store, const cbm_node_t *nodes, int node_count,
                               const char *direction, const char **edge_types, int edge_type_count,
                               int depth, int limit, int edge_limit, cbm_traverse_result_t *out) {
    memset(out, 0, sizeof(*out));
    int vcap = 0, ecap = 0;
    for (int k = 0; k < node_count; k++) {
        cbm_traverse_result_t tr = {0};
        int bfs_rc = cbm_store_bfs_with_edge_limit(store, nodes[k].id, direction, edge_types,
                                                   edge_type_count, depth, limit, edge_limit, &tr);
        if (bfs_rc != CBM_STORE_OK) {
            cbm_store_traverse_free(&tr);
            cbm_store_traverse_free(out);
            return bfs_rc;
        }
        out->truncated = out->truncated || tr.truncated;
        out->edges_truncated = out->edges_truncated || tr.edges_truncated;
        for (int i = 0; i < tr.visited_count; i++) {
            bool dup = false;
            for (int j = 0; j < out->visited_count; j++) {
                if (out->visited[j].node.id == tr.visited[i].node.id) {
                    /* Min-hop across seeds: keep-first recorded the EARLIER
                     * seed's (possibly longer) distance; hop feeds risk_labels
                     * and pagination watermarks, so it must match the
                     * single-BFS MIN(hop) semantics (#797). */
                    if (tr.visited[i].hop < out->visited[j].hop) {
                        out->visited[j].hop = tr.visited[i].hop;
                    }
                    dup = true;
                    break;
                }
            }
            if (dup) {
                continue;
            }
            if (out->visited_count >= limit) {
                out->truncated = true;
                continue;
            }
            if (out->visited_count >= vcap) {
                vcap = vcap ? vcap * 2 : 8;
                out->visited = safe_realloc(out->visited, vcap * sizeof(cbm_node_hop_t));
            }
            out->visited[out->visited_count++] = tr.visited[i];
            memset(&tr.visited[i], 0, sizeof(tr.visited[i])); /* ownership moved */
        }
        for (int i = 0; i < tr.edge_count; i++) {
            /* Overlapping seed neighborhoods yield the same edge from more
             * than one BFS — dedup by (source, target, type). */
            bool edup = false;
            for (int j = 0; j < out->edge_count; j++) {
                if (out->edges[j].source_id == tr.edges[i].source_id &&
                    out->edges[j].target_id == tr.edges[i].target_id && out->edges[j].type &&
                    tr.edges[i].type && strcmp(out->edges[j].type, tr.edges[i].type) == 0) {
                    edup = true;
                    break;
                }
            }
            if (edup) {
                continue;
            }
            if (edge_limit > 0 && out->edge_count >= edge_limit) {
                out->edges_truncated = true;
                continue;
            }
            if (out->edge_count >= ecap) {
                ecap = ecap ? ecap * 2 : 8;
                out->edges = safe_realloc(out->edges, ecap * sizeof(cbm_edge_info_t));
            }
            out->edges[out->edge_count++] = tr.edges[i];
            memset(&tr.edges[i], 0, sizeof(tr.edges[i])); /* ownership moved */
        }
        cbm_store_traverse_free(&tr); /* frees only the un-moved (root + dup) fields */
    }
    /* Canonical (hop, id) order — a pure function of the graph, independent of
     * seed iteration order; required for deterministic output and watermarks. */
    if (out->visited_count > 1) {
        qsort(out->visited, (size_t)out->visited_count, sizeof(cbm_node_hop_t),
              node_hop_cmp_hop_id);
    }
    return CBM_STORE_OK;
}

/* include_overrides (#1271): the possible runtime callees of the outbound rows
 * a page emits. A callee row is a contract when an implementation overrides
 * it. The indexer links each override to its nearest declaring ancestor only
 * (pass_semantic), so the walk follows inbound OVERRIDE edges transitively --
 * one store query per node reached, with a visited set -- and lists C.m for a
 * call to A.m when C : B : A. Only callables are contracts or
 * implementations. Nothing is written; the declared CALLS rows stay what they
 * are. TRACE_OVERRIDE_WALK_CAP bounds the nodes one response may reach, and
 * hitting it is reported, never silent. */
enum { TRACE_OVERRIDE_WALK_CAP = MCP_BFS_LIMIT_MAX };

typedef struct {
    int contract;    /* index of the contract row in the outbound traversal */
    cbm_node_t impl; /* owned strings, released by trace_possibles_free */
} trace_possible_t;

typedef CBM_DYN_ARRAY(int64_t) trace_id_array_t;

typedef struct {
    CBM_DYN_ARRAY(trace_possible_t) items;
    bool truncated; /* TRACE_OVERRIDE_WALK_CAP stopped the walk */
    bool failed;    /* a store lookup failed; the list may be incomplete */
} trace_possibles_t;

static bool trace_label_is_callable(const char *label) {
    return label && (strcmp(label, "Function") == 0 || strcmp(label, "Method") == 0);
}

static bool trace_id_seen(const trace_id_array_t *ids, int64_t id) {
    for (int i = 0; i < ids->count; i++) {
        if (ids->items[i] == id) {
            return true;
        }
    }
    return false;
}

static const char *trace_node_qn(const cbm_node_t *n) {
    return n->qualified_name ? n->qualified_name : (n->name ? n->name : "");
}

/* Contract row order (the page's own order), then implementation QN. */
static int trace_possible_cmp(const void *pa, const void *pb) {
    const trace_possible_t *a = pa;
    const trace_possible_t *b = pb;
    if (a->contract != b->contract) {
        return a->contract < b->contract ? -1 : 1;
    }
    int c = strcmp(trace_node_qn(&a->impl), trace_node_qn(&b->impl));
    if (c != 0) {
        return c;
    }
    return (a->impl.id > b->impl.id) - (a->impl.id < b->impl.id);
}

static void trace_possibles_free(trace_possibles_t *p) {
    for (int i = 0; i < p->items.count; i++) {
        free_node_contents(&p->items.items[i].impl);
    }
    cbm_da_free(&p->items);
}

/* One reached node: recorded in `seen`; a callable is walked further and,
 * unless it lives in a test file the trace hides, listed. */
static void trace_possibles_visit(cbm_store_t *store, int contract, int64_t id, bool include_tests,
                                  trace_id_array_t *seen, trace_id_array_t *frontier,
                                  trace_possibles_t *out) {
    cbm_da_push(seen, id);
    cbm_node_t impl = {0};
    if (cbm_store_find_node_by_id(store, id, &impl) != CBM_STORE_OK) {
        free_node_contents(&impl);
        out->failed = true;
        return;
    }
    if (!trace_label_is_callable(impl.label)) {
        free_node_contents(&impl);
        return;
    }
    cbm_da_push(frontier, id);
    if (include_tests || !is_test_file(impl.file_path)) {
        trace_possible_t item = {.contract = contract, .impl = impl};
        int before = out->items.count;
        cbm_da_push(&out->items, item);
        if (out->items.count == before) { /* allocation failed: not listed */
            free_node_contents(&impl);
            out->failed = true;
        }
    } else {
        free_node_contents(&impl);
    }
}

/* Whether a traced call can run an override of its declared target: it
 * goes through an instance receiver (`self.m`, `obj.m`, `$this->m`). A bare
 * call (a function, or a constructor that runs its own class), a `::` path, a
 * type or constructed-object root (`Cls.m`, `Factory().m`, `new X().m`), and a
 * super/base call (bound to the parent) run the declared target itself.
 * Callee text the edge does not carry counts as dispatching: the list says
 * "possible". */
static bool trace_call_dispatches(const char *props_json) {
    yyjson_doc *doc = props_json ? yyjson_read(props_json, strlen(props_json), 0) : NULL;
    const char *callee =
        doc ? yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "callee")) : NULL;
    bool dispatches = true;
    if (callee && callee[0]) {
        const char *dot = NULL;
        int depth = 0;
        for (const char *c = callee; *c && !dot; c++) {
            if (*c == '(' || *c == '[' || *c == '<') {
                depth++;
            } else if ((*c == ')' || *c == ']' || *c == '>') && depth > 0) {
                depth--;
            } else if (*c == '.' && depth == 0) {
                dot = c;
            }
        }
        const char *colons = strstr(callee, "::");
        const char *root = callee;
        while (*root == '$') {
            root++;
        }
        size_t root_len = 0;
        while (root[root_len] && root[root_len] != '.' && root[root_len] != '(' &&
               root[root_len] != '[' && root[root_len] != '<') {
            root_len++;
        }
        bool super_root = (root_len == strlen("super") && strncmp(root, "super", root_len) == 0) ||
                          (root_len == strlen("base") && strncmp(root, "base", root_len) == 0);
        dispatches = dot && !(colons && colons < dot) &&
                     strncmp(root, "new ", strlen("new ")) != 0 && !super_root &&
                     !(root[0] >= 'A' && root[0] <= 'Z');
    }
    if (doc) {
        yyjson_doc_free(doc);
    }
    return dispatches;
}

static int trace_id_cmp(const void *pa, const void *pb) {
    int64_t a = *(const int64_t *)pa;
    int64_t b = *(const int64_t *)pb;
    return (a > b) - (a < b);
}

static bool trace_ids_contain(const trace_id_array_t *sorted, int64_t id) {
    return sorted->count > 0 && bsearch(&id, sorted->items, (size_t)sorted->count,
                                        sizeof(sorted->items[0]), trace_id_cmp) != NULL;
}

/* A contract's implementations are listed only when some call that reaches it
 * from the traced graph (`traced`: the roots and the outbound rows, sorted)
 * dispatches. */
static bool trace_contract_dispatched(cbm_store_t *store, int64_t contract_id,
                                      const trace_id_array_t *traced, trace_possibles_t *out) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    if (cbm_store_find_edges_by_target_type(store, contract_id, "CALLS", &edges, &edge_count) !=
        CBM_STORE_OK) {
        cbm_store_free_edges(edges, edge_count);
        out->failed = true;
        return false;
    }
    bool dispatched = false;
    for (int i = 0; i < edge_count && !dispatched; i++) {
        dispatched = trace_ids_contain(traced, edges[i].source_id) &&
                     trace_call_dispatches(edges[i].properties_json);
    }
    cbm_store_free_edges(edges, edge_count);
    return dispatched;
}

/* Every implementation below one contract, through inbound OVERRIDE edges. */
static void trace_possibles_walk(cbm_store_t *store, int contract, int64_t contract_id,
                                 const trace_id_array_t *traced, bool include_tests,
                                 int *walk_budget, trace_possibles_t *out) {
    trace_id_array_t seen = {0};
    trace_id_array_t frontier = {0};
    cbm_da_push(&seen, contract_id);
    cbm_da_push(&frontier, contract_id);
    for (int head = 0; head < frontier.count && !out->truncated; head++) {
        cbm_edge_t *edges = NULL;
        int edge_count = 0;
        if (cbm_store_find_edges_by_target_type(store, frontier.items[head], "OVERRIDE", &edges,
                                                &edge_count) != CBM_STORE_OK) {
            cbm_store_free_edges(edges, edge_count);
            out->failed = true;
            break;
        }
        if (head == 0 && edge_count > 0 &&
            !trace_contract_dispatched(store, contract_id, traced, out)) {
            cbm_store_free_edges(edges, edge_count);
            break;
        }
        for (int e = 0; e < edge_count; e++) {
            if (trace_id_seen(&seen, edges[e].source_id)) {
                continue;
            }
            if (*walk_budget <= 0) {
                out->truncated = true;
                break;
            }
            (*walk_budget)--;
            trace_possibles_visit(store, contract, edges[e].source_id, include_tests, &seen,
                                  &frontier, out);
        }
        cbm_store_free_edges(edges, edge_count);
    }
    cbm_da_free(&seen);
    cbm_da_free(&frontier);
}

/* The possible callees of rows [start, start + len) of the outbound leg. */
static void trace_possibles_for_page(cbm_store_t *store, const cbm_node_t *roots, int root_count,
                                     const cbm_traverse_result_t *tr, int start, int len,
                                     bool include_tests, trace_possibles_t *out) {
    int walk_budget = TRACE_OVERRIDE_WALK_CAP;
    trace_id_array_t traced = {0};
    for (int i = 0; i < root_count; i++) {
        cbm_da_push(&traced, roots[i].id);
    }
    for (int i = 0; i < tr->visited_count; i++) {
        cbm_da_push(&traced, tr->visited[i].node.id);
    }
    if (traced.count > 1) {
        qsort(traced.items, (size_t)traced.count, sizeof(traced.items[0]), trace_id_cmp);
    }
    for (int i = start; i < start + len && i < tr->visited_count && !out->truncated; i++) {
        const cbm_node_t *contract = &tr->visited[i].node;
        if (trace_label_is_callable(contract->label)) {
            trace_possibles_walk(store, i, contract->id, &traced, include_tests, &walk_budget, out);
        }
    }
    cbm_da_free(&traced);
    if (out->items.count > 1) {
        qsort(out->items.items, (size_t)out->items.count, sizeof(out->items.items[0]),
              trace_possible_cmp);
    }
}

/* JSON: [{contract, implementations: [qn, ...]}], one entry per contract. The
 * strings are borrowed: the traversal and the list outlive serialization. */
static yyjson_mut_val *trace_possibles_json(yyjson_mut_doc *doc, const cbm_traverse_result_t *tr,
                                            const trace_possibles_t *p) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    yyjson_mut_val *implementations = NULL;
    int current = CBM_NOT_FOUND;
    for (int i = 0; i < p->items.count; i++) {
        const trace_possible_t *item = &p->items.items[i];
        if (item->contract != current) {
            current = item->contract;
            yyjson_mut_val *entry = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, entry, "contract",
                                   trace_node_qn(&tr->visited[current].node));
            implementations = yyjson_mut_arr(doc);
            yyjson_mut_obj_add_val(doc, entry, "implementations", implementations);
            yyjson_mut_arr_add_val(arr, entry);
        }
        yyjson_mut_arr_add_str(doc, implementations, trace_node_qn(&item->impl));
    }
    return arr;
}

/* Tree: one table row per (contract, implementation), like every section. */
static void trace_possibles_tree(cbm_sb_t *sb, const cbm_traverse_result_t *tr,
                                 const trace_possibles_t *p) {
    static const char *const cols[] = {"contract", "implementation"};
    cbm_tree_table_header(sb, "possible_callees", p->items.count, cols,
                          (int)(sizeof(cols) / sizeof(cols[0])));
    for (int i = 0; i < p->items.count; i++) {
        const trace_possible_t *item = &p->items.items[i];
        cbm_tree_row_begin(sb);
        cbm_tree_cell_str(sb, trace_node_qn(&tr->visited[item->contract].node), true);
        cbm_tree_cell_str(sb, trace_node_qn(&item->impl), false);
        cbm_tree_row_end(sb);
    }
}

/* ── Pagination cursors (stateless, exactly-once) ────────────────────
 * Token: "c1.<leg>.<generation>.<qhash>.<hop>.<id>" — version, trace leg
 * (o=callees, i=callers), the store generation (per-DB uid + mutation
 * counter), an FNV-1a-64 hash of the canonical query params, and the
 * (hop, node_id) watermark of the last emitted row in canonical order.
 * Stateless by design: the server re-traverses (the recursive CTE pays the
 * full reachable-set cost regardless of LIMIT, so a page costs what one
 * call costs today) and skips to the watermark. The generation stamp turns
 * every post-reindex cursor into a loud, actionable error — node ids are
 * never reused across rebuilds, so silently resuming would be wrong. */

static uint64_t cursor_fnv1a64(const char *s, uint64_t h) {
    while (s && *s) {
        h ^= (uint64_t)(unsigned char)*s++;
        h *= 0x100000001b3ULL;
    }
    return h;
}

typedef struct {
    char leg;            /* 'o' callees, 'i' callers */
    char generation[96]; /* store generation at mint time */
    uint64_t qhash;      /* canonical-params hash */
    int hop;             /* watermark: last emitted row */
    int64_t node_id;
} trace_cursor_t;

/* Hash the params that define the traversal identity. A cursor replayed with
 * different params must fail loudly, never silently mis-skip. */
static uint64_t trace_params_hash(const char *project, const char *func_name, const char *direction,
                                  const char *mode, const char *param_name, int depth,
                                  bool include_tests, bool risk_labels, bool include_evidence,
                                  bool include_overrides, int limit, const char *args) {
    uint64_t h = 0xcbf29ce484222325ULL;
    h = cursor_fnv1a64(project ? project : "", h);
    h = cursor_fnv1a64("|", h);
    h = cursor_fnv1a64(func_name ? func_name : "", h);
    h = cursor_fnv1a64("|", h);
    h = cursor_fnv1a64(direction ? direction : "", h);
    h = cursor_fnv1a64("|", h);
    h = cursor_fnv1a64(mode ? mode : "", h);
    h = cursor_fnv1a64("|", h);
    h = cursor_fnv1a64(param_name ? param_name : "", h);
    char nums[64];
    /* Output budget changes only how many whole rows fit after the exact
     * watermark; it does not change graph identity. Excluding it lets a caller
     * follow a hard-floor instruction and raise max_output_tokens without
     * invalidating the cursor that reached that page. */
    snprintf(nums, sizeof(nums), "|%d|%d|%d|%d|%d", depth, include_tests ? 1 : 0,
             risk_labels ? 1 : 0, include_evidence ? 1 : 0, limit);
    h = cursor_fnv1a64(nums, h);
    /* include_overrides adds an optional section and never changes the rows.
     * It joins the identity only when set, so a cursor minted without it is
     * the token minted before the flag existed. */
    if (include_overrides) {
        h = cursor_fnv1a64("|include_overrides", h);
    }

    /* Explicit edge types define the traversed graph. Omitting them from the
     * cursor identity allowed a token minted for CALLS to resume an IMPORTS
     * traversal at an unrelated watermark. Preserve caller order: cursors
     * intentionally require unchanged arguments. */
    yyjson_doc *doc = args ? yyjson_read(args, strlen(args), 0) : NULL;
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    yyjson_val *types = root && yyjson_is_obj(root) ? yyjson_obj_get(root, "edge_types") : NULL;
    h = cursor_fnv1a64("|edge_types=", h);
    if (types && yyjson_is_arr(types)) {
        size_t index;
        size_t maximum;
        yyjson_val *value;
        yyjson_arr_foreach(types, index, maximum, value) {
            h = cursor_fnv1a64(yyjson_is_str(value) ? yyjson_get_str(value) : "<non-string>", h);
            h = cursor_fnv1a64(";", h);
        }
    }
    if (doc) {
        yyjson_doc_free(doc);
    }
    return h;
}

static void trace_cursor_encode(const trace_cursor_t *c, char *buf, size_t bufsz) {
    snprintf(buf, bufsz, "c1.%c.%s.%016llx.%d.%lld", c->leg, c->generation,
             (unsigned long long)c->qhash, c->hop, (long long)c->node_id);
}

/* Decode + validate. Returns NULL on success, else a static teaching error. */
static const char *trace_cursor_decode(const char *token, const char *current_generation,
                                       uint64_t expected_qhash, trace_cursor_t *out) {
    memset(out, 0, sizeof(*out));
    if (!token || strncmp(token, "c1.", 3) != 0) {
        return "invalid_cursor: unrecognized token — re-run the original query without 'cursor'";
    }
    const char *p = token + 3;
    if ((*p != 'o' && *p != 'i') || p[1] != '.') {
        return "invalid_cursor: unrecognized token — re-run the original query without 'cursor'";
    }
    out->leg = *p;
    p += 2; /* leg + '.' */
    const char *gen_end = strchr(p, '.');
    if (!gen_end || gen_end == p || (size_t)(gen_end - p) >= sizeof(out->generation)) {
        return "invalid_cursor: unrecognized token — re-run the original query without 'cursor'";
    }
    memcpy(out->generation, p, (size_t)(gen_end - p));
    out->generation[gen_end - p] = '\0';
    const char *hash_start = gen_end + 1;
    const char *hash_end = strchr(hash_start, '.');
    if (!hash_end || hash_end - hash_start != 16) {
        return "invalid_cursor: unrecognized token — re-run the original query without 'cursor'";
    }
    for (const char *digit = hash_start; digit < hash_end; digit++) {
        if (!isxdigit((unsigned char)*digit)) {
            return "invalid_cursor: unrecognized token — re-run the original query without "
                   "'cursor'";
        }
    }
    errno = 0;
    char *parsed_end = NULL;
    unsigned long long qh = strtoull(hash_start, &parsed_end, 16);
    if (errno == ERANGE || parsed_end != hash_end) {
        return "invalid_cursor: unrecognized token — re-run the original query without 'cursor'";
    }
    const char *hop_start = hash_end + 1;
    const char *hop_end = strchr(hop_start, '.');
    errno = 0;
    long parsed_hop = hop_end ? strtol(hop_start, &parsed_end, 10) : -1;
    if (!hop_end || hop_end == hop_start || errno == ERANGE || parsed_end != hop_end ||
        parsed_hop < 1 || parsed_hop > INT_MAX) {
        return "invalid_cursor: unrecognized token — re-run the original query without 'cursor'";
    }
    const char *node_start = hop_end + 1;
    errno = 0;
    long long nid = strtoll(node_start, &parsed_end, 10);
    if (node_start == parsed_end || errno == ERANGE || *parsed_end != '\0' || nid <= 0) {
        return "invalid_cursor: unrecognized token — re-run the original query without 'cursor'";
    }
    out->hop = (int)parsed_hop;
    out->qhash = qh;
    out->node_id = nid;
    if (out->qhash != expected_qhash) {
        return "cursor_params_mismatch: this cursor was issued for different arguments — "
               "pass the cursor back with ALL other arguments identical";
    }
    if (strcmp(out->generation, current_generation) != 0) {
        return "stale_cursor: the project was reindexed since this cursor was issued — "
               "re-run the original query without 'cursor' (node identities changed)";
    }
    return NULL;
}

/* Validate an exactly-issued watermark and return the first row after it.
 * Treating an arbitrary (hop,id) as an insertion point let syntactically valid
 * but edited cursors skip rows. The watermarked row must still exist in the
 * selected, test-filtered leg for this generation. */
static int trace_watermark_next_index(const cbm_traverse_result_t *tr, int hop, int64_t node_id) {
    for (int i = 0; i < tr->visited_count; i++) {
        if (tr->visited[i].hop == hop && tr->visited[i].node.id == node_id) {
            return i + SKIP_ONE;
        }
        if (tr->visited[i].hop > hop ||
            (tr->visited[i].hop == hop && tr->visited[i].node.id > node_id)) {
            break;
        }
    }
    return CBM_NOT_FOUND;
}

/* json-stringified tree for one trace leg: same grouped model as the text
 * output — {cols, groups:[{qn_prefix, rows:[[name,hop,...]]}]}. Optional
 * risk/args columns mirror the flags. */
static yyjson_mut_val *bfs_to_tree_json(yyjson_mut_doc *doc, cbm_traverse_result_t *tr,
                                        bool risk_labels, bool include_tests, bool data_flow,
                                        bool include_evidence,
                                        const trace_edge_context_t *edge_ctx) {
    yyjson_mut_val *leg = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, leg, "qn_rule",
                           "qn = qn_prefix == \"\" ? name : qn_prefix + \".\" + name");
    yyjson_mut_val *cols = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_str(doc, cols, "name");
    yyjson_mut_arr_add_str(doc, cols, "hop");
    if (risk_labels) {
        yyjson_mut_arr_add_str(doc, cols, "risk");
    }
    if (include_tests) {
        yyjson_mut_arr_add_str(doc, cols, "test");
    }
    /* Keep declaration order identical to row emission below: strategy,
     * confidence, then args (#1542) — enabling data_flow must never put args
     * under a strategy column. */
    if (include_evidence) {
        yyjson_mut_arr_add_str(doc, cols, "strategy");
        yyjson_mut_arr_add_str(doc, cols, "confidence");
    }
    if (data_flow) {
        yyjson_mut_arr_add_str(doc, cols, "args");
    }
    yyjson_mut_obj_add_val(doc, leg, "cols", cols);
    yyjson_mut_val *groups = yyjson_mut_arr(doc);
    yyjson_mut_val *cur_rows = NULL;
    char *cur_group = NULL;
    bool have_group = false;
    for (int i = 0; i < tr->visited_count; i++) {
        if (!include_tests && is_test_file(tr->visited[i].node.file_path)) {
            continue;
        }
        const char *qn =
            tr->visited[i].node.qualified_name ? tr->visited[i].node.qualified_name : "";
        size_t plen = sg_qn_prefix_len(qn, tr->visited[i].node.name);
        if (!have_group || strlen(cur_group) != plen || memcmp(cur_group, qn, plen) != 0) {
            char *next_group = cbm_strndup(qn, plen);
            if (!next_group) {
                continue;
            }
            free(cur_group);
            cur_group = next_group;
            have_group = true;
            yyjson_mut_val *g = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, g, "qn_prefix", cur_group);
            cur_rows = yyjson_mut_arr(doc);
            yyjson_mut_obj_add_val(doc, g, "rows", cur_rows);
            yyjson_mut_arr_add_val(groups, g);
        }
        yyjson_mut_val *row = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_strcpy(doc, row, plen ? qn + plen + 1 : qn);
        yyjson_mut_arr_add_int(doc, row, tr->visited[i].hop);
        if (risk_labels) {
            yyjson_mut_arr_add_str(doc, row, cbm_risk_label(cbm_hop_to_risk(tr->visited[i].hop)));
        }
        if (include_tests) {
            yyjson_mut_arr_add_bool(doc, row, is_test_file(tr->visited[i].node.file_path));
        }
        const cbm_edge_info_t *predecessor = (data_flow || include_evidence)
                                                 ? trace_predecessor_edge(edge_ctx, &tr->visited[i])
                                                 : NULL;
        if (include_evidence) {
            const char *ev_class = NULL;
            double ev_conf = -1.0;
            if (trace_edge_evidence(predecessor, &ev_class, &ev_conf)) {
                yyjson_mut_arr_add_strcpy(doc, row, ev_class ? ev_class : "");
                if (ev_conf >= 0.0) {
                    yyjson_mut_arr_add_real(doc, row, ev_conf);
                } else {
                    yyjson_mut_arr_add_null(doc, row);
                }
            } else {
                /* The root hop has no inbound edge and non-CALLS edges record
                 * no strategy. The tree path emits "-" placeholders to keep the
                 * column count fixed; json says null, which is the same promise
                 * in a form a structured caller can test. */
                yyjson_mut_arr_add_null(doc, row);
                yyjson_mut_arr_add_null(doc, row);
            }
        }
        if (data_flow) {
            const trace_param_row_t *pf_row = trace_row_param_filter(edge_ctx, &tr->visited[i]);
            if (pf_row) {
                yyjson_mut_val *av = trace_edge_args_filtered_json(
                    doc, predecessor, edge_ctx->inbound, &pf_row->match_params);
                if (av) {
                    yyjson_mut_arr_add_val(row, av);
                } else {
                    yyjson_mut_arr_add_str(doc, row, "");
                }
            } else {
                size_t alen = 0;
                const char *ea = trace_edge_args(predecessor, &alen);
                if (ea && alen > 0) {
                    yyjson_mut_val *av = yyjson_mut_rawn(doc, ea, alen);
                    if (av) {
                        yyjson_mut_arr_add_val(row, av);
                    } else {
                        yyjson_mut_arr_add_str(doc, row, "");
                    }
                } else {
                    yyjson_mut_arr_add_str(doc, row, "");
                }
            }
        }
        yyjson_mut_arr_add_val(cur_rows, row);
    }
    free(cur_group);
    yyjson_mut_obj_add_val(doc, leg, "groups", groups);
    return leg;
}

/* Tree-format trace leg: rows grouped by qn-prefix (printed once), each row
 * `name hop` — same data as the TOON table, prefix-factored. Test-file rows
 * honor include_tests exactly like bfs_to_toon_table. Rows arrive in
 * canonical (hop,id) order; grouping re-sorts by (prefix, hop, id) so
 * same-module rows are adjacent (Lost-in-Distance) while hop stays visible. */
static int tree_hop_cmp_qn(const void *pa, const void *pb) {
    const cbm_node_hop_t *a = (const cbm_node_hop_t *)pa;
    const cbm_node_hop_t *b = (const cbm_node_hop_t *)pb;
    const char *qa = a->node.qualified_name ? a->node.qualified_name : "";
    const char *qb = b->node.qualified_name ? b->node.qualified_name : "";
    int c = strcmp(qa, qb);
    if (c != 0) {
        return c;
    }
    return a->hop - b->hop;
}

static void bfs_to_tree_table(cbm_sb_t *sb, const char *key, cbm_traverse_result_t *tr,
                              bool include_tests, bool include_evidence,
                              const trace_edge_context_t *edge_ctx) {
    int visible = 0;
    for (int i = 0; i < tr->visited_count; i++) {
        if (!include_tests && is_test_file(tr->visited[i].node.file_path)) {
            continue;
        }
        visible++;
    }
    char buf[CBM_SZ_256];
    snprintf(buf, sizeof(buf),
             "%s: %d  (rows: name hop%s%s; qn = group prefix empty ? "
             "name : prefix + \".\" + name; \"\" marks empty prefix)\n",
             key, visible, include_tests ? " test" : "",
             include_evidence ? " strategy confidence" : "");
    cbm_sb_append(sb, buf);
    cbm_node_hop_t *ordered = visible > 0 ? malloc((size_t)visible * sizeof(*ordered)) : NULL;
    bool ordered_owned = ordered != NULL;
    int ordered_count = 0;
    for (int i = 0; i < tr->visited_count; i++) {
        if (!include_tests && is_test_file(tr->visited[i].node.file_path)) {
            continue;
        }
        if (ordered) {
            ordered[ordered_count++] = tr->visited[i];
        }
    }
    if (!ordered && tr->visited_count > 0) {
        /* The caller already applied the test filter; in the allocation
         * failure path retain lossless rows in canonical order. */
        ordered = tr->visited;
        ordered_count = tr->visited_count;
    }
    if (ordered_count > 1) {
        qsort(ordered, (size_t)ordered_count, sizeof(*ordered), tree_hop_cmp_qn);
    }
    char *cur_group = NULL;
    for (int i = 0; i < ordered_count; i++) {
        const char *qn = ordered[i].node.qualified_name ? ordered[i].node.qualified_name : "";
        size_t plen = sg_qn_prefix_len(qn, ordered[i].node.name);
        if (!cur_group || strlen(cur_group) != plen || memcmp(cur_group, qn, plen) != 0) {
            char *next_group = cbm_strndup(qn, plen);
            if (!next_group) {
                continue;
            }
            free(cur_group);
            cur_group = next_group;
            cbm_sb_append(sb, cur_group[0] ? cur_group : "\"\"");
            cbm_sb_append(sb, ":\n");
        }
        cbm_tree_row_begin(sb);
        cbm_tree_cell_str(sb, plen ? qn + plen + 1 : qn, true);
        cbm_tree_cell_int(sb, ordered[i].hop, false);
        if (include_tests) {
            cbm_tree_cell_bool(sb, is_test_file(ordered[i].node.file_path), false);
        }
        const char *ev_class = NULL;
        double ev_conf = -1.0;
        const cbm_edge_info_t *predecessor =
            include_evidence ? trace_predecessor_edge(edge_ctx, &ordered[i]) : NULL;
        if (include_evidence && trace_edge_evidence(predecessor, &ev_class, &ev_conf)) {
            cbm_tree_cell_str(sb, ev_class, false);
            if (ev_conf >= 0.0) {
                cbm_tree_cell_real(sb, ev_conf, false);
            } else {
                cbm_tree_cell_str(sb, "-", false);
            }
        } else if (include_evidence) {
            /* The root hop has no inbound edge, and non-CALLS edges record no
             * strategy. Emit placeholders so the column count stays fixed —
             * a ragged table is worse to parse than an explicit "-". */
            cbm_tree_cell_str(sb, "-", false);
            cbm_tree_cell_str(sb, "-", false);
        }
        cbm_tree_row_end(sb);
    }
    free(cur_group);
    if (ordered_owned) {
        free(ordered);
    }
}

/* Grouping removes repeated QN prefixes, but for singleton/scattered legs its
 * rule and group headers cost more than a direct qn column. Both encodings are
 * lossless, so choose the smaller serialized response instead of assuming a
 * directory always wins. */
static void bfs_to_adaptive_tree_table(cbm_sb_t *sb, const char *key, cbm_traverse_result_t *tr,
                                       bool include_tests, bool include_evidence,
                                       const trace_edge_context_t *edge_ctx) {
    cbm_sb_t grouped;
    cbm_sb_init(&grouped);
    bfs_to_tree_table(&grouped, key, tr, include_tests, include_evidence, edge_ctx);
    char *grouped_text = cbm_sb_finish(&grouped);

    cbm_sb_t flat;
    cbm_sb_init(&flat);
    bfs_to_toon_table(&flat, key, tr, false, include_tests, false, include_evidence, edge_ctx);
    char *flat_text = cbm_sb_finish(&flat);
    if (flat_text && (!grouped_text || strlen(flat_text) < strlen(grouped_text))) {
        cbm_sb_append(sb, flat_text);
    } else if (grouped_text) {
        cbm_sb_append(sb, grouped_text);
    }
    free(flat_text);
    free(grouped_text);
}

/* Why a list may lack something: `unresolved`, see trace_call_coverage(). */
static const char *trace_missing(const char *leg, bool unresolved) {
    return !unresolved                    ? NULL
           : strcmp(leg, "callers") == 0 ? "some calls of a function with this name could not be resolved: "
                                           "callers may be missing"
                                         : "some calls in these functions could not be resolved: callees may be missing";
}

static void trace_notes_tree(cbm_sb_t *sb, const char *leg, const cbm_traverse_result_t *view,
                             const trace_edge_context_t *ctx, bool unseen, bool unresolved) {
    char key[CBM_SZ_64];
    char *guesses = trace_guesses(view, ctx, unseen);
    if (guesses) {
        snprintf(key, sizeof(key), "%s_uncertain", leg);
        cbm_tree_scalar_str(sb, key, guesses);
        free(guesses);
    }
    if (trace_missing(leg, unresolved)) {
        snprintf(key, sizeof(key), "%s_incomplete", leg);
        cbm_tree_scalar_str(sb, key, trace_missing(leg, unresolved));
    }
}

static void trace_add_note(yyjson_mut_doc *doc, yyjson_mut_val *root, const char *leg,
                           const char *what, const char *text) {
    char key[CBM_SZ_64];
    snprintf(key, sizeof(key), "%s_%s", leg, what);
    if (text) {
        yyjson_mut_obj_add(root, yyjson_mut_strcpy(doc, key), yyjson_mut_strcpy(doc, text));
    }
}

static void trace_notes_json(yyjson_mut_doc *doc, yyjson_mut_val *root, const char *leg,
                             const cbm_traverse_result_t *view, const trace_edge_context_t *ctx,
                             bool unseen, bool unresolved) {
    char *guesses = trace_guesses(view, ctx, unseen);
    trace_add_note(doc, root, leg, "uncertain", guesses);
    trace_add_note(doc, root, leg, "incomplete", trace_missing(leg, unresolved));
    free(guesses);
}

static void trace_emit_omitted_optional_fields_tree(cbm_sb_t *sb, bool risk_labels, bool data_flow,
                                                    bool include_evidence) {
    char names[CBM_SZ_64] = "";
    size_t used = 0;
    if (risk_labels) {
        used += (size_t)snprintf(names + used, sizeof(names) - used, "risk");
    }
    if (data_flow) {
        used += (size_t)snprintf(names + used, sizeof(names) - used, "%sargs", used ? "," : "");
    }
    if (include_evidence) {
        (void)snprintf(names + used, sizeof(names) - used, "%sstrategy,confidence",
                       used ? "," : "");
    }
    cbm_tree_scalar_str(sb, "omitted_optional_fields", names);
}

static void trace_emit_omitted_optional_fields_json(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                                    bool risk_labels, bool data_flow,
                                                    bool include_evidence) {
    yyjson_mut_val *names = yyjson_mut_arr(doc);
    if (risk_labels) {
        yyjson_mut_arr_add_str(doc, names, "risk");
    }
    if (data_flow) {
        yyjson_mut_arr_add_str(doc, names, "args");
    }
    if (include_evidence) {
        yyjson_mut_arr_add_str(doc, names, "strategy");
        yyjson_mut_arr_add_str(doc, names, "confidence");
    }
    yyjson_mut_obj_add_val(doc, root, "omitted_optional_fields", names);
}

/* Clamp a client-supplied traversal depth to the MCP ceiling (cbm_mcp_max_depth),
 * WARN-logging when it does so — never a silent truncation (#887). An unclamped
 * `depth` would drive the shared cbm_store_bfs to an arbitrary hop count. */
static int clamp_mcp_depth(int depth, const char *tool) {
    int cap = cbm_mcp_max_depth();
    if (depth > cap) {
        char req_buf[16];
        char cap_buf[16];
        snprintf(req_buf, sizeof(req_buf), "%d", depth);
        snprintf(cap_buf, sizeof(cap_buf), "%d", cap);
        cbm_log_warn("mcp.depth_capped", "tool", tool, "requested", req_buf, "cap", cap_buf);
        return cap;
    }
    return depth;
}

typedef struct {
    const cbm_node_t *roots;
    int root_count;
    const cbm_traverse_result_t *outbound;
    const cbm_traverse_result_t *inbound;
    bool include_tests;
    bool do_outbound;
    bool do_inbound;
} trace_coverage_scope_t;

typedef struct {
    cbm_store_t *store;
    const char *project;
    CBMHashTable *callers;
    CBMHashTable *targets;
    bool unresolved_out;
    bool unresolved_in;
} trace_coverage_match_t;

static bool trace_coverage_add_node(CBMHashTable *table, const cbm_node_t *node) {
    if (!table || !node->qualified_name) {
        return true;
    }
    cbm_ht_set(table, node->qualified_name, (void *)node);
    return cbm_ht_has(table, node->qualified_name);
}

static bool trace_coverage_add_visited(CBMHashTable *table, const cbm_traverse_result_t *tr,
                                       bool include_tests) {
    if (!table) {
        return true;
    }
    for (int i = 0; i < tr->visited_count; i++) {
        const cbm_node_t *node = &tr->visited[i].node;
        if ((include_tests || !is_test_file(node->file_path)) &&
            !trace_coverage_add_node(table, node)) {
            return false;
        }
    }
    return true;
}

static bool trace_coverage_build_sets(trace_coverage_match_t *match,
                                      const trace_coverage_scope_t *scope) {
    for (int i = 0; i < scope->root_count; i++) {
        if (!trace_coverage_add_node(match->callers, &scope->roots[i]) ||
            !trace_coverage_add_node(match->targets, &scope->roots[i])) {
            return false;
        }
    }
    return trace_coverage_add_visited(match->callers, scope->outbound, scope->include_tests) &&
           trace_coverage_add_visited(match->targets, scope->inbound, scope->include_tests);
}

static bool trace_coverage_may_target_project(const trace_coverage_match_t *match,
                                              const char *name) {
    if (!name || !name[0]) {
        return true;
    }
    cbm_node_t *nodes = NULL;
    int count = 0;
    int rc = cbm_store_find_nodes_by_name(match->store, match->project, name, &nodes, &count);
    /* An unsuccessful lookup cannot prove that the callee is outside the
     * project. Free the allocated result even when it contains zero rows.
     * Every row is asked, typed-only ones too (cbm.h CBM_PROP_TYPED_ONLY): the
     * question is whether ANY row could be the target, and its safe answer is
     * yes, so no row is dropped first. */
    bool possible = rc != CBM_STORE_OK;
    for (int i = 0; i < count && !possible; i++) {
        const char *label = nodes[i].label;
        possible = label && strcmp(label, "File") != 0 && strcmp(label, "Folder") != 0 &&
                   strcmp(label, "Project") != 0 && strcmp(label, "Module") != 0 &&
                   strcmp(label, "Package") != 0 && strcmp(label, "Section") != 0;
    }
    cbm_store_free_nodes(nodes, count);
    return possible;
}

static void trace_coverage_match_site(trace_coverage_match_t *match, const char *rel_path,
                                      yyjson_val *site) {
    const char *caller = yyjson_get_str(yyjson_obj_get(site, "caller"));
    const char *leaf = yyjson_get_str(yyjson_obj_get(site, "leaf"));
    const cbm_node_t *caller_node =
        match->callers && caller ? cbm_ht_get(match->callers, caller) : NULL;
    int line = yyjson_get_int(yyjson_obj_get(site, "line"));
    /* The producer joins the exact byte span to the extractor's innermost
     * caller. Check its file and source range too; never match a containing
     * factory merely because its range overlaps. */
    if (caller_node && caller_node->file_path && strcmp(caller_node->file_path, rel_path) == 0 &&
        (line <= 0 || (line >= caller_node->start_line && line <= caller_node->end_line)) &&
        trace_coverage_may_target_project(match, leaf)) {
        match->unresolved_out = true;
    }
}

static void trace_coverage_match_row(trace_coverage_match_t *match, const cbm_coverage_row_t *row) {
    yyjson_doc *detail = yyjson_read(row->detail, strlen(row->detail), 0);
    yyjson_val *sites = detail ? yyjson_doc_get_root(detail) : NULL;
    if (!yyjson_is_arr(sites)) {
        match->unresolved_out = true;
    } else {
        size_t idx;
        size_t max;
        yyjson_val *site;
        yyjson_arr_foreach(sites, idx, max, site) {
            if (!yyjson_is_obj(site) || yyjson_get_bool(yyjson_obj_get(site, "truncated"))) {
                match->unresolved_out = true;
                break;
            }
            trace_coverage_match_site(match, row->rel_path, site);
        }
    }
    if (detail) {
        yyjson_doc_free(detail);
    }
}

typedef struct {
    trace_coverage_match_t *match;
    CBMHashTable *files;
    bool ok;
} trace_coverage_query_t;

static void trace_coverage_query_file(const char *key, void *value, void *userdata) {
    (void)key;
    const cbm_node_t *caller = value;
    trace_coverage_query_t *query = userdata;
    const char *path = caller->file_path;
    if (!query->ok || query->match->unresolved_out || !path || cbm_ht_has(query->files, path)) {
        return;
    }
    cbm_ht_set(query->files, path, value);
    if (!cbm_ht_has(query->files, path)) {
        query->ok = false;
        return;
    }
    cbm_coverage_row_t *rows = NULL;
    int count = 0;
    query->ok = cbm_store_coverage_get_unresolved_path(query->match->store, query->match->project,
                                                       path, &rows, &count) == CBM_STORE_OK;
    for (int i = 0; query->ok && i < count; i++) {
        trace_coverage_match_row(query->match, &rows[i]);
    }
    cbm_store_free_coverage(rows, count);
}

static void trace_coverage_query_candidate(const char *key, void *value, void *userdata) {
    (void)value;
    trace_coverage_query_t *query = userdata;
    if (!query->ok || query->match->unresolved_in) {
        return;
    }
    query->ok =
        cbm_store_coverage_has_unresolved_candidate(query->match->store, query->match->project, key,
                                                    &query->match->unresolved_in) == CBM_STORE_OK;
}

static bool trace_coverage_query_evidence(trace_coverage_match_t *match,
                                          const trace_coverage_scope_t *scope) {
    trace_coverage_query_t query = {.match = match, .ok = true};
    if (scope->do_outbound) {
        query.files = cbm_ht_create(0);
        if (!query.files) {
            return false;
        }
        cbm_ht_foreach(match->callers, trace_coverage_query_file, &query);
        cbm_ht_free(query.files);
    }
    if (scope->do_inbound) {
        cbm_ht_foreach(match->targets, trace_coverage_query_candidate, &query);
    }
    return query.ok;
}

static bool trace_coverage_meta_available(cbm_store_t *store, const char *project) {
    cbm_coverage_meta_t meta = {0};
    int rc = cbm_store_coverage_meta_get(store, project, &meta);
    bool available = rc == CBM_STORE_OK &&
                     meta.coverage_version >= CBM_UNRESOLVED_CALL_COVERAGE_VERSION &&
                     meta.unresolved_calls_complete;
    cbm_store_coverage_meta_clear(&meta);
    return available;
}

static void trace_call_coverage(cbm_store_t *store, const char *project,
                                const trace_coverage_scope_t *scope, bool includes_calls,
                                bool *unresolved_out, bool *unresolved_in) {
    if (!includes_calls) {
        return;
    }
    trace_coverage_match_t match = {.store = store,
                                    .project = project,
                                    .callers = scope->do_outbound ? cbm_ht_create(0) : NULL,
                                    .targets = scope->do_inbound ? cbm_ht_create(0) : NULL};
    bool ok = trace_coverage_meta_available(store, project) &&
              (!scope->do_outbound || match.callers) && (!scope->do_inbound || match.targets) &&
              trace_coverage_build_sets(&match, scope) &&
              trace_coverage_query_evidence(&match, scope);
    *unresolved_out = ok ? match.unresolved_out : scope->do_outbound;
    *unresolved_in = ok ? match.unresolved_in : scope->do_inbound;
    cbm_ht_free(match.callers);
    cbm_ht_free(match.targets);
}

typedef enum {
    TRACE_RECURSION_UNKNOWN = -1,
    TRACE_RECURSION_FALSE,
    TRACE_RECURSION_TRUE,
} trace_recursion_flag_t;
/* Use the same roots as bfs_union_same_name, rather than borrowing a callee's
 * flag or selecting just one definition/stub. UNKNOWN: a root carries no flag;
 * TRUE: at least one root records it. This is a stored analysis signal, not
 * evidence that a resolved self-call was dropped. */
static trace_recursion_flag_t trace_recursion_metadata(const cbm_node_t *nodes, int node_count) {
    trace_recursion_flag_t flag = TRACE_RECURSION_FALSE;
    for (int i = 0; i < node_count && flag != TRACE_RECURSION_TRUE; i++) {
        const char *properties = nodes[i].properties_json;
        yyjson_doc *doc = properties ? yyjson_read(properties, strlen(properties), 0) : NULL;
        yyjson_val *value = yyjson_obj_get(yyjson_doc_get_root(doc), "self_recursive");
        if (!yyjson_is_bool(value)) {
            flag = TRACE_RECURSION_UNKNOWN;
        } else if (yyjson_get_bool(value)) {
            flag = TRACE_RECURSION_TRUE;
        }
        yyjson_doc_free(doc);
    }
    return flag;
}

static void trace_recursion_tree(cbm_sb_t *sb, trace_recursion_flag_t flag, bool includes_calls) {
    if (flag == TRACE_RECURSION_UNKNOWN) {
        cbm_sb_append(sb, "self_recursive: null\n");
    } else {
        cbm_tree_scalar_bool(sb, "self_recursive", flag == TRACE_RECURSION_TRUE);
    }
    if (includes_calls) {
        cbm_tree_scalar_str(sb, "self_call_policy", "omitted");
    }
}

static void trace_recursion_json(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                 trace_recursion_flag_t flag, bool includes_calls) {
    if (flag == TRACE_RECURSION_UNKNOWN) {
        yyjson_mut_obj_add_null(doc, root, "self_recursive");
    } else {
        yyjson_mut_obj_add_bool(doc, root, "self_recursive", flag == TRACE_RECURSION_TRUE);
    }
    if (includes_calls) {
        yyjson_mut_obj_add_str(doc, root, "self_call_policy", "omitted");
    }
}

static char *trace_stored_graph(cbm_mcp_server_t *srv, const char *args) {
    char *func_name = cbm_mcp_get_string_arg(args, "function_name");
    char *project = get_project_arg(args);
    cbm_store_t *store = resolve_store(srv, project);
    char *direction = cbm_mcp_get_string_arg(args, "direction");
    char *mode = cbm_mcp_get_string_arg(args, "mode");
    char *param_name = cbm_mcp_get_string_arg(args, "parameter_name");
    int depth = cbm_mcp_get_int_arg(args, "depth", MCP_DEFAULT_DEPTH);
    depth = clamp_mcp_depth(depth, "trace_call_path");
    /* Per-direction node budget for the BFS working set. The old fixed
     * MCP_BFS_LIMIT silently truncated hub traces at 100 nodes with no
     * signal; now the limit is a documented parameter and hitting it emits
     * `truncated: true` (never a silent truncation — same policy as the
     * depth clamp, #887). */
    int trace_limit = cbm_mcp_get_int_arg(args, "limit", MCP_BFS_LIMIT);
    if (trace_limit < 1) {
        trace_limit = 1;
    }
    if (trace_limit > MCP_BFS_LIMIT_MAX) {
        trace_limit = MCP_BFS_LIMIT_MAX;
    }
    int max_output_tokens = cbm_mcp_get_int_arg(args, "max_output_tokens", 3200);
    if (max_output_tokens < 128) {
        max_output_tokens = 128;
    } else if (max_output_tokens > 1000000) {
        max_output_tokens = 1000000;
    }
    size_t output_budget_bytes =
        (size_t)max_output_tokens * (size_t)MCP_OUTPUT_BYTES_PER_TOKEN_ESTIMATE;
    bool risk_labels = cbm_mcp_get_bool_arg(args, "risk_labels");
    bool include_tests = cbm_mcp_get_bool_arg(args, "include_tests");
    bool include_overrides = cbm_mcp_get_bool_arg(args, "include_overrides");
    /* Off by default: two extra columns on every row is exactly the kind of
     * inflation the tree format exists to avoid. Opt in when you need to judge
     * whether an edge is trustworthy. */
    bool include_evidence = cbm_mcp_get_bool_arg(args, "include_evidence");

    if (!func_name) {
        free(project);
        free(direction);
        free(mode);
        free(param_name);
        return cbm_mcp_text_result("function_name is required", true);
    }
    if (!store) {
        char *_err = build_project_list_error(srv, "project not found or not indexed");
        char *_res = cbm_mcp_text_result(_err, true);
        free(_err);
        free(func_name);
        free(project);
        free(direction);
        free(mode);
        free(param_name);
        return _res;
    }

    char *not_indexed = verify_project_indexed(store, project);
    if (not_indexed) {
        free(func_name);
        free(project);
        free(direction);
        free(mode);
        free(param_name);
        return not_indexed;
    }

    /* Pagination: decode + validate the resume cursor (if any) against the
     * current store generation and the canonical params. Errors teach the
     * recovery action instead of silently restarting from page 1. */
    char generation[96];
    (void)cbm_store_generation(store, generation, sizeof(generation));
    char *cursor_arg = cbm_mcp_get_string_arg(args, "cursor");
    trace_cursor_t cur = {0};
    bool have_cursor = false;
    /* A "legacy" generation (pre-migration DB, e.g. opened read-only before
     * any reindex) offers NO staleness detection: "legacy" == "legacy" across
     * rebuilds, so a stale watermark would silently resume on wrong node ids.
     * Cursors are therefore never minted nor accepted under it. */
    bool gen_legacy = strcmp(generation, "legacy") == 0;
    if (gen_legacy && cursor_arg && cursor_arg[0]) {
        free(cursor_arg);
        free(func_name);
        free(project);
        free(direction);
        free(mode);
        free(param_name);
        return cbm_mcp_text_result(
            "cursor_unsupported: this project's index predates generation tracking, so cursor "
            "staleness cannot be detected. Re-call with a higher 'limit' instead, or re-index "
            "the project to enable pagination.",
            true);
    }
    if (cursor_arg && cursor_arg[0]) {
        uint64_t qh = trace_params_hash(project, func_name, direction ? direction : "both", mode,
                                        param_name, depth, include_tests, risk_labels,
                                        include_evidence, include_overrides, trace_limit, args);
        const char *cerr = trace_cursor_decode(cursor_arg, generation, qh, &cur);
        if (cerr) {
            free(cursor_arg);
            free(func_name);
            free(project);
            free(direction);
            free(mode);
            free(param_name);
            return cbm_mcp_text_result(cerr, true);
        }
        have_cursor = true;
    }
    free(cursor_arg);
    if (!direction) {
        direction = heap_strdup("both");
    }
    /* Teaching error: an unknown direction used to silently produce an empty
     * trace (both leg flags false) — a field-eval agent burned four calls on
     * "callers"/"callees". */
    if (strcmp(direction, "inbound") != 0 && strcmp(direction, "outbound") != 0 &&
        strcmp(direction, "both") != 0) {
        char errbuf[CBM_SZ_256];
        snprintf(errbuf, sizeof(errbuf),
                 "invalid direction \"%s\" — use \"inbound\" (callers), \"outbound\" (callees), "
                 "or \"both\"",
                 direction);
        free(func_name);
        free(project);
        free(direction);
        free(mode);
        free(param_name);
        return cbm_mcp_text_result(errbuf, true);
    }
    if (have_cursor && ((cur.leg == 'o' && strcmp(direction, "inbound") == 0) ||
                        (cur.leg == 'i' && strcmp(direction, "outbound") == 0))) {
        free(func_name);
        free(project);
        free(direction);
        free(mode);
        free(param_name);
        return cbm_mcp_text_result(
            "invalid_cursor: cursor leg is incompatible with the requested direction — "
            "re-run the original query without 'cursor'",
            true);
    }

    /* Find the node by name. If the bare-name lookup misses, fall back to
     * qualified_name so callers passing a fully-qualified identifier (which
     * the not-found hint actually recommends) hit the same path. The QN
     * lookup uses the same scan_node helper as the bare lookup, so the
     * shallow struct copy below transfers ownership of the strdup'd string
     * fields cleanly and cbm_store_free_nodes will free them. */
    cbm_node_t *nodes = NULL;
    int node_count = 0;
    cbm_store_find_nodes_by_name(store, project, func_name, &nodes, &node_count);

    if (node_count == 0) {
        cbm_node_t qn_node = {0};
        if (cbm_store_find_node_by_qn(store, project, func_name, &qn_node) == CBM_STORE_OK) {
            /* A zero-row name lookup still returns its allocated (empty)
             * array; release it before the fallback replaces the pointer. */
            cbm_store_free_nodes(nodes, 0);
            nodes = malloc(sizeof(cbm_node_t));
            if (nodes) {
                nodes[0] = qn_node;
                node_count = 1;
            } else {
                free_node_contents(&qn_node);
            }
        }
    }
    if (node_count == 0) {
        /* A bare base QN names every signature-qualified overload (#2061);
         * several overloads report ambiguity below like same-named nodes. */
        cbm_store_free_nodes(nodes, 0);
        nodes = NULL;
        cbm_store_find_nodes_by_qn_base(store, project, func_name, false, &nodes, &node_count);
    }
    if (node_count == 0) {
        cbm_store_free_nodes(nodes, 0);
        nodes = NULL;
        cbm_store_find_nodes_by_qn_suffix(store, project, func_name, &nodes, &node_count);
    }
    if (node_count == 0) {
        cbm_store_free_nodes(nodes, 0);
        nodes = NULL;
        cbm_store_find_nodes_by_qn_base(store, project, func_name, true, &nodes, &node_count);
    }

    if (node_count == 0) {
        yyjson_mut_doc *error_doc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *error_obj = yyjson_mut_obj(error_doc);
        yyjson_mut_doc_set_root(error_doc, error_obj);
        yyjson_mut_obj_add_str(error_doc, error_obj, "error", "function not found");
        yyjson_mut_obj_add_strcpy(error_doc, error_obj, "function_name", func_name);
        yyjson_mut_obj_add_str(error_doc, error_obj, "hint",
                               "Use search_graph(name_pattern=...) to find the exact qualified "
                               "name, then pass it to trace_path.");
        char *error_json = yy_doc_to_str(error_doc);
        yyjson_mut_doc_free(error_doc);
        free(func_name);
        free(project);
        free(direction);
        free(mode);
        free(param_name);
        cbm_store_free_nodes(nodes, 0);
        char *result = cbm_mcp_text_result(error_json ? error_json : "function not found", true);
        free(error_json);
        return result;
    }

    /* Disambiguate same-named matches: prefer the real definition, and report
     * ambiguity (rather than silently tracing nodes[0]) on a genuine tie. */
    bool trace_ambiguous = false;
    int sel = pick_resolved_node(nodes, node_count, &trace_ambiguous);
    if (trace_ambiguous) {
        char *result = snippet_suggestions(func_name, nodes, node_count);
        free(func_name);
        free(project);
        free(direction);
        free(mode);
        free(param_name);
        cbm_store_free_nodes(nodes, node_count);
        return result;
    }

    /* Response encoding: tree tables by default; format:"json" emits the
     * same grouped model as structured JSON. */
    char *trace_format = cbm_mcp_get_string_arg(args, "format");
    bool trace_legacy_json = trace_format && strcmp(trace_format, "json") == 0;
    free(trace_format);

    /* Edge types: explicit > default */
    const char *edge_types[MCP_COL_16];
    int edge_type_count = 0;
    yyjson_doc *et_doc_keep = resolve_trace_edge_types(args, edge_types, &edge_type_count);

    /* Run BFS for each requested direction.
     * IMPORTANT: emitters borrow node-string pointers — traversal results
     * must stay alive until after serialization. */
    bool do_outbound = strcmp(direction, "outbound") == 0 || strcmp(direction, "both") == 0;
    bool do_inbound = strcmp(direction, "inbound") == 0 || strcmp(direction, "both") == 0;

    cbm_traverse_result_t tr_out = {0};
    cbm_traverse_result_t tr_in = {0};

    bool data_flow = mode && strcmp(mode, "data_flow") == 0;
    bool need_edge_data = data_flow || include_evidence;
    bool trace_includes_calls = false;
    for (int i = 0; i < edge_type_count; i++) {
        trace_includes_calls |= strcmp(edge_types[i], "CALLS") == 0;
    }
    int edge_data_limit = need_edge_data || trace_includes_calls ? MCP_BFS_LIMIT_MAX : 0;

    (void)sel; /* union across all same-name nodes — see bfs_union_same_name (#546) */

    /* Traverse with the SAFETY ceiling (not the page size): the recursive CTE
     * enumerates the full depth-bounded reachable set regardless of LIMIT, so
     * materializing up to MCP_BFS_LIMIT_MAX rows costs the same traversal —
     * and gives exact totals plus the rows every later page needs. The page
     * size (trace_limit) only bounds what THIS response emits. */
    int traversal_rc = CBM_STORE_OK;
    if (do_outbound) {
        traversal_rc =
            bfs_union_same_name(store, nodes, node_count, "outbound", edge_types, edge_type_count,
                                depth, MCP_BFS_LIMIT_MAX, edge_data_limit, &tr_out);
    }
    if (traversal_rc == CBM_STORE_OK && do_inbound) {
        traversal_rc =
            bfs_union_same_name(store, nodes, node_count, "inbound", edge_types, edge_type_count,
                                depth, MCP_BFS_LIMIT_MAX, edge_data_limit, &tr_in);
    }
    if (traversal_rc != CBM_STORE_OK) {
        cbm_store_traverse_free(&tr_out);
        cbm_store_traverse_free(&tr_in);
        cbm_store_free_nodes(nodes, node_count);
        free(func_name);
        free(project);
        free(direction);
        free(mode);
        free(param_name);
        if (et_doc_keep) {
            yyjson_doc_free(et_doc_keep);
        }
        return cbm_mcp_text_result("trace traversal failed; inspect index_status and retry", true);
    }
    if (!include_tests) {
        trace_filter_test_rows(&tr_out);
        trace_filter_test_rows(&tr_in);
    }
    bool out_unseen = !need_edge_data && tr_out.edges_truncated;
    bool in_unseen = !need_edge_data && tr_in.edges_truncated;
    if (!need_edge_data) { /* nobody asked for the edges, so nothing that was asked for is cut off */
        tr_out.edges_truncated = tr_in.edges_truncated = false;
    }
    bool has_param_filter = data_flow && param_name && param_name[0];
    trace_param_filter_t out_param_filter = {0};
    trace_param_filter_t in_param_filter = {0};
    if (has_param_filter) {
        if (do_outbound) {
            trace_filter_by_param(&tr_out, nodes, node_count, false, param_name, &out_param_filter);
        }
        if (do_inbound) {
            trace_filter_by_param(&tr_in, nodes, node_count, true, param_name, &in_param_filter);
        }
    }

    /* Page windows in canonical (hop,id) order. Legs drain in a fixed order
     * (callees, then callers); a resume cursor starts its leg at the row
     * after the watermark, and a page that finishes one leg with budget to
     * spare continues into the next. */
    int out_start = 0;
    int in_start = 0;
    if (have_cursor) {
        int watermark_next = CBM_NOT_FOUND;
        if (cur.leg == 'o') {
            watermark_next = trace_watermark_next_index(&tr_out, cur.hop, cur.node_id);
            out_start = watermark_next;
        } else {
            out_start = tr_out.visited_count; /* callees leg already drained */
            watermark_next = trace_watermark_next_index(&tr_in, cur.hop, cur.node_id);
            in_start = watermark_next;
        }
        if (watermark_next == CBM_NOT_FOUND) {
            trace_param_filter_free(&out_param_filter);
            trace_param_filter_free(&in_param_filter);
            cbm_store_traverse_free(&tr_out);
            cbm_store_traverse_free(&tr_in);
            cbm_store_free_nodes(nodes, node_count);
            free(func_name);
            free(project);
            free(direction);
            free(mode);
            free(param_name);
            if (et_doc_keep) {
                yyjson_doc_free(et_doc_keep);
            }
            return cbm_mcp_text_result(
                "invalid_cursor: watermark is not present in the selected visible trace leg — "
                "re-run the original query without 'cursor'",
                true);
        }
    }
    int budget = trace_limit;
    int out_len = 0;
    int in_len = 0;
    if (do_outbound) {
        out_len = tr_out.visited_count - out_start;
        if (out_len > budget) {
            out_len = budget;
        }
        budget -= out_len;
    }
    if (do_inbound) {
        in_len = tr_in.visited_count - in_start;
        if (in_len > budget) {
            in_len = budget;
        }
    }
    const int requested_out_len = out_len;
    const int requested_in_len = in_len;
    const int requested_page_rows = requested_out_len + requested_in_len;
    int row_target = requested_page_rows;
    int budget_search_low = 0;
    int budget_search_high = requested_page_rows;
    int budget_search_best = 0;
    bool budget_search_active = false;
    bool output_budget_hit = false;
    bool emit_optional_fields = risk_labels || data_flow || include_evidence;
    bool optional_fields_omitted = false;
    char *json = NULL;

    /* include_overrides: the possible callees of the outbound rows this page
     * requests, computed once. They are optional output: under the byte
     * ceiling they yield before every other field and every graph row. */
    trace_possibles_t possibles = {0};
    bool emit_possibles = include_overrides && do_outbound && trace_includes_calls;
    bool possibles_omitted = false;
    if (emit_possibles) {
        trace_possibles_for_page(store, nodes, node_count, &tr_out, out_start, requested_out_len,
                                 include_tests, &possibles);
    }
    bool unresolved_out = false;
    bool unresolved_in = false;
    trace_coverage_scope_t coverage_scope = {.roots = nodes,
                                             .root_count = node_count,
                                             .outbound = &tr_out,
                                             .inbound = &tr_in,
                                             .include_tests = include_tests,
                                             .do_outbound = do_outbound,
                                             .do_inbound = do_inbound};
    trace_call_coverage(store, project, &coverage_scope, trace_includes_calls, &unresolved_out,
                        &unresolved_in);
    trace_recursion_flag_t recursion = trace_recursion_metadata(nodes, node_count);
    const char *out_relation = unresolved_out ? "unknown" : (tr_out.truncated ? "gte" : "eq");
    const char *in_relation = unresolved_in ? "unknown" : (tr_in.truncated ? "gte" : "eq");

render_trace_output:;
    int rows_left = row_target;
    out_len = requested_out_len < rows_left ? requested_out_len : rows_left;
    rows_left -= out_len;
    in_len = requested_in_len < rows_left ? requested_in_len : rows_left;
    bool out_more = do_outbound && out_start + out_len < tr_out.visited_count;
    bool in_more = do_inbound && in_start + in_len < tr_in.visited_count;
    bool more_rows = out_more || in_more;
    bool engine_saturated = tr_out.truncated || tr_in.truncated;
    bool edge_data_saturated = tr_out.edges_truncated || tr_in.edges_truncated;
    bool trace_truncated =
        more_rows || engine_saturated || edge_data_saturated || output_budget_hit;
    char next_tok[192] = "";
    /* Never mint a cursor under a "legacy" generation (no staleness
     * detection); the truncated flag + raise-limit hint still fire below. */
    if (more_rows && !gen_legacy) {
        trace_cursor_t nc = {0};
        snprintf(nc.generation, sizeof(nc.generation), "%s", generation);
        nc.qhash =
            trace_params_hash(project, func_name, direction, mode, param_name, depth, include_tests,
                              risk_labels, include_evidence, include_overrides, trace_limit, args);
        /* The watermark is the last row ACTUALLY emitted, not the leg that
         * happens to have additional rows. At an exact outbound page boundary
         * inbound may be pending with zero emitted rows. */
        if (in_len > 0) {
            nc.leg = 'i';
            nc.hop = tr_in.visited[in_start + in_len - 1].hop;
            nc.node_id = tr_in.visited[in_start + in_len - 1].node.id;
        } else if (out_len > 0) {
            nc.leg = 'o';
            nc.hop = tr_out.visited[out_start + out_len - 1].hop;
            nc.node_id = tr_out.visited[out_start + out_len - 1].node.id;
        }
        if (in_len > 0 || out_len > 0) {
            trace_cursor_encode(&nc, next_tok, sizeof(next_tok));
        }
    }

    /* Window views: visited offset + count; the full edges array stays
     * attached so data_flow args resolve for boundary nodes whose incoming
     * edge originated on an earlier page. */
    cbm_traverse_result_t view_out = tr_out;
    view_out.visited = tr_out.visited ? tr_out.visited + out_start : NULL;
    view_out.visited_count = out_len;
    cbm_traverse_result_t view_in = tr_in;
    view_in.visited = tr_in.visited ? tr_in.visited + in_start : NULL;
    view_in.visited_count = in_len;
    trace_edge_context_t out_edge_ctx = {.full = &tr_out,
                                         .roots = nodes,
                                         .root_count = node_count,
                                         .inbound = false,
                                         .param_filter =
                                             has_param_filter ? &out_param_filter : NULL};
    trace_edge_context_t in_edge_ctx = {.full = &tr_in,
                                        .roots = nodes,
                                        .root_count = node_count,
                                        .inbound = true,
                                        .param_filter = has_param_filter ? &in_param_filter : NULL};

    /* Totals must count what the caller can actually enumerate: when
     * include_tests=false the tables hide test-file rows, so raw
     * visited_count overstated the reachable set (a field-eval agent read
     * callers_total=175 against a handful of visible rows and distrusted
     * the tool). Count with the same filter the emitters apply. */
    int out_total = 0;
    for (int i = 0; i < tr_out.visited_count; i++) {
        if (include_tests || !is_test_file(tr_out.visited[i].node.file_path)) {
            out_total++;
        }
    }
    int in_total = 0;
    for (int i = 0; i < tr_in.visited_count; i++) {
        if (include_tests || !is_test_file(tr_in.visited[i].node.file_path)) {
            in_total++;
        }
    }

    free(json);
    json = NULL;
    if (!trace_legacy_json) {
        cbm_sb_t sb;
        cbm_sb_init(&sb);
        cbm_tree_scalar_str(&sb, "function", func_name);
        cbm_tree_scalar_str(&sb, "direction", direction);
        if (mode) {
            cbm_tree_scalar_str(&sb, "mode", mode);
        }
        trace_recursion_tree(&sb, recursion, trace_includes_calls);
        /* Grouped tree is THE default; risk_labels/data_flow keep the flat
         * table (extra columns) in the same tree syntax. */
        bool render_risk = risk_labels && emit_optional_fields;
        bool render_data_flow = data_flow && emit_optional_fields;
        bool render_evidence = include_evidence && emit_optional_fields;
        bool flat_trace = render_risk || render_data_flow;
        if (do_outbound) {
            cbm_tree_scalar_int(&sb, "callees_total", out_total);
            cbm_tree_scalar_str(&sb, "callees_total_relation", out_relation);
            if (flat_trace) {
                bfs_to_toon_table(&sb, "callees", &view_out, render_risk, include_tests,
                                  render_data_flow, render_evidence, &out_edge_ctx);
            } else {
                bfs_to_adaptive_tree_table(&sb, "callees", &view_out, include_tests,
                                           render_evidence, &out_edge_ctx);
            }
            trace_notes_tree(&sb, "callees", &view_out, &out_edge_ctx, out_unseen, unresolved_out);
        }
        if (emit_possibles) {
            trace_possibles_tree(&sb, &tr_out, &possibles);
            if (possibles.truncated) {
                cbm_tree_scalar_bool(&sb, "possible_callees_truncated", true);
            }
            if (possibles.failed) {
                cbm_tree_scalar_bool(&sb, "possible_callees_incomplete", true);
            }
        }
        if (do_inbound) {
            cbm_tree_scalar_int(&sb, "callers_total", in_total);
            cbm_tree_scalar_str(&sb, "callers_total_relation", in_relation);
            if (flat_trace) {
                bfs_to_toon_table(&sb, "callers", &view_in, render_risk, include_tests,
                                  render_data_flow, render_evidence, &in_edge_ctx);
            } else {
                bfs_to_adaptive_tree_table(&sb, "callers", &view_in, include_tests, render_evidence,
                                           &in_edge_ctx);
            }
            trace_notes_tree(&sb, "callers", &view_in, &in_edge_ctx, in_unseen, unresolved_in);
        }
        if (trace_truncated) {
            cbm_tree_scalar_bool(&sb, "truncated", true);
            cbm_tree_scalar_bool(&sb, "has_more", more_rows);
            cbm_tree_scalar_str(
                &sb, "truncation_reason",
                output_budget_hit
                    ? "output_budget"
                    : (more_rows ? "page_limit"
                                 : (engine_saturated ? "engine_limit" : "edge_data_limit")));
            if (output_budget_hit) {
                cbm_tree_scalar_int(&sb, "max_output_bytes", (long long)output_budget_bytes);
            }
            if (optional_fields_omitted) {
                cbm_tree_scalar_bool(&sb, "optional_fields_omitted", true);
                trace_emit_omitted_optional_fields_tree(&sb, risk_labels, data_flow,
                                                        include_evidence);
            }
            if (possibles_omitted) {
                cbm_tree_scalar_bool(&sb, "possible_callees_omitted", true);
            }
            if (engine_saturated) {
                cbm_tree_scalar_bool(&sb, "engine_saturated", true);
            }
            if (edge_data_saturated) {
                cbm_tree_scalar_bool(&sb, "edge_data_saturated", true);
            }
            if (next_tok[0]) {
                cbm_tree_scalar_str(&sb, "next", next_tok);
                cbm_tree_scalar_str(&sb, "hint",
                                    "more rows exist — re-call with cursor set to 'next' and ALL "
                                    "other arguments identical (no duplicates), or narrow with "
                                    "depth/edge_types");
            } else if (more_rows) {
                cbm_tree_scalar_str(&sb, "hint",
                                    "more rows exist — re-call with a higher 'limit' (cursors "
                                    "unavailable: index predates generation tracking)");
            } else if (engine_saturated) {
                cbm_tree_scalar_str(
                    &sb, "hint",
                    "Traversal reached the 5000-node safety ceiling; narrow depth/edge_types "
                    "or start from a different function.");
            } else {
                cbm_tree_scalar_str(&sb, "hint",
                                    "Optional edge evidence reached its 5000-edge ceiling; narrow "
                                    "depth/edge_types or disable data_flow/include_evidence.");
            }
        }
        json = cbm_sb_finish(&sb);
    } else {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);

        yyjson_mut_obj_add_str(doc, root, "function", func_name);
        yyjson_mut_obj_add_str(doc, root, "direction", direction);
        if (mode) {
            yyjson_mut_obj_add_str(doc, root, "mode", mode);
        }
        trace_recursion_json(doc, root, recursion, trace_includes_calls);
        if (do_outbound) {
            yyjson_mut_obj_add_int(doc, root, "callees_total", out_total);
            yyjson_mut_obj_add_str(doc, root, "callees_total_relation", out_relation);
            yyjson_mut_obj_add_val(
                doc, root, "callees",
                bfs_to_tree_json(doc, &view_out, risk_labels && emit_optional_fields, include_tests,
                                 data_flow && emit_optional_fields,
                                 include_evidence && emit_optional_fields, &out_edge_ctx));
            trace_notes_json(doc, root, "callees", &view_out, &out_edge_ctx, out_unseen, unresolved_out);
        }
        if (emit_possibles) {
            yyjson_mut_obj_add_val(doc, root, "possible_callees",
                                   trace_possibles_json(doc, &tr_out, &possibles));
            if (possibles.truncated) {
                yyjson_mut_obj_add_bool(doc, root, "possible_callees_truncated", true);
            }
            if (possibles.failed) {
                yyjson_mut_obj_add_bool(doc, root, "possible_callees_incomplete", true);
            }
        }
        if (do_inbound) {
            yyjson_mut_obj_add_int(doc, root, "callers_total", in_total);
            yyjson_mut_obj_add_str(doc, root, "callers_total_relation", in_relation);
            yyjson_mut_obj_add_val(
                doc, root, "callers",
                bfs_to_tree_json(doc, &view_in, risk_labels && emit_optional_fields, include_tests,
                                 data_flow && emit_optional_fields,
                                 include_evidence && emit_optional_fields, &in_edge_ctx));
            trace_notes_json(doc, root, "callers", &view_in, &in_edge_ctx, in_unseen, unresolved_in);
        }
        if (trace_truncated) {
            yyjson_mut_obj_add_bool(doc, root, "truncated", true);
            yyjson_mut_obj_add_bool(doc, root, "has_more", more_rows);
            yyjson_mut_obj_add_str(
                doc, root, "truncation_reason",
                output_budget_hit
                    ? "output_budget"
                    : (more_rows ? "page_limit"
                                 : (engine_saturated ? "engine_limit" : "edge_data_limit")));
            if (output_budget_hit) {
                yyjson_mut_obj_add_uint(doc, root, "max_output_bytes", output_budget_bytes);
            }
            if (optional_fields_omitted) {
                yyjson_mut_obj_add_bool(doc, root, "optional_fields_omitted", true);
                trace_emit_omitted_optional_fields_json(doc, root, risk_labels, data_flow,
                                                        include_evidence);
            }
            if (possibles_omitted) {
                yyjson_mut_obj_add_bool(doc, root, "possible_callees_omitted", true);
            }
            if (engine_saturated) {
                yyjson_mut_obj_add_bool(doc, root, "engine_saturated", true);
            }
            if (edge_data_saturated) {
                yyjson_mut_obj_add_bool(doc, root, "edge_data_saturated", true);
            }
            if (next_tok[0]) {
                yyjson_mut_obj_add_strcpy(doc, root, "next_cursor", next_tok);
            }
        }
        /* Serialize BEFORE freeing traversal results (yyjson borrows strings) */
        json = yy_doc_to_str(doc);
        yyjson_mut_doc_free(doc);
    }

    /* Apply the deterministic byte ceiling after serialization. Optional
     * diagnostics yield first; if primary graph rows still do not fit, find
     * the largest whole-row prefix. Cursor watermarks are recomputed on every
     * render, so `next` always follows the last row actually emitted. */
    if (json && strlen(json) > output_budget_bytes) {
        output_budget_hit = true;
        if (emit_possibles && possibles.items.count > 0) {
            emit_possibles = false;
            possibles_omitted = true;
            goto render_trace_output;
        }
        if (emit_optional_fields) {
            emit_optional_fields = false;
            optional_fields_omitted = true;
            goto render_trace_output;
        }
        if (row_target <= 1 || requested_page_rows == 0) {
            free(json);
            bool floor_has_more = requested_page_rows > 0;
            if (!trace_legacy_json) {
                cbm_sb_t floor;
                cbm_sb_init(&floor);
                trace_recursion_tree(&floor, recursion, trace_includes_calls);
                if (do_outbound) {
                    cbm_tree_scalar_int(&floor, "callees_total", out_total);
                    cbm_tree_scalar_str(&floor, "callees_total_relation", out_relation);
                }
                if (do_inbound) {
                    cbm_tree_scalar_int(&floor, "callers_total", in_total);
                    cbm_tree_scalar_str(&floor, "callers_total_relation", in_relation);
                }
                cbm_tree_scalar_bool(&floor, "has_more", floor_has_more);
                if (floor_has_more) {
                    cbm_tree_scalar_bool(&floor, "continuation_requires_higher_budget", true);
                }
                cbm_tree_scalar_bool(&floor, "truncated", true);
                cbm_tree_scalar_str(&floor, "truncation_reason", "output_budget");
                cbm_tree_scalar_bool(&floor, "output_budget_floor_exceeded", true);
                cbm_tree_scalar_int(&floor, "max_output_bytes", (long long)output_budget_bytes);
                if (optional_fields_omitted) {
                    cbm_tree_scalar_bool(&floor, "optional_fields_omitted", true);
                    trace_emit_omitted_optional_fields_tree(&floor, risk_labels, data_flow,
                                                            include_evidence);
                }
                if (possibles_omitted) {
                    cbm_tree_scalar_bool(&floor, "possible_callees_omitted", true);
                }
                cbm_tree_scalar_str(&floor, "hint",
                                    "raise max_output_tokens; no identifier was sliced");
                json = cbm_sb_finish(&floor);
            } else {
                yyjson_mut_doc *floor_doc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *floor = yyjson_mut_obj(floor_doc);
                yyjson_mut_doc_set_root(floor_doc, floor);
                trace_recursion_json(floor_doc, floor, recursion, trace_includes_calls);
                if (do_outbound) {
                    yyjson_mut_obj_add_int(floor_doc, floor, "callees_total", out_total);
                    yyjson_mut_obj_add_str(floor_doc, floor, "callees_total_relation",
                                           out_relation);
                }
                if (do_inbound) {
                    yyjson_mut_obj_add_int(floor_doc, floor, "callers_total", in_total);
                    yyjson_mut_obj_add_str(floor_doc, floor, "callers_total_relation", in_relation);
                }
                yyjson_mut_obj_add_bool(floor_doc, floor, "has_more", floor_has_more);
                if (floor_has_more) {
                    yyjson_mut_obj_add_bool(floor_doc, floor, "continuation_requires_higher_budget",
                                            true);
                }
                yyjson_mut_obj_add_bool(floor_doc, floor, "truncated", true);
                yyjson_mut_obj_add_str(floor_doc, floor, "truncation_reason", "output_budget");
                yyjson_mut_obj_add_bool(floor_doc, floor, "output_budget_floor_exceeded", true);
                yyjson_mut_obj_add_uint(floor_doc, floor, "max_output_bytes", output_budget_bytes);
                if (optional_fields_omitted) {
                    yyjson_mut_obj_add_bool(floor_doc, floor, "optional_fields_omitted", true);
                    trace_emit_omitted_optional_fields_json(floor_doc, floor, risk_labels,
                                                            data_flow, include_evidence);
                }
                if (possibles_omitted) {
                    yyjson_mut_obj_add_bool(floor_doc, floor, "possible_callees_omitted", true);
                }
                yyjson_mut_obj_add_str(floor_doc, floor, "hint",
                                       "raise max_output_tokens; no identifier was sliced");
                json = yy_doc_to_str(floor_doc);
                yyjson_mut_doc_free(floor_doc);
            }
            goto trace_output_ready;
        }
        if (!budget_search_active) {
            budget_search_active = true;
            budget_search_low = 1;
            budget_search_high = row_target - 1;
        } else {
            budget_search_high = row_target - 1;
        }
        if (budget_search_low > budget_search_high) {
            if (budget_search_best < 1) {
                row_target = 1;
            } else {
                row_target = budget_search_best;
            }
            budget_search_active = false;
            goto render_trace_output;
        }
        row_target = budget_search_low + (budget_search_high - budget_search_low) / 2;
        goto render_trace_output;
    }
    if (budget_search_active) {
        budget_search_best = row_target;
        budget_search_low = row_target + 1;
        if (budget_search_low <= budget_search_high) {
            row_target = budget_search_low + (budget_search_high - budget_search_low + 1) / 2;
            goto render_trace_output;
        }
    }

trace_output_ready:

    /* Now safe to free traversal data */
    trace_param_filter_free(&out_param_filter);
    trace_param_filter_free(&in_param_filter);
    if (do_outbound) {
        cbm_store_traverse_free(&tr_out);
    }
    if (do_inbound) {
        cbm_store_traverse_free(&tr_in);
    }

    cbm_store_free_nodes(nodes, node_count);
    free(func_name);
    free(project);
    free(direction);
    free(mode);
    free(param_name);
    trace_possibles_free(&possibles);
    if (et_doc_keep) {
        yyjson_doc_free(et_doc_keep);
    }

    char *result = cbm_mcp_text_result(json, false);
    free(json);
    return result;
}

/* ── Helper: free heap fields of a stack-allocated node ────────── */

static void free_node_contents(cbm_node_t *n) {
    safe_str_free(&n->project);
    safe_str_free(&n->label);
    safe_str_free(&n->name);
    safe_str_free(&n->qualified_name);
    safe_str_free(&n->file_path);
    safe_str_free(&n->properties_json);
    memset(n, 0, sizeof(*n));
}

/* ── Helper: read lines [start, end] from a file ─────────────── */

static char *read_file_lines(const char *path, int start, int end) {
    FILE *fp = cbm_fopen(path, "r");
    if (!fp) {
        return NULL;
    }

    /* Whole line spans per memchr instead of one locked fgetc and one append
     * per byte. */
    enum { READ_FILE_LINES_CHUNK = 16384 };
    cbm_sb_t selected;
    cbm_sb_init(&selected);
    int lineno = 1;
    char chunk[READ_FILE_LINES_CHUNK];
    bool done = false;
    size_t got;
    while (!done && (got = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
        size_t pos = 0;
        while (pos < got) {
            const char *newline = memchr(chunk + pos, '\n', got - pos);
            size_t span_end = newline ? (size_t)(newline - chunk) + SKIP_ONE : got;
            if (lineno >= start && lineno <= end) {
                cbm_sb_append_n(&selected, chunk + pos, span_end - pos);
            }
            pos = span_end;
            if (newline) {
                if (lineno >= end) {
                    done = true;
                    break;
                }
                lineno++;
            }
        }
    }

    (void)fclose(fp);
    char *result = cbm_sb_finish(&selected);
    if (result && result[0] == '\0') {
        free(result);
        return NULL;
    }
    return result;
}

/* ── Helper: get project root_path from store ─────────────────── */

static char *project_root_from_store(cbm_store_t *store, const char *project) {
    if (!store || !project) {
        return NULL;
    }
    cbm_project_t proj = {0};
    if (cbm_store_get_project(store, project, &proj) != CBM_STORE_OK) {
        return NULL;
    }
    char *root = heap_strdup(proj.root_path);
    safe_str_free(&proj.name);
    safe_str_free(&proj.indexed_at);
    safe_str_free(&proj.root_path);
    return root;
}

static char *get_project_root(cbm_mcp_server_t *srv, const char *project) {
    return project_root_from_store(resolve_store(srv, project), project);
}

/* ── index_repository ─────────────────────────────────────────── */

/* Cap on excluded dir paths listed in the response — keep it compact on large
 * repos (node_modules / vendor / etc. can produce many skip points). The full
 * count is still reported via "count" + "truncated". */
enum { INDEX_EXCLUDED_DIR_CAP = 5 }; /* examples only — see INDEX_SKIPPED_FILE_CAP note */

/* Attach a compact summary of directory subtrees skipped during discovery (#411).
 * Shape: "excluded": {"dirs": [up to 25 rel-paths], "count": <total>, "truncated": <bool>}.
 * No-op when nothing was excluded. excluded_dirs[] is borrowed (copied into doc). */
static void add_excluded_summary(yyjson_mut_doc *doc, yyjson_mut_val *root, char **excluded_dirs,
                                 int excluded_count) {
    if (!excluded_dirs || excluded_count <= 0) {
        return;
    }
    yyjson_mut_val *excluded = yyjson_mut_obj(doc);
    yyjson_mut_val *dirs = yyjson_mut_arr(doc);
    int shown = excluded_count < INDEX_EXCLUDED_DIR_CAP ? excluded_count : INDEX_EXCLUDED_DIR_CAP;
    for (int i = 0; i < shown; i++) {
        if (excluded_dirs[i]) {
            yyjson_mut_arr_add_strcpy(doc, dirs, excluded_dirs[i]);
        }
    }
    yyjson_mut_obj_add_val(doc, excluded, "dirs", dirs);
    yyjson_mut_obj_add_int(doc, excluded, "count", excluded_count);
    yyjson_mut_obj_add_bool(doc, excluded, "truncated", excluded_count > INDEX_EXCLUDED_DIR_CAP);
    yyjson_mut_obj_add_val(doc, root, "excluded", excluded);
}

/* Cap on per-file skips embedded in the JSON response — keep it compact on
 * large repos. The FULL, uncapped list always goes to the per-run logfile;
 * the JSON carries "count" + "truncated" so nothing is silently hidden. */
/* In-response coverage lists are EXAMPLES, not the record: the full uncapped
 * lists live in the per-run logfile (path in the same response) and are
 * queryable via index_status (diagnostics=full).
 * Five examples orient the agent; anything more duplicates the logfile into
 * every index response (53 KB observed on a large repo). */
enum { INDEX_SKIPPED_FILE_CAP = 5 };

/* Attach the by-design ignored-FILES summary (#963 "purposely not indexed").
 * Individual files dropped by ignore rules — deliberate, not failures; whole
 * excluded subtrees are reported separately via "excluded". Always emits
 * "not_indexed_files_count" (the uncapped total); the list itself is capped
 * like skipped[] and marked truncated when discovery hit its storage cap. */
static void add_not_indexed_files_summary(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                          cbm_pipeline_t *p) {
    cbm_ignored_file_t *ignored = NULL;
    int stored = 0;
    int total = 0;
    cbm_pipeline_get_ignored(p, &ignored, &stored, &total);
    yyjson_mut_obj_add_int(doc, root, "not_indexed_files_count", total);
    if (!ignored || stored <= 0) {
        return;
    }
    yyjson_mut_val *ni = yyjson_mut_obj(doc);
    yyjson_mut_val *files = yyjson_mut_arr(doc);
    int shown = stored < INDEX_SKIPPED_FILE_CAP ? stored : INDEX_SKIPPED_FILE_CAP;
    for (int i = 0; i < shown; i++) {
        yyjson_mut_val *fe = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, fe, "path", ignored[i].rel_path ? ignored[i].rel_path : "");
        yyjson_mut_obj_add_strcpy(doc, fe, "reason", ignored[i].reason ? ignored[i].reason : "");
        yyjson_mut_arr_add_val(files, fe);
    }
    yyjson_mut_obj_add_val(doc, ni, "files", files);
    yyjson_mut_obj_add_int(doc, ni, "count", total);
    yyjson_mut_obj_add_bool(doc, ni, "truncated", total > shown);
    yyjson_mut_obj_add_str(doc, ni, "note",
                           "Excluded by design (gitignore/.cbmignore/skip-lists); examples only — "
                           "full list in 'logfile'.");
    yyjson_mut_obj_add_val(doc, root, "not_indexed_files", ni);
}

/* True when a recorded per-file entry is the parse-partial coverage signal
 * (#963) rather than a genuine skip. Kept out of skipped[]/skipped_count so
 * the "skipped" contract (file NOT indexed) stays exact. */
static bool is_parse_partial(const cbm_file_error_t *e) {
    return e->phase && strcmp(e->phase, "parse_partial") == 0;
}

/* The same, for the whole-file variant: one range covers 80% or more of the
 * file, so listing the lines is useless advice. Also indexed, also not a skip. */
static bool is_parse_unusable(const cbm_file_error_t *e) {
    return e->phase && strcmp(e->phase, "parse_unusable") == 0;
}

/* All coverage phases mean the file WAS indexed, so they must stay out
 * of skipped[] — a reader who sees a file there believes it is absent from the
 * graph entirely. */
static bool is_indexed_coverage(const cbm_file_error_t *e) {
    return is_parse_partial(e) || is_parse_unusable(e) ||
           (e->phase && strcmp(e->phase, "unresolved_calls") == 0);
}

/* Attach a summary of per-file skips (Stage 2 / Track B). Always emits a
 * top-level "skipped_count" (0 on clean runs) so consumers can rely on it.
 * When there are skips, also emits:
 *   "skipped": {"files":[{path,reason,phase}..(<=50)], "count":N, "truncated":bool}
 * and, if a per-run logfile was written, "logfile": "<path>".
 * The run status stays "indexed" — a skipped file is the expected handled
 * outcome, not a failure. errs[] is borrowed (copied into doc) and may contain
 * parse_partial, parse_unusable, and unresolved_calls entries. These describe
 * indexed files and are counted separately from skips. */
static void add_skipped_summary(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                const cbm_file_error_t *errs, int count, const char *logfile) {
    int skips = 0;
    int unresolved = 0;
    for (int i = 0; i < count; i++) {
        unresolved += errs[i].phase && strcmp(errs[i].phase, "unresolved_calls") == 0;
        if (!is_indexed_coverage(&errs[i])) {
            skips++;
        }
    }
    yyjson_mut_obj_add_int(doc, root, "skipped_count", skips);
    yyjson_mut_obj_add_int(doc, root, "unresolved_calls_count", unresolved);
    if (logfile && logfile[0]) {
        yyjson_mut_obj_add_strcpy(doc, root, "logfile", logfile);
    }
    if (!errs || skips <= 0) {
        return;
    }
    yyjson_mut_val *skipped = yyjson_mut_obj(doc);
    yyjson_mut_val *files = yyjson_mut_arr(doc);
    int shown = 0;
    for (int i = 0; i < count && shown < INDEX_SKIPPED_FILE_CAP; i++) {
        if (is_indexed_coverage(&errs[i])) {
            continue;
        }
        yyjson_mut_val *fe = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, fe, "path", errs[i].path ? errs[i].path : "");
        yyjson_mut_obj_add_strcpy(doc, fe, "reason", errs[i].reason ? errs[i].reason : "");
        yyjson_mut_obj_add_strcpy(doc, fe, "phase", errs[i].phase ? errs[i].phase : "");
        yyjson_mut_arr_add_val(files, fe);
        shown++;
    }
    yyjson_mut_obj_add_val(doc, skipped, "files", files);
    yyjson_mut_obj_add_int(doc, skipped, "count", skips);
    yyjson_mut_obj_add_bool(doc, skipped, "truncated", skips > INDEX_SKIPPED_FILE_CAP);
    yyjson_mut_obj_add_val(doc, root, "skipped", skipped);
}

/* Attach the best-effort parse-coverage summary (#963). Always emits a
 * top-level "parse_partial_count" (0 on clean runs). When files were flagged:
 *   "parse_partial": {"files":[{path,error_ranges}..(<=50)], "count":N,
 *                     "truncated":bool, "note":"..."}
 * These files WERE indexed — constructs inside the listed 1-based line ranges
 * are missing from the graph because tree-sitter could not parse them. The
 * note spells out the best-effort framing: absence from this list is NOT a
 * completeness guarantee. */
static void add_parse_partial_summary(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                      const cbm_file_error_t *errs, int count) {
    int partials = 0;
    for (int i = 0; i < count; i++) {
        if (is_parse_partial(&errs[i])) {
            partials++;
        }
    }
    yyjson_mut_obj_add_int(doc, root, "parse_partial_count", partials);
    if (!errs || partials <= 0) {
        return;
    }
    yyjson_mut_val *pp = yyjson_mut_obj(doc);
    yyjson_mut_val *files = yyjson_mut_arr(doc);
    int shown = 0;
    for (int i = 0; i < count && shown < INDEX_SKIPPED_FILE_CAP; i++) {
        if (!is_parse_partial(&errs[i])) {
            continue;
        }
        yyjson_mut_val *fe = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, fe, "path", errs[i].path ? errs[i].path : "");
        yyjson_mut_obj_add_strcpy(doc, fe, "error_ranges", errs[i].reason ? errs[i].reason : "");
        yyjson_mut_arr_add_val(files, fe);
        shown++;
    }
    yyjson_mut_obj_add_val(doc, pp, "files", files);
    yyjson_mut_obj_add_int(doc, pp, "count", partials);
    yyjson_mut_obj_add_bool(doc, pp, "truncated", partials > INDEX_SKIPPED_FILE_CAP);
    yyjson_mut_obj_add_str(doc, pp, "note",
                           "Indexed, but constructs in these line ranges may be missing (best-"
                           "effort signal); examples only — full list via index_status or "
                           "'logfile'.");
    yyjson_mut_obj_add_val(doc, root, "parse_partial", pp);
}

/* Attach the whole-file half of the coverage summary. Always emits a top-level
 * "parse_unusable_count" (0 on clean runs) so the CI coverage gate can read it
 * without parsing anything else. When files were flagged:
 *   "parse_unusable": {"files":[{path,range_end,whole_file}..(<=50)], "count":N,
 *                      "truncated":bool, "note":"..."}
 *
 * These files WERE indexed, exactly like parse_partial ones. The difference is
 * that their range covers 80% or more of the file, so the range is not worth
 * printing — "range_end" gives the last line the range names and "whole_file"
 * says plainly that reading the ranges is the same as reading the file. */
static void add_parse_unusable_summary(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                       const cbm_file_error_t *errs, int count) {
    int unusable = 0;
    for (int i = 0; i < count; i++) {
        if (is_parse_unusable(&errs[i])) {
            unusable++;
        }
    }
    yyjson_mut_obj_add_int(doc, root, "parse_unusable_count", unusable);
    if (!errs || unusable <= 0) {
        return;
    }
    yyjson_mut_val *pu = yyjson_mut_obj(doc);
    yyjson_mut_val *files = yyjson_mut_arr(doc);
    int shown = 0;
    for (int i = 0; i < count && shown < INDEX_SKIPPED_FILE_CAP; i++) {
        if (!is_parse_unusable(&errs[i])) {
            continue;
        }
        yyjson_mut_val *fe = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, fe, "path", errs[i].path ? errs[i].path : "");
        yyjson_mut_obj_add_bool(doc, fe, "whole_file", true);
        /* The end of the range, not the length of the file. A grammar can end
         * an error node past the last line, so this number can be larger than
         * the file. See range_end_is_not_file_length. */
        const char *dash = errs[i].reason ? strchr(errs[i].reason, '-') : NULL;
        yyjson_mut_obj_add_int(doc, fe, "range_end", dash ? atoi(dash + 1) : 0);
        yyjson_mut_arr_add_val(files, fe);
        shown++;
    }
    yyjson_mut_obj_add_val(doc, pu, "files", files);
    yyjson_mut_obj_add_int(doc, pu, "count", unusable);
    yyjson_mut_obj_add_bool(doc, pu, "truncated", unusable > INDEX_SKIPPED_FILE_CAP);
    yyjson_mut_obj_add_str(doc, pu, "note",
                           "Indexed, but the parse failed across nearly the whole file, so line "
                           "ranges are not useful here — read the source directly.");
    yyjson_mut_obj_add_val(doc, root, "parse_unusable", pu);
}

/* The pipeline persists the complete current coverage set before this
 * response is built. Prefer that set over the per-run errors so incremental
 * runs that do not revisit a flagged file do not make existing gaps appear to
 * have vanished. By-design exclusions have
 * their own response surface and are not failures. */
static bool add_persisted_failure_summaries(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                            cbm_store_t *store, const char *project,
                                            const char *logfile) {
    cbm_coverage_row_t *rows = NULL;
    int row_count = 0;
    if (cbm_store_coverage_get(store, project, &rows, &row_count) != CBM_STORE_OK) {
        return false;
    }

    int failure_count = 0;
    for (int i = 0; i < row_count; i++) {
        const char *kind = rows[i].kind ? rows[i].kind : "";
        if (strcmp(kind, "not_indexed_dir") != 0 && strcmp(kind, "not_indexed_file") != 0) {
            failure_count++;
        }
    }

    cbm_file_error_t *failures =
        failure_count > 0 ? calloc((size_t)failure_count, sizeof(*failures)) : NULL;
    if (failure_count > 0 && !failures) {
        cbm_store_free_coverage(rows, row_count);
        return false;
    }

    int n = 0;
    for (int i = 0; i < row_count; i++) {
        const char *kind = rows[i].kind ? rows[i].kind : "";
        if (strcmp(kind, "not_indexed_dir") == 0 || strcmp(kind, "not_indexed_file") == 0) {
            continue;
        }
        failures[n].path = (char *)rows[i].rel_path;
        failures[n].reason = (char *)rows[i].detail;
        failures[n].phase = (char *)rows[i].kind;
        n++;
    }

    add_skipped_summary(doc, root, failures, failure_count, logfile);
    add_parse_partial_summary(doc, root, failures, failure_count);
    add_parse_unusable_summary(doc, root, failures, failure_count);
    free(failures);
    cbm_store_free_coverage(rows, row_count);
    return true;
}

/* Write the FULL (uncapped) skip list to a per-run logfile — ONLY when >=1 file
 * was skipped (no logfile on a clean run). Location:
 *   $CBM_INDEX_LOG (override) else <cache_dir>/logs/<project>-<epoch>.log
 * Returns true and fills out_path on success. */
static bool write_skip_logfile(const char *project, const cbm_file_error_t *errs, int count,
                               char *out_path, size_t out_sz) {
    if (!errs || count <= 0) {
        return false;
    }
    char path[CBM_SZ_1K];
    const char *override = getenv("CBM_INDEX_LOG");
    if (override && override[0]) {
        /* An override that does not fit is cut off into another file's name,
         * and "wb" would create or truncate that file: no logfile then. */
        int written = snprintf(path, sizeof(path), "%s", override);
        if (written <= 0 || (size_t)written >= sizeof(path)) {
            cbm_log_warn("index.logfile_path_too_long", "source", "CBM_INDEX_LOG");
            return false;
        }
    } else {
        const char *cdir = cbm_resolve_cache_dir();
        if (!cdir) {
            return false;
        }
        char logdir[CBM_SZ_1K];
        snprintf(logdir, sizeof(logdir), "%s/logs", cdir);
        (void)cbm_mkdir_p(logdir, 0755);
        snprintf(path, sizeof(path), "%s/%s-%lld.log", logdir, project ? project : "index",
                 (long long)time(NULL));
    }
    FILE *f = cbm_fopen(path, "wb");
    if (!f) {
        cbm_log_warn("index.logfile_open_fail", "path", path);
        return false;
    }
    int partials = 0;
    for (int i = 0; i < count; i++) {
        if (is_parse_partial(&errs[i])) {
            partials++;
        }
    }
    (void)fprintf(f, "# codebase-memory-mcp index coverage report\n");
    (void)fprintf(f, "# project=%s skipped=%d parse_partial=%d\n", project ? project : "",
                  count - partials, partials);
    (void)fprintf(f, "# columns: phase\treason\tpath\n");
    for (int i = 0; i < count; i++) {
        (void)fprintf(f, "%s\t%s\t%s\n", errs[i].phase ? errs[i].phase : "",
                      errs[i].reason ? errs[i].reason : "", errs[i].path ? errs[i].path : "");
    }
    (void)fclose(f);
    if (out_path && out_sz) {
        snprintf(out_path, out_sz, "%s", path);
    }
    return true;
}

/* Build the success portion of the index_repository response.
 * Returns true when status should be "degraded": the published database could
 * not be opened or counted. */
static bool build_index_success_response(cbm_mcp_server_t *srv, yyjson_mut_doc *doc,
                                         yyjson_mut_val *root, const char *project_name,
                                         cbm_pipeline_t *p, char **excluded_dirs,
                                         int excluded_count, const cbm_file_error_t *file_errors,
                                         int file_error_count, const char *logfile) {
    add_excluded_summary(doc, root, excluded_dirs, excluded_count);
    add_not_indexed_files_summary(doc, root, p);

    int exp_nodes = -1;
    int exp_edges = -1;
    cbm_pipeline_get_committed_counts(p, &exp_nodes, &exp_edges);

    cbm_store_t *store = resolve_store(srv, project_name);
    if (!store || !add_persisted_failure_summaries(doc, root, store, project_name, logfile)) {
        add_skipped_summary(doc, root, file_errors, file_error_count, logfile);
        add_parse_partial_summary(doc, root, file_errors, file_error_count);
        add_parse_unusable_summary(doc, root, file_errors, file_error_count);
    }
    /* Denominator for quality gates. parse_partial_count on its own cannot
     * say whether sixty flagged files are a rounding error or half the
     * repository; file_hashes holds exactly one row per indexed file. */
    if (store) {
        cbm_file_hash_t *hashes = NULL;
        int hash_count = 0;
        if (cbm_store_get_file_hashes(store, project_name, &hashes, &hash_count) == CBM_STORE_OK) {
            yyjson_mut_obj_add_int(doc, root, "files_indexed", hash_count);
            /* The share, stated outright. A gate that only passes or fails
             * cannot tell anyone HOW partial the parse was, and "the graph is
             * fresh, but 6.2% of files parsed partially" is a usable hint
             * where a bare verdict is not. Tenths of a percent are derived by
             * integer division so the number never depends on rounding. */
            yyjson_mut_val *partial_val = yyjson_mut_obj_get(root, "parse_partial_count");
            if (partial_val && hash_count > 0) {
                int partial = yyjson_mut_get_int(partial_val);
                long tenths = (long)partial * 1000 / hash_count;
                yyjson_mut_obj_add_real(doc, root, "parse_partial_pct", (double)tenths / 10.0);
            }
            cbm_store_free_file_hashes(hashes, hash_count);
        }
    }
    int nodes = store ? cbm_store_count_nodes(store, project_name) : -1;
    int edges = store ? cbm_store_count_edges(store, project_name) : -1;
    bool degraded = nodes < 0;
    nodes = nodes < 0 ? 0 : nodes;
    edges = edges < 0 ? 0 : edges;

    yyjson_mut_obj_add_int(doc, root, "nodes", nodes);
    yyjson_mut_obj_add_int(doc, root, "edges", edges);
    if (exp_nodes >= 0) {
        yyjson_mut_obj_add_int(doc, root, "expected_nodes", exp_nodes);
        yyjson_mut_obj_add_int(doc, root, "expected_edges", exp_edges);
    }

    if (degraded) {
        yyjson_mut_obj_add_str(doc, root, "hint",
                               "The published index database could not be read back. "
                               "Re-run index_repository(repo_path=...) to rebuild.");
        cbm_log_warn("index.readback_failed", "project", project_name);
    }

    return degraded;
}

/* Drop the cached store so the next query reopens whatever the worker wrote (each
 * worker is a fresh process that deletes + recreates the .db). */
static void invalidate_cached_store(cbm_mcp_server_t *srv) {
    if (srv->owns_store && srv->store) {
        cbm_store_close(srv->store);
        srv->store = NULL;
    }
    free(srv->current_project);
    srv->current_project = NULL;
}

static bool mcp_result_is_error(const char *result) {
    return !result || strstr(result, "\"isError\":true") != NULL;
}

bool cbm_mcp_result_is_error(const char *result) {
    return mcp_result_is_error(result);
}

char *cbm_mcp_result_text(const char *result) {
    yyjson_doc *doc = result ? yyjson_read(result, strlen(result), 0) : NULL;
    yyjson_val *content = yyjson_obj_get(yyjson_doc_get_root(doc), "content");
    const char *text = yyjson_get_str(yyjson_obj_get(yyjson_arr_get_first(content), "text"));
    char *copy = heap_strdup(text ? text : "");
    yyjson_doc_free(doc);
    return copy;
}

char *cbm_mcp_utf8_lossy(const char *text) {
    return sanitize_utf8_lossy(text);
}

/* The old graph of C and C++ is switched off: src/refs answers for them. CBM_OLD_C_GRAPH=1 brings
 * it back with everything that used to read it, for comparison and for the tests of that code. */
static bool old_c_graph(void) {
    char value[8] = "";
    return cbm_safe_getenv("CBM_OLD_C_GRAPH", value, sizeof(value), NULL) &&
           strcmp(value, "1") == 0;
}

/* Do the tools read C and C++ of this project from the index of names and references? */
static bool has_code_index(const char *project) {
    return project && !old_c_graph() && cbm_name_project_exists(project);
}

/* The answer when another operation holds the project's write lock. */
static char *project_busy_result(const char *project) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strcpy(doc, root, "project", project);
    yyjson_mut_obj_add_str(doc, root, "status", "error");
    yyjson_mut_obj_add_str(doc, root, "reason", PROJECT_BUSY_REASON);
    yyjson_mut_obj_add_str(doc, root, "hint",
                           "This project is already being indexed by another operation; its "
                           "database was not touched. Retry when that index has finished.");
    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    char *result = cbm_mcp_text_result(json ? json : "project is already being indexed", true);
    free(json);
    return result;
}

/* Build the response for a worker that crashed, hung, failed or was cancelled.
 * The failure is already contained (this process survived); report it, with the
 * last phase the worker reached and its retained log. */
static char *index_worker_failure_response(const char *args,
                                           const cbm_index_worker_result_t *worker) {
    char *repo_path = cbm_mcp_get_string_arg(args, "repo_path");
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "status", "error");
    yyjson_mut_obj_add_str(doc, root, "outcome", cbm_proc_outcome_str(worker->outcome));
    const char *hint = NULL;
    if (worker->supervision_failed) {
        hint = "The indexing worker's process tree could not be stopped; inspect the worker log.";
    } else if (worker->cancellation_requested) {
        hint = "Indexing worker was cancelled.";
    } else if (worker->response_missing) {
        /* #1300: a clean exit without a response is a named failure. */
        yyjson_mut_obj_add_str(doc, root, "reason", "no_response");
        hint = "Indexing worker exited cleanly without writing a response. Inspect the worker log.";
    } else if (worker->outcome == CBM_PROC_SPAWN_FAILED) {
        hint = "Indexing worker could not be started; nothing was indexed.";
    } else if (worker->outcome == CBM_PROC_HANG) {
        hint = "Indexing worker timed out (a file made no progress). The worker was "
               "terminated and the server survived. Re-run to retry.";
    } else if (worker->outcome == CBM_PROC_CRASH) {
        hint = "Indexing worker crashed on a file. The crash was contained (the server "
               "survived); the worker log ends where it stopped. Re-run to retry.";
    } else {
        hint = "Indexing worker did not complete successfully. Inspect the worker log.";
    }
    yyjson_mut_obj_add_str(doc, root, "hint", hint);
    if (worker->last_phase[0]) {
        yyjson_mut_obj_add_strcpy(doc, root, "last_phase", worker->last_phase);
    }
    if (worker->worker_log[0]) {
        yyjson_mut_obj_add_strcpy(doc, root, "worker_log", worker->worker_log);
    }
    if (repo_path) {
        yyjson_mut_obj_add_strcpy(doc, root, "repo_path", repo_path);
    }
    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    free(repo_path);
    char *result = cbm_mcp_text_result(json ? json : hint, true);
    free(json);
    return result;
}

/* The file to blame for a failed attempt, or NULL: the one whose thread crashed, the only one that
 * was in work, or else the oldest one that was in work in the attempt before, too. */
static const cbm_crash_mark_t *index_bad_file(const cbm_index_worker_result_t *worker,
                                              const cbm_crash_mark_t *before, size_t before_count) {
    if (worker->marks[0].culprit || worker->mark_count == 1) {
        return &worker->marks[0];
    }
    for (size_t i = 0; i < worker->mark_count; i++) {
        for (size_t k = 0; k < before_count; k++) {
            if (strcmp(worker->marks[i].path, before[k].path) == 0) {
                return &worker->marks[i];
            }
        }
    }
    return NULL;
}

static char *index_args_with_bad_file(const char *args, const char *path, const char *phase) {
    yyjson_doc *source = yyjson_read(args, strlen(args), 0);
    yyjson_mut_doc *copy = source ? yyjson_doc_mut_copy(source, NULL) : NULL;
    yyjson_doc_free(source);
    yyjson_mut_val *root = copy ? yyjson_mut_doc_get_root(copy) : NULL;
    yyjson_mut_val *list = root ? yyjson_mut_obj_get(root, CBM_INDEX_BAD_FILES_ARG) : NULL;
    if (root && !list) {
        list = yyjson_mut_obj_add_arr(copy, root, CBM_INDEX_BAD_FILES_ARG);
    }
    yyjson_mut_val *item = list ? yyjson_mut_arr_add_obj(copy, list) : NULL;
    char *text = NULL;
    if (item && yyjson_mut_obj_add_strcpy(copy, item, "path", path) &&
        yyjson_mut_obj_add_str(copy, item, "phase", phase)) {
        text = yyjson_mut_write(copy, 0, NULL);
    }
    yyjson_mut_doc_free(copy);
    return text;
}

/* Index in a supervised worker process, which returns 100% of its RSS to the OS
 * on exit, and return its complete tool result. A file that crashes or hangs the graph stage costs
 * one more attempt without it, not the whole index. */
static char *index_run_worker(const char *args, cbm_proc_log_cb log_callback, void *log_context,
                              const atomic_int *cancel_requested) {
    enum { MAX_ATTEMPTS = 12 };
    char *current = heap_strdup(args);
    char *response = NULL;
    cbm_crash_mark_t *before = NULL; /* what was in work when the last attempt failed */
    size_t before_count = 0;
    for (int attempt = 1; !response; attempt++) {
        cbm_index_worker_result_t worker;
        (void)cbm_index_spawn_worker(current, log_callback, log_context, cancel_requested, &worker);
        response = worker.response;
        worker.response = NULL;
        bool retry = !response && attempt < MAX_ATTEMPTS && worker.mark_count > 0 &&
                     !worker.cancellation_requested && !worker.supervision_failed;
        if (retry) {
            const cbm_crash_mark_t *bad = index_bad_file(&worker, before, before_count);
            const char *phase = worker.outcome == CBM_PROC_HANG ? "hang" : "crash";
            char *next = bad ? index_args_with_bad_file(current, bad->path, phase) : NULL;
            if (next) {
                cbm_log_warn("index.file_quarantined", "path", bad->path, "outcome", phase);
                free(current);
                current = next;
            } else {
                retry = !bad && !before; /* once more: what is in work both times is to blame */
            }
            free(before);
            before = worker.marks;
            before_count = worker.mark_count;
            worker.marks = NULL;
        }
        if (!response && !retry) {
            response = index_worker_failure_response(args, &worker);
        }
        cbm_index_worker_result_free(&worker);
    }
    free(before);
    free(current);
    return response;
}

/* Arguments of an index nobody waits for. project and mode may be NULL. */
static char *index_background_args(const char *root_path, const char *project, const char *mode) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    char *args = NULL;
    if (yyjson_mut_obj_add_strcpy(doc, root, "repo_path", root_path) &&
        (!project || yyjson_mut_obj_add_strcpy(doc, root, "name", project)) &&
        (!mode || yyjson_mut_obj_add_strcpy(doc, root, "mode", mode)) &&
        yyjson_mut_obj_add_bool(doc, root, "_cbm_background", true)) {
        args = yy_doc_to_str(doc);
    }
    yyjson_mut_doc_free(doc);
    return args;
}

int cbm_mcp_watcher_index(const char *project_name, const char *root_path, void *cancel_requested) {
    char db_path[CBM_SZ_1K];
    project_db_path(project_name, db_path, sizeof(db_path));
    if (!project_is_known(project_name)) {
        return 0; /* the project was deleted: there is no index to keep fresh */
    }
    char *mode = NULL;
    if (!cbm_file_exists(db_path)) {
        mode = heap_strdup("symbols");
    } else {
        cbm_store_t *store = cbm_store_open_path_query(db_path);
        if (!store) {
            return 1; /* being replaced right now: retry on the next poll */
        }
        /* Refresh in the mode the serving index was built with. */
        cbm_coverage_meta_t meta = {0};
        mode = cbm_store_coverage_meta_get(store, project_name, &meta) == CBM_STORE_OK
                   ? heap_strdup(meta.index_mode)
                   : NULL;
        cbm_store_coverage_meta_clear(&meta);
        cbm_store_close(store);
    }

    char *args = index_background_args(root_path, project_name, mode);
    free(mode);
    if (!args) {
        return CBM_NOT_FOUND;
    }
    char *response = index_run_worker(args, NULL, NULL, cancel_requested);
    free(args);
    int rc = 0;
    if (mcp_result_is_error(response)) {
        rc = response && strstr(response, PROJECT_BUSY_REASON) ? 1 : CBM_NOT_FOUND;
    }
    free(response);
    return rc;
}

/* Index one stage only: "names" or "graph". */
#define INDEX_STAGE_ARG "_cbm_stage"

static char *index_args_with_stage(const char *args, const char *stage) {
    yyjson_doc *source = yyjson_read(args, strlen(args), 0);
    yyjson_mut_doc *copy = source ? yyjson_doc_mut_copy(source, NULL) : NULL;
    yyjson_doc_free(source);
    yyjson_mut_val *root = copy ? yyjson_mut_doc_get_root(copy) : NULL;
    char *text = NULL;
    if (root && yyjson_mut_obj_add_str(copy, root, INDEX_STAGE_ARG, stage)) {
        text = yyjson_mut_write(copy, 0, NULL);
    }
    yyjson_mut_doc_free(copy);
    return text;
}

/* Frees the run. */
static char *names_stage_result(cbm_names_run_t *names) {
    const char *problem = names->refusal ? names->refusal : names->report.error;
    char *result = cbm_mcp_text_result(names->published ? "{}"
                                       : problem        ? problem
                                                        : "cancelled",
                                       !names->published);
    cbm_names_run_free(names);
    return result;
}

static char *index_names_inline(const char *args, const char *project, const char *root,
                                const char *mode, const atomic_int *cancel_requested) {
    HANDLE lock = names_lock_acquire(project);
    if (!lock) {
        return project_busy_result(project);
    }
    cbm_names_run_t names;
    cbm_names_run(&names, args, project, root, mode, cancel_requested);
    char *result = names_stage_result(&names);
    project_write_lock_release(lock);
    return result;
}

char *cbm_mcp_run_names_stage(const char *project, const atomic_int *cancel_requested,
                              cbm_name_cache_t *cache, bool *written) {
    cbm_name_project_t known;
    *written = false;
    if (!cbm_name_project_load_file(project, &known)) {
        return cbm_mcp_text_result("the project has no index", true);
    }
    cbm_names_run_t names;
    cbm_names_run_in_memory(&names, &known, cancel_requested, cache);
    if (!names.report.too_much) {
        char *result = names_stage_result(&names);
        cbm_name_project_free(&known);
        return result;
    }
    cbm_names_run_free(&names);
    cbm_name_cache_outdated(cache, project);
    *written = true;
    char *args = index_background_args(known.root, project, known.mode);
    char *stage_args = args ? index_args_with_stage(args, "names") : NULL;
    char *result = NULL;
    if (!stage_args) {
        result = cbm_mcp_text_result("out of memory", true);
    } else if (cbm_index_supervisor_should_wrap()) {
        result = index_run_worker(stage_args, NULL, NULL, cancel_requested);
    } else {
        result = index_names_inline(stage_args, project, known.root, known.mode, cancel_requested);
    }
    free(stage_args);
    free(args);
    cbm_name_project_free(&known);
    return result;
}

/* Preserve every index option while replacing all caller-supplied repo_path
 * keys with the one canonical path that was actually authorized. A non-empty
 * project_name likewise replaces any caller "name" (#2134), so the worker
 * writes exactly the project the parent resolved. */
static char *index_args_with_repo_path(const char *args, const char *canonical_repo_path,
                                       const char *project_name) {
    yyjson_doc *source = yyjson_read(args, strlen(args), 0);
    yyjson_mut_doc *copy = source ? yyjson_doc_mut_copy(source, NULL) : NULL;
    yyjson_doc_free(source);
    yyjson_mut_val *copy_root = copy ? yyjson_mut_doc_get_root(copy) : NULL;
    if (!copy_root || !yyjson_mut_is_obj(copy_root)) {
        yyjson_mut_doc_free(copy);
        return NULL;
    }
    bool has_name = project_name && project_name[0];
    /* #2144: async/status choose how the caller waits, not what is indexed. */
    static const char *const replaced_keys[] = {"repo_path", "async", "status", "name"};
    size_t replaced_count = sizeof(replaced_keys) / sizeof(replaced_keys[0]) - (has_name ? 0 : 1);
    for (size_t i = 0; i < replaced_count; i++) {
        while (yyjson_mut_obj_get(copy_root, replaced_keys[i])) {
            (void)yyjson_mut_obj_remove_key(copy_root, replaced_keys[i]);
        }
    }
    char *rewritten = NULL;
    if ((!has_name || yyjson_mut_obj_add_strcpy(copy, copy_root, "name", project_name)) &&
        yyjson_mut_obj_add_strcpy(copy, copy_root, "repo_path", canonical_repo_path)) {
        rewritten = yy_doc_to_str(copy);
    }
    yyjson_mut_doc_free(copy);
    return rewritten;
}

/* ── Background index job (index_repository async / status) ───── */

static void index_job_utc_now(char out[CBM_SZ_32]) {
    time_t now = time(NULL);
    struct tm parts;
    out[0] = '\0';
    if (cbm_gmtime_r(&now, &parts)) {
        (void)strftime(out, CBM_SZ_32, "%Y-%m-%dT%H:%M:%SZ", &parts);
    }
}

/* The human-readable text of a failed tool result, bounded. */
static void index_job_record_error(index_job_t *job, const char *response) {
    yyjson_doc *doc = response ? yyjson_read(response, strlen(response), 0) : NULL;
    yyjson_val *content = yyjson_obj_get(yyjson_doc_get_root(doc), "content");
    const char *text = yyjson_get_str(yyjson_obj_get(yyjson_arr_get_first(content), "text"));
    snprintf(job->error, sizeof(job->error), "%s", text ? text : "indexing failed");
    cbm_utf8_trim_partial(job->error);
    yyjson_doc_free(doc);
}

static void *index_job_thread(void *arg) {
    index_job_t *job = arg;
    char *response = index_run_worker(job->args_json, NULL, NULL, &job->cancel_requested);
    index_job_state_t state = INDEX_JOB_SUCCEEDED;
    if (mcp_result_is_error(response)) {
        state = atomic_load_explicit(&job->cancel_requested, memory_order_acquire) != 0
                    ? INDEX_JOB_CANCELLED
                    : INDEX_JOB_FAILED;
        index_job_record_error(job, response);
    } else if (job->watcher) {
        (void)cbm_watcher_watch(job->watcher, job->project, job->root_path);
    }
    free(response);
    index_job_utc_now(job->finished_at);
    atomic_store_explicit(&job->state, state, memory_order_release);
    return NULL;
}

/* Stop a running job, join its thread and forget its outcome. */
static void index_job_release(index_job_t *job) {
    if (job->joinable) {
        atomic_store_explicit(&job->cancel_requested, 1, memory_order_release);
        (void)cbm_thread_join(&job->thread);
    }
    free(job->project);
    free(job->root_path);
    free(job->args_json);
    memset(job, 0, sizeof(*job));
}

static const char *index_job_state_name(int state) {
    switch (state) {
    case INDEX_JOB_RUNNING:
        return "running";
    case INDEX_JOB_SUCCEEDED:
        return "succeeded";
    case INDEX_JOB_CANCELLED:
        return "cancelled";
    default:
        return "failed";
    }
}

/* Runs the arguments in the background, in place of the last job. */
static bool index_job_launch(cbm_mcp_server_t *srv, const char *project, const char *root_path,
                             const char *args_json) {
    index_job_t *job = &srv->index_job;
    index_job_release(job);
    job->project = heap_strdup(project);
    job->root_path = heap_strdup(root_path);
    job->args_json = heap_strdup(args_json);
    job->watcher = srv->watcher;
    index_job_utc_now(job->started_at);
    job->started_ms = GetTickCount64();
    atomic_store_explicit(&job->state, INDEX_JOB_RUNNING, memory_order_release);
    if (!job->project || !job->root_path || !job->args_json ||
        cbm_thread_create(&job->thread, 0, index_job_thread, job) != 0) {
        index_job_release(job);
        return false;
    }
    job->joinable = true;
    return true;
}

static bool index_job_is_running(const cbm_mcp_server_t *srv) {
    return atomic_load_explicit(&srv->index_job.state, memory_order_acquire) == INDEX_JOB_RUNNING;
}

/* A question about C# or Rust: if their files changed, the graph is brought up to date behind it.
 * The answer still comes from the graph as it is. */
static void refresh_graph_later(cbm_mcp_server_t *srv, const char *project) {
    char db_path[CBM_SZ_1K];
    project_db_path(project, db_path, sizeof(db_path));
    cbm_name_project_t known;
    if (!srv->background_tasks || !cbm_index_supervisor_should_wrap() ||
        index_job_is_running(srv) || !cbm_file_exists(db_path) ||
        !cbm_index_graph_changed(srv->updates, project) ||
        !cbm_name_project_load(project, &known)) {
        return;
    }
    char *args = index_background_args(known.root, project, known.mode);
    char *stage_args = args ? index_args_with_stage(args, "graph") : NULL;
    if (stage_args) {
        srv->index_job.automatic = index_job_launch(srv, project, known.root, stage_args);
    }
    free(stage_args);
    free(args);
    cbm_name_project_free(&known);
}

/* index_repository(async: true): start, or join, the project's background job
 * and return at once. The job ends with the server. */
static char *index_job_start(cbm_mcp_server_t *srv, const char *project, const char *root_path,
                             const char *args_json) {
    index_job_t *job = &srv->index_job;
    bool running = atomic_load_explicit(&job->state, memory_order_acquire) == INDEX_JOB_RUNNING;
    bool joined = running && strcmp(job->project, project) == 0;
    if (running && !joined && !job->automatic) {
        return cbm_mcp_text_result("another project is being indexed in the background by this "
                                   "server; retry async later, or call without async",
                                   true);
    }
    if (!joined) {
        /* The job reads everything; until then a question brings C and C++ up to date itself. */
        cbm_index_update_before(srv->updates, project, root_path);
        cbm_index_update_after(srv->updates, project, CBM_CHANGED_SYMBOLS);
    }
    if (!joined && !index_job_launch(srv, project, root_path, args_json)) {
        return cbm_mcp_text_result("the background index could not be started", true);
    }
    cbm_log_info("index.async", "project", project, "joined", joined ? "true" : "false");

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strcpy(doc, root, "project", project);
    yyjson_mut_obj_add_str(doc, root, "state", "running");
    yyjson_mut_obj_add_bool(doc, root, "async", true);
    yyjson_mut_obj_add_bool(doc, root, "joined", joined);
    yyjson_mut_obj_add_str(doc, root, "poll",
                           "call index_repository with the same repo_path and status: true "
                           "until state is succeeded, failed or cancelled");
    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    char *result = cbm_mcp_text_result(json ? json : "{}", false);
    free(json);
    return result;
}

/* index_repository(status: true): the running or last background job of
 * `project`. A project this server ran no job for is idle when it has an index
 * and an error otherwise. */
static char *index_job_status(cbm_mcp_server_t *srv, const char *project) {
    index_job_t *job = &srv->index_job;
    int state = atomic_load_explicit(&job->state, memory_order_acquire);
    bool known = state != INDEX_JOB_NONE && strcmp(job->project, project) == 0;
    if (!known) {
        if (!project_is_known(project)) {
            char message[CBM_SZ_1K];
            snprintf(message, sizeof(message),
                     "no index job or index is known for project '%s'; start one with "
                     "index_repository(repo_path=..., async: true)",
                     project);
            return cbm_mcp_text_result(message, true);
        }
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strcpy(doc, root, "project", project);
    if (known) {
        yyjson_mut_obj_add_str(doc, root, "state", index_job_state_name(state));
        yyjson_mut_obj_add_bool(doc, root, "async", true);
        yyjson_mut_obj_add_strcpy(doc, root, "started_at", job->started_at);
        if (state == INDEX_JOB_RUNNING) {
            yyjson_mut_obj_add_str(doc, root, "poll",
                                   "call again with status: true until state is succeeded, failed "
                                   "or cancelled");
        } else {
            yyjson_mut_obj_add_strcpy(doc, root, "finished_at", job->finished_at);
        }
        if (state == INDEX_JOB_FAILED || state == INDEX_JOB_CANCELLED) {
            yyjson_mut_obj_add_strcpy(doc, root, "error", job->error);
        }
    } else {
        yyjson_mut_obj_add_str(doc, root, "state", "idle");
        yyjson_mut_obj_add_str(doc, root, "detail",
                               "no background index job has run for this project in this server; "
                               "index_status describes the published graph");
    }
    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    char *result = cbm_mcp_text_result(json ? json : "{}", false);
    free(json);
    return result;
}

/* #1211: index_repository requires repo_path, but list_projects only ever
 * advertises the project NAME, and every read tool accepts that name back via
 * get_project_arg's "project"/"project_name"/"project_id"/"projectName"
 * aliases. Re-indexing an already-indexed project by that same
 * name had no resolution path and fell straight to "repo_path is required".
 * Look up the project's own stored root_path (list_projects proves it's on
 * file) before giving up. Query-only open, always closed here: this never
 * creates a store or touches srv->store/srv->current_project, so it cannot
 * disturb whatever project the server has cached. */
static char *resolved_repo_path_from_project_arg(const char *args) {
    char *project = get_project_arg(args);
    if (!project) {
        return NULL;
    }
    char db_path[CBM_SZ_1K];
    project_db_path(project, db_path, sizeof(db_path));
    cbm_store_t *store = db_path[0] ? cbm_store_open_path_query(db_path) : NULL;
    char *root_path = NULL;
    if (store) {
        cbm_project_t proj = {0};
        if (cbm_store_get_project(store, project, &proj) == CBM_STORE_OK) {
            root_path = proj.root_path ? heap_strdup(proj.root_path) : NULL;
            cbm_project_free_fields(&proj);
        }
        cbm_store_close(store);
    }
    cbm_name_project_t names;
    if (!root_path && cbm_name_project_load(project, &names)) {
        root_path = heap_strdup(names.root);
        cbm_name_project_free(&names);
    }
    free(project);
    return root_path;
}

static bool project_db_is_servable(const char *project, const char *db_path) {
    cbm_store_t *store = db_path && db_path[0] ? cbm_store_open_path_query(db_path) : NULL;
    if (!store) {
        return false;
    }
    cbm_project_t stored_project = {0};
    bool servable = cbm_store_get_project(store, project, &stored_project) == CBM_STORE_OK &&
                    stored_project.root_path && stored_project.root_path[0];
    cbm_project_free_fields(&stored_project);
    cbm_store_close(store);
    return servable;
}

/* #2134: an index_repository call without `name` derived the project key from
 * the path alone, so re-indexing a root that was first indexed under an
 * explicit name silently forked a second index (same root_path, path-derived
 * name) and left the original stale while it kept being served. Resolve the
 * key from the indexes already on disk instead:
 *   - the path-derived project exists            -> keep it (unchanged path);
 *   - exactly one other project owns this root   -> adopt its name (update it);
 *   - several other projects own this root       -> ambiguous: fail loudly,
 *                                                   naming them, never guess;
 *   - none                                       -> first index, derived name.
 * Roots compare as stored: both sides are the canonical repo path. Returns
 * false only for the ambiguous / allocation-failure case, with *error_out set
 * to a heap message; *owner_out is a heap name or NULL. */
static bool index_root_owner_append(char **list, size_t *len, size_t *cap, const char *name) {
    size_t need = *len + strlen(name) + 3;
    if (need > *cap) {
        size_t grown_cap = need * 2;
        char *grown = cbm_realloc(CBM_MEM_CLASS_OTHER, *list, grown_cap);
        if (!grown) {
            return false;
        }
        *list = grown;
        *cap = grown_cap;
    }
    *len += (size_t)snprintf(*list + *len, *cap - *len, "%s%s", *len ? ", " : "", name);
    return true;
}

static bool index_root_owner_resolve(const char *repo_path, char **owner_out, char **error_out) {
    *owner_out = NULL;
    *error_out = NULL;
    char *derived = cbm_project_name_from_path(repo_path);
    if (!derived) {
        return true; /* the caller reports the derivation failure itself */
    }
    if (project_is_known(derived)) {
        safe_free(derived);
        return true; /* fast path: the path-derived project is already on disk */
    }
    char dir_path[CBM_SZ_1K];
    cache_dir(dir_path, sizeof(dir_path));
    cbm_dir_t *d = cbm_opendir(dir_path);
    if (!d) {
        safe_free(derived);
        return true;
    }
    char *owner = NULL;
    char *owners = NULL;
    size_t owners_len = 0;
    size_t owners_cap = 0;
    int owner_count = 0;
    bool derived_exists = false;
    bool ok = true;
    cbm_dirent_t *entry;
    while (ok && !derived_exists && (entry = cbm_readdir(d)) != NULL) {
        if (!is_project_entry(entry->name)) {
            continue;
        }
        mcp_project_record_t record = {0};
        project_record_status_t status =
            read_project_record_identity(dir_path, entry->name, 0, &record);
        if (status == PROJECT_RECORD_OOM) {
            ok = false;
            break;
        }
        if (status != PROJECT_RECORD_OK) {
            continue;
        }
        if (strcmp(record.name, derived) == 0) {
            derived_exists = true;
        } else if (strcmp(record.root_path, repo_path) == 0) {
            owner_count++;
            ok = index_root_owner_append(&owners, &owners_len, &owners_cap, record.name);
            if (owner_count == 1 && ok) {
                owner = heap_strdup(record.name);
                ok = owner != NULL;
            }
        }
        project_record_clear(&record);
    }
    cbm_closedir(d);
    safe_free(derived);

    if (ok && !derived_exists && owner_count == 1) {
        cbm_free(CBM_MEM_CLASS_OTHER, owners);
        *owner_out = owner;
        return true;
    }
    safe_free(owner);
    if (ok && (derived_exists || owner_count == 0)) {
        cbm_free(CBM_MEM_CLASS_OTHER, owners);
        return true;
    }
    char msg[CBM_SZ_4K];
    if (ok) {
        snprintf(msg, sizeof(msg),
                 "several indexed projects share root_path %s: %s. Pass name=<project> to "
                 "choose which one to re-index (or delete_project the stale ones).",
                 repo_path, owners);
    } else {
        snprintf(msg, sizeof(msg), "out of memory while resolving the project for root_path %s",
                 repo_path);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, owners);
    *error_out = heap_strdup(msg);
    return false;
}

/* Normalize a root path for cross-root ownership comparison: canonicalize
 * existing paths (resolving symlinks and junctions), fold separators to '/',
 * and strip trailing slashes except filesystem roots ("/" or "C:/"). Returns
 * false when a non-existent path exceeds out_sz so the caller compares the
 * raw string instead of a truncated prefix. */
static bool normalize_comparable_root_path(const char *path, char *out, size_t out_sz) {
    if (!path || !out || out_sz == 0) {
        return false;
    }
    if (!cbm_canonical_path(path, out, out_sz)) {
        size_t len = strlen(path);
        if (len >= out_sz) {
            return false;
        }
        memcpy(out, path, len + 1);
    }
    cbm_normalize_path_sep(out);
    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/') {
        if (len == 3 && isalpha((unsigned char)out[0]) && out[1] == ':') {
            break;
        }
        out[--len] = '\0';
    }
    return true;
}

static bool comparable_root_paths_equal(const char *left, const char *right) {
    if (!left || !right) {
        return false;
    }
    char left_norm[CBM_SZ_4K];
    char right_norm[CBM_SZ_4K];
    const char *lhs =
        normalize_comparable_root_path(left, left_norm, sizeof(left_norm)) ? left_norm : left;
    const char *rhs =
        normalize_comparable_root_path(right, right_norm, sizeof(right_norm)) ? right_norm : right;
    wchar_t *wide_left = cbm_utf8_to_wide(lhs);
    wchar_t *wide_right = cbm_utf8_to_wide(rhs);
    bool equal = false;
    if (wide_left && wide_right) {
        size_t left_len = wcslen(wide_left);
        size_t right_len = wcslen(wide_right);
        equal = left_len == right_len && left_len <= INT_MAX &&
                CompareStringOrdinal(wide_left, (int)left_len, wide_right, (int)right_len, TRUE) ==
                    CSTR_EQUAL;
    }
    safe_free(wide_left);
    safe_free(wide_right);
    return equal;
}

/* Size the refusal message dynamically so long project names or root paths
 * never truncate the trailing delete_project advice. */
static char *format_index_collision_error(const char *existing_name, const char *existing_root,
                                          const char *requested_root) {
#define INDEX_COLLISION_FMT                                                        \
    "project name '%s' already indexes '%s' and cannot be overwritten with '%s'. " \
    "Pass a different name, or call delete_project('%s') first."
    int needed = snprintf(NULL, 0, INDEX_COLLISION_FMT, existing_name, existing_root,
                          requested_root, existing_name);
    if (needed < 0) {
        return NULL;
    }
    size_t cap = (size_t)needed + SKIP_ONE;
    char *msg = cbm_alloc(CBM_MEM_CLASS_OTHER, cap);
    if (!msg) {
        return NULL;
    }
    (void)snprintf(msg, cap, INDEX_COLLISION_FMT, existing_name, existing_root, requested_root,
                   existing_name);
#undef INDEX_COLLISION_FMT
    return msg;
}

/* #1578: refuse to replace an existing project database when it already owns a
 * different repository root. Unreadable, corrupt, or empty-root databases are
 * skipped consistently with index_root_owner_resolve so recovery re-indexing
 * stays possible. */
static bool index_target_project_check_collision(const char *target_project, const char *repo_path,
                                                 char **error_out) {
    *error_out = NULL;
    char db_path[CBM_SZ_2K];
    project_db_path(target_project, db_path, sizeof(db_path));
    if (!db_path[0]) {
        *error_out = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, "invalid project name");
        return false;
    }
    if (!project_is_known(target_project)) {
        return true;
    }

    char dir_path[CBM_SZ_1K];
    cache_dir(dir_path, sizeof(dir_path));
    char db_file[CBM_SZ_1K];
    int db_file_len = snprintf(db_file, sizeof(db_file), "%s%s", target_project,
                               cbm_file_exists(db_path) ? ".db" : NAMES_ENTRY_TAIL);
    if (db_file_len <= 0 || (size_t)db_file_len >= sizeof(db_file)) {
        *error_out = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, "invalid project name");
        return false;
    }

    mcp_project_record_t record = {0};
    project_record_status_t status = read_project_record_identity(dir_path, db_file, 0, &record);
    if (status == PROJECT_RECORD_OOM) {
        *error_out = cbm_mem_strdup(CBM_MEM_CLASS_OTHER,
                                    "out of memory while checking existing index ownership");
        return false;
    }
    if (status != PROJECT_RECORD_OK || !record.root_path || !record.root_path[0]) {
        project_record_clear(&record);
        return true;
    }

    bool same_root = comparable_root_paths_equal(record.root_path, repo_path);
    if (!same_root) {
        const char *existing_name = (record.name && record.name[0]) ? record.name : target_project;
        cbm_log_warn("index.name_collision_refused", "project", existing_name, "existing_root",
                     record.root_path, "requested_root", repo_path);
        *error_out = format_index_collision_error(existing_name, record.root_path, repo_path);
    }
    project_record_clear(&record);
    return same_root;
}

/* The project key of an index call: an explicit name is a name, whatever folders exist. */
static char *index_project_key(const char *name, const char *repo_path) {
    return name && name[0] ? cbm_project_name_sanitize(name)
                           : cbm_project_name_from_path(repo_path);
}

static bool index_project_name_check_collision(const char *name, const char *repo_path,
                                               char **error_out) {
    *error_out = NULL;
    char *target_project = index_project_key(name, repo_path);
    if (!target_project) {
        *error_out = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, "could not resolve index project name");
        return false;
    }
    bool ok = index_target_project_check_collision(target_project, repo_path, error_out);
    safe_free(target_project);
    return ok;
}

/* Background CPU headroom is for a refresh of a graph that already serves.
 * A project's first index keeps every core, even when it was started
 * automatically: the caller is waiting on a graph that does not exist yet.
 * An empty or unreadable file is not a committed index. */
static bool project_has_committed_index(const char *project) {
    if (!project || !project[0]) {
        return false;
    }
    char db_path[CBM_SZ_1K];
    project_db_path(project, db_path, sizeof(db_path));
    return db_path[0] && project_db_is_servable(project, db_path);
}

static void locks_release(HANDLE write_lock, HANDLE names_lock) {
    if (names_lock) {
        project_write_lock_release(names_lock);
    }
    if (write_lock) {
        project_write_lock_release(write_lock);
    }
}

/* The three heap strings handle_index_repository owns from
 * cbm_mcp_get_string_arg / resolved_repo_path_from_project_arg. One release
 * point keeps the dozen early-return paths in step; free(NULL) is a no-op, so
 * a path may pass NULL for an argument it never obtained. */
static void index_args_free(char *repo_path, char *mode_str, char *name_override) {
    free(repo_path);
    free(mode_str);
    free(name_override);
}

/* #2144: async and status are strict booleans. A present non-boolean value is
 * refused rather than read as false, so "async":"true" never silently blocks
 * for the whole index. */
static bool index_call_mode_arg(const char *args, const char *key, bool *value_out) {
    *value_out = false;
    yyjson_doc *doc = args ? yyjson_read(args, strlen(args), 0) : NULL;
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    yyjson_val *value = root && yyjson_is_obj(root) ? yyjson_obj_get(root, key) : NULL;
    bool valid = !value || yyjson_is_bool(value);
    *value_out = valid && value && yyjson_get_bool(value);
    yyjson_doc_free(doc);
    return valid;
}

/* The process-wide indexing boundary, or NULL when none is configured. */
static const char *mcp_allowed_root(char *buf, size_t buf_sz) {
    return cbm_safe_getenv("CBM_ALLOWED_ROOT", buf, buf_sz, NULL);
}

/* The project key a status query names: an explicit name override wins (the
 * key the index call used), then repo_path resolved exactly as for indexing
 * (canonical form, workspace boundary, and the #2134 root owner an unnamed start
 * adopts), then a known project alias. NULL with *error_out
 * set when none identifies a project. */
static char *index_status_project_key(const char *args, char *error_out, size_t error_size) {
    char *name = cbm_mcp_get_string_arg(args, "name");
    if (name && name[0]) {
        char *key = index_project_key(name, NULL);
        safe_free(name);
        return key;
    }
    safe_free(name);
    char *repo_path = cbm_mcp_get_string_arg(args, "repo_path");
    if (!repo_path) {
        char *project = get_project_arg(args);
        if (!project) {
            (void)snprintf(error_out, error_size,
                           "status needs the repo_path (or name) the index call used");
        }
        return project;
    }
    cbm_normalize_path_sep(repo_path);
    repo_path = canonicalize_repo_path_if_exists(repo_path);
    char allowed_root_buf[CBM_SZ_4K];
    const char *allowed_root = mcp_allowed_root(allowed_root_buf, sizeof(allowed_root_buf));
    if (repo_path && repo_path[0] &&
        !cbm_workspace_root_allowed(repo_path, cbm_workspace_home_dir(), cbm_workspace_cache_dir(),
                                    allowed_root, error_out, error_size)) {
        safe_free(repo_path);
        return NULL;
    }
    /* An unnamed start of a root another project owns keys its job by that
     * owner (#2134), so the poll naming the same repo_path must resolve the
     * same owner, and fail on the same ambiguity, or it never finds the job. */
    char *owner = NULL;
    char *owner_error = NULL;
    if (repo_path && repo_path[0] && !index_root_owner_resolve(repo_path, &owner, &owner_error)) {
        (void)snprintf(error_out, error_size, "%s",
                       owner_error ? owner_error : "could not resolve index project name");
        safe_free(owner_error);
        safe_free(repo_path);
        return NULL;
    }
    char *key = owner || repo_path ? index_project_key(owner, repo_path) : NULL;
    safe_free(owner);
    safe_free(repo_path);
    if (!key) {
        (void)snprintf(error_out, error_size, "could not resolve index project name");
    }
    return key;
}

static char *handle_index_repository_status(cbm_mcp_server_t *srv, const char *args) {
    char error[CBM_SZ_4K] = {0}; /* the #2134 ambiguity error lists every owner */
    char *project = index_status_project_key(args, error, sizeof(error));
    if (!project) {
        return cbm_mcp_text_result(error[0] ? error : "could not resolve index project name", true);
    }
    char *result = index_job_status(srv, project);
    free(project);
    return result;
}

static bool target_is_directory(const char *repo_path) {
    cbm_path_info_t target = {0};
    return cbm_path_info_utf8(repo_path, &target) == CBM_PATH_INFO_OK && target.is_directory;
}

/* The answer without a graph stage. `graph_follows`: the caller starts it now, else mode is
 * "symbols" or nothing could be listed. */
static char *names_only_response(const cbm_names_run_t *names, const char *project,
                                 const char *repo_path, bool graph_follows) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strcpy(doc, root, "project", project);
    yyjson_mut_obj_add_str(doc, root, "status", names->published ? "indexed" : "error");
    yyjson_mut_obj_add_str(doc, root, "mode", graph_follows ? names->project.mode : "symbols");
    cbm_names_run_describe(names, doc, root);
    if (names->published && graph_follows) {
        yyjson_mut_obj_add_str(doc, root, "graph", "building in the background");
        yyjson_mut_obj_add_str(
            doc, root, "hint",
            "C and C++ are ready: find_symbol, find_references. The graph of C# and "
            "Rust follows; status: true or index_status tell when it is done.");
    } else if (names->published) {
        yyjson_mut_obj_add_str(
            doc, root, "hint",
            "C and C++ are ready: find_symbol, find_references. The graph of C# and "
            "Rust was not built or updated: mode full, moderate or fast does that.");
    } else {
        const char *reason = target_is_directory(repo_path) ? "names_failed" : "target_unavailable";
        const char *hint = names->refusal ? names->refusal : names->report.error;
        yyjson_mut_obj_add_str(doc, root, "reason", reason);
        yyjson_mut_obj_add_strcpy(doc, root, "hint", hint ? hint : "");
    }
    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    char *result = cbm_mcp_text_result(json ? json : "out of memory", !names->published);
    free(json);
    return result;
}

/* index_repository in worker processes: C and C++ first. In a session the graph then goes on in the
 * background and the call returns; a one-shot process waits for both. */
static char *index_in_workers(cbm_mcp_server_t *srv, const char *project, const char *repo_path,
                              const char *args, bool with_graph) {
    bool other_job = index_job_is_running(srv) && !srv->index_job.automatic &&
                     strcmp(srv->index_job.project, project) != 0;
    bool apart = with_graph && srv->background_tasks && !other_job && !old_c_graph();
    char *names_args = apart ? index_args_with_stage(args, "names") : NULL;
    char *graph_args = apart ? index_args_with_stage(args, "graph") : NULL;
    apart = names_args && graph_args;
    cbm_index_update_before(srv->updates, project, repo_path);
    invalidate_cached_store(srv);
    char *result = index_run_worker(apart ? names_args : args, srv->index_log_callback,
                                    srv->index_log_context, &srv->pipeline_cancel_requested);
    bool done = !mcp_result_is_error(result);
    cbm_index_update_after(srv->updates, project, done ? 0 : CBM_CHANGED_ALL);
    if (done && apart && !index_job_launch(srv, project, repo_path, graph_args)) {
        free(result);
        result = index_run_worker(graph_args, srv->index_log_callback, srv->index_log_context,
                                  &srv->pipeline_cancel_requested);
    }
    if (srv->watcher && !mcp_result_is_error(result)) {
        (void)cbm_watcher_watch(srv->watcher, project, repo_path);
    }
    free(names_args);
    free(graph_args);
    return result;
}

static char *handle_index_repository(cbm_mcp_server_t *srv, const char *args) {
    bool async_mode = false;
    bool status_mode = false;
    if (!index_call_mode_arg(args, "async", &async_mode) ||
        !index_call_mode_arg(args, "status", &status_mode)) {
        return cbm_mcp_text_result("async and status must be booleans", true);
    }
    if (async_mode && status_mode) {
        return cbm_mcp_text_result(
            "async and status are exclusive: start with async: true, then poll with status: true",
            true);
    }
    if (status_mode) {
        return handle_index_repository_status(srv, args);
    }
    if (async_mode && (!srv->background_tasks || !cbm_index_supervisor_should_wrap())) {
        return cbm_mcp_text_result("index_repository async needs an MCP session: this one-shot "
                                   "process ends with the call; call without async",
                                   true);
    }

    char *repo_path = cbm_mcp_get_string_arg(args, "repo_path");
    char *mode_str = cbm_mcp_get_string_arg(args, "mode");
    char *name_override = cbm_mcp_get_string_arg(args, "name");
    bool background = cbm_mcp_get_bool_arg(args, "_cbm_background");
    cbm_normalize_path_sep(repo_path);

    if (!repo_path) {
        repo_path = resolved_repo_path_from_project_arg(args);
        cbm_normalize_path_sep(repo_path);
    }

    if (!repo_path) {
        index_args_free(NULL, mode_str, name_override);
        return cbm_mcp_text_result("repo_path is required", true);
    }

    repo_path = canonicalize_repo_path_if_exists(repo_path);

    /* Workspace boundary: refuses roots that are too broad to index as a unit
     * and paths outside CBM_ALLOWED_ROOT. */
    char allowed_root_buf[CBM_SZ_4K];
    const char *allowed_root = mcp_allowed_root(allowed_root_buf, sizeof(allowed_root_buf));
    char boundary_err[CBM_SZ_1K];
    if (repo_path && repo_path[0] &&
        !cbm_workspace_root_allowed(repo_path, cbm_workspace_home_dir(), cbm_workspace_cache_dir(),
                                    allowed_root, boundary_err, sizeof(boundary_err))) {
        index_args_free(repo_path, mode_str, name_override);
        return cbm_mcp_text_result(boundary_err, true);
    }

    /* ignore_worktrees: an EXPLICIT index_repository call on a linked worktree
     * is refused with the two ways forward (per-call override, or turn the
     * setting off) rather than silently skipped — a silent success would be
     * indistinguishable from a real index to the caller. */
    if (cbm_mcp_ignore_worktrees_enabled(srv) && !cbm_mcp_get_bool_arg(args, "index_worktree") &&
        cbm_git_is_linked_worktree(repo_path)) {
        index_args_free(repo_path, mode_str, name_override);
        return cbm_mcp_text_result(
            "repo_path is a linked git worktree and ignore_worktrees is enabled. Pass "
            "index_worktree=true to index it anyway, or run: codebase-memory-mcp config set "
            "ignore_worktrees false",
            true);
    }

    if ((!name_override || !name_override[0]) && repo_path && repo_path[0]) {
        char *owner = NULL;
        char *owner_error = NULL;
        if (!index_root_owner_resolve(repo_path, &owner, &owner_error)) {
            index_args_free(repo_path, mode_str, name_override);
            char *result = cbm_mcp_text_result(
                owner_error ? owner_error : "could not resolve index project name", true);
            safe_free(owner_error);
            return result;
        }
        if (owner) {
            cbm_log_info("index.root_owner_reused", "root", repo_path, "project", owner);
            safe_free(name_override);
            name_override = owner;
        }
    }

    /* #1578: refuse a conflicting project name before touching the existing
     * database. */
    if (repo_path && repo_path[0]) {
        char *collision_error = NULL;
        if (!index_project_name_check_collision(name_override, repo_path, &collision_error)) {
            index_args_free(repo_path, mode_str, name_override);
            char *result = cbm_mcp_text_result(
                collision_error ? collision_error : "project name belongs to another repository",
                true);
            cbm_free(CBM_MEM_CLASS_OTHER, collision_error);
            return result;
        }
    }

    char *project = index_project_key(name_override, repo_path);
    if (!project) {
        index_args_free(repo_path, mode_str, name_override);
        return cbm_mcp_text_result("could not resolve index project name", true);
    }

    /* Hand the work to a crash/hang-isolating worker. This process holds no
     * write lock on this path: the worker takes it before it runs the
     * in-process pipeline below. */
    if (cbm_index_supervisor_should_wrap()) {
        char *worker_args = index_args_with_repo_path(args, repo_path, name_override);
        char *result;
        if (!worker_args) {
            result = cbm_mcp_text_result("failed to prepare the index request", true);
        } else if (async_mode) {
            result = index_job_start(srv, project, repo_path, worker_args);
        } else {
            result = index_in_workers(srv, project, repo_path, worker_args,
                                      !mode_str || strcmp(mode_str, "symbols") != 0);
        }
        free(worker_args);
        free(project);
        index_args_free(repo_path, mode_str, name_override);
        return result;
    }

    char *stage = cbm_mcp_get_string_arg(args, INDEX_STAGE_ARG);
    bool names_stage = stage && strcmp(stage, "names") == 0;
    bool graph_stage = stage && strcmp(stage, "graph") == 0;
    bool symbols_only = names_stage || (mode_str && strcmp(mode_str, "symbols") == 0);
    free(stage);
    HANDLE write_lock = symbols_only ? NULL : project_write_lock_acquire(project);
    HANDLE names_lock = !symbols_only && !write_lock ? NULL : names_lock_acquire(project);
    if (!names_lock) {
        char *result = project_busy_result(project);
        locks_release(write_lock, names_lock);
        free(project);
        index_args_free(repo_path, mode_str, name_override);
        return result;
    }
    /* Re-check under the write lock so a writer that published <project>.db for
     * another root in the meantime is not overwritten. */
    if (repo_path[0]) {
        char *collision_error = NULL;
        if (!index_target_project_check_collision(project, repo_path, &collision_error)) {
            locks_release(write_lock, names_lock);
            free(project);
            index_args_free(repo_path, mode_str, name_override);
            char *result = cbm_mcp_text_result(
                collision_error ? collision_error : "project name belongs to another repository",
                true);
            cbm_free(CBM_MEM_CLASS_OTHER, collision_error);
            return result;
        }
    }

    cbm_index_mode_t mode = CBM_MODE_FULL;
    if (mode_str && strcmp(mode_str, "fast") == 0) {
        mode = CBM_MODE_FAST;
    } else if (mode_str && strcmp(mode_str, "moderate") == 0) {
        mode = CBM_MODE_MODERATE;
    }

    /* C and C++ come first and are published at once: their tools work while the graph is built. */
    cbm_names_run_t names;
    if (!graph_stage || !cbm_names_run_load(&names, args, project)) {
        cbm_names_run(&names, args, project, repo_path, mode_str, &srv->pipeline_cancel_requested);
    }
    locks_release(NULL, names_lock);
    names_lock = NULL;
    cbm_mem_collect();
    free(mode_str);
    if (symbols_only || names.refusal || names.report.cancelled) {
        char *result = names_only_response(
            &names, project, repo_path, names_stage && strcmp(names.project.mode, "symbols") != 0);
        cbm_names_run_free(&names);
        locks_release(write_lock, NULL);
        free(project);
        free(name_override);
        free(repo_path);
        return result;
    }

    cbm_pipeline_t *p = cbm_pipeline_new(repo_path, NULL, mode);
    if (!p) {
        cbm_names_run_free(&names);
        project_write_lock_release(write_lock);
        free(project);
        free(name_override);
        free(repo_path);
        return cbm_mcp_text_result("failed to create pipeline", true);
    }
    if (name_override && name_override[0] && !cbm_pipeline_set_project_name(p, project)) {
        cbm_pipeline_free(p);
        cbm_names_run_free(&names);
        project_write_lock_release(write_lock);
        free(project);
        free(name_override);
        free(repo_path);
        return cbm_mcp_text_result("invalid project name", true);
    }
    free(name_override);
    cbm_pipeline_set_background(p, background &&
                                       project_has_committed_index(cbm_pipeline_project_name(p)));
    cbm_pipeline_set_selection(p, &names.selection);
    if (!old_c_graph()) {
        cbm_pipeline_leave_out_c_family(p);
    }
    char *project_name = heap_strdup(cbm_pipeline_project_name(p));

    /* Close cached store — pipeline will delete + recreate the .db file */
    invalidate_cached_store(srv);

    /* Serialize pipeline runs to prevent concurrent writes. */
    cbm_pipeline_lock();
    cbm_pipeline_bind_cancel_flag(p, &srv->pipeline_cancel_requested);
    int rc = cbm_pipeline_run(p);
    cbm_pipeline_unlock();

    /* Capture the excluded-subtree list (#411) while the pipeline (which owns
     * the strings) is still alive — the response builder copies them into the
     * JSON doc, so they need only outlive that call, not cbm_pipeline_free. */
    char **excluded_dirs = NULL;
    int excluded_count = 0;
    cbm_pipeline_get_excluded(p, &excluded_dirs, &excluded_count);

    /* Capture the per-file skip list (Stage 2 / Track B) while the pipeline
     * still owns the strings; the response builder copies them into the doc. */
    cbm_file_error_t *file_errors = NULL;
    int file_error_count = 0;
    cbm_pipeline_get_file_errors(p, &file_errors, &file_error_count);

    cbm_mem_collect(); /* return mimalloc pages to OS after large indexing */

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "project", project_name);
    if (!graph_stage) {
        cbm_names_run_describe(&names, doc, root);
    }

    if (rc == 0) {
        /* Write the per-run logfile ONLY when there were skips (no logfile on a
         * clean run). The FULL list goes to the file; the JSON caps at 50. */
        char logfile_path[CBM_SZ_1K];
        logfile_path[0] = '\0';
        bool has_logfile = write_skip_logfile(project_name, file_errors, file_error_count,
                                              logfile_path, sizeof(logfile_path));
        bool degraded = build_index_success_response(srv, doc, root, project_name, p, excluded_dirs,
                                                     excluded_count, file_errors, file_error_count,
                                                     has_logfile ? logfile_path : NULL);
        yyjson_mut_obj_add_str(doc, root, "status", degraded ? "degraded" : "indexed");
        if (cbm_pipeline_had_format_migration(p)) {
            yyjson_mut_obj_add_bool(doc, root, "format_migration", true);
        }
    } else if (rc == CBM_PIPELINE_ABORT_OVER_BUDGET) {
        /* Decision A (#1997 #832): resident memory stayed above the budget
         * after back-pressure and one confirmation cycle, so the run stopped
         * before publication. Name the cause, the numbers and the fact that
         * the previous index still serves — the generic "check repo_path"
         * hint below sent people debugging a path that was fine. */
        int budget_mb = (int)(cbm_mem_budget() / (1024 * 1024));
        int peak_rss_mb = (int)(cbm_mem_peak_rss() / (1024 * 1024));
        char budget_text[CBM_SZ_32];
        char peak_text[CBM_SZ_32];
        (void)snprintf(budget_text, sizeof(budget_text), "%d", budget_mb);
        (void)snprintf(peak_text, sizeof(peak_text), "%d", peak_rss_mb);
        cbm_log_error("index.abort", "reason", "over_memory_budget", "project", project_name,
                      "budget_mb", budget_text, "peak_rss_mb", peak_text);
        yyjson_mut_obj_add_str(doc, root, "status", "error");
        yyjson_mut_obj_add_str(doc, root, "reason", "over_memory_budget");
        yyjson_mut_obj_add_str(doc, root, "previous_index", "preserved");
        yyjson_mut_obj_add_int(doc, root, "budget_mb", budget_mb);
        yyjson_mut_obj_add_int(doc, root, "peak_rss_mb", peak_rss_mb);
        /* A CONCRETE retry value, because "raise CBM_MEM_BUDGET_MB" alone makes
         * the caller guess — and the obvious guess is wrong. peak_rss_mb is
         * where the run was STOPPED (it is pinned just above the budget by
         * construction), not what the repo needs, so retrying at peak+10% fails
         * again. Measured 2026-09-13 on the linux kernel: aborted at 25622 MB
         * against a 24576 MB budget, but completing it actually took 31.75 GB —
         * 1.32x the budget, 1.24x the reported peak. Suggest 1.5x the budget so
         * the first retry has a real chance, and say plainly that the peak is a
         * floor rather than a requirement. */
        /* (3*b+1)/2 rather than b + b/2: integer division makes the latter
         * degenerate to b for b == 1, so the "suggestion" would repeat the
         * budget that just failed. Rounding up keeps it strictly larger for
         * every positive budget. */
        int suggested_budget_mb = budget_mb > 0 ? (budget_mb * 3 + 1) / 2 : 0;
        char hint_text[CBM_SZ_512];
        (void)snprintf(hint_text, sizeof(hint_text),
                       "Indexing stopped: resident memory stayed above the budget after "
                       "backpressure; no partial graph was published and the previous index "
                       "still serves. peak_rss_mb is where indexing was STOPPED, not what this "
                       "repo needs — the real requirement is higher, so retrying just above the "
                       "peak will fail again. Retry with CBM_MEM_BUDGET_MB=%d (1.5x the current "
                       "budget) if the machine has the RAM, or lower CBM_WORKERS, or exclude "
                       "large subtrees.",
                       suggested_budget_mb);
        if (suggested_budget_mb > 0) {
            yyjson_mut_obj_add_int(doc, root, "suggested_budget_mb", suggested_budget_mb);
        }
        yyjson_mut_obj_add_strcpy(doc, root, "hint", hint_text);
    } else if (rc == CBM_PIPELINE_ABORT_PRESERVE_DB) {
        /* The truthful abort message (#2020): the old generic "check repo_path"
         * hint sent people debugging a path that was fine, when the run
         * aborted pre-publication (inputs changed mid-run, or a
         * discovery/manifest phase failed transiently) and the previous index
         * is intact. */
        yyjson_mut_obj_add_str(doc, root, "status", "aborted_previous_preserved");
        yyjson_mut_obj_add_str(doc, root, "hint",
                               "Indexing aborted before publication; the previous index is "
                               "intact and still serving. Causes: files changed while the run "
                               "was in flight, or a discovery/manifest phase failed "
                               "transiently. Retry; if it repeats, check the run log.");
    } else if (rc == CBM_PIPELINE_PERSIST_FAILED) {
        yyjson_mut_obj_add_str(doc, root, "status", "persist_failed");
        yyjson_mut_obj_add_str(doc, root, "hint",
                               "The validated staging database could not be published. Check "
                               "free disk space and permissions on the cache directory; the "
                               "previous index may have been rolled back.");
    } else {
        yyjson_mut_obj_add_str(doc, root, "status", "error");
        /* A repository that is not there at all is a different failure from a
         * pipeline that fell over inside one that is — the hint below reads
         * identically for both, so callers could not tell them apart. The
         * split is deliberately about the ROOT: an unreadable subtree is a
         * pipeline failure, not a missing target. */
        yyjson_mut_obj_add_str(doc, root, "reason",
                               target_is_directory(repo_path) ? "pipeline_failed"
                                                              : "target_unavailable");
        yyjson_mut_obj_add_str(doc, root, "hint",
                               "Pipeline failed. Check repo_path exists and contains source "
                               "files. Try mode='fast' for a quicker diagnostic run.");
    }

    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    /* Free the pipeline only after the response doc copied the excluded list.
     * Supervised worker: skip the deep free — the process exits right after
     * handing over the response (main.c fast-exits), and piecemeal-freeing a
     * multi-GB graph before process death costs minutes on kernel-scale repos;
     * the OS reclaims it wholesale at exit. */
    if (cbm_index_worker_active()) {
        cbm_log_info("index.worker.fast_exit", "skip", "pipeline_free");
    } else {
        cbm_pipeline_free(p);
    }
    cbm_names_run_free(&names);
    free(project_name);
    free(repo_path);

    project_write_lock_release(write_lock);
    free(project);

    char *result = cbm_mcp_text_result(json, rc != 0);
    free(json);
    return result;
}

/* ── get_code_snippet ─────────────────────────────────────────── */

/* Copy a node from an array into a heap-allocated standalone node. */
static void copy_node(const cbm_node_t *src, cbm_node_t *dst) {
    dst->id = src->id;
    dst->project = heap_strdup(src->project);
    dst->label = heap_strdup(src->label);
    dst->name = heap_strdup(src->name);
    dst->qualified_name = heap_strdup(src->qualified_name);
    dst->file_path = heap_strdup(src->file_path);
    dst->start_line = src->start_line;
    dst->end_line = src->end_line;
    dst->properties_json = src->properties_json ? heap_strdup(src->properties_json) : NULL;
}

/* Build a JSON suggestions response for ambiguous or fuzzy results. */
static char *snippet_suggestions(const char *input, cbm_node_t *nodes, int count) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "status", "ambiguous");

    char msg[CBM_SZ_512];
    snprintf(msg, sizeof(msg),
             "%d matches for \"%s\". Pick a qualified_name from suggestions below, "
             "or use search_graph(name_pattern=\"...\") to narrow results.",
             count, input);
    yyjson_mut_obj_add_str(doc, root, "message", msg);

    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (int i = 0; i < count; i++) {
        yyjson_mut_val *s = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, s, "qualified_name",
                               nodes[i].qualified_name ? nodes[i].qualified_name : "");
        yyjson_mut_obj_add_str(doc, s, "name", nodes[i].name ? nodes[i].name : "");
        yyjson_mut_obj_add_str(doc, s, "label", nodes[i].label ? nodes[i].label : "");
        yyjson_mut_obj_add_str(doc, s, "file_path", nodes[i].file_path ? nodes[i].file_path : "");
        yyjson_mut_arr_append(arr, s);
    }
    yyjson_mut_obj_add_val(doc, root, "suggestions", arr);

    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);

    char *result = cbm_mcp_text_result(json, false);
    free(json);
    return result;
}

/* Canonicalize `path` (resolve symlinks/junctions and `..`) into `out`
 * (>= CBM_SZ_4K bytes); returns true on success. */
static bool resolve_canonical_path(const char *path, char *out, size_t out_sz) {
    if (!cbm_canonical_path(path, out, out_sz)) {
        return false;
    }
    cbm_normalize_path_sep(out);
    return true;
}

static bool canonical_path_has_root(const char *root_path, const char *candidate_path) {
    wchar_t *wide_root = cbm_utf8_to_wide(root_path);
    wchar_t *wide_candidate = cbm_utf8_to_wide(candidate_path);
    bool contained = false;
    if (wide_root && wide_candidate) {
        size_t root_len = wcslen(wide_root);
        size_t candidate_len = wcslen(wide_candidate);
        bool prefix_equal = root_len <= candidate_len && root_len <= INT_MAX &&
                            CompareStringOrdinal(wide_candidate, (int)root_len, wide_root,
                                                 (int)root_len, TRUE) == CSTR_EQUAL;
        bool root_ends_separator =
            root_len > 0 && (wide_root[root_len - 1] == L'/' || wide_root[root_len - 1] == L'\\');
        bool boundary = root_ends_separator || root_len == candidate_len ||
                        (root_len < candidate_len &&
                         (wide_candidate[root_len] == L'/' || wide_candidate[root_len] == L'\\'));
        contained = prefix_equal && boundary;
    }
    free(wide_root);
    free(wide_candidate);
    return contained;
}

bool cbm_path_within_root(const char *root_path, const char *abs_path) {
    if (!root_path || !abs_path) {
        return false;
    }
    char real_root[CBM_SZ_4K];
    char real_file[CBM_SZ_4K];
    if (resolve_canonical_path(root_path, real_root, sizeof(real_root)) &&
        resolve_canonical_path(abs_path, real_file, sizeof(real_file))) {
        if (canonical_path_has_root(real_root, real_file)) {
            return true;
        }
    }
    return false;
}

/* #1690: a path-shaped `project` names a directory; the installed guidance tells
 * agents to pass their working directory. Turning it into the path-DERIVED name
 * alone missed a checkout indexed under an explicit name and every directory
 * below an indexed root, so the agent got "project not found" and dropped the
 * graph. Keep the derived name when an index exists under it (the unchanged
 * fast path); otherwise adopt the indexed project whose stored root_path owns
 * the directory. The deepest owning root wins. Two projects owning that root
 * are ambiguous and keep the derived name, so the not-found error lists every
 * project instead of a guess. Takes ownership of `derived`; returns a heap name. */
static char *resolve_path_owner(const char *path, char *derived) {
    if (project_is_known(derived)) {
        return derived;
    }
    char real_path[CBM_SZ_4K];
    char dir_path[CBM_SZ_1K];
    cache_dir(dir_path, sizeof(dir_path));
    cbm_dir_t *d =
        resolve_canonical_path(path, real_path, sizeof(real_path)) ? cbm_opendir(dir_path) : NULL;
    if (!d) {
        return derived;
    }
    char *owner = NULL;
    size_t owner_depth = 0;
    bool ambiguous = false;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(d)) != NULL) {
        mcp_project_record_t record = {0};
        if (!is_project_entry(entry->name) ||
            read_project_record_identity(dir_path, entry->name, 0, &record) != PROJECT_RECORD_OK) {
            continue;
        }
        char real_root[CBM_SZ_4K];
        if (record.root_path[0] &&
            resolve_canonical_path(record.root_path, real_root, sizeof(real_root)) &&
            canonical_path_has_root(real_root, real_path)) {
            size_t depth = strlen(real_root);
            if (depth > owner_depth) {
                safe_free(owner);
                owner = record.name;
                record.name = NULL;
                owner_depth = depth;
                ambiguous = false;
            } else if (depth == owner_depth) {
                ambiguous = true;
            }
        }
        project_record_clear(&record);
    }
    cbm_closedir(d);
    if (!owner || ambiguous) {
        safe_free(owner);
        return derived;
    }
    cbm_log_info("mcp.project_path_resolved", "path", real_path, "resolved", owner);
    safe_free(derived);
    return owner;
}

/* #2585: when captured is non-NULL the lines come from those already-read
 * bytes instead of a fresh read of the file. */
static char *resolve_snippet_source(const char *root_path, const char *file_path, int start,
                                    int end, cbm_sb_t *captured, char **out_abs_path) {
    *out_abs_path = NULL;
    if (!root_path || !file_path) {
        return NULL;
    }
    size_t apsz = strlen(root_path) + strlen(file_path) + MCP_SEPARATOR;
    char *abs_path = malloc(apsz);
    snprintf(abs_path, apsz, "%s/%s", root_path, file_path);

    *out_abs_path = abs_path;
    if (cbm_path_within_root(root_path, abs_path)) {
        return captured ? mcp_slice_lines(captured, start, end)
                        : read_file_lines(abs_path, start, end);
    }
    return NULL;
}

static bool utf8_is_cont(unsigned char c) {
    return (c & 0xC0) == 0x80;
}

static size_t utf8_sequence_len(const unsigned char *p, const unsigned char *end) {
    size_t remaining = (size_t)(end - p);
    unsigned char c = *p;
    if (c < 0x80) {
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF && remaining >= 2 && utf8_is_cont(p[1])) {
        return 2;
    }
    if (c == 0xE0 && remaining >= 3 && p[1] >= 0xA0 && p[1] <= 0xBF && utf8_is_cont(p[2])) {
        return 3;
    }
    if (c >= 0xE1 && c <= 0xEC && remaining >= 3 && utf8_is_cont(p[1]) && utf8_is_cont(p[2])) {
        return 3;
    }
    if (c == 0xED && remaining >= 3 && p[1] >= 0x80 && p[1] <= 0x9F && utf8_is_cont(p[2])) {
        return 3;
    }
    if (c >= 0xEE && c <= 0xEF && remaining >= 3 && utf8_is_cont(p[1]) && utf8_is_cont(p[2])) {
        return 3;
    }
    if (c == 0xF0 && remaining >= 4 && p[1] >= 0x90 && p[1] <= 0xBF && utf8_is_cont(p[2]) &&
        utf8_is_cont(p[3])) {
        return 4;
    }
    if (c >= 0xF1 && c <= 0xF3 && remaining >= 4 && utf8_is_cont(p[1]) && utf8_is_cont(p[2]) &&
        utf8_is_cont(p[3])) {
        return 4;
    }
    if (c == 0xF4 && remaining >= 4 && p[1] >= 0x80 && p[1] <= 0x8F && utf8_is_cont(p[2]) &&
        utf8_is_cont(p[3])) {
        return 4;
    }
    return 0;
}

static char *sanitize_utf8_lossy(const char *s) {
    enum { UTF8_REPLACEMENT_LEN = 3 };
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s);
    if (len > (((size_t)-1) - SKIP_ONE) / UTF8_REPLACEMENT_LEN) {
        return NULL;
    }
    char *out = malloc(len * UTF8_REPLACEMENT_LEN + SKIP_ONE);
    if (!out) {
        return NULL;
    }

    const unsigned char *p = (const unsigned char *)s;
    const unsigned char *end = p + len;
    unsigned char *dst = (unsigned char *)out;
    while (p < end) {
        size_t n = utf8_sequence_len(p, end);

        if (n > 0) {
            memcpy(dst, p, n);
            dst += n;
            p += n;
        } else {
            *dst++ = 0xEF;
            *dst++ = 0xBF;
            *dst++ = 0xBD;
            p++;
        }
    }
    *dst = '\0';
    return out;
}

/* Build an enriched snippet response for a resolved node. */
/* Add a string array to a JSON object (no-op if count == 0). */
static void add_string_array(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                             char **strings, int count) {
    if (count <= 0) {
        return;
    }
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (int i = 0; i < count; i++) {
        yyjson_mut_arr_add_str(doc, arr, strings[i]);
    }
    yyjson_mut_obj_add_val(doc, obj, key, arr);
}

/* get_code_snippet coverage note (#963): if the resolved node's file is
 * flagged parse_partial or parse_unusable, warn that the graph may
 * under-report this file. Correlated by construction — the result names its
 * file. (An entirely-skipped file cannot appear here: it has no nodes to
 * resolve a snippet from.) */
static void add_snippet_coverage_note(yyjson_mut_doc *doc, yyjson_mut_val *root_obj,
                                      cbm_store_t *store, const cbm_node_t *node) {
    if (!node->file_path || !node->file_path[0] || !node->project) {
        return;
    }
    cbm_coverage_row_t *rows = NULL;
    int count = 0;
    if (cbm_store_coverage_get_path(store, node->project, node->file_path, &rows, &count) !=
        CBM_STORE_OK) {
        return;
    }
    for (int i = 0; i < count; i++) {
        if (!rows[i].rel_path || strcmp(rows[i].rel_path, node->file_path) != 0 || !rows[i].kind) {
            continue;
        }
        char note[CBM_SZ_1K];
        if (strcmp(rows[i].kind, "parse_unusable") == 0) {
            snprintf(note, sizeof(note),
                     "The parse of this file failed across nearly the whole of it, so most "
                     "constructs are missing from the graph and naming line ranges would not "
                     "help. Read the source directly — the source above is ground truth. "
                     "(best-effort signal)");
        } else if (strcmp(rows[i].kind, "parse_partial") == 0) {
            snprintf(note, sizeof(note),
                     "This file was only PARTIALLY indexed — line range(s) %s could not be "
                     "parsed, so constructs there may be missing from the graph (callers/callees "
                     "and search results can under-report this file). The source above is ground "
                     "truth. (best-effort signal)",
                     rows[i].detail && rows[i].detail[0] ? rows[i].detail : "?");
        } else {
            continue;
        }
        yyjson_mut_obj_add_strcpy(doc, root_obj, "coverage_note", note);
        break;
    }
    cbm_store_free_coverage(rows, count);
}

static int snippet_member_cmp(const void *left, const void *right) {
    const cbm_node_t *a = left;
    const cbm_node_t *b = right;
    if (a->start_line != b->start_line) {
        return a->start_line < b->start_line ? -1 : 1;
    }
    if (a->end_line != b->end_line) {
        return a->end_line < b->end_line ? -1 : 1;
    }
    int qn_cmp = strcmp(a->qualified_name ? a->qualified_name : "",
                        b->qualified_name ? b->qualified_name : "");
    if (qn_cmp != 0) {
        return qn_cmp;
    }
    return a->id < b->id ? -1 : a->id > b->id ? 1 : 0;
}

static void snippet_obj_set_int(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                                int value) {
    (void)yyjson_mut_obj_remove_key(obj, key);
    yyjson_mut_obj_add_int(doc, obj, key, value);
}

static void snippet_obj_set_bool(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                                 bool value) {
    (void)yyjson_mut_obj_remove_key(obj, key);
    yyjson_mut_obj_add_bool(doc, obj, key, value);
}

static char *snippet_render_payload(yyjson_mut_doc *doc, const char *args) {
    char *json = yy_doc_to_str(doc);
    if (!json || mcp_wants_json(args)) {
        return json;
    }
    char *tree = cbm_json_to_tree(json);
    free(json);
    return tree;
}

static int snippet_source_line_count(const char *source) {
    if (!source || !source[0]) {
        return 0;
    }
    int lines = 1;
    for (const char *p = source; *p; p++) {
        if (*p == '\n' && p[1] != '\0') {
            lines++;
        }
    }
    return lines;
}

/* Copy at most `line_limit` complete physical lines. A single over-budget
 * line therefore yields no source instead of a corrupt byte prefix. */
static char *snippet_source_line_prefix(const char *source, int line_limit) {
    if (!source || line_limit <= 0) {
        return NULL;
    }
    const char *end = source;
    int lines = 0;
    while (*end && lines < line_limit) {
        const char *newline = strchr(end, '\n');
        if (!newline) {
            end += strlen(end);
            break;
        }
        end = newline + 1;
        lines++;
    }
    size_t len = (size_t)(end - source);
    char *copy = malloc(len + 1U);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, source, len);
    copy[len] = '\0';
    return copy;
}

static void snippet_set_source_prefix(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                      const char *whole_source, int line_count, int start,
                                      int original_end) {
    (void)yyjson_mut_obj_remove_key(root, "source");
    (void)yyjson_mut_obj_remove_key(root, "source_omitted");
    (void)yyjson_mut_obj_remove_key(root, "next_start_line");
    (void)yyjson_mut_obj_remove_key(root, "continuation_requires_higher_budget");
    (void)yyjson_mut_obj_remove_key(root, "continuation");
    if (line_count > 0) {
        char *prefix = snippet_source_line_prefix(whole_source, line_count);
        if (prefix) {
            yyjson_mut_obj_add_strcpy(doc, root, "source", prefix);
            free(prefix);
        } else {
            yyjson_mut_obj_add_bool(doc, root, "source_omitted", true);
            line_count = 0;
        }
    } else {
        yyjson_mut_obj_add_bool(doc, root, "source_omitted", true);
    }
    int returned_end = line_count > 0 ? start + line_count - 1 : start;
    snippet_obj_set_int(doc, root, "end_line", returned_end);
    snippet_obj_set_bool(doc, root, "source_truncated", true);
    snippet_obj_set_bool(doc, root, "source_clipped", true);
    (void)yyjson_mut_obj_remove_key(root, "truncation_reason");
    yyjson_mut_obj_add_str(doc, root, "truncation_reason", "output_budget");
    if (line_count > 0) {
        yyjson_mut_obj_add_int(doc, root, "next_start_line", returned_end + 1);
    } else {
        yyjson_mut_obj_add_bool(doc, root, "continuation_requires_higher_budget", true);
        yyjson_mut_obj_add_str(
            doc, root, "continuation",
            "raise max_output_tokens; no complete source line fits the current budget");
    }
    snippet_obj_set_int(doc, root, "original_end_line", original_end);
    snippet_obj_set_int(doc, root, "source_lines_returned", line_count);
}

static char *snippet_budget_floor(bool json_format, int max_output_tokens) {
    if (!json_format) {
        cbm_sb_t sb;
        cbm_sb_init(&sb);
        cbm_tree_scalar_str(&sb, "source_mode", "omitted");
        cbm_tree_scalar_bool(&sb, "truncated", true);
        cbm_tree_scalar_str(&sb, "truncation_reason", "output_budget");
        cbm_tree_scalar_int(&sb, "max_output_tokens", max_output_tokens);
        cbm_tree_scalar_bool(&sb, "continuation_requires_higher_budget", true);
        cbm_tree_scalar_str(&sb, "continuation",
                            "raise max_output_tokens; no partial line or identifier was emitted");
        return cbm_sb_finish(&sb);
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "source_mode", "omitted");
    yyjson_mut_obj_add_bool(doc, root, "truncated", true);
    yyjson_mut_obj_add_str(doc, root, "truncation_reason", "output_budget");
    yyjson_mut_obj_add_int(doc, root, "max_output_tokens", max_output_tokens);
    yyjson_mut_obj_add_bool(doc, root, "continuation_requires_higher_budget", true);
    yyjson_mut_obj_add_str(doc, root, "continuation",
                           "raise max_output_tokens; no partial line or identifier was emitted");
    char *json = yy_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    return json;
}

static void mcp_count_newlines(const char *buf, size_t len, int *newlines) {
    for (const char *p = buf, *end = buf + len; p < end;) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) {
            break;
        }
        if (*newlines < INT_MAX - 1) {
            (*newlines)++;
        }
        p = nl + 1;
    }
}

static int mcp_count_bytes_lines(const char *buf, size_t len) {
    if (!buf || len == 0) {
        return 0;
    }
    int newlines = 0;
    mcp_count_newlines(buf, len, &newlines);
    return buf[len - 1U] == '\n' ? newlines : newlines + 1;
}

/* Count physical lines in an in-root file without heap allocation (-1 if outside/unreadable). */
static int mcp_count_file_lines(const char *root_path, const char *file_path) {
    if (!root_path || !root_path[0] || !file_path) {
        return -1;
    }
    char abs_path[CBM_SZ_4K];
    int n = snprintf(abs_path, sizeof(abs_path), "%s%s%s", root_path,
                     root_path[strlen(root_path) - 1U] == '/' ? "" : "/", file_path);
    if (n < 0 || (size_t)n >= sizeof(abs_path) || !cbm_path_within_root(root_path, abs_path)) {
        return -1;
    }
    FILE *fp = cbm_fopen(abs_path, "rb");
    if (!fp) {
        return -1;
    }
    enum { COUNT_LINES_CHUNK = 16384 };
    char chunk[COUNT_LINES_CHUNK];
    int newlines = 0;
    bool saw_any = false;
    char last_byte = '\0';
    size_t got;
    while ((got = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
        saw_any = true;
        last_byte = chunk[got - 1U];
        mcp_count_newlines(chunk, got, &newlines);
    }
    bool err = ferror(fp) != 0;
    if (fclose(fp) != 0 || err) {
        return -1;
    }
    return !saw_any ? 0 : (last_byte == '\n' ? newlines : newlines + 1);
}

static const char *snippet_capture_freshness(cbm_mcp_server_t *srv, const cbm_node_t *node,
                                             const char *root_path, bool *outside,
                                             bool *content_verified, bool *drift,
                                             cbm_sb_t *captured, bool *captured_ok) {
    const char *freshness =
        coverage_path_freshness_capture(srv->store, node->project, root_path, node->file_path,
                                        outside, content_verified, captured, captured_ok);
    *drift = *content_verified && !coverage_freshness_current(freshness, *content_verified);
    return freshness;
}

static char *build_snippet_response(cbm_mcp_server_t *srv, cbm_node_t *node,
                                    const char *match_method, bool include_neighbors,
                                    cbm_node_t *alternatives, int alt_count, const char *args) {
    char *root_path = get_project_root(srv, node->project);

    int original_start = node->start_line > 0 ? node->start_line : SKIP_ONE;
    /* A one-line symbol legitimately has end == start. Treat only missing or
     * inverted end metadata as unknown; expanding a valid one-line node by 50
     * lines both wastes output and lies about the continuation range. */
    int original_end =
        node->end_line >= original_start ? node->end_line : original_start + SNIPPET_DEFAULT_LINES;
    char *source_mode = cbm_mcp_get_string_arg(args, "source_mode");
    bool explicit_full = source_mode && strcmp(source_mode, "full") == 0;
    bool explicit_outline = source_mode && strcmp(source_mode, "outline") == 0;
    free(source_mode);

    bool is_file_node = node->label && strcmp(node->label, "File") == 0;
    bool container =
        node->label && (is_file_node || strcmp(node->label, "Module") == 0 ||
                        strcmp(node->label, "Class") == 0 || strcmp(node->label, "Interface") == 0);
    const char *source_freshness = NULL;
    bool source_content_verified = false;
    bool source_drift = false;
    cbm_sb_t captured;
    cbm_sb_init(&captured);
    bool captured_ok = false;
    bool capture_attempted = false;

    /* File nodes are indexed with start_line=0, end_line=0. Measure the real
     * in-root file length before computing outline/window bounds so File
     * snippets never silently cap at 51 lines or clamp page 2 back to 1. */
    if (is_file_node && node->end_line < original_start && root_path && node->file_path) {
        int file_lines = -1;
        if (!explicit_outline) {
            bool outside = false;
            source_freshness =
                snippet_capture_freshness(srv, node, root_path, &outside, &source_content_verified,
                                          &source_drift, &captured, &captured_ok);
            capture_attempted = true;
            if (!source_drift) {
                if (captured_ok) {
                    file_lines = mcp_count_bytes_lines(captured.buf, captured.len);
                } else if (!outside &&
                           (!source_freshness || strcmp(source_freshness, "missing") != 0)) {
                    file_lines = mcp_count_file_lines(root_path, node->file_path);
                }
            }
        } else {
            file_lines = mcp_count_file_lines(root_path, node->file_path);
        }
        if (file_lines >= 0) {
            original_end = file_lines >= original_start ? file_lines : original_start;
        }
    }

    bool outline =
        explicit_outline || (!explicit_full && container && original_end - original_start >= 200);

    int start = outline ? original_start : cbm_mcp_get_int_arg(args, "start_line", original_start);
    if (start < original_start || start > original_end) {
        start = original_start;
    }
    int end = original_end;
    int max_lines = cbm_mcp_get_int_arg(args, "max_lines", 0);
    int max_output_tokens =
        cbm_mcp_get_int_arg(args, "max_output_tokens", explicit_full ? 0 : 2500);
    if (max_output_tokens < 0) {
        max_output_tokens = 0;
    } else if (max_output_tokens > 0 && max_output_tokens < 128) {
        max_output_tokens = 128;
    } else if (max_output_tokens > 1000000) {
        max_output_tokens = 1000000;
    }
    if (max_lines > MCP_SNIPPET_MAX_LINES) {
        max_lines = MCP_SNIPPET_MAX_LINES;
    }
    if (!outline && max_lines > 0 && start + max_lines - 1 < end) {
        end = start + max_lines - 1;
    }
    /* Context-bomb guard: a structural node (Module/File) spans its whole file,
     * so an unclipped read returned the ENTIRE source — a field-eval agent that
     * fell back to a Module snippet pulled 400KB in one call. Cap the line span
     * (far above any real function) and flag it; the exact range is still in
     * start_line/end_line for a targeted re-read. */
    bool snippet_clipped = false;
    if (!outline && end - start + 1 > MCP_SNIPPET_MAX_LINES) {
        end = start + MCP_SNIPPET_MAX_LINES - 1;
        snippet_clipped = true;
    }
    if (!outline && end < original_end) {
        snippet_clipped = true;
    }
    /* #2585: start/end are indexed line numbers. Slice the file only when its
     * bytes are the indexed bytes; otherwise the same range can hold another
     * symbol's code. The file is read once: the slice comes from the same
     * bytes whose hash was checked, so a concurrent write cannot slip in
     * between. Unverifiable files keep the previous behavior and say so
     * through content_verified. */
    if (!capture_attempted && !outline && root_path && node->file_path) {
        bool outside = false;
        source_freshness =
            snippet_capture_freshness(srv, node, root_path, &outside, &source_content_verified,
                                      &source_drift, &captured, &captured_ok);
    }
    char *abs_path = NULL;
    char *source = NULL;
    if (!outline && !source_drift) {
        /* Without captured bytes (not tracked, unreadable) the file is read
         * here, and the snippet is never content-verified. */
        source = resolve_snippet_source(root_path, node->file_path, start, end,
                                        captured_ok ? &captured : NULL, &abs_path);
    }
    cbm_sb_free(&captured);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root_obj = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root_obj);

    yyjson_mut_obj_add_str(doc, root_obj, "name", node->name ? node->name : "");
    yyjson_mut_obj_add_str(doc, root_obj, "qualified_name",
                           node->qualified_name ? node->qualified_name : "");
    yyjson_mut_obj_add_str(doc, root_obj, "label", node->label ? node->label : "");

    const char *display_path = "";
    if (abs_path) {
        display_path = abs_path;
    } else if (node->file_path) {
        display_path = node->file_path;
    }
    yyjson_mut_obj_add_str(doc, root_obj, "file_path", display_path);
    yyjson_mut_obj_add_int(doc, root_obj, "start_line", start);
    yyjson_mut_obj_add_int(doc, root_obj, "end_line", end);
    mcp_add_store_generation(doc, root_obj, srv->store);
    yyjson_mut_obj_add_bool(doc, root_obj, "content_verified", source_content_verified);
    if (source_drift) {
        yyjson_mut_obj_add_bool(doc, root_obj, "source_drift", true);
        yyjson_mut_obj_add_strcpy(doc, root_obj, "freshness", source_freshness);
        yyjson_mut_obj_add_str(doc, root_obj, "recommended_action", "reindex_then_retry");
    }
    if (snippet_clipped) {
        yyjson_mut_obj_add_bool(doc, root_obj, "source_truncated", true);
        yyjson_mut_obj_add_bool(doc, root_obj, "source_clipped", true); /* compatibility */
        yyjson_mut_obj_add_int(doc, root_obj, "next_start_line", end + 1);
        yyjson_mut_obj_add_int(doc, root_obj, "original_end_line", original_end);
    }

    yyjson_mut_val *outline_members = NULL;
    int outline_member_offset = 0;
    int outline_members_total = 0;
    int outline_members_returned = 0;
    if (outline) {
        cbm_node_t *members = NULL;
        int member_count = 0;
        (void)cbm_store_find_nodes_by_file(srv->store, node->project, node->file_path, &members,
                                           &member_count);
        if (member_count > 1) {
            qsort(members, (size_t)member_count, sizeof(*members), snippet_member_cmp);
        }
        int member_limit = cbm_mcp_get_int_arg(args, "member_limit", 50);
        int member_offset = cbm_mcp_get_int_arg(args, "member_offset", 0);
        if (member_limit < 1) {
            member_limit = 1;
        } else if (member_limit > 500) {
            member_limit = 500;
        }
        if (member_offset < 0) {
            member_offset = 0;
        }
        int eligible = 0;
        for (int i = 0; i < member_count; i++) {
            if (members[i].id != node->id && members[i].start_line >= original_start &&
                members[i].end_line <= original_end) {
                eligible++;
            }
        }
        yyjson_mut_val *member_rows = yyjson_mut_arr(doc);
        int seen = 0;
        int emitted = 0;
        for (int i = 0; i < member_count && emitted < member_limit; i++) {
            if (members[i].id == node->id || members[i].start_line < original_start ||
                members[i].end_line > original_end) {
                continue;
            }
            if (seen++ < member_offset) {
                continue;
            }
            yyjson_mut_val *member = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, member, "qualified_name",
                                      members[i].qualified_name ? members[i].qualified_name : "");
            yyjson_mut_obj_add_strcpy(doc, member, "label",
                                      members[i].label ? members[i].label : "");
            yyjson_mut_obj_add_int(doc, member, "start_line", members[i].start_line);
            yyjson_mut_obj_add_int(doc, member, "end_line", members[i].end_line);
            yyjson_mut_arr_add_val(member_rows, member);
            emitted++;
        }
        yyjson_mut_obj_add_str(doc, root_obj, "source_mode", "outline");
        yyjson_mut_obj_add_val(doc, root_obj, "members", member_rows);
        yyjson_mut_obj_add_int(doc, root_obj, "members_total", eligible);
        yyjson_mut_obj_add_int(doc, root_obj, "members_returned", emitted);
        yyjson_mut_obj_add_bool(doc, root_obj, "members_has_more",
                                member_offset + emitted < eligible);
        if (member_offset + emitted < eligible) {
            yyjson_mut_obj_add_int(doc, root_obj, "next_member_offset", member_offset + emitted);
        }
        yyjson_mut_obj_add_bool(doc, root_obj, "full_source_available", true);
        outline_members = member_rows;
        outline_member_offset = member_offset;
        outline_members_total = eligible;
        outline_members_returned = emitted;
        cbm_store_free_nodes(members, member_count);
    } else if (source) {
        yyjson_mut_obj_add_str(doc, root_obj, "source_mode", "full");
        char *safe_source = sanitize_utf8_lossy(source);
        if (safe_source) {
            yyjson_mut_obj_add_strcpy(doc, root_obj, "source", safe_source);
            free(safe_source);
        } else {
            yyjson_mut_obj_add_str(doc, root_obj, "source", "(source not available)");
        }
    } else {
        yyjson_mut_obj_add_str(doc, root_obj, "source_mode", "full");
        yyjson_mut_obj_add_str(doc, root_obj, "source", "(source not available)");
    }

    /* match_method — omitted for exact matches */
    if (match_method) {
        yyjson_mut_obj_add_str(doc, root_obj, "match_method", match_method);
    }

    /* No property-blob enrichment: the verbatim source IS the payload here —
     * signature/docstring are literally in it. Metrics stay reachable via
     * search_graph fields=[...]. */

    /* Caller/callee counts — store already resolved by calling handler */
    cbm_store_t *store = srv->store;
    int in_deg = 0;
    int out_deg = 0;
    cbm_store_node_degree(store, node->id, &in_deg, &out_deg);
    yyjson_mut_obj_add_int(doc, root_obj, "callers", in_deg);
    yyjson_mut_obj_add_int(doc, root_obj, "callees", out_deg);

    add_snippet_coverage_note(doc, root_obj, store, node);

    char **nb_callers = NULL;
    int nb_caller_count = 0;
    char **nb_callees = NULL;
    int nb_callee_count = 0;
    if (include_neighbors) {
        cbm_store_node_neighbor_names(store, node->id, MCP_DEFAULT_LIMIT, &nb_callers,
                                      &nb_caller_count, &nb_callees, &nb_callee_count);
        add_string_array(doc, root_obj, "caller_names", nb_callers, nb_caller_count);
        add_string_array(doc, root_obj, "callee_names", nb_callees, nb_callee_count);
    }

    /* Alternatives (when auto-resolved from ambiguous) */
    if (alternatives && alt_count > 0) {
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        for (int i = 0; i < alt_count; i++) {
            yyjson_mut_val *a = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, a, "qualified_name",
                                   alternatives[i].qualified_name ? alternatives[i].qualified_name
                                                                  : "");
            yyjson_mut_obj_add_str(doc, a, "file_path",
                                   alternatives[i].file_path ? alternatives[i].file_path : "");
            yyjson_mut_arr_append(arr, a);
        }
        yyjson_mut_obj_add_val(doc, root_obj, "alternatives", arr);
    }

    bool bounded_default = max_output_tokens > 0;
    size_t snippet_byte_budget =
        bounded_default ? (size_t)max_output_tokens * (size_t)MCP_OUTPUT_BYTES_PER_TOKEN_ESTIMATE
                        : (size_t)-1;
    bool json_format = mcp_wants_json(args);
    char *payload = snippet_render_payload(doc, args);

    /* An outline is already the quality-preserving alternative to dumping a
     * large container. If its member page is still too large, page whole
     * member rows before considering the minimal floor; retain symbol identity
     * and an exact continuation offset throughout. */
    if (bounded_default && payload && strlen(payload) > snippet_byte_budget && outline &&
        outline_members) {
        (void)yyjson_mut_obj_remove_key(root_obj, "truncation_reason");
        yyjson_mut_obj_add_str(doc, root_obj, "truncation_reason", "output_budget");
        while (strlen(payload) > snippet_byte_budget && outline_members_returned > 0) {
            free(payload);
            outline_members_returned--;
            yyjson_mut_arr_remove(outline_members, (size_t)outline_members_returned);
            snippet_obj_set_int(doc, root_obj, "members_returned", outline_members_returned);
            snippet_obj_set_bool(doc, root_obj, "members_has_more",
                                 outline_member_offset + outline_members_returned <
                                     outline_members_total);
            (void)yyjson_mut_obj_remove_key(root_obj, "next_member_offset");
            if (outline_member_offset + outline_members_returned < outline_members_total) {
                yyjson_mut_obj_add_int(doc, root_obj, "next_member_offset",
                                       outline_member_offset + outline_members_returned);
            }
            payload = snippet_render_payload(doc, args);
            if (!payload) {
                break;
            }
        }
    }

    if (bounded_default && payload && strlen(payload) > snippet_byte_budget && !outline && source) {
        char *safe_whole_source = sanitize_utf8_lossy(source);
        int available_lines = snippet_source_line_count(safe_whole_source);
        int low = 0;
        int high = available_lines;
        int best_lines = -1;
        char *best_payload = NULL;
        while (low <= high) {
            int middle = low + (high - low) / 2;
            snippet_set_source_prefix(doc, root_obj, safe_whole_source, middle, start,
                                      original_end);
            char *candidate = snippet_render_payload(doc, args);
            if (candidate && strlen(candidate) <= snippet_byte_budget) {
                free(best_payload);
                best_payload = candidate;
                best_lines = middle;
                low = middle + 1;
            } else {
                free(candidate);
                high = middle - 1;
            }
        }
        free(payload);
        if (best_payload) {
            snippet_set_source_prefix(doc, root_obj, safe_whole_source, best_lines, start,
                                      original_end);
            payload = best_payload;
        } else {
            snippet_set_source_prefix(doc, root_obj, safe_whole_source, 0, start, original_end);
            payload = snippet_render_payload(doc, args);
        }
        free(safe_whole_source);
    }

    /* Large outlines/neighbor/alternative metadata still obey the default
     * ceiling. Do not slice identifiers: if the metadata floor itself cannot
     * fit, return a small continuation record. */
    if (bounded_default && (!payload || strlen(payload) > snippet_byte_budget)) {
        free(payload);
        payload = snippet_budget_floor(json_format, max_output_tokens);
    }
    yyjson_mut_doc_free(doc);
    for (int i = 0; i < nb_caller_count; i++) {
        free(nb_callers[i]);
    }
    for (int i = 0; i < nb_callee_count; i++) {
        free(nb_callees[i]);
    }
    free(nb_callers);
    free(nb_callees);
    free(root_path);
    free(abs_path);
    free(source);

    char *result = cbm_mcp_text_result(payload ? payload : "out of memory", payload == NULL);
    free(payload);
    return result;
}

static bool file_outline_request_cancelled(void *context) {
    return mcp_request_cancelled((const cbm_mcp_server_t *)context);
}

static char *get_file_outline(cbm_mcp_server_t *srv, const char *args, const char *project) {
    const char *args_text = args ? args : "{}";
    yyjson_doc *args_doc = yyjson_read(args_text, strlen(args_text), 0);
    yyjson_val *root = args_doc ? yyjson_doc_get_root(args_doc) : NULL;
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(args_doc);
        return cbm_mcp_text_result("get_file_outline arguments must be a JSON object", true);
    }

    yyjson_val *file_value = yyjson_obj_get(root, "file_path");
    const char *file_path =
        file_value && yyjson_is_str(file_value) ? yyjson_get_str(file_value) : NULL;
    if (!file_path || !file_path[0]) {
        yyjson_doc_free(args_doc);
        return cbm_mcp_text_result("file_path is required", true);
    }

    char normalized_path[CBM_SZ_4K];
    if (coverage_normalize_rel(file_path, false, normalized_path, sizeof(normalized_path)) !=
        COVERAGE_PATH_OK) {
        yyjson_doc_free(args_doc);
        return cbm_mcp_text_result("file_path must be a repository-relative path without '..'",
                                   true);
    }

    int limit = 100;
    yyjson_val *limit_value = yyjson_obj_get(root, "limit");
    if (limit_value) {
        if (!yyjson_is_int(limit_value)) {
            yyjson_doc_free(args_doc);
            return cbm_mcp_text_result("limit must be an integer", true);
        }
        int64_t parsed = yyjson_get_sint(limit_value);
        if (parsed < 1 || parsed > CBM_STORE_FILE_OUTLINE_MAX_LIMIT) {
            yyjson_doc_free(args_doc);
            return cbm_mcp_text_result("limit must be between 1 and 200", true);
        }
        limit = (int)parsed;
    }

    int offset = 0;
    yyjson_val *offset_value = yyjson_obj_get(root, "offset");
    if (offset_value) {
        if (!yyjson_is_int(offset_value)) {
            yyjson_doc_free(args_doc);
            return cbm_mcp_text_result("offset must be a non-negative integer", true);
        }
        int64_t parsed = yyjson_get_sint(offset_value);
        if (parsed < 0 || parsed > INT_MAX) {
            yyjson_doc_free(args_doc);
            return cbm_mcp_text_result("offset must be a non-negative integer", true);
        }
        offset = (int)parsed;
    }

    bool json_format = false;
    yyjson_val *format_value = yyjson_obj_get(root, "format");
    if (format_value) {
        const char *format = yyjson_is_str(format_value) ? yyjson_get_str(format_value) : NULL;
        if (!format || (strcmp(format, "tree") != 0 && strcmp(format, "json") != 0)) {
            yyjson_doc_free(args_doc);
            return cbm_mcp_text_result("format must be either 'tree' or 'json'", true);
        }
        json_format = strcmp(format, "json") == 0;
    }

    const char *labels[CBM_STORE_FILE_OUTLINE_MAX_LABELS];
    int label_count = 0;
    yyjson_val *labels_value = yyjson_obj_get(root, "labels");
    if (labels_value) {
        if (!yyjson_is_arr(labels_value) ||
            yyjson_arr_size(labels_value) > CBM_STORE_FILE_OUTLINE_MAX_LABELS) {
            yyjson_doc_free(args_doc);
            return cbm_mcp_text_result("labels must be an array of at most 16 strings", true);
        }
        size_t index = 0;
        size_t max = 0;
        yyjson_val *item;
        yyjson_arr_foreach(labels_value, index, max, item) {
            const char *label = yyjson_is_str(item) ? yyjson_get_str(item) : NULL;
            if (!label || !label[0] || strlen(label) >= CBM_SZ_128) {
                yyjson_doc_free(args_doc);
                return cbm_mcp_text_result("labels must contain only non-empty bounded strings",
                                           true);
            }
            labels[label_count++] = label;
        }
    }

    bool has_names = cbm_name_project_exists(project);
    const char *notice =
        has_names ? cbm_index_update(srv->updates, project, &srv->pipeline_cancel_requested, srv->names)
                  : NULL;
    cbm_name_cache_renew(srv->names);
    cbm_store_t *store = resolve_store(srv, project);
    if (!store && !has_names) {
        char *error = build_project_list_error(srv, "project not found or not indexed");
        char *result = cbm_mcp_text_result(error, true);
        free(error);
        yyjson_doc_free(args_doc);
        return result;
    }
    char *not_indexed = store ? verify_project_indexed(store, project) : NULL;
    if (not_indexed) {
        yyjson_doc_free(args_doc);
        return not_indexed;
    }

    cbm_file_outline_row_t *rows = NULL;
    int row_count = 0;
    int total = 0;
    int rc = !store
                 ? CBM_STORE_OK
                 : cbm_store_get_file_outline(store, project, normalized_path, labels, label_count,
                                              limit, offset, file_outline_request_cancelled, srv,
                                              &rows, &row_count, &total);
    bool from_names = false;
    if (rc == CBM_STORE_OK && total == 0 && has_names) {
        cbm_store_free_file_outline(rows, row_count);
        rows = NULL;
        row_count = 0;
        from_names = cbm_names_outline(srv->names, project, normalized_path, labels, label_count,
                                       limit, offset, &rows, &row_count, &total);
    }
    if (rc != CBM_STORE_OK) {
        yyjson_doc_free(args_doc);
        if (rc == CBM_STORE_CANCELLED) {
            return cbm_mcp_text_result("get_file_outline cancelled for this request", true);
        }
        if (rc == CBM_STORE_SCAN_LIMIT) {
            return cbm_mcp_text_result("get_file_outline exceeded its fixed output safety limit",
                                       true);
        }
        return cbm_mcp_text_result("get_file_outline query failed", true);
    }

    char *payload = NULL;
    if (!json_format) {
        cbm_sb_t sb;
        cbm_sb_init(&sb);
        cbm_tree_scalar_str(&sb, "file_path", normalized_path);
        if (from_names && notice) {
            cbm_tree_scalar_str(&sb, "outdated", notice);
        }
        /* The full name of C and C++ ends with the name: that need not stand there twice. */
        static const char *const columns[] = {"name", "label", "lines", "qn"};
        static const char *const short_columns[] = {"qn", "label", "lines"};
        cbm_tree_table_header(&sb, "results", row_count, from_names ? short_columns : columns,
                              from_names ? 3 : 4);
        for (int i = 0; i < row_count; i++) {
            char lines[CBM_SZ_32];
            bool one_line = from_names && rows[i].end_line <= rows[i].start_line;
            if (rows[i].start_line > 0) {
                snprintf(lines, sizeof(lines), "%d-%d", rows[i].start_line,
                         rows[i].end_line > rows[i].start_line ? rows[i].end_line
                                                               : rows[i].start_line);
            } else {
                lines[0] = '\0';
            }
            cbm_tree_row_begin(&sb);
            cbm_tree_cell_str(&sb, from_names ? rows[i].qualified_name : rows[i].name, true);
            cbm_tree_cell_str(&sb, rows[i].label, false);
            if (one_line) {
                cbm_tree_cell_int(&sb, rows[i].start_line, false);
            } else {
                cbm_tree_cell_str(&sb, lines, false);
            }
            if (!from_names) {
                cbm_tree_cell_str(&sb, rows[i].qualified_name, false);
            }
            cbm_tree_row_end(&sb);
        }
        cbm_tree_scalar_int(&sb, "total", total);
        cbm_tree_scalar_int(&sb, "offset", offset);
        cbm_tree_scalar_int(&sb, "limit", limit);
        cbm_tree_scalar_int(&sb, "returned", row_count);
        cbm_tree_scalar_bool(&sb, "has_more", (int64_t)offset + row_count < total);
        payload = cbm_sb_finish(&sb);
    } else {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *object = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, object);
        yyjson_mut_obj_add_str(doc, object, "file_path", normalized_path);
        if (from_names && notice) {
            yyjson_mut_obj_add_strcpy(doc, object, "outdated", notice);
        }
        yyjson_mut_val *columns = yyjson_mut_arr(doc);
        static const char *const column_names[] = {"name", "label", "lines", "qn"};
        for (size_t i = 0; i < sizeof(column_names) / sizeof(column_names[0]); i++) {
            yyjson_mut_arr_add_str(doc, columns, column_names[i]);
        }
        yyjson_mut_obj_add_val(doc, object, "cols", columns);
        yyjson_mut_val *json_rows = yyjson_mut_arr(doc);
        for (int i = 0; i < row_count; i++) {
            char lines[CBM_SZ_32];
            if (rows[i].start_line > 0) {
                snprintf(lines, sizeof(lines), "%d-%d", rows[i].start_line,
                         rows[i].end_line > rows[i].start_line ? rows[i].end_line
                                                               : rows[i].start_line);
            } else {
                lines[0] = '\0';
            }
            yyjson_mut_val *row = yyjson_mut_arr(doc);
            yyjson_mut_arr_add_strcpy(doc, row, rows[i].name);
            yyjson_mut_arr_add_strcpy(doc, row, rows[i].label);
            yyjson_mut_arr_add_strcpy(doc, row, lines);
            yyjson_mut_arr_add_strcpy(doc, row, rows[i].qualified_name);
            yyjson_mut_arr_add_val(json_rows, row);
        }
        yyjson_mut_obj_add_val(doc, object, "rows", json_rows);
        yyjson_mut_obj_add_int(doc, object, "total", total);
        yyjson_mut_obj_add_int(doc, object, "offset", offset);
        yyjson_mut_obj_add_int(doc, object, "limit", limit);
        yyjson_mut_obj_add_int(doc, object, "returned", row_count);
        yyjson_mut_obj_add_bool(doc, object, "has_more", (int64_t)offset + row_count < total);
        payload = yy_doc_to_str(doc);
        yyjson_mut_doc_free(doc);
    }

    cbm_store_free_file_outline(rows, row_count);
    yyjson_doc_free(args_doc);
    if (!payload) {
        return cbm_mcp_text_result("get_file_outline output allocation failed", true);
    }
    if (strlen(payload) > MCP_FILE_OUTLINE_OUTPUT_MAX) {
        free(payload);
        return cbm_mcp_text_result("get_file_outline exceeded its fixed output safety limit", true);
    }
    char *result = cbm_mcp_text_result(payload, false);
    free(payload);
    return result;
}

/* Respond from one lookup tier's candidates (always consumed), or NULL when
 * the tier found nothing. One match answers directly; several prefer the real
 * definition (a .c body over a .h declaration, a Function over a Module) so
 * an unambiguous-by-preference match resolves without a disambiguation round
 * trip; only a genuine tie returns suggestions. */
static char *snippet_from_tier(cbm_mcp_server_t *srv, cbm_node_t *nodes, int count,
                               const char *input, const char *match_method, bool include_neighbors,
                               const char *args) {
    if (count <= 0) {
        cbm_store_free_nodes(nodes, count);
        return NULL;
    }
    bool ambiguous = false;
    int sel = count == SKIP_ONE ? 0 : pick_resolved_node(nodes, count, &ambiguous);
    if (ambiguous) {
        char *result = snippet_suggestions(input, nodes, count);
        cbm_store_free_nodes(nodes, count);
        return result;
    }
    cbm_node_t node = {0};
    copy_node(&nodes[sel], &node);
    cbm_store_free_nodes(nodes, count);
    char *result =
        build_snippet_response(srv, &node, match_method, include_neighbors, NULL, 0, args);
    free_node_contents(&node);
    return result;
}

static char *snippet_of_stored_graph(cbm_mcp_server_t *srv, const char *args) {
    char *qn = cbm_mcp_get_string_arg(args, "qualified_name");
    char *project = get_project_arg(args);
    bool include_neighbors = cbm_mcp_get_bool_arg(args, "include_neighbors");

    if (!qn) {
        free(project);
        return cbm_mcp_text_result("qualified_name is required", true);
    }

    cbm_store_t *store = resolve_store(srv, project);
    if (!store) {
        char *_err = build_project_list_error(srv, "project not found or not indexed");
        char *_res = cbm_mcp_text_result(_err, true);
        free(_err);
        free(qn);
        free(project);
        return _res;
    }

    char *not_indexed = verify_project_indexed(store, project);
    if (not_indexed) {
        free(qn);
        free(project);
        return not_indexed;
    }

    /* Default to current project (same as all other tools) */
    const char *effective_project = project ? project : srv->current_project;

    /* Tier 1: Exact QN match */
    cbm_node_t node = {0};
    int rc = cbm_store_find_node_by_qn(store, effective_project, qn, &node);
    if (rc == CBM_STORE_OK) {
        char *result = build_snippet_response(srv, &node, NULL, include_neighbors, NULL, 0, args);
        free_node_contents(&node);
        free(qn);
        free(project);
        return result;
    }

    /* Tier 1b: a bare base QN names every signature-qualified overload of it
     * (#2061). Finds nothing for QNs without a callable identity suffix. */
    cbm_node_t *tier_nodes = NULL;
    int tier_count = 0;
    cbm_store_find_nodes_by_qn_base(store, effective_project, qn, false, &tier_nodes, &tier_count);
    char *result =
        snippet_from_tier(srv, tier_nodes, tier_count, qn, "base", include_neighbors, args);

    /* Tier 2: Suffix match — handles partial QNs ("main.HandleRequest")
     * and short names ("ProcessOrder") via LIKE '%.X'. */
    if (!result) {
        tier_nodes = NULL;
        tier_count = 0;
        cbm_store_find_nodes_by_qn_suffix(store, effective_project, qn, &tier_nodes, &tier_count);
        result =
            snippet_from_tier(srv, tier_nodes, tier_count, qn, "suffix", include_neighbors, args);
    }

    /* Tier 2b: the partial/short form of Tier 1b ("Session.upload"). */
    if (!result) {
        tier_nodes = NULL;
        tier_count = 0;
        cbm_store_find_nodes_by_qn_base(store, effective_project, qn, true, &tier_nodes,
                                        &tier_count);
        result =
            snippet_from_tier(srv, tier_nodes, tier_count, qn, "suffix", include_neighbors, args);
    }

    /* Tier 3: the C-macro namespace. A macro's QN is `<module>.<NAME>#macro`
     * (CBM_MACRO_QN_SUFFIX), out of reach of '%.X'. Tried only when no
     * definition answered to the name above (tie rule), for a short name, a
     * partial QN, or the macro's plain QN. */
    if (!result) {
        char macro_qn[CBM_SZ_512];
        int macro_len = snprintf(macro_qn, sizeof(macro_qn), "%s" CBM_MACRO_QN_SUFFIX, qn);
        if (macro_len > 0 && (size_t)macro_len < sizeof(macro_qn)) {
            tier_nodes = NULL;
            tier_count = 0;
            cbm_store_find_nodes_by_qn_suffix(store, effective_project, macro_qn, &tier_nodes,
                                              &tier_count);
            result = snippet_from_tier(srv, tier_nodes, tier_count, qn, "suffix", include_neighbors,
                                       args);
        }
    }
    bool path_like = strchr(qn, '/') != NULL || strchr(qn, '\\') != NULL;
    free(qn);
    free(project);
    if (result) {
        return result;
    }
    if (path_like) {
        return cbm_mcp_text_result(
            "symbol not found: qualified_name looks like a file path. Use get_file_outline for a "
            "file, or search_graph(name_pattern=\"...\") to find a symbol's qualified_name.",
            true);
    }

    /* Nothing found — guide the caller toward search_graph */
    return cbm_mcp_text_result(
        "symbol not found. Use search_graph(name_pattern=\"...\") first to discover "
        "the exact qualified_name, then pass it to get_code_snippet.",
        true);
}

/* ── C and C++: answers from the index of names and references ─── */

/* What the handlers of mcp_code.h need. Brings the index up to date first; that is part of the time
 * that one call may take. */
static cbm_code_request_t code_request(cbm_mcp_server_t *srv, const char *project,
                                       const char *args) {
    enum { CALL_LIMIT_MS = 60000 };
    cbm_code_request_t request = {.cache = srv->names,
                                  .project = project,
                                  .args = args,
                                  .cancelled = &srv->pipeline_cancel_requested,
                                  .deadline = GetTickCount64() + CALL_LIMIT_MS,
                                  .choices = &srv->choices};
    request.notice =
        cbm_index_update(srv->updates, project, &srv->pipeline_cancel_requested, srv->names);
    cbm_name_cache_renew(srv->names);
    return request;
}

static bool has_stored_graph(const char *project) {
    char db_path[CBM_SZ_1K];
    project_db_path(project, db_path, sizeof(db_path));
    return db_path[0] && cbm_file_exists(db_path);
}

/* The argument, or the project of the current folder. NULL: *error_result is the answer. */
static char *project_or_default(cbm_mcp_server_t *srv, const char *args, char **error_result) {
    char *project = get_project_arg(args);
    if (!project) {
        project = cbm_names_default_project(srv->session_root);
    }
    if (!project) {
        char *error = build_project_list_error(
            srv,
            "project is needed: none or several are indexed and the current folder is in none");
        *error_result = cbm_mcp_text_result(error, true);
        free(error);
    }
    return project;
}

/* The arguments with the project in them, for the handlers that read it there. free() it. */
static char *args_with_project(const char *args, const char *project) {
    yyjson_doc *source = yyjson_read(args, strlen(args), 0);
    yyjson_mut_doc *copy = source ? yyjson_doc_mut_copy(source, NULL) : NULL;
    yyjson_mut_val *root = copy ? yyjson_mut_doc_get_root(copy) : NULL;
    char *text = NULL;
    if (root && yyjson_mut_is_obj(root)) {
        while (yyjson_mut_obj_get(root, "project")) {
            (void)yyjson_mut_obj_remove_key(root, "project");
        }
        (void)yyjson_mut_obj_add_strcpy(copy, root, "project", project);
        text = yyjson_mut_write(copy, 0, NULL);
    }
    yyjson_mut_doc_free(copy);
    yyjson_doc_free(source);
    return text ? text : heap_strdup(args);
}

/* Runs the handler with the project that is meant: "project" may be missing, but not `required`. */
static char *with_project(cbm_mcp_server_t *srv, const char *args, const char *required,
                          char *(*handler)(cbm_mcp_server_t *srv, const char *args,
                                           const char *project)) {
    args = args ? args : "{}";
    char *needed = required ? cbm_mcp_get_string_arg(args, required) : NULL;
    if (required && (!needed || !needed[0])) {
        char message[CBM_SZ_128];
        snprintf(message, sizeof(message), "%s is required", required);
        free(needed);
        return cbm_mcp_text_result(message, true);
    }
    free(needed);
    char *result = NULL;
    char *given = get_project_arg(args);
    char *project = given ? given : project_or_default(srv, args, &result);
    char *full = project && !given ? args_with_project(args, project) : NULL;
    if (project) {
        result = handler(srv, full ? full : args, project);
    }
    free(full);
    free(project);
    return result;
}

/* What C# and Rust have under the name of an answer about C and C++, or the other way round. */
static char *note_graph_names(char *result, const char *project, const char *name) {
    char db_path[CBM_SZ_1K];
    project_db_path(project, db_path, sizeof(db_path));
    if (!name || cbm_symbol_is_place(name) || mcp_result_is_error(result) || !db_path[0] ||
        !cbm_file_exists(db_path)) {
        return result;
    }
    return cbm_mcp_add_note(result, "csharp_rust", cbm_same_name_in_graph(db_path, project, name));
}

static char *note_code_names(cbm_mcp_server_t *srv, char *result, const char *project,
                             const char *name) {
    if (!name || mcp_result_is_error(result)) {
        return result;
    }
    const cbm_name_index_t *index = cbm_name_cache_index(srv->names, project);
    return cbm_mcp_add_note(result, "c_cpp", cbm_same_name_in_code(index, name));
}

/* "Not in the index" may only be so because the index is behind: an error says that, too. */
static char *note_outdated(char *result, const cbm_code_request_t *request) {
    if (!request->notice || !mcp_result_is_error(result)) {
        return result;
    }
    char *text = result ? cbm_mcp_result_text(result) : NULL;
    cbm_sb_t whole;
    cbm_sb_init(&whole);
    cbm_sb_append(&whole, text);
    cbm_sb_append(&whole, "\noutdated: ");
    cbm_sb_append(&whole, request->notice);
    free(text);
    text = cbm_sb_finish(&whole);
    char *noted = text ? cbm_mcp_text_result(text, true) : NULL;
    free(text);
    if (!noted) {
        return result;
    }
    free(result);
    return noted;
}

/* The result of a handler of mcp_code.h; frees both. */
static char *code_result(char *text, char *error) {
    char *result = text ? cbm_mcp_text_result(text, false)
                        : cbm_mcp_text_result(error ? error : "out of memory", true);
    free(text);
    free(error);
    return result;
}

static char *handle_find_symbol(cbm_mcp_server_t *srv, const char *args) {
    args = args ? args : "{}";
    char *result = NULL;
    char *project = project_or_default(srv, args, &result);
    if (!project) {
        return result;
    }
    char *error = NULL;
    cbm_code_request_t request = code_request(srv, project, args);
    char *json = cbm_names_find(srv->names, project, args, request.notice, &error);
    if (!json && !project_is_known(project)) {
        free(error);
        error = build_no_store_error_checked(srv, project);
    }
    result = json ? mcp_result_from_json(args, json)
                  : cbm_mcp_text_result(error ? error : "out of memory", true);
    free(json);
    free(error);
    free(project);
    return result;
}

/* The same question to the graph of C# and Rust: callers and callees only. */
static char *trace_reference(cbm_mcp_server_t *srv, const char *project, const char *args) {
    char *relation = cbm_mcp_get_string_arg(args, "relation");
    char *name = cbm_mcp_get_string_arg(args, "name");
    char *format = cbm_mcp_get_string_arg(args, "format");
    bool down = relation && (strcmp(relation, "callees") == 0 || strcmp(relation, "calls") == 0);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "function_name", name ? name : "");
    yyjson_mut_obj_add_str(doc, root, "project", project);
    yyjson_mut_obj_add_str(doc, root, "direction", down ? "outbound" : "inbound");
    yyjson_mut_obj_add_int(doc, root, "depth", cbm_mcp_get_int_arg(args, "depth", 1));
    yyjson_mut_obj_add_str(doc, root, "format", format ? format : "tree");
    char *trace_args = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    char *result = trace_args ? trace_stored_graph(srv, trace_args) : NULL;
    free(trace_args);
    free(format);
    free(name);
    free(relation);
    return result;
}

static char *handle_find_references(cbm_mcp_server_t *srv, const char *args) {
    args = args ? args : "{}";
    char *result = NULL;
    char *project = project_or_default(srv, args, &result);
    if (!project) {
        return result;
    }
    bool unknown = !cbm_name_project_exists(project);
    cbm_code_request_t request = {0};
    char *error = NULL;
    char *text = NULL;
    if (unknown) {
        char *problem = build_no_store_error_checked(srv, project);
        error = project_is_known(project)
                    ? heap_strdup("the project has no index of C and C++: run index_repository")
                    : heap_strdup(problem);
        free(problem);
    } else {
        request = code_request(srv, project, args);
        text = cbm_code_references(&request, &unknown, &error);
        cbm_name_cache_trim(srv->names);
    }
    bool about_code = text != NULL;
    if (unknown && has_stored_graph(project)) { /* also with a text: nothing declares the name, but C# may */
        refresh_graph_later(srv, project);
        result = trace_reference(srv, project, args);
        if (mcp_result_is_error(result)) {
            free(result);
            result = NULL;
        }
    }
    if (result) {
        about_code = false;
        free(text);
        free(error);
    } else {
        result = note_outdated(code_result(text, error), &request);
    }
    if (about_code && cbm_mcp_get_int_arg(args, "offset", 0) <= 0) {
        char *name = cbm_mcp_get_string_arg(args, "name");
        result = note_graph_names(result, project, name);
        free(name);
    }
    free(project);
    return result;
}

static char *trace_call_path(cbm_mcp_server_t *srv, const char *args, const char *project) {
    if (!has_code_index(project)) {
        return trace_stored_graph(srv, args);
    }
    char *name = cbm_mcp_get_string_arg(args, "function_name");
    bool cpp_name = name && (strstr(name, "::") || cbm_symbol_is_place(name));
    char *result = NULL;
    if (!cpp_name && has_stored_graph(project)) {
        refresh_graph_later(srv, project);
        result = note_code_names(srv, trace_stored_graph(srv, args), project, name);
    }
    if (!result || mcp_result_is_error(result)) {
        bool unknown = false;
        char *error = NULL;
        cbm_code_request_t request = code_request(srv, project, args);
        char *text = cbm_code_trace(&request, &unknown, &error);
        cbm_name_cache_trim(srv->names);
        if (text || !result) {
            free(result);
            result = note_outdated(code_result(text, error), &request);
            result = cpp_name ? note_graph_names(result, project, name) : result;
        } else {
            free(error); /* the graph has said it, too */
        }
    }
    free(name);
    return result;
}

static char *handle_trace_call_path(cbm_mcp_server_t *srv, const char *args) {
    return with_project(srv, args, "function_name", trace_call_path);
}

static char *get_code_snippet(cbm_mcp_server_t *srv, const char *args, const char *project) {
    char *name = cbm_mcp_get_string_arg(args, "qualified_name");
    char *result = NULL;
    if (name && has_code_index(project)) {
        /* "a.b.Name" is a name of the graph */
        bool stored_name = strchr(name, '.') && !strstr(name, "::") && !cbm_symbol_is_place(name);
        bool stored = has_stored_graph(project);
        if (stored && stored_name) {
            result = snippet_of_stored_graph(srv, args);
        }
        if (!result || mcp_result_is_error(result)) {
            bool unknown = false;
            char *error = NULL;
            cbm_code_request_t request = code_request(srv, project, args);
            char *text = cbm_code_snippet(&request, &unknown, &error);
            if (text) {
                free(result);
                result = note_graph_names(code_result(text, NULL), project, name);
            } else if (!result && stored && unknown) {
                result = snippet_of_stored_graph(srv, args);
            } else if (!result) {
                result = cbm_mcp_text_result(
                    unknown ? "symbol not found. find_symbol(name=...) finds it from a part of its "
                              "name; pass scope::name or file:line."
                            : error,
                    true);
                result = note_outdated(result, &request);
            }
            free(error);
        }
    }
    free(name);
    return result ? result : snippet_of_stored_graph(srv, args);
}

static char *handle_get_code_snippet(cbm_mcp_server_t *srv, const char *args) {
    return with_project(srv, args, "qualified_name", get_code_snippet);
}

/* Both parts of a search in one answer. `graph` may be NULL; `state` is that of the graph, unless
 * it is simply ready. Frees `code` and `graph`. */
static char *join_searches(const char *args, char *code, uint64_t code_total, char *graph,
                           const char *state) {
    cbm_sb_t text;
    cbm_sb_init(&text);
    if (mcp_wants_json(args)) {
        /* {"c_cpp": ..., then the answer of the graph as it always was} */
        bool merges = graph && graph[0] == '{' && graph[1] != '}';
        cbm_sb_append(&text, "{\"c_cpp\":");
        cbm_sb_append(&text, code);
        if (state) {
            cbm_sb_append(&text, ",\"csharp_rust\":\"");
            cbm_sb_append(&text, state);
            cbm_sb_append(&text, "\"");
        }
        cbm_sb_append(&text, merges ? "," : "}");
        cbm_sb_append(&text, merges ? graph + 1 : "");
    } else {
        char *tree = cbm_json_to_tree(code);
        bool graph_empty = !graph || (code_total && strstr(graph, "total: 0\n"));
        cbm_sb_append(&text, "[C and C++]\n");
        cbm_sb_append(&text, tree);
        cbm_sb_append(&text, "[C# and Rust]\n");
        if (state) {
            cbm_sb_append(&text, "graph: ");
            cbm_sb_append(&text, state);
            cbm_sb_append(&text, "\n");
        }
        cbm_sb_append(&text, !graph ? "" : graph_empty ? "total: 0\n" : graph);
        free(tree);
    }
    char *whole = cbm_sb_finish(&text);
    char *result = cbm_mcp_text_result(whole ? whole : "out of memory", !whole);
    free(whole);
    free(code);
    free(graph);
    return result;
}

static char *search_graph(cbm_mcp_server_t *srv, const char *args, const char *project) {
    if (!has_code_index(project)) {
        return search_stored_graph(srv, args);
    }
    uint64_t total = 0;
    char *error = NULL;
    cbm_code_request_t request = code_request(srv, project, args);
    char *code = cbm_code_search(&request, &total, &error);
    char *result = NULL;
    if (!code) {
        result = note_outdated(code_result(NULL, error), &request);
    } else if (!has_stored_graph(project)) {
        bool building = strcmp(graph_state(srv, project, false), "none") != 0;
        result = join_searches(args, code, total, NULL,
                               building ? "being built, not searched" : "not built, not searched");
    } else {
        refresh_graph_later(srv, project);
        char *graph = search_stored_graph(srv, args);
        if (mcp_result_is_error(graph)) {
            free(code);
            result = graph;
        } else {
            bool updating = strcmp(graph_state(srv, project, true), "ready") != 0;
            result = join_searches(args, code, total, cbm_mcp_result_text(graph),
                                   updating ? "being updated, files changed since" : NULL);
            free(graph);
        }
    }
    return result;
}

static char *handle_search_graph(cbm_mcp_server_t *srv, const char *args) {
    return with_project(srv, args, NULL, search_graph);
}

static char *handle_get_file_outline(cbm_mcp_server_t *srv, const char *args) {
    return with_project(srv, args, "file_path", get_file_outline);
}

/* ── Tool dispatch ────────────────────────────────────────────── */

static char *dispatch_tool(cbm_mcp_server_t *srv, const char *tool_name, const char *args_json) {
    if (!tool_name) {
        return cbm_mcp_text_result("missing tool name", true);
    }

    if (strcmp(tool_name, "list_projects") == 0) {
        return handle_list_projects(srv, args_json);
    }
    if (strcmp(tool_name, "find_symbol") == 0) {
        return handle_find_symbol(srv, args_json);
    }
    if (strcmp(tool_name, "find_references") == 0) {
        return handle_find_references(srv, args_json);
    }
    if (strcmp(tool_name, "search_graph") == 0) {
        return handle_search_graph(srv, args_json);
    }
    if (strcmp(tool_name, "index_status") == 0) {
        return handle_index_status(srv, args_json);
    }
    if (strcmp(tool_name, "check_index_coverage") == 0) {
        return handle_check_index_coverage(srv, args_json);
    }
    if (strcmp(tool_name, "delete_project") == 0) {
        return handle_delete_project(srv, args_json);
    }
    if (strcmp(tool_name, "trace_path") == 0 || strcmp(tool_name, "trace_call_path") == 0) {
        return handle_trace_call_path(srv, args_json);
    }

    /* Pipeline-dependent tools */
    if (strcmp(tool_name, "index_repository") == 0) {
        return handle_index_repository(srv, args_json);
    }
    if (strcmp(tool_name, "get_code_snippet") == 0) {
        return handle_get_code_snippet(srv, args_json);
    }
    if (strcmp(tool_name, "get_file_outline") == 0) {
        return handle_get_file_outline(srv, args_json);
    }
    char msg[CBM_SZ_256];
    snprintf(msg, sizeof(msg), "unknown tool: %s", tool_name);
    return cbm_mcp_text_result(msg, true);
}

/* Read tools whose work is store reads from start to end run them in one store
 * read batch (cbm_store_read_batch_begin). Left out: tools that write, open
 * their own transaction, or hold the store across a git subprocess (index_status). */
static bool mcp_tool_reads_in_batch(const char *tool_name) {
    static const char *const batched[] = {
        "trace_path",       "trace_call_path",  "search_graph",
        "get_code_snippet", "get_file_outline", "check_index_coverage",
    };
    for (size_t i = 0; tool_name && i < sizeof(batched) / sizeof(batched[0]); i++) {
        if (strcmp(tool_name, batched[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* File-backed query stores are request-scoped. Keeping one open between MCP
 * calls pins an old database generation after another process atomically
 * replaces the project DB. On Windows it can also prevent that replacement
 * entirely. Embedded/in-memory stores have no path and retain their existing
 * process lifetime. */
static void release_request_store(cbm_mcp_server_t *srv) {
    if (!srv || !srv->owns_store || !srv->store || !cbm_store_db_path(srv->store)) {
        return;
    }
    cbm_store_close(srv->store);
    srv->store = NULL;
    free(srv->current_project);
    srv->current_project = NULL;
    /* The close above frees a connection's worth of page cache. Ask the
     * allocator to hand those pages back now, which keeps a long-lived server
     * flat across thousands of request-scoped stores (#581). */
    cbm_mem_collect();
}

char *cbm_mcp_handle_tool(cbm_mcp_server_t *srv, const char *tool_name, const char *args_json) {
    bool request_scope = !srv || cbm_mcp_server_request_scope_begin(srv);
    if (!request_scope) {
        release_request_store(srv);
        return cbm_mcp_text_result("request cancellation scope unavailable", true);
    }
    if (srv) {
        srv->read_batch_tool = mcp_tool_reads_in_batch(tool_name);
    }
    char *result = dispatch_tool(srv, tool_name, args_json);
    if (srv) {
        /* An embedded store outlives the request: end its batch here. */
        srv->read_batch_tool = false;
        cbm_store_read_batch_end(srv->store);
    }
    if (srv) {
        cbm_mcp_server_request_scope_end(srv);
    }
    release_request_store(srv);
    /* Adjacency layers nobody used for a while go now: the next request is
     * the clock, so no timer thread is needed (store/graph_mem.h). */
    cbm_graph_mem_evict_expired();
    return result;
}

/* ── Session detection + auto-index ────────────────────────────── */

/* The session root is the working directory the client started the server in. */
static void detect_session(cbm_mcp_server_t *srv) {
    if (srv->session_detected) {
        return;
    }
    srv->session_detected = true;

    char cwd[CBM_SZ_4K];
    if (cbm_canonical_path(".", cwd, sizeof(cwd))) {
        cbm_normalize_path_sep(cwd);
        const char *home = cbm_get_home_dir();
        /* The home directory is not a project; other roots that are too broad
         * are refused by the workspace boundary. */
        if (strlen(cwd) < sizeof(srv->session_root) &&
            (home == NULL || cbm_strcasecmp(cwd, home) != 0)) {
            snprintf(srv->session_root, sizeof(srv->session_root), "%s", cwd);
            cbm_log_info("session.root.cwd", "path", cwd);
        }
    }

    /* Derive project name from path — must match cbm_project_name_from_path
     * used by the pipeline, otherwise session queries look for a .db file
     * that doesn't match the indexed project name. */
    if (srv->session_root[0]) {
        char *pname = cbm_project_name_from_path(srv->session_root);
        if (pname) {
            snprintf(srv->session_project, sizeof(srv->session_project), "%s", pname);
            free(pname);
        }
    }
}

/* ignore_worktrees config: gates automatic indexing of LINKED git worktrees
 * (default off, so existing setups keep indexing them). Users who create many
 * short-lived worktrees can stop each throwaway checkout from registering a
 * new permanent project with `config set ignore_worktrees true`. */
bool cbm_mcp_ignore_worktrees_enabled(const cbm_mcp_server_t *srv) {
    if (!srv || !srv->config) {
        return false; /* default off */
    }
    return cbm_config_get_bool(srv->config, CBM_CONFIG_IGNORE_WORKTREES, false);
}

/* Register the session project with the background watcher, when there is one
 * (config auto_watch). */
static void register_session_watch(cbm_mcp_server_t *srv) {
    if (srv->watcher && srv->session_project[0] && srv->session_root[0]) {
        (void)cbm_watcher_watch(srv->watcher, srv->session_project, srv->session_root);
    }
}

/* Background auto-index thread function */
/* Extraction builds a THREAD-LOCAL node-type bitset cache (cbm_kind_in_set).
 * Every worker thread that runs extraction must free that cache before it exits,
 * or the calloc'd bitsets are orphaned when the thread's TLS is torn down and
 * LeakSanitizer reports them at process exit. Parallel workers do this in
 * pass_parallel.c; the in-process (sequential) auto-index runs extraction on
 * THIS short-lived thread, so it must free its own cache too. Declared extern
 * (not via internal/cbm/helpers.h) to avoid pulling the extraction layer's
 * header into the MCP TU — the same pattern test_main.c uses for teardown. */
extern void cbm_kind_in_set_free_cache(void);

static void *autoindex_thread(void *arg) {
    cbm_mcp_server_t *srv = (cbm_mcp_server_t *)arg;

    cbm_log_info("autoindex.start", "project", srv->session_project, "path", srv->session_root);

    /* #832: use the supervised worker subprocess. Indexing the whole session in
     * this long-lived server thread ratchets RSS (mimalloc v3 does not reclaim the
     * pages worker threads abandon at exit); running it in a child that exits hands
     * 100% of that memory back to the OS every cycle. */
    if (cbm_index_supervisor_should_wrap()) {
        char *args = index_background_args(srv->session_root, NULL, NULL);
        char *resp = args ? index_run_worker(args, NULL, NULL, &srv->shutdown_requested) : NULL;
        free(args);
        if (mcp_result_is_error(resp)) {
            cbm_log_error("autoindex.failed", "project", srv->session_project);
        } else {
            cbm_log_info("autoindex.done", "project", srv->session_project, "mode", "supervised");
            register_session_watch(srv);
        }
        free(resp);
        return NULL;
    }

    cbm_pipeline_t *p = cbm_pipeline_new(srv->session_root, NULL, CBM_MODE_FULL);
    if (!p) {
        cbm_log_warn("autoindex.err", "msg", "pipeline_create_failed");
        return NULL;
    }
    cbm_pipeline_set_background(p, project_has_committed_index(cbm_pipeline_project_name(p)));
    if (!old_c_graph()) {
        cbm_pipeline_leave_out_c_family(p);
    }

    /* Block until any concurrent pipeline finishes */
    cbm_pipeline_lock();
    int rc = cbm_pipeline_run(p);
    cbm_pipeline_unlock();

    cbm_pipeline_free(p);
    cbm_kind_in_set_free_cache(); /* free THIS thread's extraction bitset cache (see above) */
    cbm_mem_collect();            /* return mimalloc pages to OS after indexing (in-process only) */

    if (rc == 0) {
        cbm_log_info("autoindex.done", "project", srv->session_project);
        register_session_watch(srv);
    } else {
        cbm_log_warn("autoindex.err", "msg", "pipeline_run_failed");
    }
    return NULL;
}

bool cbm_mcp_auto_index_within_file_limit(const char *root_path, int file_limit,
                                          int *file_count_out) {
    if (file_count_out) {
        *file_count_out = -1;
    }
    if (!root_path || !root_path[0] || file_limit < 0) {
        return false;
    }
    enum { AUTO_INDEX_COUNT_TIMEOUT_MS = 5000 };
    cbm_discover_opts_t options = {
        .mode = CBM_MODE_FULL,
        .ignore_file = NULL,
        .max_file_size = 0,
    };
    int count = -1;
    cbm_discover_status_t status = cbm_discover_count_bounded(
        root_path, &options, file_limit, cbm_now_ms() + AUTO_INDEX_COUNT_TIMEOUT_MS, &count);
    if (file_count_out) {
        *file_count_out = status == CBM_DISCOVER_LIMIT_EXCEEDED
                              ? (file_limit < INT_MAX ? file_limit + 1 : INT_MAX)
                              : count;
    }
    return status == CBM_DISCOVER_OK;
}

/* Start auto-indexing if configured and project not yet indexed. */
static void maybe_auto_index(cbm_mcp_server_t *srv) {
    if (srv->session_root[0] == '\0') {
        return; /* no session root detected */
    }

    /* Automatic work must honor the same workspace boundary as an explicit
     * index_repository. Do this before the existing-DB watcher branch and before
     * bounded discovery, so a refused session root begins no automatic
     * observation or indexing. */
    char allowed_root_buf[CBM_SZ_4K];
    const char *allowed_root = mcp_allowed_root(allowed_root_buf, sizeof(allowed_root_buf));
    char boundary_err[CBM_SZ_1K];
    if (!cbm_workspace_root_allowed(srv->session_root, cbm_workspace_home_dir(),
                                    cbm_workspace_cache_dir(), allowed_root, boundary_err,
                                    sizeof(boundary_err))) {
        cbm_log_warn("autoindex.skip", "reason", "workspace_boundary", "detail", boundary_err);
        return;
    }

    /* Check if project already has a DB */
    const char *home = cbm_get_home_dir();
    if (home) {
        if (project_is_known(srv->session_project)) {
            /* Already indexed → register watcher for change detection */
            cbm_log_info("autoindex.skip", "reason", "already_indexed", "project",
                         srv->session_project);
            register_session_watch(srv);
            return;
        }
    }

    /* Check auto_index config */
    bool auto_index = false;
    int file_limit = CBM_MCP_DEFAULT_AUTO_INDEX_LIMIT;
    if (srv->config) {
        auto_index = cbm_config_get_bool(srv->config, CBM_CONFIG_AUTO_INDEX, false);
        file_limit = cbm_config_get_int(srv->config, CBM_CONFIG_AUTO_INDEX_LIMIT,
                                        CBM_MCP_DEFAULT_AUTO_INDEX_LIMIT);
    }

    if (!auto_index) {
        cbm_log_info("autoindex.skip", "reason", "disabled", "hint",
                     "run: codebase-memory-mcp config set auto_index true");
        return;
    }

    if (cbm_mcp_ignore_worktrees_enabled(srv) && cbm_git_is_linked_worktree(srv->session_root)) {
        cbm_log_info("autoindex.skip", "reason", "linked_worktree", "project",
                     srv->session_project);
        return;
    }

    /* Quick tracked-file count check to avoid OOM on massive repos. */
    int file_count = -1;
    if (!cbm_mcp_auto_index_within_file_limit(srv->session_root, file_limit, &file_count)) {
        char files[32];
        char limit[32];
        (void)snprintf(files, sizeof(files), "%d", file_count);
        (void)snprintf(limit, sizeof(limit), "%d", file_limit);
        char root_disp[CBM_SZ_1K];
        (void)snprintf(root_disp, sizeof(root_disp), "%s", srv->session_root);
        cbm_normalize_path_sep(
            root_disp); /* forward-slash paths in diagnostics (Windows \\ -> /) */
        cbm_log_warn("autoindex.skip", "reason",
                     file_count >= 0 ? "too_many_files" : "unsafe_or_unavailable_path", "files",
                     files, "limit", limit, "root", root_disp);
        return;
    }

    /* Launch auto-index in background */
    if (cbm_thread_create(&srv->autoindex_tid, 0, autoindex_thread, srv) == 0) {
        srv->autoindex_active = true;
    }
}

/* Checks the index of the session's project now, so that the first question need not wait. */
static void warm_up(cbm_mcp_server_t *srv) {
    char *project = srv->session_root[0] ? cbm_names_default_project(srv->session_root) : NULL;
    if (project && cbm_index_supervisor_should_wrap()) {
        cbm_index_update_begin(srv->updates, project);
    }
    free(project);
}

/* ── Methods for editors: mcp/editor.h ───────────────────────── */

static char *editor_index(void *server, const char *args) {
    return handle_index_repository(server, args);
}

static cbm_editor_job_t editor_job(void *server, const char *project, uint64_t *since_ms,
                                   const char **error) {
    const cbm_mcp_server_t *srv = server;
    const index_job_t *job = &srv->index_job;
    int state = atomic_load_explicit(&job->state, memory_order_acquire);
    if (state == INDEX_JOB_NONE || job->automatic || !job->project ||
        strcmp(job->project, project) != 0) {
        return CBM_EDITOR_JOB_NONE;
    }
    *since_ms = GetTickCount64() - job->started_ms;
    *error = job->error;
    return state == INDEX_JOB_RUNNING     ? CBM_EDITOR_JOB_RUNNING
           : state == INDEX_JOB_SUCCEEDED ? CBM_EDITOR_JOB_DONE
                                          : CBM_EDITOR_JOB_FAILED;
}

/* The result, or NULL and *error_json; both NULL if there is no such method. */
static char *handle_editor(cbm_mcp_server_t *srv, const cbm_jsonrpc_request_t *req,
                           char **error_json) {
    srv->editor = srv->editor ? srv->editor : cbm_editor_new();
    cbm_editor_host_t host = {.names = srv->names,
                              .updates = srv->updates,
                              .cancelled = &srv->pipeline_cancel_requested,
                              .server = srv,
                              .index = editor_index,
                              .job = editor_job};
    cbm_editor_error_t error;
    char *result = cbm_editor_answer(srv->editor, &host, req->method, req->params_raw, &error);
    if (error.code) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_int(doc, root, "code", error.code);
        yyjson_mut_obj_add_strcpy(doc, root, "message", error.message ? error.message : "");
        *error_json = yy_doc_to_str(doc);
        yyjson_mut_doc_free(doc);
        free(error.message);
    }
    return result;
}

/* ── Server request handler ───────────────────────────────────── */

static long long mcp_elapsed_us(struct timespec start, struct timespec end) {
    return ((long long)(end.tv_sec - start.tv_sec) * MCP_S_TO_US) +
           ((long long)(end.tv_nsec - start.tv_nsec) / MCP_MS_TO_US);
}

typedef struct {
    char code[CBM_SZ_64];
    char message[CBM_SZ_256];
} mcp_error_reason_t;

static void mcp_copy_bounded_utf8(char *out, size_t size, const char *text) {
    snprintf(out, size, "%s", text);
    cbm_utf8_trim_partial(out);
}

static mcp_error_reason_t mcp_error_reason(const char *json, const char *object_key) {
    mcp_error_reason_t reason = {0};
    yyjson_doc *doc = json ? yyjson_read(json, strlen(json), 0) : NULL;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *holder = object_key ? yyjson_obj_get(root, object_key) : root;
    yyjson_val *code = yyjson_obj_get(holder, "code");
    yyjson_val *message = yyjson_obj_get(holder, "error");
    if (!yyjson_is_str(message)) {
        message = yyjson_obj_get(holder, "message");
    }
    if (yyjson_is_str(code)) {
        mcp_copy_bounded_utf8(reason.code, sizeof(reason.code), yyjson_get_str(code));
    } else if (yyjson_is_int(code)) {
        snprintf(reason.code, sizeof(reason.code), "%lld", (long long)yyjson_get_sint(code));
    }
    if (yyjson_is_str(message)) {
        mcp_copy_bounded_utf8(reason.message, sizeof(reason.message), yyjson_get_str(message));
    }
    yyjson_doc_free(doc);
    return reason;
}

char *cbm_mcp_server_handle(cbm_mcp_server_t *srv, const char *line) {
    cbm_jsonrpc_request_t req = {0};
    if (cbm_jsonrpc_parse(line, &req) < 0) {
        return cbm_jsonrpc_format_error(0, JSONRPC_PARSE_ERROR, "Parse error");
    }

    /* Notifications (no id) → handle cancellation, then no response */
    if (!req.has_id) {
        if (req.method && strcmp(req.method, "notifications/cancelled") == 0) {
            if (cbm_mcp_cancel_request_matches(req.params_raw, srv->active_request_id,
                                               srv->active_request_id_str) &&
                cbm_mcp_server_cancel_active(srv)) {
                cbm_log_info("mcp.cancelled", "match", "true");
            }
        }
        cbm_jsonrpc_request_free(&req);
        return NULL;
    }

    if (!cbm_mcp_server_request_scope_begin(srv)) {
        int64_t request_id = req.id;
        cbm_jsonrpc_request_free(&req);
        return cbm_jsonrpc_format_error(request_id, JSONRPC_INTERNAL_ERROR,
                                        "Request cancellation scope unavailable");
    }

    struct timespec req_t0;
    cbm_clock_gettime(CLOCK_MONOTONIC, &req_t0);
    char *result_json = NULL;
    char *request_tool_name = NULL;
    long long handler_duration_us = 0;
    bool request_is_error = false;
    bool request_cancelled = false;
    bool request_timed_out = false;
    mcp_error_reason_t request_error = {0};

    char *editor_error = NULL;
    if (strncmp(req.method, "editor/", strlen("editor/")) == 0) {
        result_json = handle_editor(srv, &req, &editor_error);
    }

    if (result_json) {
        /* answered */
    } else if (strcmp(req.method, "initialize") == 0) {
        result_json = cbm_mcp_initialize_response(req.params_raw);
        detect_session(srv);
        if (srv->background_tasks) {
            maybe_auto_index(srv);
            warm_up(srv);
        }
    } else if (strcmp(req.method, "ping") == 0) {
        result_json = heap_strdup("{}");
    } else if (strcmp(req.method, "resources/list") == 0) {
        /* This server exposes no resources, but clients probe these on
         * connect regardless of declared capabilities and surface -32601 as
         * a failed connection (#958). Empty lists are interoperable. */
        result_json = heap_strdup("{\"resources\":[]}");
    } else if (strcmp(req.method, "resources/templates/list") == 0) {
        result_json = heap_strdup("{\"resourceTemplates\":[]}");
    } else if (strcmp(req.method, "tools/list") == 0) {
        result_json = cbm_mcp_tools_list_page(req.params_raw);
    } else if (strcmp(req.method, "tools/call") == 0) {
        char *tool_name = req.params_raw ? cbm_mcp_get_tool_name(req.params_raw) : NULL;
        char *tool_args =
            req.params_raw ? cbm_mcp_get_arguments(req.params_raw) : heap_strdup("{}");
        request_tool_name = tool_name;
        srv->active_request_id = req.id;
        free(srv->active_request_id_str);
        srv->active_request_id_str = req.id_str ? heap_strdup(req.id_str) : NULL;

        result_json = cbm_mcp_handle_tool(srv, tool_name, tool_args);
        srv->active_request_id = CBM_NOT_FOUND;
        free(srv->active_request_id_str);
        srv->active_request_id_str = NULL;
        struct timespec t1;
        cbm_clock_gettime(CLOCK_MONOTONIC, &t1);
        bool is_err = (result_json != NULL) && (strstr(result_json, "\"isError\":true") != NULL);
        handler_duration_us = mcp_elapsed_us(req_t0, t1);
        request_is_error = is_err;
        if (is_err) {
            request_error = mcp_error_reason(result_json, "structuredContent");
        }
        request_cancelled = mcp_request_cancelled(srv);
        request_timed_out =
            result_json && strstr(result_json, "\"code\":\"request_timeout\"") != NULL;

        free(tool_args);
    } else {
        /* Echo the original id (string or numeric, issue #253) on the error. */
        char err_obj[160];
        snprintf(err_obj, sizeof(err_obj), "{\"code\":%d,\"message\":\"Method not found\"}",
                 JSONRPC_METHOD_NOT_FOUND);
        const char *err_text = editor_error ? editor_error : err_obj;
        cbm_jsonrpc_response_t err_resp = {
            .id = req.id,
            .id_str = req.id_str,
            .error_json = err_text,
        };
        struct timespec t1;
        cbm_clock_gettime(CLOCK_MONOTONIC, &t1);
        long long handler_us = mcp_elapsed_us(req_t0, t1);
        struct timespec serialize_t0;
        cbm_clock_gettime(CLOCK_MONOTONIC, &serialize_t0);
        char *err = cbm_jsonrpc_format_response(&err_resp);
        struct timespec serialize_t1;
        cbm_clock_gettime(CLOCK_MONOTONIC, &serialize_t1);
        long long serialization_us = mcp_elapsed_us(serialize_t0, serialize_t1);
        long long duration_us = mcp_elapsed_us(req_t0, serialize_t1);
        /* server/discover is the modern connect probe. -32601 stays so the
         * client falls back to initialize; that miss is not an error (#2433). */
        mcp_error_reason_t reason = mcp_error_reason(err_text, NULL);
        cbm_log_mcp_request(req.method, NULL, strcmp(req.method, "server/discover") != 0,
                            duration_us, handler_us, serialization_us, false, false, reason.code,
                            reason.message);
        free(editor_error);
        cbm_mcp_server_request_scope_end(srv);
        cbm_jsonrpc_request_free(&req);
        return err;
    }

    cbm_jsonrpc_response_t resp = {
        .id = req.id,
        .id_str = req.id_str,
        .result_json = result_json,
    };
    struct timespec serialize_t0;
    cbm_clock_gettime(CLOCK_MONOTONIC, &serialize_t0);
    char *out = cbm_jsonrpc_format_response(&resp);
    struct timespec serialize_t1;
    cbm_clock_gettime(CLOCK_MONOTONIC, &serialize_t1);
    long long serialization_us = mcp_elapsed_us(serialize_t0, serialize_t1);
    long long duration_us = mcp_elapsed_us(req_t0, serialize_t1);
    request_is_error = request_is_error || out == NULL;
    if (!request_tool_name) {
        handler_duration_us = duration_us - serialization_us;
    }
    cbm_log_mcp_request(req.method, request_tool_name, request_is_error, duration_us,
                        handler_duration_us, serialization_us, request_cancelled, request_timed_out,
                        request_error.code, request_error.message);
    free(request_tool_name);
    free(result_json);
    cbm_mcp_server_request_scope_end(srv);
    cbm_jsonrpc_request_free(&req);
    return out;
}

/* Read through one newline without ever growing the buffer beyond max_bytes.
 * Returns 1 for a line (including a final unterminated line), 0 for clean EOF,
 * and -1 for I/O, allocation, or size failure. */
static int read_bounded_line(FILE *in, char **line, size_t *cap, size_t max_bytes,
                             size_t *out_len) {
    if (!in || !line || !cap || !out_len || max_bytes == 0) {
        return CBM_NOT_FOUND;
    }

    size_t len = 0;
    for (;;) {
        int ch = fgetc(in);
        if (ch == EOF) {
            if (ferror(in)) {
                return CBM_NOT_FOUND;
            }
            if (len == 0) {
                return 0;
            }
            break;
        }
        if (len >= max_bytes) {
            return CBM_NOT_FOUND;
        }

        size_t needed = len + 2; /* byte plus trailing NUL */
        if (*cap < needed) {
            size_t limit_cap = max_bytes + 1;
            size_t new_cap = *cap ? *cap : (limit_cap < 256 ? limit_cap : 256);
            while (new_cap < needed && new_cap < max_bytes + 1) {
                size_t doubled = new_cap * 2;
                new_cap = doubled > limit_cap ? limit_cap : doubled;
            }
            if (new_cap < needed) {
                return CBM_NOT_FOUND;
            }
            char *grown = realloc(*line, new_cap);
            if (!grown) {
                return CBM_NOT_FOUND;
            }
            /* Zero the tail: every byte of the buffer is then defined in any
             * caller's model (parse_content_length reads up to one byte past
             * the matched prefix), and a future over-read degrades to reading
             * NULs instead of undefined memory. One memset per growth step. */
            memset(grown + len, 0, new_cap - len);
            *line = grown;
            *cap = new_cap;
        }

        (*line)[len++] = (char)ch;
        if (ch == '\n') {
            break;
        }
    }

    (*line)[len] = '\0';
    *out_len = len;
    return SKIP_ONE;
}

static bool parse_content_length(const char *line, size_t *out) {
    if (!line || !out || strncmp(line, "Content-Length:", SLEN("Content-Length:")) != 0) {
        return false;
    }

    const char *cursor = line + MCP_CONTENT_PREFIX;
    while (*cursor == ' ' || *cursor == '\t') {
        cursor++;
    }
    if (!isdigit((unsigned char)*cursor)) {
        return false;
    }

    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(cursor, &end, CBM_DECIMAL_BASE);
    if (errno == ERANGE || end == cursor) {
        return false;
    }
    while (*end == ' ' || *end == '\t') {
        end++;
    }
    if (*end != '\0' || parsed == 0 || parsed > MCP_MAX_MESSAGE_SIZE) {
        return false;
    }
    *out = (size_t)parsed;
    return true;
}

int cbm_mcp_read_message(FILE *in, char **message, bool *content_length_framed) {
    if (!in || !message || !content_length_framed) {
        return CBM_NOT_FOUND;
    }
    *message = NULL;
    *content_length_framed = false;

    char *line = NULL;
    size_t cap = 0;
    for (;;) {
        size_t line_read = 0;
        int line_status = read_bounded_line(in, &line, &cap, MCP_MAX_MESSAGE_SIZE, &line_read);
        if (line_status <= 0) {
            free(line);
            return line_status;
        }
        if (memchr(line, '\0', line_read) != NULL) {
            free(line);
            return CBM_NOT_FOUND;
        }

        size_t len = line_read;
        while (len > 0 && (line[len - SKIP_ONE] == '\n' || line[len - SKIP_ONE] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) {
            continue;
        }

        if (strncmp(line, "Content-Length:", SLEN("Content-Length:")) != 0) {
            *message = line;
            return SKIP_ONE;
        }

        size_t content_len = 0;
        if (line_read > MCP_MAX_HEADER_SIZE || !parse_content_length(line, &content_len)) {
            free(line);
            return CBM_NOT_FOUND;
        }

        bool found_separator = false;
        size_t header_bytes = line_read;
        for (;;) {
            if (header_bytes >= MCP_MAX_HEADER_SIZE) {
                free(line);
                return CBM_NOT_FOUND;
            }
            size_t header_read = 0;
            int header_status = read_bounded_line(in, &line, &cap,
                                                  MCP_MAX_HEADER_SIZE - header_bytes, &header_read);
            if (header_status <= 0) {
                break;
            }
            if (memchr(line, '\0', header_read) != NULL) {
                free(line);
                return CBM_NOT_FOUND;
            }
            header_bytes += header_read;
            size_t header_len = header_read;
            while (header_len > 0 &&
                   (line[header_len - SKIP_ONE] == '\n' || line[header_len - SKIP_ONE] == '\r')) {
                line[--header_len] = '\0';
            }
            if (header_len == 0) {
                found_separator = true;
                break;
            }
        }
        if (!found_separator) {
            free(line);
            return CBM_NOT_FOUND;
        }
        free(line);

        char *body = malloc(content_len + SKIP_ONE);
        if (!body) {
            return CBM_NOT_FOUND;
        }
        size_t total = 0;
        while (total < content_len) {
            size_t nread = fread(body + total, SKIP_ONE, content_len - total, in);
            if (nread == 0) {
                free(body);
                return CBM_NOT_FOUND;
            }
            total += nread;
        }
        if (memchr(body, '\0', content_len) != NULL) {
            free(body);
            return CBM_NOT_FOUND;
        }
        body[content_len] = '\0';
        *message = body;
        *content_length_framed = true;
        return SKIP_ONE;
    }
}
