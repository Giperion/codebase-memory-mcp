
/*
 * registry.c — Function/Method/Class registry for call resolution.
 *
 * Indexes all callable symbols by qualified name and simple name.
 * Resolution uses a prioritized strategy chain:
 *   1. Import map lookup
 *   2. Same-module match
 *   3. Unique name (single candidate project-wide)
 *   4. Suffix match with import distance scoring
 */
#include "foundation/constants.h"

enum { REG_MIN_CANDIDATES = 3, REG_RESOLVED = 1 };
/* Names with more registered definitions than this are unresolvable by name
 * alone: candidate_count_penalty already floors their confidence to ~3/count
 * (<= 0.006 at 256), so the emitted edge is noise — while the candidate walk
 * (reachability + scoring per candidate, re-done per file) is the dominant
 * resolution cost on identifier-dense repos. On the Linux kernel, 274 names
 * exceed 256 candidates ("list_head" 7188, "flags" 5520, "dev" 4374, ...) and
 * accounted for ~900 s of the 987 s usage-resolution CPU. Bail out early. */
enum { REG_MAX_CANDIDATES = 256 };
#define REG_FULL_CONF 1.0
#define REG_HALF_PENALTY 0.5

#define DEFAULT_CONFIDENCE 0.5
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/lsp_resolve.h"
#include "cbm.h"
#include "discover/discover.h" /* cbm_language_for_filename */
#include "foundation/compat.h" /* CBM_TLS */
#include "foundation/hash_table.h"
#include "foundation/arena.h"
#include "foundation/log.h"
#include "foundation/dyn_array.h"
#include "foundation/mem_core.h"
#include "foundation/platform.h"
#include "callable_sig.h" /* cbm_qn_callable_base_len_named: overloads share the name key */

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ── Resolution confidence scores ────────────────────────────────── */
/* Strategy 1: import_map — direct import → high confidence */
#define CONF_IMPORT_MAP 0.95
#define CONF_IMPORT_MAP_SUFFIX 0.85
/* Strategy 2: same_module — same file/package → high confidence */
#define CONF_SAME_MODULE 0.90
/* Strategy 3: unique_name — only one candidate project-wide */
#define CONF_UNIQUE_NAME 0.75
/* Strategy 4: suffix_match — multiple candidates, filtered */
#define CONF_SUFFIX_MATCH 0.55
/* Candidate count penalty cap */
#define CANDIDATE_PENALTY_CAP 3.0

/* ── Internal types ──────────────────────────────────────────────── */

/* Array of QN strings for byName index, with each entry's test verdict beside
 * it. The verdict is the extractor's, handed to cbm_registry_add by the caller
 * that already computed it from the file path and the definition's attributes;
 * it is stored rather than derived, so every entry always has one. Field order
 * and names match CBM_DYN_ARRAY(char *) so cbm_da_push works on it. */
typedef struct {
    char **items;
    int count;
    int cap;
    uint8_t *is_test; /* the caller's verdict for items[i], one byte per entry */
    int is_test_cap;
    /* Language of the file that defined items[i] (a CBMLanguage; CBM_LANG_COUNT
     * = unknown, compatible with every caller), one byte per entry. Grown in
     * lockstep with is_test, so is_test_cap bounds it too. */
    uint8_t *lang;
} qn_array_t;

_Static_assert(CBM_LANG_COUNT <= UINT8_MAX, "CBMLanguage must fit the per-entry lang byte");

struct cbm_registry {
    /* Interned label strings (<=~30 distinct labels; owned here, freed in
     * _free). The exact map's VALUES point into this pool instead of one
     * strdup per registered definition (~8.5M strdups on the kernel). */
    char *label_pool[64];
    int label_pool_n;
    /* exact: qualifiedName → label string (heap-owned copies) */
    CBMHashTable *exact;

    /* byName: simpleName → qn_array_t* (heap-owned) */
    CBMHashTable *by_name;
    /* C and C++: the names of the scopes definitions declare inside a file
     * (owned keys and values), and the QNs defined at file scope (borrowed
     * exact-map keys). */
    CBMHashTable *scope_names;
    CBMHashTable *file_scope_defs;
};

/* ── Helpers ─────────────────────────────────────────────────────── */

/* Extract the last path segment from a QN. Returns pointer into s.
 * Recognizes both '.' (most langs) and Rust/C++ '::' separators, so a
 * scoped callee like "lib::square" yields "square" rather than the whole
 * scoped path (which never matches the by-name index). */
static const char *simple_name(const char *qn) {
    const char *dot = strrchr(qn, '.');
    const char *seg = dot ? dot + SKIP_ONE : qn;
    static const char conversion[] = "operator ";
    const char *op = strstr(seg, conversion);
    if (op && (op == seg || (op - seg >= 2 && op[-1] == ':' && op[-2] == ':'))) {
        return op;
    }
    /* Find the last "::" and, if it sits after the last '.', use the
     * segment following it. */
    const char *colons = NULL;
    for (const char *p = qn; (p = strstr(p, "::")) != NULL; p += 2) {
        colons = p;
    }
    if (colons && colons + 2 > seg) {
        seg = colons + 2;
    }
    return seg;
}

/* Count common dot-separated prefix segments. One pass over the shared prefix:
 * the same answer as measuring each segment of both strings with strchr and
 * strlen and comparing them, which walked every candidate's whole name per
 * call (the scaling lane's x3.4, waste sanitizer 2026-09-17). */
static int common_prefix_len(const char *a, const char *b) {
    if (!a || !b) {
        return 0;
    }
    int count = 0;
    size_t i = 0;
    while (a[i] != '\0' && b[i] != '\0') { /* a segment starts here in both */
        while (a[i] == b[i] && a[i] != '.' && a[i] != '\0') {
            i++;
        }
        bool a_ends = a[i] == '.' || a[i] == '\0';
        bool b_ends = b[i] == '.' || b[i] == '\0';
        if (!a_ends || !b_ends) {
            break; /* the segments differ in content or in length */
        }
        count++;
        if (a[i] == '\0' || b[i] == '\0') {
            break; /* one name stops here: no further segment to compare */
        }
        i++; /* both stand on '.': step into the next segment */
    }
    return count;
}

enum { REG_TEST_PENALTY = 1000 };

/* A directory segment that, by name alone, holds test doubles: fake and mock
 * packages, and the testing / testutil helper packages. Whole segments only,
 * compared exactly. */
static bool test_double_dir_segment(const char *seg, size_t len) {
    static const char *const dirs[] = {"fake", "mock", "mocks", "testing", "testutil"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        if (strlen(dirs[i]) == len && memcmp(seg, dirs[i], len) == 0) {
            return true;
        }
    }
    return false;
}

bool cbm_registry_test_double_path(const char *rel_path) {
    if (!rel_path) {
        return false;
    }
    const char *seg = rel_path;
    for (const char *slash = strchr(seg, '/'); slash; slash = strchr(seg, '/')) {
        if (test_double_dir_segment(seg, (size_t)(slash - seg))) {
            return true;
        }
        seg = slash + SKIP_ONE;
    }
    return false;
}

/* The stored test verdicts. index_under_name drops an entry it cannot record a
 * verdict for, so this covers every entry of a non-empty bucket. */
static const uint8_t *qn_test_flags(const qn_array_t *arr) {
    return arr->is_test;
}

/* The stored candidate languages. Both side arrays grow together and share
 * is_test_cap, and index_under_name drops an entry that does not fit both, so
 * this covers every entry of a non-empty bucket too. */
static const uint8_t *qn_lang_flags(const qn_array_t *arr) {
    return arr->lang;
}

/* Score a candidate for tiebreaking. Higher = better.
 * Layer 1: Non-test code preferred over test code (+1000)
 * Layer 2: Namespace proximity via common prefix length (+plen)
 * `is_test` is the verdict stored for this candidate at registration. */
static int candidate_score(const char *candidate_qn, const char *module_qn, bool is_test) {
    int score = 0;
    if (!is_test) {
        score += REG_TEST_PENALTY;
    }
    score += common_prefix_len(candidate_qn, module_qn);
    return score;
}

/* How plainly a candidate is something a call can target, lower = better: a
 * function or method; then any other definition (a class for a constructor
 * call, a macro, a type); then a candidate whose label is unknown; last a
 * variable or field, which a call reaches only when it holds a function. */
enum {
    REG_RANK_CALLABLE = 0,
    REG_RANK_OTHER_DEF = 1,
    REG_RANK_UNKNOWN = 2,
    REG_RANK_DATA = 3,
};

static int callable_rank(const cbm_registry_t *r, const char *qn) {
    const char *label = r ? cbm_registry_label_of(r, qn) : NULL;
    if (!label) {
        return REG_RANK_UNKNOWN;
    }
    if (strcmp(label, "Function") == 0 || strcmp(label, "Method") == 0) {
        return REG_RANK_CALLABLE;
    }
    if (strcmp(label, "Variable") == 0 || strcmp(label, "Field") == 0) {
        return REG_RANK_DATA;
    }
    return REG_RANK_OTHER_DEF;
}

/* A .NET reference assembly (`src/libraries/<Asm>/ref/<Asm>.cs`) declares an
 * assembly's public surface with `throw null` bodies in one shallow file; a
 * call that could equally mean the implementation means the implementation.
 * C# only: elsewhere a `ref` directory is an ordinary name. */
static bool csharp_reference_stub(const char *qn, uint8_t lang) {
    return lang == CBM_LANG_CSHARP && strstr(qn, ".ref.") != NULL;
}

/* Total order among candidates that tie on candidate_score. The registry's
 * by-name bucket is in registration order, which follows the file list; a
 * tie broken by bucket position made the resolved target a function of
 * that order (kernel: 632 CALLS edges differed between two indexes of the
 * same tree, `dev_name` flipping between twenty same-named struct fields
 * and unresolved, `sg_set_buf` between include/linux and tools/virtio).
 * The rule, a pure function of the candidate set (O9):
 *   1. the more plainly callable candidate (`dev_name` the function over the
 *      struct fields);
 *   2. for C#, an implementation over a reference-assembly stub;
 *   3. the lexicographically smaller QN (include/linux over tools/virtio).
 * Nesting depth is deliberately not a criterion. */
static bool candidate_outranks_on_tie(const cbm_registry_t *r, const char *candidate,
                                      uint8_t candidate_lang, const char *best, uint8_t best_lang) {
    int ck = callable_rank(r, candidate);
    int bk = callable_rank(r, best);
    if (ck != bk) {
        return ck < bk;
    }
    bool cs = csharp_reference_stub(candidate, candidate_lang);
    bool bs = csharp_reference_stub(best, best_lang);
    if (cs != bs) {
        return !cs;
    }
    return strcmp(candidate, best) < 0;
}

/* Pick candidate with highest composite score (test-deprioritization + namespace
 * proximity), ties settled by candidate_outranks_on_tie. `is_test_flags` are
 * the candidates' stored test verdicts, always given: every by-name entry has
 * one, and a filtered subset carries its own copies. `lang_flags` are their
 * languages, or NULL when the caller has none. `caller_test`: the reference
 * comes from test or test-double code, which may use test code as freely as
 * real code, so no candidate takes the test penalty and proximity alone ranks.
 * Production references keep the full penalty. */
static const char *best_by_import_distance(const cbm_registry_t *r, const char **candidates,
                                           const uint8_t *is_test_flags, const uint8_t *lang_flags,
                                           int count, const char *module_qn, bool caller_test) {
    const char *best = NULL;
    uint8_t best_lang = (uint8_t)CBM_LANG_COUNT;
    int best_score = CBM_NOT_FOUND;
    for (int i = 0; i < count; i++) {
        int score =
            candidate_score(candidates[i], module_qn, is_test_flags[i] != 0 && !caller_test);
        uint8_t lang = lang_flags ? lang_flags[i] : (uint8_t)CBM_LANG_COUNT;
        if (score > best_score ||
            (score == best_score && best &&
             candidate_outranks_on_tie(r, candidates[i], lang, best, best_lang))) {
            best_score = score;
            best = candidates[i];
            best_lang = lang;
        }
    }
    return best;
}

/* ── Per-file is_import_reachable memoization cache ───────────────
 *
 * The hot path on kubernetes spends ~50% of resolve_calls CPU in
 * is_import_reachable's O(candidates × imports × strstr) scan. The
 * SAME candidate_qn is re-evaluated dozens of times per file because
 * the same callee_name appears in multiple call sites and each lookup
 * re-checks all candidates for that name.
 *
 * Cache life-cycle is per-FILE (because import_vals changes between
 * files). resolve_file_calls calls _begin at file entry and _end at
 * file exit. Thread-local so each worker has its own cache without
 * contention. */
static CBM_TLS CBMHashTable *_reach_cache = NULL;
/* The cache's key copies live in one per-file arena, released with the cache:
 * a strdup per memoized candidate would be millions of malloc + free pairs on
 * a large corpus. */
static CBM_TLS CBMArena _reach_keys;
static CBM_TLS bool _reach_keys_live = false;
/* The arena opens on the first memoized key, with a small first block that
 * doubles: opened eagerly at the 64 KB default it would be almost all unused. */
enum { REACH_KEYS_FIRST_BLOCK = 4096 };

/* Sentinels stored as values in the cache. NULL means "not cached".
 * We need two distinct non-NULL pointers to encode true/false. */
#define REACH_CACHE_TRUE ((void *)(uintptr_t)1)
#define REACH_CACHE_FALSE ((void *)(uintptr_t)2)

void cbm_registry_reach_cache_begin(int estimated_capacity) {
    if (_reach_cache) {
        /* Defensive: caller forgot to call _end. Clear and reuse. */
        cbm_ht_clear(_reach_cache);
        if (_reach_keys_live) {
            cbm_arena_reset(&_reach_keys);
        }
        return;
    }
    if (estimated_capacity < 16)
        estimated_capacity = 16;
    _reach_cache = cbm_ht_create((uint32_t)estimated_capacity);
}

void cbm_registry_reach_cache_end(void) {
    if (!_reach_cache)
        return;
    cbm_ht_free(_reach_cache);
    _reach_cache = NULL;
    if (_reach_keys_live) {
        cbm_arena_destroy(&_reach_keys);
        _reach_keys_live = false;
    }
}

