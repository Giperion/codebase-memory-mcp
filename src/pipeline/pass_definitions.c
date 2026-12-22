/*
 * pass_definitions.c — Extract definitions from source files.
 *
 * For each discovered file:
 *   1. Read source content from disk
 *   2. Call cbm_extract_file() to get defs, calls, imports
 *   3. Create Function/Class/Method/Variable/Module nodes in graph buffer
 *   4. Register callables in the function registry
 *   5. Store import maps and call sites for later passes
 *
 * Depends on: extraction layer (cbm.h), graph_buffer, pipeline internals
 */
#include "foundation/constants.h"

enum { PD_RING = 4, PD_RING_MASK = 3, PD_JSON_MARGIN = 10, PD_ESC_MARGIN = 3, PD_ESC_SPACE = 2 };
/* Fixed bytes around a serialized JSON field: ,"key":"value" / ,"key":[...]
 * -> comma + 2 key quotes + colon + 2 value quotes (resp. brackets). */
enum { PD_JSON_FIELD_OVERHEAD = 6 };
#include "pipeline/pipeline.h"
#include <stdint.h>
#include <ctype.h>
#include "pipeline/pipeline_internal.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/log.h"
#include "foundation/mem_core.h" /* cbm_alloc/cbm_free: the grown properties buffer */
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/limits.h"
#include "foundation/mem_core.h"
#include "foundation/str_util.h"
#include "cbm.h"
#include "helpers.h" /* cbm_is_test_file */
#include "arena.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* True when the node carries is_test:true in its properties JSON. */
bool cbm_node_is_test(const cbm_gbuf_node_t *n) {
    if (!n || !n->properties_json) {
        return false;
    }
    return strstr(n->properties_json, "\"is_test\":true") != NULL;
}

bool cbm_pipeline_caller_is_test(const cbm_gbuf_node_t *source, const char *rel, CBMLanguage lang) {
    return cbm_node_is_test(source) || cbm_is_test_file(rel, lang) ||
           cbm_registry_test_double_path(rel);
}

/* Read entire file into heap-allocated buffer. Returns NULL on error.
 * Caller must free(). Sets *out_len to byte count. *out_size receives the
 * on-disk size and *out_status the failure reason, so the caller can attribute
 * a skip to the right phase/reason (read vs oversized) instead of a silent
 * drop. Both out params may be NULL. */
static char *read_file(const char *path, int *out_len, long *out_size,
                       cbm_read_status_t *out_status) {
    if (out_size) {
        *out_size = 0;
    }
    if (out_status) {
        *out_status = CBM_READ_OK;
    }
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        if (out_status) {
            *out_status = CBM_READ_OPEN_FAIL;
        }
        return NULL;
    }

    (void)fseek(f, 0, SEEK_END);
    long size = ftell(f);
    (void)fseek(f, 0, SEEK_SET);
    if (out_size) {
        *out_size = size;
    }

    if (size <= 0) {
        (void)fclose(f);
        if (out_status) {
            *out_status = CBM_READ_EMPTY;
        }
        return NULL;
    }
    if (size > cbm_max_file_bytes()) { /* generous, env-configurable cap (B4) */
        (void)fclose(f);
        if (out_status) {
            *out_status = CBM_READ_OVERSIZED;
        }
        return NULL;
    }

    /* +16 padding: tree-sitter's lexer peeks a few bytes past the final UTF-8
     * character when computing lookahead, reading beyond the logical end.
     * Over-allocate and zero the tail so that read stays in-bounds (ASan
     * flags it as a heap-buffer-overflow otherwise; harmless but real UB). */
    enum { CBM_TS_LOOKAHEAD_PAD = 16 };
    char *buf = malloc((size_t)size + CBM_TS_LOOKAHEAD_PAD);
    if (!buf) {
        (void)fclose(f);
        if (out_status) {
            *out_status = CBM_READ_OOM;
        }
        return NULL;
    }

    size_t nread = fread(buf, SKIP_ONE, size, f);
    (void)fclose(f);

    if (nread > (size_t)size) {
        nread = (size_t)size;
    }
    memset(buf + nread, 0, CBM_TS_LOOKAHEAD_PAD);
    *out_len = (int)nread;
    return buf;
}

/* Format int to string for logging. Thread-safe via TLS. */
static const char *itoa_log(int val) {
    static CBM_TLS char bufs[PD_RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & PD_RING_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* Append a JSON-escaped string value to buf at position *pos.
 * Writes: ,"key":"escaped_value"
 * Handles: \, ", \n, \r, \t */
static int def_json_escape_char(char *buf, size_t avail, char ch) {
    char esc = 0;
    switch (ch) {
    case '"':
        esc = '"';
        break;
    case '\\':
        esc = '\\';
        break;
    case '\n':
        esc = 'n';
        break;
    case '\r':
        esc = 'r';
        break;
    case '\t':
        esc = 't';
        break;
    default:
        if (avail >= SKIP_ONE) {
            /* Any other raw control byte (e.g. form feed) is invalid inside a
             * JSON string — degrade to a space. */
            buf[0] = ((unsigned char)ch < 0x20) ? ' ' : ch;
        }
        return SKIP_ONE;
    }
    if (avail >= PD_ESC_SPACE) {
        buf[0] = '\\';
        buf[SKIP_ONE] = esc;
    }
    return PD_ESC_SPACE;
}

/* Escaped length of a string under def_json_escape_char's rules: escaped
 * characters expand to 2 bytes, everything else stays 1. */
static size_t def_json_escaped_len(const char *s) {
    size_t n = 0;
    for (; *s; s++) {
        switch (*s) {
        case '"':
        case '\\':
        case '\n':
        case '\r':
        case '\t':
            n += PD_ESC_SPACE;
            break;
        default:
            n += SKIP_ONE;
        }
    }
    return n;
}

/* Appends are ATOMIC: a field is emitted only if the WHOLE serialized form
 * fits (with PD_ESC_SPACE bytes reserved for the closing '}' + NUL). Cutting a
 * field mid-value produced unterminated strings/arrays — malformed properties
 * JSON that aborts every json_extract()-based consumer downstream (seen on the
 * Linux kernel: 50-param functions truncated at the 2 KB cap). Dropping an
 * oversized optional field whole keeps the JSON valid. */
static void append_json_string(char *buf, size_t bufsize, size_t *pos, const char *key,
                               const char *val) {
    if (!val || val[0] == '\0') {
        return;
    }
    /* ,"key":"<escaped>" — comma + 2 key quotes + colon + 2 value quotes */
    size_t required = strlen(key) + def_json_escaped_len(val) + PD_JSON_FIELD_OVERHEAD;
    if (*pos + required + PD_ESC_SPACE > bufsize) {
        return; /* whole field would not fit — skip it atomically */
    }
    size_t p = *pos;
    int w = snprintf(buf + p, bufsize - p, ",\"%s\":\"", key);
    if (w <= 0 || (size_t)w >= bufsize - p) {
        return;
    }
    p += (size_t)w;
    for (const char *s = val; *s && p < bufsize - PD_ESC_MARGIN; s++) {
        p += (size_t)def_json_escape_char(buf + p, bufsize - p - PD_ESC_SPACE, *s);
    }
    if (p < bufsize - SKIP_ONE) {
        buf[p++] = '"';
    }
    buf[p] = '\0';
    *pos = p;
}

/* Append an already-serialized JSON value verbatim: ,"key":<json>. Atomic like
 * append_json_string. For `variants`, which extraction builds as a JSON array
 * of objects (cbm.h). Twin of pass_parallel.c -- keep both in sync. */
static void append_json_raw(char *buf, size_t bufsize, size_t *pos, const char *key,
                            const char *json) {
    if (!json || json[0] == '\0') {
        return;
    }
    size_t required = strlen(key) + strlen(json) + PD_JSON_FIELD_OVERHEAD;
    if (*pos + required + PD_ESC_SPACE > bufsize) {
        return; /* whole field would not fit — skip it atomically */
    }
    int w = snprintf(buf + *pos, bufsize - *pos, ",\"%s\":%s", key, json);
    if (w > 0 && (size_t)w < bufsize - *pos) {
        *pos += (size_t)w;
    }
}

/* Append a JSON array of strings: ,"key":["a","b","c"]. Atomic like
 * append_json_string: emitted only if the whole array fits. */
static void append_json_str_array(char *buf, size_t bufsize, size_t *pos, const char *key,
                                  const char **arr) {
    if (!arr || !arr[0] || *pos >= bufsize - PD_JSON_MARGIN) {
        return;
    }
    /* ,"key":[ + per item "<escaped>" + separating commas + ] */
    size_t required = strlen(key) + PD_JSON_FIELD_OVERHEAD;
    for (int i = 0; arr[i]; i++) {
        required += def_json_escaped_len(arr[i]) + PD_ESC_SPACE + (i > 0 ? SKIP_ONE : 0);
    }
    if (*pos + required + PD_ESC_SPACE > bufsize) {
        return; /* whole array would not fit — skip it atomically */
    }
    size_t p = *pos;
    int n = snprintf(buf + p, bufsize - p, ",\"%s\":[", key);
    if (n <= 0 || p + (size_t)n >= bufsize - PD_ESC_SPACE) {
        return;
    }
    p += (size_t)n;
    for (int i = 0; arr[i]; i++) {
        if (i > 0 && p < bufsize - SKIP_ONE) {
            buf[p++] = ',';
        }
        if (p < bufsize - SKIP_ONE) {
            buf[p++] = '"';
        }
        /* Full escaping (not just quote/backslash): items like C param types
         * sliced from multi-line declarations carry raw \n/\t bytes, which are
         * invalid inside JSON strings. */
        for (const char *s = arr[i]; *s && p < bufsize - PD_ESC_SPACE; s++) {
            p += (size_t)def_json_escape_char(buf + p, bufsize - p - PD_ESC_SPACE, *s);
        }
        if (p < bufsize - SKIP_ONE) {
            buf[p++] = '"';
        }
    }
    if (p < bufsize - SKIP_ONE) {
        buf[p++] = ']';
    }
    buf[p] = '\0';
    *pos = p;
}

/* Build properties JSON for a definition node. */
static void build_def_props(char *buf, size_t bufsize, const CBMDefinition *def) {
    /* The complexity/loop/recursion metrics are only meaningful for executable
     * units (Function/Method). Emitting them on the millions of Macro/Field/
     * Variable/Class/Enum nodes — where they are always zero — bloats every
     * node's properties (~150 B), inflating RAM, the gbuf merge copy and the
     * dump. Gate the block to functions; other labels keep the lean base. */
    const bool is_fn =
        def->label && (strcmp(def->label, "Function") == 0 || strcmp(def->label, "Method") == 0);
    int n;
    if (is_fn) {
        n = snprintf(buf, bufsize,
                     "{\"complexity\":%d,\"cognitive\":%d,\"loop_count\":%d,\"loop_depth\":%d,"
                     "\"self_recursive\":%s,\"param_count\":%d,\"max_access_depth\":%d,"
                     "\"linear_scan_in_loop\":%d,\"alloc_in_loop\":%d,\"recursion_in_loop\":%s,"
                     "\"unguarded_recursion\":%s,"
                     "\"lines\":%d,\"is_exported\":%s,\"is_test\":%s,\"is_entry_point\":%s",
                     def->complexity, def->cognitive, def->loop_count, def->loop_depth,
                     def->is_recursive ? "true" : "false", def->param_count, def->max_access_depth,
                     def->linear_scan_in_loop, def->alloc_in_loop,
                     def->recursion_in_loop ? "true" : "false",
                     def->unguarded_recursion ? "true" : "false", def->lines,
                     def->is_exported ? "true" : "false", def->is_test ? "true" : "false",
                     def->is_entry_point ? "true" : "false");
    } else {
        n = snprintf(buf, bufsize,
                     "{\"complexity\":%d,\"lines\":%d,\"is_exported\":%s,\"is_test\":%s,"
                     "\"is_entry_point\":%s",
                     def->complexity, def->lines, def->is_exported ? "true" : "false",
                     def->is_test ? "true" : "false", def->is_entry_point ? "true" : "false");
    }

    if (n <= 0 || (size_t)n >= bufsize) {
        buf[0] = '\0';
        return;
    }
    size_t pos = (size_t)n;
    append_json_string(buf, bufsize, &pos, "docstring", def->docstring);
    /* The buffer is sized for every field below (pd_props_buf), so none can be
     * squeezed out. */
    append_json_raw(buf, bufsize, &pos, "variants", def->variants);
    append_json_string(buf, bufsize, &pos, "signature", def->signature);
    append_json_string(buf, bufsize, &pos, "return_type", def->return_type);
    append_json_string(buf, bufsize, &pos, "parent_class", def->parent_class);
    append_json_str_array(buf, bufsize, &pos, "decorators", def->decorators);
    append_json_str_array(buf, bufsize, &pos, "base_classes", def->base_classes);
    append_json_str_array(buf, bufsize, &pos, "param_names", def->param_names);
    append_json_str_array(buf, bufsize, &pos, "param_types", def->param_types);

    if (pos < bufsize - SKIP_ONE) {
        buf[pos] = '}';
        buf[pos + SKIP_ONE] = '\0';
    }
}

/* Upper bound of build_def_props' fixed prefix: the Function/Method metrics
 * literal (about 330 B) with nine ints and six true/false strings at
 * their widest stays under 600 B. */
enum { PD_PROPS_PREFIX_MAX = CBM_SZ_1K };

/* Serialized size of one optional field as append_json_string emits it
 * (0 when the field is absent). */
static size_t pd_str_field_len(const char *key, const char *val) {
    return val && val[0] ? strlen(key) + def_json_escaped_len(val) + PD_JSON_FIELD_OVERHEAD : 0;
}

/* Serialized size of a string array as append_json_str_array emits it. */
static size_t pd_arr_field_len(const char *key, const char **arr) {
    if (!arr || !arr[0]) {
        return 0;
    }
    size_t n = strlen(key) + PD_JSON_FIELD_OVERHEAD;
    for (int i = 0; arr[i]; i++) {
        n += def_json_escaped_len(arr[i]) + PD_ESC_SPACE + (i > 0 ? SKIP_ONE : 0);
    }
    return n;
}

/* A def's properties buffer, sized so EVERY field build_def_props appends fits:
 * the fixed metrics prefix (PD_PROPS_PREFIX_MAX) plus each optional field's
 * whole serialized form. A field that does not fit is dropped whole, so a buffer
 * sized for only some of them would let a long signature, decorator list or
 * parameter list squeeze out the fields behind them. Returns `stack` when
 * everything fits it, or when the larger buffer cannot be allocated. Twin of
 * pass_parallel.c -- keep both in sync. */
static char *pd_props_buf(const CBMDefinition *def, char *stack, size_t *size) {
    size_t need = PD_PROPS_PREFIX_MAX + pd_str_field_len("docstring", def->docstring);
    if (def->variants && def->variants[0]) {
        need += strlen("variants") + strlen(def->variants) + PD_JSON_FIELD_OVERHEAD;
    }
    need += pd_str_field_len("signature", def->signature) +
            pd_str_field_len("return_type", def->return_type) +
            pd_str_field_len("parent_class", def->parent_class) +
            pd_arr_field_len("decorators", def->decorators) +
            pd_arr_field_len("base_classes", def->base_classes) +
            pd_arr_field_len("param_names", def->param_names) +
            pd_arr_field_len("param_types", def->param_types);
    need += PD_ESC_SPACE; /* the closing '}' + NUL */
    if (need <= *size) {
        return stack;
    }
    char *buf = cbm_alloc(CBM_MEM_CLASS_GBUF_STRING, need);
    if (!buf) {
        return stack;
    }
    *size = need;
    return buf;
}

/* Add a file's own doc (Rust inner docs) to its File
 * node as "docstring". Twin of pass_parallel.c -- keep both in sync. */
static void pd_add_file_doc(cbm_gbuf_t *gb, const cbm_gbuf_node_t *file_node, const char *doc) {
    if (!file_node || !doc || !doc[0]) {
        return;
    }
    const char *old = file_node->properties_json ? file_node->properties_json : "{}";
    size_t olen = strlen(old);
    if (olen < PAIR_LEN || old[olen - SKIP_ONE] != '}') {
        return; /* not a JSON object -- leave it untouched */
    }
    size_t cap = olen + strlen("docstring") + def_json_escaped_len(doc) + PD_JSON_FIELD_OVERHEAD +
                 PD_ESC_SPACE + SKIP_ONE;
    char *neu = cbm_alloc(CBM_MEM_CLASS_GBUF_STRING, cap);
    if (!neu) {
        return;
    }
    size_t pos = olen - SKIP_ONE; /* without the closing brace */
    memcpy(neu, old, pos);
    neu[pos] = '\0';
    append_json_string(neu, cap, &pos, "docstring", doc);
    if (olen == PAIR_LEN && pos > PAIR_LEN) { /* "{}": drop the leading comma */
        memmove(neu + SKIP_ONE, neu + PAIR_LEN, pos - SKIP_ONE);
        pos--;
    }
    neu[pos++] = '}';
    neu[pos] = '\0';
    (void)cbm_gbuf_node_set_properties_json(gb, (cbm_gbuf_node_t *)file_node, neu);
    cbm_free(CBM_MEM_CLASS_GBUF_STRING, neu);
}

/* DEFINES_METHOD from a method's type. Looks the parent up by QN, so the
 * parent's node must exist. */
static void link_def_parents(cbm_pipeline_ctx_t *ctx, const CBMDefinition *def, int64_t node_id) {
    if (node_id <= 0) {
        return;
    }
    if (def->parent_class && def->label && strcmp(def->label, "Method") == 0) {
        const cbm_gbuf_node_t *parent = cbm_gbuf_find_by_qn(ctx->gbuf, def->parent_class);
        if (parent) {
            cbm_gbuf_insert_edge(ctx->gbuf, parent->id, node_id, "DEFINES_METHOD", "{}");
        }
    }
}

/* Process one definition: create node, register, DEFINES edge. `file_doc`,
 * the file's own doc (passed with its first def only), goes on the File node.
 * `link_parents` links its DEFINES_METHOD parent right away; with
 * the result cache the pass links them once every file is registered. */
static void process_def(cbm_pipeline_ctx_t *ctx, const CBMDefinition *def, const char *rel,
                        const char *file_doc, CBMLanguage lang, size_t module_prefix_len,
                        bool link_parents) {
    if (!def->qualified_name || !def->name) {
        return;
    }
    char stack[CBM_SZ_2K];
    size_t props_size = sizeof(stack);
    char *props = pd_props_buf(def, stack, &props_size);
    build_def_props(props, props_size, def);
    const char *def_rel = def->file_path ? def->file_path : rel;
    int64_t node_id = cbm_gbuf_upsert_node(ctx->gbuf, def->label ? def->label : "Function",
                                           def->name, def->qualified_name, def_rel,
                                           (int)def->start_line, (int)def->end_line, props);
    if (props != stack) {
        cbm_free(CBM_MEM_CLASS_GBUF_STRING, props);
    }
    /* Registry membership is defined ONCE by cbm_label_is_registry_symbol
     * (helpers.c): callables + type-like containers (INHERITS/IMPLEMENTS/method/
     * field resolution) and Variable/Field (READS/WRITES resolution). pass_parallel.c and
     * pipeline_incremental.c seed through the same predicate, so the three registries cannot
     * diverge. The registry's test verdict is the extractor's, OR the extractor's own file rule
     * (cbm_is_test_file) on the node's file and language, OR the test-double path rule
     * (cbm_registry_test_double_path), at all three. The file rule is needed because the extractor
     * gives a definition the file's verdict only for functions, methods and the module: a variable,
     * field or class in a test file keeps is_test=false, and ranked as real
     * code it beat production candidates on proximity. Ranking only: the
     * stored is_test property is untouched. */
    if (node_id > 0 && cbm_label_is_registry_symbol(def->label)) {
        bool is_test = def->is_test || cbm_is_test_file(def_rel, lang) ||
                       cbm_registry_test_double_path(def_rel);
        cbm_registry_add_lang_in_module(ctx->registry, def->name, def->qualified_name, def->label,
                                        lang, module_prefix_len, is_test);
    }
    char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
    const cbm_gbuf_node_t *file_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    pd_add_file_doc(ctx->gbuf, file_node, file_doc);
    if (file_node && node_id > 0) {
        cbm_gbuf_insert_edge(ctx->gbuf, file_node->id, node_id, "DEFINES", "{}");
    }
    free(file_qn);
    if (link_parents) {
        link_def_parents(ctx, def, node_id);
    }
}

/* Parent links of the definitions cached in Phase 1, made once EVERY file's
 * nodes exist. A method is often defined in a file the directory walk returns
 * before its type's file (an out-of-line C++ method in foo.cpp before foo.h); linking it while
 * files were still being registered found no parent, so the sequential pipeline lost the edge --
 * and the IMPLEMENTS / OVERRIDE edges derived from it -- that the parallel registry build
 * (pass_parallel.c register_and_link_def) keeps. */
static void link_cached_def_parents(cbm_pipeline_ctx_t *ctx, CBMFileResult **cache,
                                    int file_count) {
    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            return;
        }
        const CBMFileResult *result = cache[i];
        if (!result) {
            continue;
        }
        for (int d = 0; d < result->defs.count; d++) {
            const CBMDefinition *def = &result->defs.items[d];
            if (!def->parent_class || !def->qualified_name) {
                continue;
            }
            const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(ctx->gbuf, def->qualified_name);
            if (node) {
                link_def_parents(ctx, def, node->id);
            }
        }
    }
}