/* ── Per-file import-map prefix → module-QN hash ──────────────────
 *
 * resolve_import_map does a linear strcmp scan over the per-file
 * import list for every call (and every usage, throw, rw, def). On
 * kubernetes typical files have 20-30 imports and ~200 calls. That's
 * 4000-6000 strcmps per file × 20K files = ~80M strcmps.
 *
 * Build a hash from prefix → module_qn ONCE per file at file entry.
 * Each lookup becomes O(1). Keys and values are BORROWED from the
 * caller's import_map — they outlive the cache scope. */
static CBM_TLS CBMHashTable *_import_map_cache = NULL;

/* The names the current file's imports bind through a path that starts inside
 * the project (cbm_registry_project_names_begin). Borrowed from the caller. */
static CBM_TLS const char *const *_project_names = NULL;
static CBM_TLS int _project_name_count = 0;

void cbm_registry_project_names_begin(const char *const *names, int count) {
    _project_names = names;
    _project_name_count = names ? count : 0;
}

void cbm_registry_project_names_end(void) {
    _project_names = NULL;
    _project_name_count = 0;
}

void cbm_registry_import_map_cache_begin(const char **keys, const char **vals, int count) {
    if (_import_map_cache) {
        cbm_ht_free(_import_map_cache);
        _import_map_cache = NULL;
    }
    if (!keys || !vals || count <= 0)
        return;
    _import_map_cache = cbm_ht_create((uint32_t)count * 2u + 8u);
    if (!_import_map_cache)
        return;
    for (int i = 0; i < count; i++) {
        if (keys[i] && vals[i]) {
            cbm_ht_set(_import_map_cache, keys[i], (void *)(uintptr_t)vals[i]);
        }
    }
}

void cbm_registry_import_map_cache_end(void) {
    if (!_import_map_cache)
        return;
    /* Keys/values borrowed from caller — no free callback needed. */
    cbm_ht_free(_import_map_cache);
    _import_map_cache = NULL;
}

/* ── Per-file full-result cache for cbm_registry_resolve ──────────
 *
 * THE big one: 98.7% of resolve_calls CPU on kubernetes lives inside
 * cbm_registry_resolve's strategy chain (suffix_match iterating
 * hundreds of candidates per common name like "Get"/"Add"/"New"
 * × 1M LSP-miss calls = ~800s of work).
 *
 * Since module_qn is CONSTANT per file, the resolution for a given
 * callee_name within a file is also constant — same name resolves
 * to the same QN every time. Cache the full cbm_resolution_t result
 * keyed by callee_name; first lookup does the full chain, repeats
 * are O(1). A typical file has ~200 calls but only ~50
 * unique callee_names → ~75% hit rate → ~75% of the resolve cost
 * eliminated. */
typedef struct {
    cbm_resolution_t res;
    size_t scope_len;  /* length of the module QN the answer was asked for */
    bool skip_members; /* a C call and a C reference to the same name share it too */
    bool calls_path;   /* a call and a reference to the same name share it too */
    bool cs_keywords;  /* a C# call and a C# reference to the same name share it too */
    bool caller_test;  /* a test and a production function of one file share it too */
} resolve_cache_entry_t;

static CBM_TLS CBMHashTable *_resolve_cache = NULL;
/* Entries are malloc'd; keys are strdup'd. Both freed in _end. */

static void resolve_cache_free_entry(const char *key, void *val, void *ud) {
    (void)ud;
    free((char *)key);
    free(val);
}

void cbm_registry_resolve_cache_begin(int estimated_capacity) {
    if (_resolve_cache) {
        cbm_ht_foreach(_resolve_cache, resolve_cache_free_entry, NULL);
        cbm_ht_free(_resolve_cache);
        _resolve_cache = NULL;
    }
    if (estimated_capacity < 32)
        estimated_capacity = 32;
    _resolve_cache = cbm_ht_create((uint32_t)estimated_capacity);
}

void cbm_registry_resolve_cache_end(void) {
    if (!_resolve_cache)
        return;
    cbm_ht_foreach(_resolve_cache, resolve_cache_free_entry, NULL);
    cbm_ht_free(_resolve_cache);
    _resolve_cache = NULL;
}

/* Check if candidate's module prefix appears in import map values.
 * Uses stack buffer to avoid malloc/free per call in hot resolution loop.
 * Per-file memoization via TLS cache: repeated lookups of the same
 * candidate_qn (same name appears in many call sites) become O(1)
 * after the first computation. */
static bool is_import_reachable(const char *candidate_qn, const char **import_vals,
                                int import_count) {
    if (_reach_cache) {
        void *cached = cbm_ht_get(_reach_cache, candidate_qn);
        if (cached == REACH_CACHE_TRUE)
            return true;
        if (cached == REACH_CACHE_FALSE)
            return false;
    }

    char cand_mod[CBM_SZ_512];
    const char *last = strrchr(candidate_qn, '.');
    if (last) {
        size_t len = (size_t)(last - candidate_qn);
        if (len >= sizeof(cand_mod)) {
            len = sizeof(cand_mod) - SKIP_ONE;
        }
        memcpy(cand_mod, candidate_qn, len);
        cand_mod[len] = '\0';
    } else {
        snprintf(cand_mod, sizeof(cand_mod), "%s", candidate_qn);
    }
    bool reachable = false;
    for (int i = 0; i < import_count; i++) {
        if (strstr(cand_mod, import_vals[i]) || strstr(import_vals[i], cand_mod)) {
            reachable = true;
            break;
        }
    }

    if (_reach_cache) {
        if (!_reach_keys_live) {
            cbm_arena_init_sized(&_reach_keys, REACH_KEYS_FIRST_BLOCK);
            _reach_keys_live = true;
        }
        char *kdup = cbm_arena_strdup(&_reach_keys, candidate_qn);
        if (kdup) {
            cbm_ht_set(_reach_cache, kdup, reachable ? REACH_CACHE_TRUE : REACH_CACHE_FALSE);
        }
    }
    return reachable;
}

/* Scale confidence inversely with candidate count. */
static double candidate_count_penalty(double base, int count) {
    if (count <= REG_MIN_CANDIDATES) {
        return base;
    }
    return base * fmin(REG_FULL_CONF, CANDIDATE_PENALTY_CAP / (double)count);
}

static cbm_resolution_t empty_result(void) {
    cbm_resolution_t r = {0};
    return r;
}

/* A module specifier that names a path inside the indexed tree ("./x", "../x",
 * "/abs/x", and on Windows "C:\x", "C:/x", "\\server\share\x") rather than an
 * external package. Package specifiers are everything else. Windows paths must count as in-tree
 * here: pr-smoke runs this pipeline on Windows, and misclassifying a drive-letter or UNC specifier
 * as "external" is exactly the false-external edge this guard exists to prevent (#1355). */
static bool specifier_is_relative(const char *module_path) {
    if (!module_path || !module_path[0]) {
        return false;
    }
    if (module_path[0] == '.' || module_path[0] == '/') {
        return true;
    }
    /* UNC share: \\server\share\... */
    if (module_path[0] == '\\' && module_path[1] == '\\') {
        return true;
    }
    /* Drive-letter absolute path: C:\repo\... or C:/repo/... */
    if (isalpha((unsigned char)module_path[0]) && module_path[1] == ':' &&
        (module_path[2] == '\\' || module_path[2] == '/')) {
        return true;
    }
    return false;
}

/* True when the specifier names a package that the indexed tree DECLARES —
 * a workspace sibling, not a third-party dependency. `indexed_packages` is the
 * pipeline's package map, keyed by the `name` of every manifest found in the
 * tree (Cargo.toml), so a cargo workspace registers each of its own packages
 * here.
 *
 * The key is the bare package name, so a subpath specifier is walked back one
 * slash at a time.
 *
 * Deliberately a NAME test, not a resolution test: whether the tree claims
 * the name is decidable from the manifest alone. */
static bool specifier_names_indexed_package(const CBMHashTable *indexed_packages,
                                            const char *module_path) {
    if (!indexed_packages || !module_path || !module_path[0]) {
        return false;
    }
    if (cbm_ht_has(indexed_packages, module_path)) {
        return true;
    }
    char buf[CBM_SZ_512];
    if (strlen(module_path) >= sizeof(buf)) {
        return false;
    }
    snprintf(buf, sizeof(buf), "%s", module_path);
    for (char *slash = strrchr(buf, '/'); slash != NULL; slash = strrchr(buf, '/')) {
        *slash = '\0';
        if (cbm_ht_has(indexed_packages, buf)) {
            return true;
        }
    }
    return false;
}

/* True when the specifier is a package PATH the indexed tree itself DECLARES.
 * `declared_packages` is the pipeline's namespace map, keyed by the
 * dot-normalized `namespace` declaration of every indexed file
 * (cbm_pipeline_namespace_map_build), so this is the C# counterpart of the
 * manifest-name test above: the language has no specifier shape that separates
 * in-tree from third-party.
 *
 * A namespace path names a member inside a namespace, so the trailing segment
 * is walked off one at a time, exactly like the namespace-map lookup in
 * cbm_pipeline_resolve_import_node: `App.Tests.Shared.AssertEquals` ->
 * `App.Tests.Shared`, which a project file declares, so the call keeps its
 * edge. `System.Net.Http` walks to `System.Net` then `System`, which no project
 * file declares, so it stays external.
 *
 * Separator normalization mirrors the map builder's. NULL disables the
 * check. */
static bool specifier_names_declared_package(const CBMHashTable *declared_packages,
                                             const char *module_path) {
    if (!declared_packages || !module_path || !module_path[0]) {
        return false;
    }
    char buf[CBM_SZ_512];
    if (strlen(module_path) >= sizeof(buf)) {
        return false;
    }
    snprintf(buf, sizeof(buf), "%s", module_path);
    char *brace = strchr(buf, '{');
    if (brace) {
        *brace = '\0'; /* grouped import — the prefix is the package */
    }
    char *alias = strstr(buf, " as ");
    if (alias) {
        *alias = '\0';
    }
    for (char *p = buf; *p; p++) {
        if (*p == '\\' || *p == ':' || *p == '/') {
            *p = '.';
        }
    }
    /* Collapse the empty segments "::" just produced, then strip glob/
     * separator noise off the tail. */
    for (;;) {
        char *dd = strstr(buf, "..");
        if (!dd) {
            break;
        }
        memmove(dd, dd + 1, strlen(dd + 1) + 1);
    }
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '*' || buf[len - 1] == '.' || buf[len - 1] == ' ')) {
        buf[--len] = '\0';
    }
    if (buf[0] == '\0') {
        return false;
    }
    if (cbm_ht_has(declared_packages, buf)) {
        return true;
    }
    /* The walk has no floor, and that is a deliberate false-NEGATIVE: once the
     * tree declares `com.example`, EVERY specifier under `com.example.**` reads
     * as in-tree, including a third-party library that happens to publish under
     * a declared prefix. Such a call keeps the same-name fallback it has on
     * main, so the cost is a fabricated edge this guard could have removed —
     * never a real edge lost. Stopping earlier would need a rule for where a
     * package path ends and a type begins, and getting that wrong fails the
     * other way. Pinned by external_import_shadow_declared_prefix_is_permissive
     * in test_registry.c. */
    for (char *dot = strrchr(buf, '.'); dot != NULL; dot = strrchr(buf, '.')) {
        *dot = '\0';
        if (cbm_ht_has(declared_packages, buf)) {
            return true;
        }
    }
    return false;
}

static bool import_map_binds(const char **import_map_keys, int import_map_count,
                             const char *local_name) {
    if (!import_map_keys || import_map_count <= 0) {
        return false;
    }
    for (int i = 0; i < import_map_count; i++) {
        if (import_map_keys[i] && strcmp(import_map_keys[i], local_name) == 0) {
            return true;
        }
    }
    return false;
}

/* #1355: a bare call whose name the calling file binds to an EXTERNAL package
 * import must not fall back to a project-wide same-name guess.
 *
 * `use serde_json::to_string;` binds `to_string` in this file's scope. When the
 * package is not part of the indexed tree it materializes no IMPORTS edge, so
 * the import map has no entry, strategies 1-2 miss, and strategy 3/4 attach
 * `to_string(&v)` to whatever project symbol happens to share the simple
 * name — a CALLS edge into an unrelated local helper. The explicit import
 * statement is positive evidence, taken from the caller's own source, that the
 * identifier does NOT denote that symbol.
 *
 * Fires only when ALL of:
 *   - the callee is a BARE identifier: member (`x.foo()`) and package/namespace
 *     qualified callees are the receiver-aware guards' business, not this one;
 *   - the match came from a project-wide guess (suffix_match / unique_name;
 *     field_type_hint / fuzzy listed as defensive insurance) — every import-, receiver- or
 * module-aware strategy is KEPT;
 *   - the file imports that exact local name from a NON-RELATIVE specifier;
 *   - no import-map key binds the name, i.e. that import resolved to nothing in
 *     the graph. A name the map does bind already had its chance at strategy 1
 *     and is import-aware by construction.
 *
 * Relative specifiers are deliberately excluded: they name a path inside the
 * indexed tree, so a missing IMPORTS edge is an in-project resolution gap and
 * the same-name fallback can still be right. A name imported from both a
 * relative and a package specifier keeps the edge — the relative binding wins
 * the tie explicitly, so the outcome does not depend on import order.
 *
 * `indexed_packages` extends that same reasoning to workspace monorepos, where
 * a BARE specifier also names in-tree code: a sibling package, not a
 * dependency. A specifier the tree's own manifests claim is treated exactly like a relative
 * one. NULL disables the check and restores the specifier-shape-only contract.
 *
 * `declared_packages` closes the same hole for C#, where NO specifier shape
 * says in-tree and only the tree's own `namespace` declarations tell the two
 * apart. It is permissive by construction — any
 * specifier UNDER a declared package prefix counts as in-tree, see the note on
 * the walk — so it can leave a fabricated edge in place, never remove a real
 * one. NULL disables the check.
 *
 * Pure + side-effect-free so the contract is unit-testable without a pipeline. */
bool cbm_suppress_external_import_shadow(const char *callee_name, const char *strategy,
                                         const CBMImportArray *file_imports,
                                         const char **import_map_keys, int import_map_count,
                                         const CBMHashTable *indexed_packages,
                                         const CBMHashTable *declared_packages) {
    if (!callee_name || !callee_name[0] || !strategy || !strategy[0]) {
        return false;
    }
    if (strcmp(strategy, "suffix_match") != 0 && strcmp(strategy, "unique_name") != 0 &&
        strcmp(strategy, "field_type_hint") != 0 && strcmp(strategy, "fuzzy") != 0) {
        return false;
    }
    if (strchr(callee_name, '.') != NULL || strstr(callee_name, "::") != NULL) {
        return false;
    }
    if (!file_imports || file_imports->count <= 0) {
        return false;
    }
    if (import_map_binds(import_map_keys, import_map_count, callee_name)) {
        return false;
    }
    bool external_binding = false;
    for (int i = 0; i < file_imports->count; i++) {
        const CBMImport *imp = &file_imports->items[i];
        if (!imp->local_name || !imp->module_path || strcmp(imp->local_name, callee_name) != 0) {
            continue;
        }
        if (specifier_is_relative(imp->module_path) ||
            specifier_names_indexed_package(indexed_packages, imp->module_path) ||
            specifier_names_declared_package(declared_packages, imp->module_path)) {
            return false; /* an in-tree binding for this name — never suppress */
        }
        external_binding = true;
    }
    return external_binding;
}

/* C and C++ are one family for cross-language checks: .h maps to CBM_LANG_CPP
 * in the extension table, so a .c file referencing a symbol declared in its
 * own header would otherwise read as a language boundary. */
static bool c_cpp_family(CBMLanguage lang) {
    return lang == CBM_LANG_C || lang == CBM_LANG_CPP;
}

/* ── Cross-language resolution compatibility ─────────────────────────
 * A name-based registry guess (qualified_suffix / unique_name / suffix_match)
 * carries no import or type evidence, so its answer only stands when the
 * caller's language can actually call the target by that name
 * (cbm_registry_name_guess_vetoed). same_module joins them: module QNs drop
 * the extension, so tests/x.c and tests/x.rs share one module, and a call in
 * the C file found the Rust function by name inside it. C and C++ are one
 * family; every other language is its own. An unknown language on either side
 * (CBM_LANG_COUNT) is compatible with everything: without evidence, no filter.
 * The languages are the DETECTED languages of the calling file and of the
 * defining file, so full, parallel and incremental registries agree. */
bool cbm_lang_resolution_compatible(CBMLanguage caller, CBMLanguage target) {
    if (caller < 0 || caller >= CBM_LANG_COUNT || target < 0 || target >= CBM_LANG_COUNT) {
        return true; /* unknown on either side: no evidence to filter on */
    }
    return caller == target || (c_cpp_family(caller) && c_cpp_family(target));
}

static const char *path_basename(const char *path) {
    if (!path || !path[0]) {
        return path;
    }
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) {
        slash = bslash;
    }
    return slash ? slash + 1 : path;
}

bool cbm_suppress_cross_language_suffix_match(CBMLanguage caller_lang, const char *target_file_path,
                                              const char *strategy) {
    /* Two same-named symbols in different languages: suffix_match picks one
     * winner by import-distance and attaches every bare-name call to it
     * (#725). unique_name is the candidates==1 case (#1572) and is not this
     * guard. */
    if (!strategy || strcmp(strategy, "suffix_match") != 0) {
        return false;
    }
    if (caller_lang == CBM_LANG_COUNT || !target_file_path || !target_file_path[0]) {
        return false;
    }
    CBMLanguage target_lang = cbm_language_for_filename(path_basename(target_file_path));
    if (target_lang == CBM_LANG_COUNT) {
        return false;
    }
    return caller_lang != target_lang;
}

bool cbm_suppress_cross_language_ref(CBMLanguage caller_lang, const char *target_file_path) {
    /* #1928: USAGE / WRITES / READS analog of the CALLS guard above. A
     * variable or field reference resolved by the short-name registry must
     * not cross a language boundary: unlike CALLS, a reference edge carries
     * no import-closure evidence at all — a Rust test's local `event` and a
     * C function's automatic `event` share nothing but the spelling, so
     * EVERY registry strategy is a bare-name guess here and none is exempt.
     * LSP-backed semantic references resolve before the registry fallback
     * and never reach this predicate. C/C++ count as one family (.h maps to
     * CBM_LANG_CPP). */
    if (caller_lang == CBM_LANG_COUNT || !target_file_path || !target_file_path[0]) {
        return false;
    }
    CBMLanguage target_lang = cbm_language_for_filename(path_basename(target_file_path));
    if (target_lang == CBM_LANG_COUNT) {
        return false;
    }
    if (caller_lang == target_lang) {
        return false;
    }
    if (c_cpp_family(caller_lang) && c_cpp_family(target_lang)) {
        return false;
    }
    return true;
}

bool cbm_suppress_bare_field_ref(CBMLanguage lang, bool is_member_access,
                                 const char *target_label) {
    /* #2666: a bare C identifier can never denote a struct field. A struct
     * member is named only as the member half of `a.b`, `a->b` or a designator
     * `.b`, all recorded as field_identifier; a bare C identifier (a macro
     * argument such as RUN_SELECTED_SUITE(mcp), a stray name in an unexpanded
     * macro body) is never one. The extractor strips the receiver before the
     * resolver runs (resolve_lhs_write_name records the trailing field name;
     * is_reference_node records the inner field_identifier), so the reference
     * TEXT is always dot-less and cannot carry the distinction — the recorded
     * is_member_access shape can. Only a reference that was never the member
     * half of a selector is refused a Field bind. The call path already drops
     * a bare C call onto a Field (cbm_call_onto_field_policy).
     *
     * C-gated: a C# or C++ method body legitimately references its own members
     * bare (cp_reads_writes_cs_static_field pins that shape as required), so a
     * global veto would break those languages. A `.h` is parsed as C++ and
     * keeps that behavior. */
    if (lang != CBM_LANG_C || is_member_access || !target_label) {
        return false;
    }
    return strcmp(target_label, "Field") == 0;
}

cbm_field_call_policy_t cbm_call_onto_field_policy(CBMLanguage caller_lang, const char *callee_text,
                                                   const char *target_label,
                                                   const char *target_file_path,
                                                   const char *caller_qn, const char *target_qn) {
    /* The short-name registry holds Field nodes, so a call spelled like some
     * struct member can resolve onto that Field. Three shapes are decided here:
     *   - a caller in another language: nothing but the spelling connects a
     *     Rust `sorted()` to a C struct member. The unique_name exemption of
     *     the CALLS guard (#1572) is about functions; for a Field the #1928
     *     reference rule applies, with its C/C++ family exemption;
     *   - a bare C call (`socket(...)`, a function-pointer parameter
     *     `want(x)`): a bare C name is never a struct member;
     *   - a C or C++ member call (`cb.close(ctx)`, `text.size()`): the type of
     *     the object decides which struct's member is called, never the
     *     member name alone. The C LSP publishes owners in both modes.
     * A bare C++ call keeps its resolution from a method of the member's class
     * (a method body reaches its own members without a selector), and a
     * qualified one when its qualifier is that class (`Box::handler(x)`);
     * `handle(x)` in another class or `std::string(x)` names no member.
     * Every other language keeps its resolution. */
    if (!target_label || strcmp(target_label, "Field") != 0) {
        return CBM_FIELD_CALL_KEEP;
    }
    if (cbm_suppress_cross_language_ref(caller_lang, target_file_path)) {
        return CBM_FIELD_CALL_DROP;
    }
    if (caller_lang != CBM_LANG_C && caller_lang != CBM_LANG_CPP) {
        return CBM_FIELD_CALL_KEEP;
    }
    if (callee_text && (strchr(callee_text, '.') || strstr(callee_text, "->"))) {
        return CBM_FIELD_CALL_BY_OWNER;
    }
    if (caller_lang == CBM_LANG_C) {
        return CBM_FIELD_CALL_DROP;
    }
    const char *name_dot = target_qn ? strrchr(target_qn, '.') : NULL;
    const char *owner = NULL;
    size_t owner_len = 0;
    if (name_dot) {
        owner = name_dot;
        while (owner > target_qn && owner[-1] != '.') {
            owner--;
        }
        owner_len = (size_t)(name_dot - owner);
    }
    const char *colons = NULL;
    for (const char *p = callee_text; p && (p = strstr(p, "::")) != NULL; p += 2) {
        colons = p;
    }
    const char *scope = colons ? callee_text : caller_qn;
    const char *scope_end = colons ? colons : (caller_qn ? caller_qn + strlen(caller_qn) : NULL);
    for (const char *seg = scope; owner_len > 0 && seg && seg < scope_end;) {
        const char *sep = seg;
        while (sep < scope_end && *sep != '.' && *sep != ':') {
            sep++;
        }
        if ((size_t)(sep - seg) == owner_len && strncmp(seg, owner, owner_len) == 0 &&
            (!colons || sep == scope_end)) {
            return CBM_FIELD_CALL_KEEP;
        }
        seg = sep;
        while (seg < scope_end && (*seg == '.' || *seg == ':')) {
            seg++;
        }
    }
    return owner_len > 0 ? CBM_FIELD_CALL_DROP : CBM_FIELD_CALL_KEEP;
}

bool cbm_c_arrow_member_call(CBMLanguage caller_lang, const char *callee_text) {
    if (caller_lang != CBM_LANG_C && caller_lang != CBM_LANG_CPP) {
        return false;
    }
    return callee_text != NULL && strstr(callee_text, "->") != NULL;
}

bool cbm_c_member_rule_file(CBMLanguage lang, const char *rel_path) {
    if (lang == CBM_LANG_C) {
        return true;
    }
    if (lang != CBM_LANG_CPP || !rel_path) {
        return false;
    }
    size_t len = strlen(rel_path);
    return len > PAIR_LEN && strcmp(rel_path + len - PAIR_LEN, ".h") == 0;
}

bool cbm_c_member_binds_by_owner(bool is_c, bool is_member_access) {
    /* The member half of `a.b` / `a->b` is not a name in any C scope: only the
     * type of `a` gives `b` a meaning. Handing the bare `b` to the short-name
     * registry bound whichever Field (or function, or variable) was called
     * `b` -- on this repository 9,150 USAGE and 2,810 WRITES edges onto
     * Fields, 3,976 of the USAGE edges on a name several structs share. Such a
     * reference binds through the C LSP's field-owner rows; an object the LSP
     * could not type binds only a member name that is unique in the project
     * (cbm_registry_unique_field_qn), never one of several.
     *
     * C-gated like the rule above: a C++ method body reaches its own members
     * without a selector, and its member accesses keep the existing
     * resolution. */
    return is_c && is_member_access;
}

/* ── Lifecycle ──────────────────────────────────────────────────── */

cbm_registry_t *cbm_registry_new(void) {
    cbm_registry_t *r = calloc(CBM_ALLOC_ONE, sizeof(cbm_registry_t));
    if (!r) {
        return NULL;
    }
    r->exact = cbm_ht_create(CBM_SZ_1K);
    r->by_name = cbm_ht_create(CBM_SZ_512);
    return r;
}

static void free_label(const char *key, void *value, void *ud) {
    (void)ud;
    (void)value; /* interned in the registry's label_pool */
    free((void *)key);
}

static void free_qn_array(const char *key, void *value, void *ud) {
    (void)ud;
    qn_array_t *arr = value;
    if (arr) {
        /* items borrow the exact map's keys — freed there, not here */
        cbm_free(CBM_MEM_CLASS_DYN_ARRAY, arr->is_test);
        cbm_free(CBM_MEM_CLASS_DYN_ARRAY, arr->lang);
        cbm_da_free(arr);
        free(arr);
    }
    free((void *)key);
}

static void free_scope_name(const char *key, void *value, void *ud) {
    (void)ud;
    cbm_free(CBM_MEM_CLASS_OTHER, value);
    cbm_free(CBM_MEM_CLASS_OTHER, (void *)key);
}

void cbm_registry_free(cbm_registry_t *r) {
    if (!r) {
        return;
    }
    /* by_name first: its items borrow exact's keys. */
    cbm_ht_foreach(r->by_name, free_qn_array, NULL);
    cbm_ht_free(r->by_name);
    if (r->scope_names) {
        cbm_ht_foreach(r->scope_names, free_scope_name, NULL);
        cbm_ht_free(r->scope_names);
    }
    cbm_ht_free(r->file_scope_defs); /* keys borrowed from exact */
    cbm_ht_foreach(r->exact, free_label, NULL);
    cbm_ht_free(r->exact);
    for (int i = 0; i < r->label_pool_n; i++) {
        free(r->label_pool[i]);
    }
    free(r);
}

/* ── Registration ────────────────────────────────────────────────── */

/* Record `owned_qn` in the by-name bucket for `key`, keeping the bucket's
 * is_test and lang side arrays in step with its entries.
 *
 * No array dedup needed: cbm_registry_add's exact-map check guarantees the QN
 * is new, and it calls this at most once per distinct key. */
static void index_under_name(cbm_registry_t *r, const char *key, const char *owned_qn, bool is_test,
                             CBMLanguage lang) {
    qn_array_t *arr = cbm_ht_get(r->by_name, key);
    if (!arr) {
        arr = calloc(CBM_ALLOC_ONE, sizeof(qn_array_t));
        cbm_ht_set(r->by_name, strdup(key), arr);
    }
    int before = arr->count;
    cbm_da_push(arr, (char *)owned_qn);
    if (arr->count == before) {
        return; /* the name could not be recorded: no verdict to store */
    }
    if (arr->count > arr->is_test_cap) {
        int want = arr->cap > 0 ? arr->cap : arr->count;
        uint8_t *grown =
            cbm_realloc(CBM_MEM_CLASS_DYN_ARRAY, arr->is_test, (size_t)want * sizeof(uint8_t));
        if (grown) {
            arr->is_test = grown;
            uint8_t *grown_lang =
                cbm_realloc(CBM_MEM_CLASS_DYN_ARRAY, arr->lang, (size_t)want * sizeof(uint8_t));
            /* Both side arrays share is_test_cap: on failure it stays below
             * count, and the entry is dropped below. */
            if (grown_lang) {
                arr->lang = grown_lang;
                arr->is_test_cap = want;
            }
        }
    }
    if (arr->count > arr->is_test_cap) {
        /* The verdict can no longer be recomputed from the QN, so an entry
         * without one would be scored as non-test and outrank real code. Drop
         * it instead: one missing candidate beats a wrong winner. The language
         * shares is_test_cap, so the drop covers it as well. */
        arr->count = before;
        cbm_log_warn("registry.verdict_alloc_failed", "key", key);
        return;
    }
    arr->is_test[arr->count - SKIP_ONE] = is_test ? 1 : 0;
    arr->lang[arr->count - SKIP_ONE] =
        (uint8_t)(lang >= 0 && lang < CBM_LANG_COUNT ? lang : CBM_LANG_COUNT);
}