/* Create IMPORTS edges for one file's imports.  Mirrors the resolution
 * logic in pass_parallel.c register_and_link_def — keep the two in sync. */
static int create_import_edges_for_file(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                        const char *rel, CBMLanguage language,
                                        CBMHashTable *namespace_map) {
    int count = 0;
    char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
    const cbm_gbuf_node_t *source_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    if (!source_node) {
        free(file_qn);
        return 0;
    }
    for (int j = 0; j < result->imports.count; j++) {
        const CBMImport *imp = &result->imports.items[j];
        if (!imp->module_path) {
            continue;
        }
        const cbm_gbuf_node_t *target =
            cbm_pipeline_resolve_import_node(ctx, rel, file_qn, language, imp, namespace_map);
        if (target && target->id != source_node->id) {
            char esc_ln[CBM_SZ_128];
            cbm_json_escape(esc_ln, sizeof(esc_ln), imp->local_name ? imp->local_name : "");
            char imp_props[CBM_SZ_256];
            snprintf(imp_props, sizeof(imp_props), "{\"local_name\":\"%s\"}", esc_ln);
            cbm_gbuf_insert_edge(ctx->gbuf, source_node->id, target->id, "IMPORTS", imp_props);
            count++;
        }
    }
    free(file_qn);
    return count;
}