/* Record `qualified_name` in the exact map. Returns the registry's owned copy
 * of the QN, or NULL when it is already registered or cannot be recorded. */
static const char *registry_add_exact(cbm_registry_t *r, const char *qualified_name,
                                      const char *label) {
    /* Check for duplicate */
    if (cbm_ht_get(r->exact, qualified_name)) {
        return NULL;
    }

    /* Intern the label (bounded set; linear scan is fine at this size). */
    const char *interned = NULL;
    for (int i = 0; i < r->label_pool_n; i++) {
        if (strcmp(r->label_pool[i], label) == 0) {
            interned = r->label_pool[i];
            break;
        }
    }
    if (!interned && r->label_pool_n < (int)(sizeof(r->label_pool) / sizeof(r->label_pool[0]))) {
        r->label_pool[r->label_pool_n] = strdup(label);
        interned = r->label_pool[r->label_pool_n];
        r->label_pool_n++;
    }
    if (!interned) {
        return NULL; /* pool exhausted (cannot happen with sane label sets) */
    }

    /* Store in exact map: QN → interned label. The key is the registry's ONE
     * owned copy of the QN; by_name borrows it (same lifetime) instead
     * of a second strdup — this pair of copies was ~280 MB on the kernel. */
    cbm_ht_set(r->exact, strdup(qualified_name), (void *)interned);
    return cbm_ht_get_key(r->exact, qualified_name);
}

void cbm_registry_add(cbm_registry_t *r, const char *name, const char *qualified_name,
                      const char *label, bool is_test) {
    cbm_registry_add_lang_in_module(r, name, qualified_name, label, CBM_LANG_COUNT, 0, is_test);
}

void cbm_registry_add_lang(cbm_registry_t *r, const char *name, const char *qualified_name,
                           const char *label, CBMLanguage lang, bool is_test) {
    cbm_registry_add_lang_in_module(r, name, qualified_name, label, lang, 0, is_test);
}

void cbm_registry_add_lang_in_module(cbm_registry_t *r, const char *name,
                                     const char *qualified_name, const char *label,
                                     CBMLanguage lang, size_t module_prefix_len, bool is_test) {
    if (!r || !qualified_name || !label) {
        return;
    }
    const char *owned_qn = registry_add_exact(r, qualified_name, label);
    if (!owned_qn) {
        return;
    }
    size_t qn_len = strlen(owned_qn);
    if (c_cpp_family(lang) && module_prefix_len > 0 && module_prefix_len < qn_len &&
        owned_qn[module_prefix_len] == '.') {
        const char *last = strrchr(owned_qn, '.');
        if (last == owned_qn + module_prefix_len) {
            if (!r->file_scope_defs) {
                r->file_scope_defs = cbm_ht_create(CBM_SZ_1K);
            }
            if (r->file_scope_defs) {
                cbm_ht_set(r->file_scope_defs, owned_qn, (void *)owned_qn);
            }
        }
        for (const char *seg = owned_qn + module_prefix_len + SKIP_ONE; seg < last;) {
            const char *end = strchr(seg, '.');
            const char *args = memchr(seg, '<', (size_t)(end - seg));
            size_t seg_len = (size_t)((args ? args : end) - seg);
            char scope[CBM_SZ_256];
            if (seg_len > 0 && seg_len < sizeof(scope)) {
                memcpy(scope, seg, seg_len);
                scope[seg_len] = '\0';
                if (!r->scope_names) {
                    r->scope_names = cbm_ht_create(CBM_SZ_256);
                }
                if (r->scope_names && !cbm_ht_get(r->scope_names, scope)) {
                    char *key = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, scope);
                    char *value = cbm_mem_strdup(CBM_MEM_CLASS_OTHER, scope);
                    if (key && value) {
                        cbm_ht_set(r->scope_names, key, value);
                    } else {
                        if (key) {
                            cbm_free(CBM_MEM_CLASS_OTHER, key);
                        }
                        if (value) {
                            cbm_free(CBM_MEM_CLASS_OTHER, value);
                        }
                    }
                }
            }
            seg = end + SKIP_ONE;
        }
    }

    /* Index the symbol under the QN's last dot segment, and additionally under
     * the name its caller passed when that segment carries a '#' fence.
     *
     * The derived key is the one every language has always used and it stays
     * unconditional, so a grammar whose QNs carry no '#' is byte-identical to
     * before this commit. The second key exists for one shape: a fenced tail is
     * a literal string no bare callee is ever written as. A QN such as
     * "proj.lib.add#cfg(test)" (Rust cfg twins were minted that way until they
     * became variants of one definition) would otherwise be filed under the
     * whole string "add#cfg(test)" — simple_name() has no '#' handling — where
     * no bare `add` callee could reach it.
     *
     * Gating on the fence rather than on the file's language is what makes
     * "unchanged for every other grammar" checkable instead of asserted. Every
     * by-name lookup keys through simple_name(), which splits on '.' and "::"
     * only, so a passed name that differs from the derived key by anything
     * OTHER than a fence is a key no lookup can reach.
     *
     * `name` is NULL or empty only for callers that have no symbol name to
     * give; those have the derived key and nothing else.
     *
     * A signature-qualified callable (#2061) is indexed by its bare `name` in
     * place of the derived key, so every overload shares one bucket; any other
     * QN keeps its historical last-segment key. */
    const char *derived = simple_name(qualified_name);
    const char *primary =
        name && cbm_qn_callable_base_len_named(owned_qn, name) < strlen(owned_qn) ? name : derived;
    index_under_name(r, primary, owned_qn, is_test, lang);
    /* '#' is a QN fence; no extractor mints one for a REGISTERED definition
     * today (Rust cfg twins are variants of one plain QN; a C macro's QN ends in
     * "#macro", but Macro is no registry label, so it never gets here). A
     * grammar that starts minting a '#' opts into this second key by doing so, whatever it means by
     * the fence: its symbols become reachable under the passed name as well,
     * and they share that name's bucket with everything else filed under it.
     * The passed name is compared with the key already written: a
     * signature-qualified callable is filed under `name` already, and its
     * capped suffix may carry a '#' of its own. */
    if (name && name[0] && strchr(derived, '#') && strcmp(name, primary) != 0) {
        index_under_name(r, name, owned_qn, is_test, lang);
    }
}

/* ── Lookup ──────────────────────────────────────────────────────── */

bool cbm_registry_exists(const cbm_registry_t *r, const char *qn) {
    if (!r || !qn) {
        return false;
    }
    return cbm_ht_get(r->exact, qn) != NULL;
}

const char *cbm_registry_label_of(const cbm_registry_t *r, const char *qn) {
    if (!r || !qn) {
        return NULL;
    }
    return cbm_ht_get(r->exact, qn);
}

const char *cbm_registry_value_target(const cbm_registry_t *r, const char *qn) {
    const char *label = cbm_registry_label_of(r, qn);
    if (!label || strcmp(label, "Method") != 0) {
        return qn;
    }
    char twin[CBM_SZ_1K];
    int n = snprintf(twin, sizeof(twin), "%s#field", qn);
    if (n < 0 || (size_t)n >= sizeof(twin)) {
        return qn;
    }
    const char *owned = cbm_ht_get_key(r->exact, twin);
    return owned ? owned : qn;
}

int cbm_registry_find_by_name(const cbm_registry_t *r, const char *name, const char ***out,
                              int *count) {
    if (!r || !out || !count) {
        return CBM_NOT_FOUND;
    }
    qn_array_t *arr = cbm_ht_get(r->by_name, name);
    if (arr && arr->count > 0) {
        *out = (const char **)arr->items;
        *count = arr->count;
    } else {
        *out = NULL;
        *count = 0;
    }
    return 0;
}

const char *cbm_registry_unique_field_qn(const cbm_registry_t *r, const char *member_name) {
    /* A member name that exactly one Field in the whole project carries names
     * that Field without any choice being made. This is what an untyped C
     * member access may still bind: the defect in bare-name member resolution
     * was the arbitrary pick among SEVERAL same-named members (kernel: 359,236
     * of the edges a typed rule alone dropped were onto such a unique name).
     * Only Fields are candidates -- a function or variable of the same name
     * can never be what `a.b` means -- and two of them bind nothing. */
    const char **qns = NULL;
    int count = 0;
    if (!member_name || cbm_registry_find_by_name(r, member_name, &qns, &count) != 0 || !qns) {
        return NULL;
    }
    const char *only = NULL;
    for (int i = 0; i < count; i++) {
        const char *label = qns[i] ? cbm_registry_label_of(r, qns[i]) : NULL;
        if (!label || strcmp(label, "Field") != 0) {
            continue;
        }
        if (only) {
            return NULL;
        }
        only = qns[i];
    }
    return only;
}

int cbm_registry_size(const cbm_registry_t *r) {
    return r ? (int)cbm_ht_count(r->exact) : 0;
}

/* ── Resolution ──────────────────────────────────────────────────── */

static const char *import_map_lookup(const char *name, const char **keys, const char **vals,
                                     int count) {
    if (!keys || !vals || count <= 0)
        return NULL;
    if (_import_map_cache)
        return (const char *)cbm_ht_get(_import_map_cache, name);
    for (int i = 0; i < count; i++) {
        if (keys[i] && strcmp(keys[i], name) == 0)
            return vals[i];
    }
    return NULL;
}

/* Strategy 1: Import map lookup (exact → suffix fallback) */
static cbm_resolution_t resolve_import_map(const cbm_registry_t *r, const char *prefix,
                                           const char *suffix, const char **keys, const char **vals,
                                           int map_count) {
    if (!keys || !vals || map_count <= 0) {
        return empty_result();
    }
    /* A wildcard import (`use m::*`) binds no local name: its "*" entry only
     * makes the module import-reachable for the strategies below. */
    if (strcmp(prefix, "*") == 0) {
        return empty_result();
    }

    const char *resolved = import_map_lookup(prefix, keys, vals, map_count);
    if (!resolved) {
        return empty_result();
    }

    /* Build candidate: resolved.suffix or resolved.prefix.
     * When the callee has a dot ("pkg.Func"), prefix="pkg" is the import key
     * and suffix="Func" is the function name, so the target QN is
     * resolved.Func. When the callee is bare ("requireAdmin"), prefix IS the
     * function name and suffix is NULL, so the target QN must be
     * resolved.requireAdmin — not just resolved, which would point at the
     * module node and miss the function entirely. */
    /* Direct hit ONLY for suffix-less callees (an aliased direct-symbol
     * import called bare: `use m::f as g; g()` — #875/#979). With a suffix present
     * (`imported.method()`), returning the bare base here would swallow
     * the suffix and bind the call to the imported symbol's own node
     * (a Variable/Class/module) instead of base.method — exactly the
     * mis-resolution the comment above warns about (#1000). */
    if (!suffix || !suffix[0]) {
        const char *direct = cbm_ht_get_key(r->exact, resolved);
        if (direct) {
            return (cbm_resolution_t){direct, "import_map", CONF_IMPORT_MAP, REG_RESOLVED};
        }
    }
    char candidate[CBM_SZ_512];
    if (suffix && suffix[0]) {
        snprintf(candidate, sizeof(candidate), "%s.%s", resolved, suffix);
    } else {
        snprintf(candidate, sizeof(candidate), "%s.%s", resolved, prefix);
    }
    /* Use cbm_ht_get_key to get the persistent heap-owned key string. */
    const char *stored_key = cbm_ht_get_key(r->exact, candidate);
    if (stored_key) {
        return (cbm_resolution_t){stored_key, "import_map", CONF_IMPORT_MAP, REG_RESOLVED};
    }

    /* import_map_suffix fallback: find a QN starting with resolved+"." and
     * ending with "."+suffix. Any such QN's last segment equals the last
     * segment of suffix, so probe the by_name index and tail-check the (few)
     * candidates instead of cbm_ht_foreach over the WHOLE exact table per
     * unresolved call. */
    if (suffix && suffix[0]) {
        char resolved_dot[CBM_SZ_512];
        char dot_suffix[CBM_SZ_256];
        snprintf(resolved_dot, sizeof(resolved_dot), "%s.", resolved);
        snprintf(dot_suffix, sizeof(dot_suffix), ".%s", suffix);
        qn_array_t *arr = cbm_ht_get(r->by_name, simple_name(suffix));
        if (arr) {
            size_t rd_len = strlen(resolved_dot);
            size_t ds_len = strlen(dot_suffix);
            for (int i = 0; i < arr->count; i++) {
                const char *qn = arr->items[i];
                size_t klen = strlen(qn);
                if (klen >= rd_len + ds_len && strncmp(qn, resolved_dot, rd_len) == 0 &&
                    strcmp(qn + klen - ds_len, dot_suffix) == 0) {
                    return (cbm_resolution_t){qn, "import_map_suffix", CONF_IMPORT_MAP_SUFFIX,
                                              REG_RESOLVED};
                }
            }
        }
    }
    return empty_result();
}

/* Exact same-module lookup without ever hashing a truncated candidate. The
 * long path uses the canonical short-name bucket, not heuristic name limits. */
static const char *same_module_candidate(const cbm_registry_t *r, const char *module_qn,
                                         size_t scope_len, const char *name) {
    if (!module_qn || !name)
        return NULL;
    size_t name_len = strlen(name);
    char candidate[CBM_SZ_512];
    if (scope_len < sizeof(candidate) && name_len < sizeof(candidate) - scope_len - 1) {
        memcpy(candidate, module_qn, scope_len);
        candidate[scope_len] = '.';
        memcpy(candidate + scope_len + 1, name, name_len + 1);
        return cbm_ht_get_key(r->exact, candidate);
    }
    qn_array_t *arr = (qn_array_t *)cbm_ht_get(r->by_name, simple_name(name));
    if (!arr)
        return NULL;
    for (int i = 0; i < arr->count; i++) {
        const char *qn = arr->items[i];
        if (!qn)
            continue;
        size_t qn_len = strlen(qn);
        if (qn_len > scope_len && qn_len - scope_len - 1 == name_len &&
            memcmp(qn, module_qn, scope_len) == 0 && qn[scope_len] == '.' &&
            memcmp(qn + scope_len + 1, name, name_len) == 0)
            return qn;
    }
    return NULL;
}

/* Strategy 2: Same-module match. */
static cbm_resolution_t resolve_same_module(const cbm_registry_t *r, const char *callee_name,
                                            const char *suffix, const char *module_qn) {
    size_t scope_len = module_qn ? strlen(module_qn) : 0;
    const char *stored_key = same_module_candidate(r, module_qn, scope_len, callee_name);
    if (!stored_key && suffix && suffix[0])
        stored_key = same_module_candidate(r, module_qn, scope_len, suffix);
    if (stored_key)
        return (cbm_resolution_t){stored_key, "same_module", CONF_SAME_MODULE, REG_RESOLVED};
    return empty_result();
}

/* Strategy 4: multiple candidates with import filtering. `caller_test`: see
 * best_by_import_distance. */
static cbm_resolution_t resolve_multi_with_imports(const cbm_registry_t *r, const qn_array_t *arr,
                                                   const char *module_qn, const char **import_vals,
                                                   int import_count, bool caller_test) {
    const char *filtered[CBM_SZ_256];
    uint8_t filtered_test[CBM_SZ_256];
    uint8_t filtered_lang[CBM_SZ_256];
    const uint8_t *flags = qn_test_flags(arr);
    const uint8_t *langs = qn_lang_flags(arr);
    int fcount = 0;
    for (int i = 0; i < arr->count && fcount < CBM_SZ_256; i++) {
        if (is_import_reachable(arr->items[i], import_vals, import_count)) {
            filtered_test[fcount] = flags[i];
            filtered_lang[fcount] = langs[i];
            filtered[fcount] = arr->items[i];
            fcount++;
        }
    }
    if (fcount == SKIP_ONE) {
        double conf = candidate_count_penalty(CONF_SUFFIX_MATCH, arr->count);
        return (cbm_resolution_t){filtered[0], "suffix_match", conf, arr->count};
    }
    if (fcount > SKIP_ONE) {
        const char *best = best_by_import_distance(r, filtered, filtered_test, filtered_lang,
                                                   fcount, module_qn, caller_test);
        if (best) {
            double conf = candidate_count_penalty(CONF_SUFFIX_MATCH, fcount);
            return (cbm_resolution_t){best, "suffix_match", conf, fcount};
        }
    }
    /* No import-reachable — use all candidates with penalty */
    const char *best =
        best_by_import_distance(r, (const char **)arr->items, qn_test_flags(arr),
                                qn_lang_flags(arr), arr->count, module_qn, caller_test);
    if (best) {
        double conf = candidate_count_penalty(CONF_SUFFIX_MATCH * REG_HALF_PENALTY, arr->count);
        return (cbm_resolution_t){best, "suffix_match", conf, arr->count};
    }
    return empty_result();
}

/* Confidence for a full qualified-tail match (Strategy 3.5). A package- or
 * namespace-qualified callee that uniquely matches one candidate's full tail is
 * as trustworthy as a same-module hit. */
#define CONF_QUALIFIED_SUFFIX 0.90

/* When a callee is package/namespace-qualified (Foo::Bar::sub or Foo.Bar.sub),
 * disambiguate among same-simple-name candidates by matching the FULL qualified
 * tail against each candidate QN at a segment boundary. Returns the sole
 * candidate whose QN equals or ends with ".<dotted-callee>", or NULL when zero
 * or several candidates match (the caller then falls back to bare-name scoring).
 *
 * Fixes qualified cross-file calls collapsing onto one namespace when the bare
 * symbol name is defined in several — e.g. C++'s Foo::Bar::run and Foo::Baz::run
 * both reduce to "run", so the bare-name scorer would route every caller to a
 * single winner. Language agnostic: callees with no separator return NULL and
 * leave behavior unchanged. */

static const char *qualified_suffix_match(const qn_array_t *arr, const char *callee_name,
                                          const cbm_registry_t *skip_members_of) {
    /* Normalize "::" → "." so the tail composes with dotted candidate QNs. */
    char dotted[CBM_SZ_512];
    size_t w = 0;
    for (const char *s = callee_name; *s && w + SKIP_ONE < sizeof(dotted);) {
        if (s[0] == ':' && s[1] == ':') {
            dotted[w++] = '.';
            s += 2;
        } else {
            dotted[w++] = *s++;
        }
    }
    dotted[w] = '\0';
    /* Must be qualified (contain a '.') — a bare name matches every candidate
     * and carries no disambiguating signal. */
    if (!strchr(dotted, '.')) {
        return NULL;
    }
    const char *match = NULL;
    for (int i = 0; i < arr->count; i++) {
        const char *qn = arr->items[i];
        size_t qlen = strlen(qn);
        const char *tail = qlen >= w ? qn + (qlen - w) : NULL;
        /* A lookup that cannot name a member leaves Field and Method
         * candidates out of the count, as candidates_without_members does. */
        if (skip_members_of) {
            const char *label = cbm_registry_label_of(skip_members_of, qn);
            if (label && (strcmp(label, "Field") == 0 || strcmp(label, "Method") == 0)) {
                continue;
            }
        }
        /* Segment boundary: tail is the whole QN or is preceded by '.'. */
        if (!tail || strcmp(tail, dotted) != 0 || (tail != qn && tail[-1] != '.')) {
            continue;
        }
        if (match) {
            return NULL; /* ambiguous — more than one qualified tail matches */
        }
        match = qn;
    }
    return match;
}

/* True when the first segment of the dotted chain `dotted` is one of C#'s
 * built-in type keywords (int, string, bool, ...; nint and nuint since C# 9).
 * Closed list: these words are grammar, not a naming heuristic. `dynamic` is
 * not on it: the type has no static members, so `dynamic.X` is a variable
 * named `dynamic` and stays an ordinary lower-case value root. */
static bool cs_type_keyword_root(const char *dotted) {
    static const char *const keywords[] = {
        "bool",  "byte",   "char",  "decimal", "double", "float", "int",   "long",   "nint",
        "nuint", "object", "sbyte", "short",   "string", "uint",  "ulong", "ushort", "void",
    };
    const char *dot = strchr(dotted, '.');
    size_t len = dot ? (size_t)(dot - dotted) : strlen(dotted);
    for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
        if (strlen(keywords[i]) == len && strncmp(dotted, keywords[i], len) == 0) {
            return true;
        }
    }
    return false;
}

/* A dotted callee whose FIRST segment starts upper-case names a type — URLSession,
 * Calendar, JSONEncoder. That receiver chain is evidence the bare-name scorers
 * throw away, and throwing it away binds a library's URLSession.shared.data to
 * a project's own PickedFile.data: high confidence, and nothing in the graph
 * shows it is wrong. Require instead that the candidate's own parent segment
 * appears somewhere in the chain. Calendar.utcGregorian.startOfDayUTC resolving
 * to AuthDTOs.Calendar.startOfDayUTC passes, because Calendar is in the chain.
 *
 * Only an upper-case first segment is guarded here. A lower-case root names a
 * value (vm.load, http.Get, os.path.join) whose declared type the chain does
 * not show, so the chain proves nothing there and the call passes through
 * unchanged; on the CALLS path value_receiver_blind judges it instead. A
 * callee with no separator passes through as well.
 *
 * One exception, for C# CALLS only (#2121): C# spells its built-in types as
 * lower-case keywords, so in `int.TryParse` or `string.Join` the root names a
 * type and gets the same check (cs_type_keyword_root). `lang` is the calling
 * file's language on the CALLS path (cbm_registry_resolve_call_lang) and
 * CBM_LANG_COUNT on every other resolve. Elsewhere these words are ordinary
 * identifiers, so a variable named `object` stays a value root there.
 *
 * Otherwise language agnostic by design: every language that writes receiver
 * chains gains the same protection. */
bool cbm_registry_scope_judgeable(const cbm_registry_t *r, const char *scope, size_t len,
                                  const char *candidate_qn) {
    char name[CBM_SZ_256];
    if (!r || !r->scope_names || !scope || !candidate_qn || len == 0 || len >= sizeof(name) ||
        (r->file_scope_defs && cbm_ht_get(r->file_scope_defs, candidate_qn))) {
        return false;
    }
    memcpy(name, scope, len);
    name[len] = '\0';
    if (!cbm_ht_get(r->scope_names, name)) {
        return false;
    }
    const qn_array_t *same = cbm_ht_get(r->by_name, name);
    for (int i = 0; same && i < same->count; i++) {
        if (cbm_label_is_type_like(cbm_registry_label_of(r, same->items[i]))) {
            return false;
        }
    }
    return true;
}

static bool receiver_chain_admits(const cbm_registry_t *r, const char *callee_name,
                                  const char *candidate_qn, CBMLanguage lang, bool std_scope_only,
                                  bool candidate_in_caller_file) {
    bool c_family = c_cpp_family(lang);
    const char *root =
        callee_name[0] == ':' && callee_name[1] == ':' ? callee_name + 2 : callee_name;
    const char *root_end = root;
    int depth = 0;
    for (; *root_end; root_end++) {
        char c = *root_end;
        if (c == '<') {
            depth++;
        } else if (c == '>' && depth > 0) {
            depth--;
        } else if (depth == 0 && !(c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                                   (c >= 'A' && c <= 'Z'))) {
            break;
        }
    }
    bool lower_scope = c_family && root_end > root && (*root < 'A' || *root > 'Z') &&
                       root_end[0] == ':' && root_end[1] == ':';
    bool std_root = lower_scope && root_end - root == 3 && strncmp(root, "std", 3) == 0;
    const char *root_args = memchr(root, '<', (size_t)(root_end - root));
    const char *access = strchr(root_end, '.');
    bool value_access = access != NULL;
    for (const char *s = root_end; value_access && s < access; s++) {
        value_access =
            *s != '(' && *s != '<' && !(s[0] == ':' && s[1] == ':' && s[2] >= 'A' && s[2] <= 'Z');
    }
    bool scope_qualified =
        lower_scope &&
        (std_root ||
         (!candidate_in_caller_file && !value_access &&
          cbm_registry_scope_judgeable(r, root, (size_t)((root_args ? root_args : root_end) - root),
                                       candidate_qn)));
    if (std_scope_only && !std_root) {
        return true;
    }
    depth = 0;
    /* Normalize "::" -> "." so the chain composes with dotted candidate QNs,
     * the same way qualified_suffix_match does. */
    char dotted[CBM_SZ_512];
    size_t w = 0;
    for (const char *s = callee_name; *s && w + SKIP_ONE < sizeof(dotted);) {
        if (scope_qualified && *s == '<') {
            depth++;
        } else if (scope_qualified && *s == '>' && depth > 0) {
            depth--;
        }
        if (depth == 0 && s[0] == ':' && s[1] == ':') {
            dotted[w++] = '.';
            s += 2;
        } else {
            dotted[w++] = *s++;
        }
    }
    dotted[w] = '\0';

    const char *chain = scope_qualified && dotted[0] == '.' ? dotted + SKIP_ONE : dotted;
    const char *last_dot = strrchr(chain, '.');
    if (!last_dot) {
        return true; /* bare name — no receiver chain to judge */
    }
    bool value_root = (chain[0] < 'A' || chain[0] > 'Z') &&
                      !(lang == CBM_LANG_CSHARP && cs_type_keyword_root(chain));
    if (!scope_qualified && value_root) {
        return true; /* lower-case root names a value, not a type */
    }
    /* A name written in capitals with underscores is a constant holding a
     * value, not a type: ISO_4217_URL.lower is a string's own method. JSON and
     * URL carry no underscore and stay guarded. */
    int has_underscore = 0;
    int all_caps = 1;
    for (size_t i = 0; chain[i] && chain[i] != '.'; i++) {
        if (chain[i] == '_') {
            has_underscore = 1;
        } else if (chain[i] >= 'a' && chain[i] <= 'z') {
            all_caps = 0;
            break;
        }
    }
    if (!scope_qualified && all_caps && has_underscore) {
        return true;
    }

    /* The candidate's ancestry: every segment before its final name. */
    const char *cand_last = strrchr(candidate_qn, '.');
    if (std_root) {
        const char *qual = last_dot;
        while (qual > chain && qual[-1] != '.') {
            qual--;
        }
        const char *parent = cand_last;
        while (parent && parent > candidate_qn && parent[-1] != '.') {
            parent--;
        }
        if (!parent || parent == cand_last) {
            return false;
        }
        const char *side[2] = {qual, parent};
        size_t side_len[2] = {(size_t)(last_dot - qual), (size_t)(cand_last - parent)};
        const char *args[2] = {memchr(qual, '<', side_len[0]), memchr(parent, '<', side_len[1])};
        size_t base_len[2] = {args[0] ? (size_t)(args[0] - qual) : side_len[0],
                              args[1] ? (size_t)(args[1] - parent) : side_len[1]};
        bool same_base = base_len[0] == base_len[1] && strncmp(qual, parent, base_len[0]) == 0;
        const char *seg_end = cand_last;
        for (const char *seg = parent;
             !same_base && !args[1] && seg > candidate_qn && seg[0] == '_' &&
             (seg[1] == '_' || (seg[1] >= 'A' && seg[1] <= 'Z')) &&
             cbm_registry_scope_judgeable(r, seg, (size_t)(seg_end - seg), candidate_qn);) {
            seg_end = seg - SKIP_ONE;
            seg = seg_end;
            while (seg > candidate_qn && seg[-1] != '.') {
                seg--;
            }
            same_base =
                base_len[0] == (size_t)(seg_end - seg) && strncmp(qual, seg, base_len[0]) == 0;
        }
        if (!same_base) {
            return false;
        }
        if (!args[0] || !args[1]) {
            return true;
        }
        size_t at[2] = {base_len[0], base_len[1]};
        for (;;) {
            for (int k = 0; k < 2; k++) {
                for (bool skipped = true; skipped;) {
                    size_t ident = at[k];
                    for (; ident < side_len[k]; ident++) {
                        char ch = side[k][ident];
                        if (!(ch == '_' || (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
                              (ch >= 'A' && ch <= 'Z'))) {
                            break;
                        }
                    }
                    skipped = at[k] < side_len[k] && side[k][at[k]] == ' ';
                    if (skipped) {
                        at[k]++;
                    } else if (ident > at[k] && ident + 1 < side_len[k] && side[k][ident] == ':' &&
                               side[k][ident + 1] == ':') {
                        at[k] = ident + 2;
                        skipped = true;
                    }
                }
            }
            if (at[0] == side_len[0] || at[1] == side_len[1]) {
                return at[0] == side_len[0] && at[1] == side_len[1];
            }
            if (side[0][at[0]] != side[1][at[1]]) {
                return false;
            }
            at[0]++;
            at[1]++;
        }
    }
    if (!cand_last || cand_last == candidate_qn) {
        return true; /* top-level candidate — no ancestry to look for */
    }

    /* Walk the chain — every segment before the final callee name. A trailing
     * "()" is dropped so JSONEncoder().encode reads as JSONEncoder. A chain
     * segment admits the candidate when it names ANY segment of the candidate's
     * ancestry, not only the immediate parent: Settings.builder().putList binds
     * settings.Settings.Builder.putList because Settings owns Builder, and
     * RequestOptions.DEFAULT.toBuilder().setWarningsHandler binds
     * RequestOptions.Builder.setWarningsHandler the same way.
     * A foreign root still finds nothing in the ancestry — Base64.getEncoder
     * does not admit DocOffsetsCodec.getEncoder, URLSession.shared.data does
     * not admit PickedFile.data — so the #1893 refusals hold. */
    for (const char *seg = chain; seg < last_dot;) {
        const char *end = strchr(seg, '.');
        size_t len = (size_t)(end - seg);
        if (len >= 2 && seg[len - 2] == '(' && seg[len - 1] == ')') {
            len -= 2; /* an empty "()" — JSONEncoder().encode names JSONEncoder */
        }
        const char *seg_args = scope_qualified ? (const char *)memchr(seg, '<', len) : NULL;
        if (seg_args) {
            len = (size_t)(seg_args - seg);
        }
        for (const char *anc = candidate_qn; anc < cand_last;) {
            const char *anc_end = strchr(anc, '.');
            size_t anc_len = (size_t)(anc_end - anc);
            const char *anc_args = scope_qualified ? (const char *)memchr(anc, '<', anc_len) : NULL;
            if (anc_args) {
                anc_len = (size_t)(anc_args - anc);
            }
            if (anc_len == len && len > 0 && strncmp(seg, anc, len) == 0) {
                return true;
            }
            anc = anc_end + SKIP_ONE;
        }
        seg = end + SKIP_ONE;
    }
    return false;
}

/* A receiver ROOT that is the calling object or its class hierarchy: a call
 * through it names a member the caller's own class defines or inherits, so
 * its receiver is not unknown. `this_` and `_this` are the local aliases of
 * `this` generated protobuf code uses. Lower-case
 * spellings only; an upper-case root (Self, Me, MyBase) stays with
 * receiver_chain_admits as before. */
static bool self_receiver_root(const char *root, size_t len) {
    static const char *const roots[] = {"this", "self", "cls", "super", "base", "this_", "_this"};
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
        if (strlen(roots[i]) == len && strncmp(root, roots[i], len) == 0) {
            return true;
        }
    }
    return false;
}