int cbm_pipeline_pass_definitions(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                  int file_count) {
    cbm_log_info("pass.start", "pass", "definitions", "files", itoa_log(file_count));

    /* Ensure extraction library is initialized */
    cbm_init();

    /* Defensive: a prior pipeline run may have left a thread-local parser whose
     * lexer holds pointers into a slab that has since been reclaimed. Drop it
     * here so the first cbm_extract_file below recreates a fresh parser. */
    cbm_destroy_thread_parser();

    int total_defs = 0;
    int total_calls = 0;
    int total_imports = 0;
    int errors = 0;

    /* Sequential pass must extract all defs (which create Module/Function/...
     * nodes) BEFORE resolving imports — otherwise a workspace import in the
     * first file processed can't find the target Module node, because the
     * target file's defs haven't been extracted yet. Result cache is
     * required for this two-phase ordering. */
    CBMFileResult **local_cache = ctx->result_cache;
    bool owns_local_cache = false;
    if (!local_cache) {
        local_cache = (CBMFileResult **)cbm_calloc(CBM_MEM_CLASS_EXTRACT,
                                                   (size_t)file_count * sizeof(CBMFileResult *));
        owns_local_cache = (local_cache != NULL);
    }

    /* Phase 1: extract every file and create def-derived nodes (Modules,
     * Functions, ...) so any file's IMPORTS can resolve against the
     * complete in-memory graph in Phase 2. */
    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            /* Cancellation mid-extraction: release the cache this pass owns,
             * including results already extracted into it (the normal cleanup
             * at the end of the pass does the same) -- clang-analyzer caught
             * this return leaking the whole cache. */
            if (owns_local_cache) {
                for (int j = 0; j < file_count; j++) {
                    if (local_cache[j]) {
                        cbm_free_result(local_cache[j]);
                    }
                }
                cbm_free(CBM_MEM_CLASS_EXTRACT, local_cache);
            }
            cbm_work_arena_release();
            return CBM_NOT_FOUND;
        }

        const char *path = files[i].path;
        const char *rel = files[i].rel_path;
        CBMLanguage lang = files[i].language;

        /* Read source file */
        int source_len = 0;
        long file_size = 0;
        cbm_read_status_t rst = CBM_READ_OK;
        char *source = read_file(path, &source_len, &file_size, &rst);
        if (!source) {
            errors++;
            if (rst == CBM_READ_OVERSIZED) {
                /* Never a silent drop: record the oversized skip + WARN so the
                 * file surfaces in the response/logfile with its sizes. */
                long cap = cbm_max_file_bytes();
                char reason[96];
                snprintf(reason, sizeof(reason), "oversized (%lld MB > %lld MB)",
                         (long long)(file_size / (CBM_SZ_1K * CBM_SZ_1K)),
                         (long long)(cap / (CBM_SZ_1K * CBM_SZ_1K)));
                cbm_pipeline_add_file_error(ctx->pipeline, rel, reason, "oversized");
                cbm_log_warn("index.file_oversized", "path", rel, "size_mb",
                             itoa_log((int)(file_size / (CBM_SZ_1K * CBM_SZ_1K))), "cap_mb",
                             itoa_log((int)(cap / (CBM_SZ_1K * CBM_SZ_1K))));
            } else if (rst == CBM_READ_OPEN_FAIL || rst == CBM_READ_OOM) {
                cbm_pipeline_add_file_error(ctx->pipeline, rel, "read failed", "read");
            }
            continue;
        }

        CBMIncludeScope include_scope = cbm_pipeline_include_scope(ctx);
        CBMFileResult *result = cbm_extract_file_ex(
            source, source_len, lang, ctx->project_name, rel, CBM_EXTRACT_BUDGET, NULL,
            NULL /* no extra defines or include paths */, &include_scope);
        free(source);

        if (!result) {
            errors++;
            cbm_pipeline_add_file_error(ctx->pipeline, rel, "extract failed", "extract");
            continue;
        }
        /* Consume the previously-ignored has_error flag: a parse timeout /
         * parse failure / unsupported-grammar result carries no defs but must
         * still be reported (phase "extract", reason = the extractor's message).
         * The empty result flows through unchanged (the defs loop is a no-op). */
        if (result->has_error) {
            cbm_pipeline_add_file_error(ctx->pipeline, rel,
                                        result->error_msg ? result->error_msg : "extract failed",
                                        "extract");
            errors++;
        } else if (result->parse_incomplete) {
            /* Best-effort parse-coverage signal (#963): indexed, but with
             * ERROR/MISSING regions — see pass_parallel.c (keep in sync). */
            cbm_pipeline_add_file_error(
                ctx->pipeline, rel, result->error_ranges ? result->error_ranges : "unknown",
                result->parse_unusable ? "parse_unusable" : "parse_partial");
        }
        /* Create nodes for each definition. */
        const char *file_doc = result->module_doc; /* goes with the first def */
        size_t symbol_prefix_len = cbm_pipeline_fqn_symbol_prefix_len(ctx->project_name, rel);
        for (int d = 0; d < result->defs.count; d++) {
            process_def(ctx, &result->defs.items[d], rel, file_doc, lang, symbol_prefix_len,
                        !local_cache);
            file_doc = NULL;
            total_defs++;
        }

        /* Store calls for pass_calls (we save them in the extraction results
         * for now — a future optimization would batch these) */
        total_calls += result->calls.count;

        if (local_cache) {
            /* The cache lives through every later pass: hold the result as the
             * parallel extract does (pass_parallel.c), without its tree (the
             * cross-file LSP re-parses) and compacted. */
            cbm_free_tree(result);
            cbm_result_compact(result);
            local_cache[i] = result;
        } else {
            /* Cache unavailable: imports for this file can still only
             * resolve to defs already in the graph, but the file's
             * own defs are now persisted before the lookup. No namespace
             * map is available without the cache (single-file scope). */
            total_imports +=
                create_import_edges_for_file(ctx, result, rel, files[i].language, NULL);
            cbm_free_result(result);
        }
    }
    cbm_work_arena_release(); /* the working arena compaction kept between files */

    /* Every file's nodes exist now: link methods to their parents (without the cache each file
     * linked its own above). */
    if (local_cache) {
        link_cached_def_parents(ctx, local_cache, file_count);
    }

    /* Phase 2: now that all extraction results are cached and Module
     * nodes for every file are in the graph, walk the cache again to
     * create IMPORTS edges. Imports resolve against the full
     * project graph. */
    if (local_cache) {
        /* Build a namespace/package → File-QN map so that namespace imports
         * (C# `using`) resolve to the file that declares the namespace. */
        CBMHashTable *namespace_map = NULL;
        const char **namespaces =
            cbm_calloc(CBM_MEM_CLASS_OTHER, (size_t)file_count * sizeof(char *));
        if (namespaces) {
            for (int i = 0; i < file_count; i++) {
                namespaces[i] = local_cache[i] ? local_cache[i]->namespace_name : NULL;
            }
            cbm_pipeline_import_maps_build(ctx, files, file_count, namespaces, &namespace_map);
            cbm_free(CBM_MEM_CLASS_OTHER, namespaces);
        }
        for (int i = 0; i < file_count; i++) {
            if (cbm_pipeline_check_cancel(ctx)) {
                break;
            }
            CBMFileResult *result = local_cache[i];
            if (!result) {
                continue;
            }
            total_imports += create_import_edges_for_file(ctx, result, files[i].rel_path,
                                                          files[i].language, namespace_map);
        }
        /* Publish instead of free — see the twin in pass_parallel.c (#1355). */
        cbm_pipeline_namespace_map_free(cbm_pipeline_get_nsmap());
        cbm_pipeline_set_nsmap(namespace_map);
        if (owns_local_cache) {
            for (int i = 0; i < file_count; i++) {
                if (local_cache[i]) {
                    cbm_free_result(local_cache[i]);
                }
            }
            cbm_free(CBM_MEM_CLASS_EXTRACT, local_cache);
        }
    }

    cbm_log_info("pass.done", "pass", "definitions", "defs", itoa_log(total_defs), "calls",
                 itoa_log(total_calls), "imports", itoa_log(total_imports), "errors",
                 itoa_log(errors));
    return 0;
}