static bool ascii_is_upper(char c) {
    return c >= 'A' && c <= 'Z';
}

static char ascii_upper(char c) {
    return c >= 'a' && c <= 'z' ? (char)(c - ('a' - 'A')) : c;
}

static bool ascii_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* One receiver-chain segment, normalized for naming: surrounding whitespace,
 * a constructor's `new `, a call's or an index's trailing `(...)` / `[...]`
 * dropped, then a field prefix `_` / `m_` and a trailing number
 * (`context2`). */
typedef struct {
    const char *text;
    size_t len;
} gate_seg_t;

static gate_seg_t gate_segment(const char *seg, size_t len) {
    while (len > 0 && ascii_is_space(seg[0])) {
        seg++;
        len--;
    }
    static const char ctor[] = "new ";
    if (len > sizeof(ctor) - SKIP_ONE && strncmp(seg, ctor, sizeof(ctor) - SKIP_ONE) == 0) {
        seg += sizeof(ctor) - SKIP_ONE;
        len -= sizeof(ctor) - SKIP_ONE;
    }
    for (size_t i = 0; i < len; i++) {
        if (seg[i] == '(' || seg[i] == '[' || seg[i] == '<') {
            len = i;
            break;
        }
    }
    while (len > 0 && ascii_is_space(seg[len - 1])) {
        len--;
    }
    if (len > 0 && (seg[0] == '_' || seg[0] == '$')) {
        seg++;
        len--;
    }
    if (len > 2 && seg[0] == 'm' && seg[1] == '_') {
        seg += 2;
        len -= 2;
    }
    while (len > 1 && seg[len - 1] >= '0' && seg[len - 1] <= '9') {
        len--;
    }
    return (gate_seg_t){seg, len};
}

/* A name split into words at `_` / `-` and at camel-case boundaries:
 * fetchSize -> fetch|size, JSONParser -> JSON|parser, flagd_ui -> flagd|ui,
 * otel_guard -> otel|guard. Compared case-blind, word by word. */
enum { GATE_WORDS_MAX = 16, GATE_WORDS_MIN_CHARS = 3 };

typedef struct {
    const char *at[GATE_WORDS_MAX];
    size_t len[GATE_WORDS_MAX];
    int n;
    size_t chars;
} gate_words_t;

static bool ascii_is_lower_or_digit(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

static bool gate_word_sep(char c) {
    return c == '_' || c == '-' || c == '$';
}

static void gate_words(const char *s, size_t len, gate_words_t *out) {
    out->n = 0;
    out->chars = 0;
    size_t i = 0;
    while (i < len && out->n < GATE_WORDS_MAX) {
        while (i < len && gate_word_sep(s[i])) {
            i++;
        }
        if (i >= len) {
            break;
        }
        size_t start = i++;
        while (i < len && !gate_word_sep(s[i])) {
            bool acronym_end = ascii_is_upper(s[i - 1]) && i + SKIP_ONE < len &&
                               s[i + SKIP_ONE] >= 'a' && s[i + SKIP_ONE] <= 'z';
            if (ascii_is_upper(s[i]) && (ascii_is_lower_or_digit(s[i - 1]) || acronym_end)) {
                break;
            }
            i++;
        }
        out->at[out->n] = s + start;
        out->len[out->n] = i - start;
        out->chars += i - start;
        out->n++;
    }
}

static bool gate_word_eq(const gate_words_t *a, int i, const gate_words_t *b, int j) {
    if (a->len[i] != b->len[j]) {
        return false;
    }
    for (size_t k = 0; k < a->len[i]; k++) {
        if (ascii_upper(a->at[i][k]) != ascii_upper(b->at[j][k])) {
            return false;
        }
    }
    return true;
}

static bool gate_words_equal(const gate_words_t *a, const gate_words_t *b) {
    if (a->n == 0 || a->n != b->n) {
        return false;
    }
    for (int i = 0; i < a->n; i++) {
        if (!gate_word_eq(a, i, b, i)) {
            return false;
        }
    }
    return true;
}

/* `a`'s words appear in order among `b`'s, ending on `b`'s last word:
 * client in Mock|Client, transaction|manager in Transaction|State|Manager. */
static bool gate_words_end_within(const gate_words_t *a, const gate_words_t *b) {
    if (a->n == 0 || a->n > b->n || a->chars < GATE_WORDS_MIN_CHARS ||
        !gate_word_eq(a, a->n - 1, b, b->n - 1)) {
        return false;
    }
    int j = b->n - 2;
    for (int i = a->n - 2; i >= 0; i--) {
        while (j >= 0 && !gate_word_eq(a, i, b, j)) {
            j--;
        }
        if (j < 0) {
            return false;
        }
        j--;
    }
    return true;
}

/* A chain segment names an ancestry segment: the same words (`repo` / Repo,
 * `store` / the store package, `otel_guard` / OtelGuard), or, for a type
 * (upper-case) ancestry segment, the words of one end within the other's
 * (`cleanerManager` / LogCleanerManager, `spyLogManager` / LogManager,
 * `transactionManager` / TransactionStateManager, `client` / MockClient). */
static bool segment_names(gate_seg_t s, const char *anc, size_t anc_len) {
    if (s.len == 0 || anc_len == 0) {
        return false;
    }
    gate_words_t sw;
    gate_words_t aw;
    gate_words(s.text, s.len, &sw);
    gate_words(anc, anc_len, &aw);
    if (gate_words_equal(&sw, &aw)) {
        return true;
    }
    return ascii_is_upper(anc[0]) &&
           (gate_words_end_within(&sw, &aw) || gate_words_end_within(&aw, &sw));
}

/* The same words only: a type root (`Scheduler` for the scheduler module,
 * `FlagdUi` for flagd_ui) names its type exactly. */
static bool segment_names_exactly(gate_seg_t s, const char *anc, size_t anc_len) {
    gate_words_t sw;
    gate_words_t aw;
    gate_words(s.text, s.len, &sw);
    gate_words(anc, anc_len, &aw);
    return gate_words_equal(&sw, &aw);
}

/* Calls `visit` on each top-level segment of the receiver chain of
 * `callee_name` (every segment before the final name; dots inside a call's
 * arguments do not split), and on the receiver a mocking call hands in
 * (`verify(consumer).commitAsync`, `when(rlm).fetch`, `doReturn(x).when(log)`:
 * its first argument). Stops and returns true when `visit` does. */
typedef bool (*gate_visit_fn)(gate_seg_t seg, const char *candidate_qn);

static bool gate_visit_segment(const char *seg, size_t len, gate_visit_fn visit,
                               const char *candidate_qn) {
    gate_seg_t s = gate_segment(seg, len);
    if (s.len > 0 && visit(s, candidate_qn)) {
        return true;
    }
    static const char *const mockers[] = {"verify", "when", "spy", "inOrder"};
    for (size_t m = 0; m < sizeof(mockers) / sizeof(mockers[0]); m++) {
        size_t mlen = strlen(mockers[m]);
        if (s.len != mlen || strncmp(s.text, mockers[m], mlen) != 0) {
            continue;
        }
        const char *open = memchr(seg, '(', len);
        if (!open) {
            return false;
        }
        const char *arg = open + SKIP_ONE;
        const char *end = arg;
        while (end < seg + len && *end != ',' && *end != ')' && *end != '(') {
            end++;
        }
        gate_seg_t a = gate_segment(arg, (size_t)(end - arg));
        return a.len > 0 && visit(a, candidate_qn);
    }
    return false;
}

static bool gate_chain_any(const char *callee_name, gate_visit_fn visit, const char *candidate_qn) {
    const char *seg = callee_name;
    int depth = 0;
    const char *last_top_dot = NULL;
    for (const char *p = callee_name; *p; p++) {
        if (*p == '(' || *p == '[') {
            depth++;
        } else if ((*p == ')' || *p == ']') && depth > 0) {
            depth--;
        } else if (*p == '.' && depth == 0) {
            last_top_dot = p;
        }
    }
    if (!last_top_dot) {
        return false;
    }
    depth = 0;
    for (const char *p = callee_name; p <= last_top_dot; p++) {
        if (*p == '(' || *p == '[') {
            depth++;
        } else if ((*p == ')' || *p == ']') && depth > 0) {
            depth--;
        } else if (*p == '.' && depth == 0) {
            if (gate_visit_segment(seg, (size_t)(p - seg), visit, candidate_qn)) {
                return true;
            }
            seg = p + SKIP_ONE;
        }
    }
    return false;
}

/* Some ancestry segment of `candidate_qn` (everything before its final name)
 * is named by `seg` (segment_names). */
static bool seg_names_ancestry(gate_seg_t seg, const char *candidate_qn) {
    const char *cand_last = strrchr(candidate_qn, '.');
    if (!cand_last || cand_last == candidate_qn) {
        return false;
    }
    for (const char *anc = candidate_qn; anc < cand_last;) {
        const char *anc_end = strchr(anc, '.');
        if (segment_names(seg, anc, (size_t)(anc_end - anc))) {
            return true;
        }
        anc = anc_end + SKIP_ONE;
    }
    return false;
}

/* As seg_names_ancestry, by segment_names_exactly. */
static bool seg_names_ancestry_exactly(gate_seg_t seg, const char *candidate_qn) {
    const char *cand_last = strrchr(candidate_qn, '.');
    if (!cand_last || cand_last == candidate_qn) {
        return false;
    }
    for (const char *anc = candidate_qn; anc < cand_last;) {
        const char *anc_end = strchr(anc, '.');
        if (segment_names_exactly(seg, anc, (size_t)(anc_end - anc))) {
            return true;
        }
        anc = anc_end + SKIP_ONE;
    }
    return false;
}

/* The field-type hint's own convention (try_field_type_hint, pass_parallel.c):
 * the candidate's owner -- the segment before its final name -- is the
 * receiver's name capitalized, or that name with an interface `I`. */
static bool seg_is_hint_owner(gate_seg_t seg, const char *candidate_qn) {
    const char *last = strrchr(candidate_qn, '.');
    if (!last || last == candidate_qn) {
        return false;
    }
    const char *owner = last;
    while (owner > candidate_qn && owner[-1] != '.') {
        owner--;
    }
    size_t olen = (size_t)(last - owner);
    if (olen == seg.len + SKIP_ONE && owner[0] == 'I') {
        owner++;
        olen--;
    }
    return olen == seg.len && seg.len > 0 && owner[0] == ascii_upper(seg.text[0]) &&
           strncmp(owner + SKIP_ONE, seg.text + SKIP_ONE, seg.len - SKIP_ONE) == 0;
}

/* The first top-level dot of `callee_name` (not one inside a call's
 * arguments), or NULL. */
static const char *gate_first_dot(const char *callee_name) {
    int depth = 0;
    for (const char *p = callee_name; *p; p++) {
        if (*p == '(' || *p == '[') {
            depth++;
        } else if ((*p == ')' || *p == ']') && depth > 0) {
            depth--;
        } else if (*p == '.' && depth == 0) {
            return p;
        }
    }
    return NULL;
}

/* receiver_chain_admits judges a chain rooted in a TYPE and lets a lower-case
 * root through: `tp.topic`, `vm.load`, `os.path.join` name a value or a module
 * whose type the chain does not show. So on the CALLS path the name alone
 * chose the target of every such member call the LSP had not typed:
 * `tp.topic()` (a TopicPartition) bound ConsumerRecord.topic, the project's
 * one `topic`. This is the same gate for those calls, a value root
 * or a constructor root (`new X(...)`, whose type the chain does name): the
 * name-only exits (unique_name, suffix_match) bind such a call only on
 * evidence that it means the chosen candidate --
 *   - a chain segment names a segment of its ancestry (segment_names: `repo`
 *     for Repo, `store` for the store package, `cleanerManager` for
 *     LogCleanerManager, `new RaftContext.Builder()` for RaftContext.Builder);
 *   - it lives in the caller's own module (a class beside the caller, a nested
 *     class of its file);
 *   - it is reachable through the file's imports;
 *   - or, in C and C++, the C member resolver decides a call onto a struct
 *     member from the object's type (cbm_call_onto_field_policy), and a
 *     candidate whose owner type the caller's own file declares
 *     (caller_declares_owner) is that type's member.
 * When another candidate is the field-type hint's own pick (its owner is the
 * receiver's name capitalized) the call is left as before, for the parallel
 * resolver to re-pick. Otherwise the guess is refused: a veto, never a
 * re-pick, so a refused call stays unresolved instead of falling to the next
 * name-only candidate. A self receiver (this, self, cls, super, base, this_,
 * _this) is not unknown, and a `::` path (a Rust or C++ namespace) is not a
 * receiver; both, and a type root, stay with
 * receiver_chain_admits. Every strategy before these exits -- import_map,
 * same_module, qualified_suffix and lsp_* -- is untouched. `lang` is the
 * calling file's language (CALLS path only); a C# keyword root
 * (`int.TryParse`) is a type there. */
/* C and C++: the caller's own file declares the candidate's owner type -- a
 * class re-declared or declared ahead of its use in the calling translation
 * unit (`class Widget { public: int get_id() const; };` above `Widget w(n);
 * w.get_id()`). The C++ resolver types the receiver against that declaration,
 * whose methods have no definition to bind; the candidate is the type's
 * definition elsewhere. */
static bool caller_declares_owner(const cbm_registry_t *r, const char *chosen,
                                  const char *module_qn) {
    const char *last = strrchr(chosen, '.');
    if (!last || !module_qn || !module_qn[0]) {
        return false;
    }
    const char *owner = last;
    while (owner > chosen && owner[-1] != '.') {
        owner--;
    }
    if (owner == chosen || owner == last) {
        return false;
    }
    char qn[CBM_SZ_1K];
    int n = snprintf(qn, sizeof(qn), "%s.%.*s", module_qn, (int)(last - owner), owner);
    if (n < 0 || (size_t)n >= sizeof(qn)) {
        return false;
    }
    return cbm_label_is_type_like(cbm_registry_label_of(r, qn));
}

static bool value_receiver_blind(const cbm_registry_t *r, const qn_array_t *arr,
                                 const char *callee_name, const char *chosen, const char *module_qn,
                                 const char **import_vals, int import_count, CBMLanguage lang) {
    const char *dot = gate_first_dot(callee_name);
    const char *colons = strstr(callee_name, "::");
    if (!dot || (colons && colons < dot)) {
        return false; /* bare name, or a :: path */
    }
    const char *start = callee_name;
    while (ascii_is_space(*start)) {
        start++;
    }
    bool ctor = strncmp(start, "new ", 4) == 0;
    if (!ctor &&
        (ascii_is_upper(start[0]) || (lang == CBM_LANG_CSHARP && cs_type_keyword_root(start)))) {
        return false; /* a type root: receiver_chain_admits */
    }
    gate_seg_t root = gate_segment(start, (size_t)(dot - start));
    if (!ctor && self_receiver_root(root.text, root.len)) {
        return false;
    }
    if (import_count > 0 && is_import_reachable(chosen, import_vals, import_count)) {
        return false;
    }
    size_t mlen = module_qn ? strlen(module_qn) : 0;
    if (mlen > 0 && strncmp(chosen, module_qn, mlen) == 0 && chosen[mlen] == '.') {
        return false;
    }
    if (c_cpp_family(lang)) {
        const char *label = cbm_registry_label_of(r, chosen);
        if (label && strcmp(label, "Field") == 0) {
            return false; /* CBM_FIELD_CALL_BY_OWNER: the C member resolver decides */
        }
        if (caller_declares_owner(r, chosen, module_qn)) {
            return false;
        }
    }
    if (gate_chain_any(callee_name, seg_names_ancestry, chosen)) {
        return false;
    }
    if (!ctor) {
        for (int i = 0; i < arr->count; i++) {
            if (arr->items[i] != chosen && seg_is_hint_owner(root, arr->items[i])) {
                return false;
            }
        }
    }
    return true;
}

/* Where the receiver gate applies, by the calling file's language: an
 * allowlist by measurement. A language is listed only where a hand-read
 * seeded sample of the calls the gate refuses there, on a real corpus, was
 * at least ~85% wrong. GATE_FULL: both its unique_name binds and its
 * suffix_match picks cleared that. GATE_SUFFIX_ONLY: only the suffix_match
 * picks (a choice among same-named candidates by path proximity alone) did,
 * so the language keeps its unique_name binds. Every other language -- C,
 * where it refused nothing, and every language not measured -- keeps its
 * name-only binds. */
typedef enum { GATE_OFF, GATE_SUFFIX_ONLY, GATE_FULL } gate_scope_t;

static gate_scope_t gate_scope(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_CPP:
    case CBM_LANG_CSHARP:
        return GATE_FULL;
    case CBM_LANG_RUST:
        return GATE_SUFFIX_ONLY;
    default:
        return GATE_OFF;
    }
}

/* #1897's type check for the one name-only exit it did not cover: the
 * fallback of resolve_multi_with_imports that ranks every candidate when the
 * file's imports reach none. Refused when the chosen candidate's ancestry is
 * not in the chain and no candidate's is by the same words -- when one is, the
 * pick is left for the parallel resolver's field-type hint. */
static bool type_receiver_blind(const cbm_registry_t *r, const qn_array_t *arr,
                                const char *callee_name, const char *chosen, CBMLanguage lang) {
    if (receiver_chain_admits(r, callee_name, chosen, lang, false, false)) {
        return false;
    }
    for (int i = 0; i < arr->count; i++) {
        if (gate_chain_any(callee_name, seg_names_ancestry_exactly, arr->items[i])) {
            return false;
        }
    }
    return true;
}

/* The same-name candidates without the members -- Field and Method nodes --
 * or, when `members` is false, without the free Function nodes, in `view`
 * (backed by the caller's buffers, at most REG_MAX_CANDIDATES
 * entries). Every entry of a non-empty bucket has its stored verdict and
 * language (index_under_name), and the view carries them over. */
static void candidates_without(const cbm_registry_t *r, const qn_array_t *arr, bool members,
                               qn_array_t *view, char **items, uint8_t *is_test, uint8_t *lang) {
    const uint8_t *flags = qn_test_flags(arr);
    const uint8_t *langs = qn_lang_flags(arr);
    int n = 0;
    for (int i = 0; i < arr->count; i++) {
        const char *label = cbm_registry_label_of(r, arr->items[i]);
        bool member = label && (strcmp(label, "Field") == 0 || strcmp(label, "Method") == 0);
        bool free_function = label && strcmp(label, "Function") == 0;
        if (members ? member : free_function) {
            continue;
        }
        items[n] = arr->items[i];
        is_test[n] = flags[i];
        lang[n] = langs[i];
        n++;
    }
    *view = (qn_array_t){
        .items = items, .count = n, .cap = n, .is_test = is_test, .is_test_cap = n, .lang = lang};
}

/* Whether a C-family unique candidate is a Function defined in the caller's
 * own file: its name continues the caller's module QN with either its final
 * name (file scope) or a scope some definition declared inside a file
 * (scope_names). A header and its same-stem source share the module QN, and
 * that pairing is intended. A file in a subdirectory named like the caller's
 * file stem (src/util/strings.cc beside src/util.cc) continues the prefix with
 * a path segment instead, so it is not the caller's file. */
static bool c_family_own_file_function(const cbm_registry_t *r, const char *qn,
                                       const char *module_qn, CBMLanguage lang) {
    if (!c_cpp_family(lang)) {
        return false;
    }
    size_t mlen = module_qn ? strlen(module_qn) : 0;
    if (mlen == 0 || strncmp(qn, module_qn, mlen) != 0 || qn[mlen] != '.') {
        return false;
    }
    const char *label = cbm_registry_label_of(r, qn);
    if (!label || strcmp(label, "Function") != 0) {
        return false;
    }
    const char *seg = qn + mlen + SKIP_ONE;
    const char *end = strchr(seg, '.');
    if (!end) {
        return true; /* defined at the top of the caller's file */
    }
    const char *args = memchr(seg, '<', (size_t)(end - seg));
    size_t len = (size_t)((args ? args : end) - seg);
    char scope[CBM_SZ_256];
    if (!r->scope_names || len == 0 || len >= sizeof(scope)) {
        return false;
    }
    memcpy(scope, seg, len);
    scope[len] = '\0';
    return cbm_ht_get(r->scope_names, scope) != NULL;
}

/* Strategies 3.5, 3 and 4 over one same-name candidate set. `lang` reaches
 * receiver_chain_admits and value_receiver_blind only (see there): it is the
 * calling file's language on the CALLS path and CBM_LANG_COUNT on every other
 * resolve. `caller_test` reaches best_by_import_distance only. */
static cbm_resolution_t resolve_name_candidates(const cbm_registry_t *r, const qn_array_t *arr,
                                                const char *callee_name, const char *module_qn,
                                                const char **import_vals, int import_count,
                                                CBMLanguage lang, bool caller_test) {
    gate_scope_t gate = gate_scope(lang);
    /* Strategy 3.5: a qualified callee disambiguates among multiple same-name
     * candidates by full qualified tail, before bare-name scoring collapses
     * them onto a single winner. */
    if (arr->count > 1) {
        const char *q = qualified_suffix_match(arr, callee_name, NULL);
        if (q) {
            return (cbm_resolution_t){q, "qualified_suffix", CONF_QUALIFIED_SUFFIX, REG_RESOLVED};
        }
    }

    /* Strategy 3: unique name, judged by the receiver gate only where it is
     * whole (gate_scope). */
    if (arr->count == SKIP_ONE) {
        bool own_file_function = c_family_own_file_function(r, arr->items[0], module_qn, lang);
        if (!receiver_chain_admits(r, callee_name, arr->items[0], lang, false, own_file_function) ||
            (gate == GATE_FULL &&
             value_receiver_blind(r, arr, callee_name, arr->items[0], module_qn, import_vals,
                                  import_count, lang))) {
            return empty_result();
        }
        double conf = CONF_UNIQUE_NAME;
        if (import_vals && import_count > 0 &&
            !is_import_reachable(arr->items[0], import_vals, import_count)) {
            conf *= DEFAULT_CONFIDENCE;
        }
        return (cbm_resolution_t){arr->items[0], "unique_name", conf, REG_RESOLVED};
    }

    /* Strategy 4: multiple candidates */
    if (import_vals && import_count > 0) {
        cbm_resolution_t res =
            resolve_multi_with_imports(r, arr, module_qn, import_vals, import_count, caller_test);
        /* An answer the file's imports do not reach came from the fallback
         * that ranks every candidate: a name-only guess like the exits here,
         * so on the CALLS path it passes the same receiver gates. */
        if (gate != GATE_OFF && res.qualified_name && res.qualified_name[0] &&
            !is_import_reachable(res.qualified_name, import_vals, import_count) &&
            (type_receiver_blind(r, arr, callee_name, res.qualified_name, lang) ||
             value_receiver_blind(r, arr, callee_name, res.qualified_name, module_qn, import_vals,
                                  import_count, lang))) {
            return empty_result();
        }
        return res;
    }
    const char *best =
        best_by_import_distance(r, (const char **)arr->items, qn_test_flags(arr),
                                qn_lang_flags(arr), arr->count, module_qn, caller_test);
    if (best) {
        if (!receiver_chain_admits(r, callee_name, best, lang, false, false) ||
            (gate != GATE_OFF &&
             value_receiver_blind(r, arr, callee_name, best, module_qn, NULL, 0, lang))) {
            return empty_result();
        }
        double conf = candidate_count_penalty(CONF_SUFFIX_MATCH, arr->count);
        return (cbm_resolution_t){best, "suffix_match", conf, arr->count};
    }
    return empty_result();
}

/* Strategy 3+4: Name lookup + suffix match. skip_members: the callee cannot
 * name a member (a bare C call: C has no methods, and a struct member is only
 * ever reached through its object), so Field and Method nodes do not compete.
 * With a Field in the bucket, a unique header function became a suffix_match
 * that the #725 guard then refused (.h is C++): kernel `put_page(page)`
 * 345 -> 9 callers (2026-10-13 graph audit). Dropping only the Fields made
 * libc `read()` the unique name of a C++ adapter's Method instead. */
/* Whether a qualified callee names a namespace of this project, judged from
 * what the registry knows. Its root segment, the part before the first `.` or
 * `::`, must be one of:
 *   - a name an import of this file binds through a path starting inside the
 *     project (`use crate::loom::cell::UnsafeCell`, `use super::Thing`, a
 *     workspace crate), whether or not that import resolved: a re-export
 *     often does not. `use std::...` and a dependency's path never count;
 *   - a name the import map holds (an import that resolved to project code);
 *   - a namespace the caller sits in or under: the matched candidate's QN,
 *     less the callee's own tail, is the caller's module or an ancestor of it
 *     (`other::Other::new()` beside `mod other;`).
 * Anything else may be a dependency's or the standard library's name that
 * happens to end like a project definition (#2924). A `crate::` / `self::` /
 * `super::` callee never reaches here: no QN has such a segment, so its whole
 * tail matches no candidate. */
static bool qualified_root_names_project(const char *callee_name, const char *candidate_qn,
                                         const char *module_qn, const char **import_keys,
                                         int import_count) {
    size_t root_len = strcspn(callee_name, ".:");
    if (root_len == 0) {
        return false;
    }
    for (int i = 0; i < _project_name_count; i++) {
        if (strlen(_project_names[i]) == root_len &&
            strncmp(_project_names[i], callee_name, root_len) == 0) {
            return true;
        }
    }
    for (int i = 0; import_keys && i < import_count; i++) {
        if (import_keys[i] && strlen(import_keys[i]) == root_len &&
            strncmp(import_keys[i], callee_name, root_len) == 0) {
            return true;
        }
    }
    /* The callee's tail, normalized as qualified_suffix_match does: `::` is
     * one character shorter than two. */
    size_t tail_len = strlen(callee_name);
    for (const char *s = strstr(callee_name, "::"); s; s = strstr(s + 2, "::")) {
        tail_len--;
    }
    size_t qlen = strlen(candidate_qn);
    if (!module_qn || strchr(candidate_qn, '#') || qlen < tail_len) {
        return false;
    }
    size_t ns_len = qlen - tail_len;
    if (ns_len == 0) {
        return true;
    }
    ns_len--; /* the '.' before the tail */
    size_t mlen = strlen(module_qn);
    return mlen >= ns_len && strncmp(module_qn, candidate_qn, ns_len) == 0 &&
           (mlen == ns_len || module_qn[ns_len] == '.');
}

static cbm_resolution_t resolve_name_lookup(const cbm_registry_t *r, const char *callee_name,
                                            const char *module_qn, const char **import_keys,
                                            const char **import_vals, int import_count,
                                            bool skip_members, CBMLanguage lang, bool caller_test) {
    const char *lookup = simple_name(callee_name);
    const qn_array_t *arr = cbm_ht_get(r->by_name, lookup);
    if (!arr || arr->count == 0) {
        return empty_result();
    }
    if (arr->count > REG_MAX_CANDIDATES) {
        /* Too many to weigh by name. A qualified callee whose whole tail names
         * one candidate needs no weighing (#2924): one string comparison each,
         * no reachability walk, and a bare name returns before the loop. It
         * answers only when the callee's root names this project's own
         * namespace; a dependency's name that ends alike abstains, as it did
         * before. */
        /* A Rust path is written with `::`; a `.` there is a method call on a
         * value, whose name only happens to match a module or type. */
        if (lang == CBM_LANG_RUST && strchr(callee_name, '.')) {
            return empty_result();
        }
        const char *q = qualified_suffix_match(arr, callee_name, skip_members ? r : NULL);
        if (q &&
            qualified_root_names_project(callee_name, q, module_qn, import_keys, import_count)) {
            return (cbm_resolution_t){q, "qualified_suffix", CONF_QUALIFIED_SUFFIX, REG_RESOLVED};
        }
        return empty_result(); /* unresolvably ambiguous — see REG_MAX_CANDIDATES */
    }
    bool member_call = lang == CBM_LANG_CPP && strchr(callee_name, '.');
    if (skip_members || member_call) {
        qn_array_t view;
        char *view_items[REG_MAX_CANDIDATES];
        uint8_t view_test[REG_MAX_CANDIDATES];
        uint8_t view_lang[REG_MAX_CANDIDATES];
        candidates_without(r, arr, skip_members, &view, view_items, view_test, view_lang);
        if (view.count == 0) {
            return empty_result();
        }
        return resolve_name_candidates(r, &view, callee_name, module_qn, import_vals, import_count,
                                       lang, caller_test);
    }
    return resolve_name_candidates(r, arr, callee_name, module_qn, import_vals, import_count, lang,
                                   caller_test);
}

/* The strategy chain (no caching here — registry_resolve_scoped owns the
 * per-file cache). `lang`: see
 * receiver_chain_admits; `caller_test`: see best_by_import_distance. */
static cbm_resolution_t registry_resolve_chain(const cbm_registry_t *r, const char *callee_name,
                                               const char *module_qn, const char **import_map_keys,
                                               const char **import_map_vals, int import_map_count,
                                               bool skip_members, CBMLanguage lang,
                                               bool caller_test) {
    /* Split callee at the first path separator: "pkg.Func" → prefix="pkg",
     * suffix="Func".  Rust/C++ use "::" rather than ".", so honor whichever
     * separator appears first ("lib::square" → prefix="lib", suffix="square").
     * Both separators are unambiguous, so handling "::" never affects "."-only
     * callees. */
    char prefix[CBM_SZ_256] = {0};
    const char *suffix = NULL;
    const char *dot = strchr(callee_name, '.');
    const char *colons = strstr(callee_name, "::");
    const char *sep = dot;
    size_t sep_len = SKIP_ONE; /* length of '.' */
    if (colons && (!sep || colons < sep)) {
        sep = colons;
        sep_len = 2; /* length of "::" */
    }
    if (sep) {
        size_t plen = sep - callee_name;
        if (plen >= sizeof(prefix)) {
            plen = sizeof(prefix) - SKIP_ONE;
        }
        memcpy(prefix, callee_name, plen);
        prefix[plen] = '\0';
        suffix = sep + sep_len;
    } else {
        snprintf(prefix, sizeof(prefix), "%s", callee_name);
    }

    /* Strategy 1: import map */
    cbm_resolution_t res =
        resolve_import_map(r, prefix, suffix, import_map_keys, import_map_vals, import_map_count);
    if (!(res.qualified_name && res.qualified_name[0])) {
        /* Strategy 2: same module */
        res = resolve_same_module(r, callee_name, suffix, module_qn);
    }
    if (!(res.qualified_name && res.qualified_name[0])) {
        /* Strategy 3+4: name lookup */
        res = resolve_name_lookup(r, callee_name, module_qn, import_map_keys, import_map_vals,
                                  import_map_count, skip_members, lang, caller_test);
    }
    return res;
}

/* The recorded language of the registry entry `qn` (the owned key pointer a
 * resolution returns), or CBM_LANG_COUNT when unknown. The by-name bucket is
 * at most REG_MAX_CANDIDATES long whenever a name strategy produced `qn`,
 * except for a qualified_suffix answer from a longer one. */
static CBMLanguage registry_entry_language(const cbm_registry_t *r, const char *qn) {
    const qn_array_t *arr = cbm_ht_get(r->by_name, simple_name(qn));
    if (!arr) {
        return CBM_LANG_COUNT;
    }
    for (int i = 0; i < arr->count; i++) {
        if (arr->items[i] == qn || strcmp(arr->items[i], qn) == 0) {
            return (CBMLanguage)arr->lang[i];
        }
    }
    return CBM_LANG_COUNT;
}

/* The cross-language veto (see cbm_lang_resolution_compatible). A name-only
 * answer carries no import or module evidence, so it only stands when the
 * caller's language can call the target: a Rust `app.get` must not bind a
 * C# `Dict.get` because it is the one "get" in the project. A veto, not a
 * re-pick among the remaining candidates: re-picking promotes the next
 * same-language short-name guess.
 * field_type_hint is included: it re-picks by type-name substring across ALL
 * candidates, language-blind. */
bool cbm_registry_name_guess_vetoed(const cbm_registry_t *r, CBMLanguage caller_lang,
                                    const cbm_resolution_t *res) {
    if (!r || !res || caller_lang < 0 || caller_lang >= CBM_LANG_COUNT || !res->qualified_name ||
        !res->qualified_name[0] || !res->strategy) {
        return false;
    }
    if (strcmp(res->strategy, "unique_name") != 0 && strcmp(res->strategy, "suffix_match") != 0 &&
        strcmp(res->strategy, "qualified_suffix") != 0 &&
        strcmp(res->strategy, "field_type_hint") != 0 &&
        strcmp(res->strategy, "same_module") != 0) {
        return false;
    }
    return !cbm_lang_resolution_compatible(caller_lang,
                                           registry_entry_language(r, res->qualified_name));
}

/* call_lang: the calling file's language for a CALLS resolve, CBM_LANG_COUNT
 * for every other one (see receiver_chain_admits). caller_test: the reference
 * comes from test or test-double code (see best_by_import_distance). */
static cbm_resolution_t registry_resolve_scoped(const cbm_registry_t *r, const char *callee_name,
                                                const char *module_qn, const char **import_map_keys,
                                                const char **import_map_vals, int import_map_count,
                                                bool skip_members, CBMLanguage call_lang,
                                                bool caller_test) {
    if (!r || !callee_name) {
        return empty_result();
    }
    size_t scope_len = module_qn ? strlen(module_qn) : 0;

    /* Per-file cache: same callee_name in N call sites → 1 chain walk
     * + N-1 O(1) hash hits. module_qn is constant per file so the
     * cache key only needs callee_name. Within one file call_lang is
     * either the file's own language (a CALLS resolve, which the receiver
     * gate and the C# keyword rule read) or CBM_LANG_COUNT, so "is it a
     * CALLS resolve" pins it and is all the entry has to record of it
     * beside the C# bit; the caller's test verdict can differ between two
     * functions of one file. */
    bool calls_path = call_lang < CBM_LANG_COUNT;
    bool cs_keywords = call_lang == CBM_LANG_CSHARP;
    resolve_cache_entry_t *cached =
        _resolve_cache ? (resolve_cache_entry_t *)cbm_ht_get(_resolve_cache, callee_name) : NULL;
    if (cached && cached->scope_len == scope_len && cached->skip_members == skip_members &&
        cached->calls_path == calls_path && cached->cs_keywords == cs_keywords &&
        cached->caller_test == caller_test)
        return cached->res;

    cbm_resolution_t res =
        registry_resolve_chain(r, callee_name, module_qn, import_map_keys, import_map_vals,
                               import_map_count, skip_members, call_lang, caller_test);

    /* Cache the result (including empty — caching the negative answer
     * is just as valuable; same name asks the same question). */
    if (cached) {
        /* Same key, different request: reuse its owned entry/key. */
        cached->res = res;
        cached->scope_len = scope_len;
        cached->skip_members = skip_members;
        cached->calls_path = calls_path;
        cached->cs_keywords = cs_keywords;
        cached->caller_test = caller_test;
    } else if (_resolve_cache) {
        resolve_cache_entry_t *e = (resolve_cache_entry_t *)malloc(sizeof(*e));
        if (e) {
            e->res = res;
            e->scope_len = scope_len;
            e->skip_members = skip_members;
            e->calls_path = calls_path;
            e->cs_keywords = cs_keywords;
            e->caller_test = caller_test;
            char *kdup = strdup(callee_name);
            if (kdup) {
                cbm_ht_set(_resolve_cache, kdup, e);
            } else {
                free(e);
            }
        }
    }
    return res;
}

cbm_resolution_t cbm_registry_resolve(const cbm_registry_t *r, const char *callee_name,
                                      const char *module_qn, const char **import_map_keys,
                                      const char **import_map_vals, int import_map_count) {
    return registry_resolve_scoped(r, callee_name, module_qn, import_map_keys, import_map_vals,
                                   import_map_count, false, CBM_LANG_COUNT, false);
}

cbm_resolution_t cbm_registry_resolve_lang(const cbm_registry_t *r, const char *callee_name,
                                           const char *module_qn, const char **import_map_keys,
                                           const char **import_map_vals, int import_map_count,
                                           CBMLanguage lang) {
    return registry_resolve_scoped(r, callee_name, module_qn, import_map_keys, import_map_vals,
                                   import_map_count, false, CBM_LANG_COUNT, false);
}

cbm_resolution_t cbm_registry_resolve_base(const cbm_registry_t *r, const char *base_name,
                                           const char *module_qn, const char **import_map_keys,
                                           const char **import_map_vals, int import_map_count,
                                           CBMLanguage lang) {
    return registry_resolve_scoped(r, base_name, module_qn, import_map_keys, import_map_vals,
                                   import_map_count, true, CBM_LANG_COUNT, false);
}

cbm_resolution_t cbm_registry_resolve_ref(const cbm_registry_t *r, const char *ref_name,
                                          const char *module_qn, const char **import_map_keys,
                                          const char **import_map_vals, int import_map_count,
                                          CBMLanguage lang, bool caller_test) {
    return registry_resolve_scoped(r, ref_name, module_qn, import_map_keys, import_map_vals,
                                   import_map_count, false, CBM_LANG_COUNT, caller_test);
}

static cbm_resolution_t resolve_call_lang(const cbm_registry_t *r, const char *callee_name,
                                          const char *module_qn, const char **import_map_keys,
                                          const char **import_map_vals, int import_map_count,
                                          CBMLanguage lang, bool caller_test) {
    /* A bare C call never names a member: a struct member is reached through
     * its object (cbm_call_onto_field_policy refuses every Field it lands on)
     * and C has no methods. So its Field and Method namesakes do not compete
     * for the name; a C member call and every other language keep them. */
    bool skip_members = lang == CBM_LANG_C && callee_name && !strchr(callee_name, '.') &&
                        !strstr(callee_name, "->");
    cbm_resolution_t res =
        registry_resolve_scoped(r, callee_name, module_qn, import_map_keys, import_map_vals,
                                import_map_count, skip_members, lang, caller_test);
    if (res.qualified_name && res.qualified_name[0] &&
        !receiver_chain_admits(r, callee_name, res.qualified_name, lang, true, false)) {
        res = empty_result();
    }
    const char *chosen_label = res.qualified_name && res.qualified_name[0]
                                   ? cbm_registry_label_of(r, res.qualified_name)
                                   : NULL;
    if (lang == CBM_LANG_CPP && callee_name && strchr(callee_name, '.') && chosen_label &&
        strcmp(chosen_label, "Function") == 0) {
        res = empty_result();
    }
    return res;
}

cbm_resolution_t cbm_registry_resolve_call_lang(const cbm_registry_t *r, const char *callee_name,
                                                const char *module_qn, const char **import_map_keys,
                                                const char **import_map_vals, int import_map_count,
                                                CBMLanguage lang) {
    return resolve_call_lang(r, callee_name, module_qn, import_map_keys, import_map_vals,
                             import_map_count, lang, false);
}

/* The registry step both call resolvers (pass_calls.c, pass_parallel.c) run
 * once the LSP has not answered. One entry point, so the two resolvers cannot
 * diverge on the rule. */
cbm_resolution_t cbm_registry_resolve_call_scoped(const cbm_registry_t *r, const char *callee_name,
                                                  const char *module_qn,
                                                  const char **import_map_keys,
                                                  const char **import_map_vals,
                                                  int import_map_count, CBMLanguage lang,
                                                  const char *scope_qn, bool caller_test) {
    return resolve_call_lang(r, callee_name, module_qn, import_map_keys, import_map_vals,
                             import_map_count, lang, caller_test);
}
