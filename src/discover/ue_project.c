#include "discover/ue_project.h"

#include "foundation/arena.h"
#include "foundation/compat_thread.h"
#include "foundation/hash_table.h"
#include "foundation/win_utf8.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <yyjson/yyjson.h>

/* The order is the precedence of plugins with the same name, as in UnrealBuildTool's PluginType. */
typedef enum { ORIGIN_OTHER = 0, ORIGIN_ENGINE, ORIGIN_PROJECT, ORIGIN_EXTERNAL, ORIGIN_MOD } origin_t;

typedef struct {
    const char *name;
    int64_t version; /* -1 = any */
    bool enabled;
    bool optional;
    bool applies; /* to the editor on Win64 */
} plugin_ref_t;

typedef struct plugin {
    const char *name;
    const char *dir;
    origin_t origin;
    int64_t version;
    int enabled_by_default; /* -1 = not said */
    bool extension;         /* a platform extension of another plugin */
    bool win64;             /* a default reference applies to Win64 */
    bool enabled;
    bool needed; /* not enabled, but a module in use names one of its modules: UnrealBuildTool warns and builds it */
    plugin_ref_t *refs;
    size_t ref_count;
    struct plugin *extensions; /* linked by `next` */
    struct plugin *next;       /* another plugin of this name, or the next extension */
    yyjson_doc *json;
} plugin_t;

typedef struct module {
    const char *path; /* absolute, of the *.Build.cs */
    const char *dir;  /* absolute */
    const char *name; /* lower case */
    char *text;       /* NULL until it is needed */
    plugin_t *plugin; /* NULL = none */
    size_t folder;    /* index in `folders` + 1, 0 = not third party */
    bool live;        /* in use: its references count */
    struct module *same_name;
} module_t;

/* One library: a folder directly below a ThirdParty folder. */
typedef struct {
    const char *path;          /* relative to root */
    size_t first_dir, end_dir; /* range in tree->dirs */
    size_t same_name;          /* next folder of this name + 1 */
    size_t modules, live_modules;
    bool for_tools; /* Engine/Extras/ThirdPartyNotUE */
} folder_t;

struct cbm_ue_project {
    CBMArena arena;
    const char *path;
    const char *dir;
    yyjson_doc *json;
    const char **plugin_dirs;
    size_t plugin_dir_count;

    const cbm_ue_tree_t *tree;
    const char *engine; /* NULL if there is none in the tree */
    plugin_t *plugins;
    size_t plugin_count;
    CBMHashTable *plugin_by_name; /* lower case -> the version that counts */
    CBMHashTable *plugin_by_dir;
    CBMHashTable *decided; /* plugins named by the targets or the project: no default applies */
    bool engine_defaults;

    module_t *modules;
    size_t module_count;
    CBMHashTable *module_by_name; /* lower case; those that are not in use from the start */
    folder_t *folders;
    size_t folder_count;
    CBMHashTable *folder_by_name; /* index + 1 */
    module_t **queue;             /* live modules in the order found */
    size_t queue_count;

    char *warnings;
    size_t warnings_len, warnings_cap;
};

/* ---- text ---- */

static char lower_char(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

static const char *lower(CBMArena *arena, const char *text, size_t len) {
    char *copy = cbm_arena_strndup(arena, text, len);
    for (char *p = copy; p && *p; p++) {
        *p = lower_char(*p);
    }
    return copy ? copy : "";
}

static bool same_text(const char *a, size_t len, const char *b) {
    return strlen(b) == len && _strnicmp(a, b, len) == 0;
}

static bool ends_with(const char *text, const char *tail) {
    size_t len = strlen(text), tail_len = strlen(tail);
    return len >= tail_len && _stricmp(text + len - tail_len, tail) == 0;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static const char *parent_dir(CBMArena *arena, const char *path) {
    const char *slash = strrchr(path, '/');
    const char *dir = cbm_arena_strndup(arena, path, slash ? (size_t)(slash - path) : 0);
    return dir ? dir : "";
}

/* The rest of `path` below `dir`, or NULL. */
static const char *below(const char *path, const char *dir) {
    size_t len = strlen(dir);
    if (!len) {
        return path;
    }
    return _strnicmp(path, dir, len) == 0 && path[len] == '/' ? path + len + 1 : NULL;
}

/* Cuts the first component off `*path`; false if no slash follows it. */
static bool cut_component(const char **path, const char **name, size_t *len) {
    const char *slash = strchr(*path, '/');
    if (!slash) {
        return false;
    }
    *name = *path;
    *len = (size_t)(slash - *path);
    *path = slash + 1;
    return true;
}

static size_t depth_of(const char *path) {
    size_t depth = 0;
    for (; *path; path++) {
        depth += *path == '/';
    }
    return depth;
}

bool cbm_is_third_party_name(const char *name, size_t len) {
    static const char *const names[] = {"thirdparty", "thirdparties", "thirdpartynotue", "3rdparty",
                                        "3rdparties", "vendor",       "vendored",        NULL};
    char plain[20];
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        if (name[i] == '-' || name[i] == '_' || name[i] == ' ') {
            continue;
        }
        if (n == sizeof(plain) - 1) {
            return false;
        }
        plain[n++] = lower_char(name[i]);
    }
    plain[n] = '\0';
    for (size_t i = 0; names[i]; i++) {
        if (strcmp(plain, names[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void warn(cbm_ue_project_t *p, const char *text) {
    size_t len = text ? strlen(text) : 0;
    if (p->warnings_len + len + 2 > p->warnings_cap) {
        size_t cap = (p->warnings_cap + len + 2) * 2;
        char *grown = realloc(p->warnings, cap);
        if (!grown) {
            return;
        }
        p->warnings = grown;
        p->warnings_cap = cap;
    }
    memcpy(p->warnings + p->warnings_len, text, len);
    p->warnings_len += len;
    memcpy(p->warnings + p->warnings_len++, "\n", 2);
}

/* ---- files ---- */

static char *read_file(const char *path, size_t *len) {
    enum { MAX_DESCRIPTOR = 64 << 20 };
    wchar_t *wide = cbm_path_to_wide(path);
    HANDLE file = wide ? CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                     OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL)
                       : INVALID_HANDLE_VALUE;
    free(wide);
    if (file == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    LARGE_INTEGER size;
    DWORD got = 0;
    char *text =
        GetFileSizeEx(file, &size) && size.QuadPart < MAX_DESCRIPTOR ? malloc((size_t)size.QuadPart + 1) : NULL;
    if (text && !ReadFile(file, text, (DWORD)size.QuadPart, &got, NULL)) {
        free(text);
        text = NULL;
    }
    CloseHandle(file);
    if (text) {
        text[got] = '\0';
        *len = got;
    }
    return text;
}

static yyjson_doc *read_json(const char *path) {
    size_t len = 0;
    char *text = read_file(path, &len);
    yyjson_doc *doc = text ? yyjson_read(text, len,
                                         YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_ALLOW_COMMENTS |
                                             YYJSON_READ_ALLOW_INVALID_UNICODE | YYJSON_READ_ALLOW_BOM)
                           : NULL;
    free(text);
    return doc;
}

typedef struct {
    cbm_ue_project_t *project;
    void (*read)(cbm_ue_project_t *project, size_t index);
    LONG64 count;
    volatile LONG64 next;
} batch_t;

static void *batch_thread(void *arg) {
    batch_t *batch = arg;
    for (LONG64 i; (i = InterlockedIncrement64(&batch->next) - 1) < batch->count;) {
        batch->read(batch->project, (size_t)i);
    }
    return NULL;
}

static void read_all(cbm_ue_project_t *p, size_t count, void (*read)(cbm_ue_project_t *, size_t)) {
    enum { MAX_THREADS = 64, FILES_PER_THREAD = 16 };
    batch_t batch = {.project = p, .read = read, .count = (LONG64)count};
    cbm_thread_t threads[MAX_THREADS];
    int started = 0;
    int wanted = p->tree->threads < MAX_THREADS ? p->tree->threads : MAX_THREADS;
    while (started < wanted - 1 && (size_t)(started + 1) * FILES_PER_THREAD < count &&
           cbm_thread_create(&threads[started], 0, batch_thread, &batch) == 0) {
        started++;
    }
    batch_thread(&batch);
    for (int i = 0; i < started; i++) {
        cbm_thread_join(&threads[i]);
    }
}

/* ---- descriptors ---- */

static yyjson_val *json_list(yyjson_val *object, const char *name, const char *old_name) {
    yyjson_val *value = yyjson_obj_get(object, name);
    if (!value && old_name) {
        value = yyjson_obj_get(object, old_name);
    }
    return yyjson_is_arr(value) ? value : NULL;
}

static bool list_has(yyjson_val *list, const char *text) {
    size_t i, count;
    yyjson_val *item;
    yyjson_arr_foreach(list, i, count, item) {
        if (yyjson_is_str(item) && _stricmp(yyjson_get_str(item), text) == 0) {
            return true;
        }
    }
    return false;
}

static bool lists_allow(yyjson_val *allow, yyjson_val *deny, const char *text) {
    return (yyjson_arr_size(allow) == 0 || list_has(allow, text)) && !list_has(deny, text);
}

/* The lists of build configurations are not looked at: some configuration will want the plugin.
 * SupportedTargetPlatforms does not matter to the editor (bIncludePluginsForTargetPlatforms). */
static bool ref_applies(yyjson_val *object) {
    yyjson_val *platforms = json_list(object, "PlatformAllowList", "WhitelistPlatforms");
    if (yyjson_get_bool(yyjson_obj_get(object, "HasExplicitPlatforms")) && !list_has(platforms, "Win64")) {
        return false;
    }
    return lists_allow(platforms, json_list(object, "PlatformDenyList", "BlacklistPlatforms"), "Win64") &&
           lists_allow(json_list(object, "TargetAllowList", "WhitelistTargets"),
                       json_list(object, "TargetDenyList", "BlacklistTargets"), "Editor");
}

static size_t read_refs(CBMArena *arena, yyjson_val *root, plugin_ref_t **out) {
    yyjson_val *list = json_list(root, "Plugins", NULL);
    plugin_ref_t *refs = cbm_arena_calloc(arena, (yyjson_arr_size(list) + 1) * sizeof(*refs));
    size_t used = 0, i, count;
    yyjson_val *item;
    yyjson_arr_foreach(list, i, count, item) {
        const char *name = yyjson_get_str(yyjson_obj_get(item, "Name"));
        name = name && refs ? cbm_arena_strdup(arena, name) : NULL;
        if (!name) {
            continue;
        }
        yyjson_val *version = yyjson_obj_get(item, "Version");
        refs[used++] = (plugin_ref_t){.name = name,
                                      .version = yyjson_is_int(version) ? yyjson_get_sint(version) : -1,
                                      .enabled = yyjson_get_bool(yyjson_obj_get(item, "Enabled")),
                                      .optional = yyjson_get_bool(yyjson_obj_get(item, "Optional")),
                                      .applies = ref_applies(item)};
    }
    *out = refs;
    return used;
}

static void load_plugin(cbm_ue_project_t *p, size_t i) {
    enum { MAX_PATH_BYTES = 32768 };
    plugin_t *plugin = &p->plugins[i];
    char *path = malloc(MAX_PATH_BYTES);
    if (path && snprintf(path, MAX_PATH_BYTES, "%s/%s.uplugin", plugin->dir, plugin->name) < MAX_PATH_BYTES) {
        plugin->json = read_json(path);
    }
    free(path);
}

static void parse_plugin(cbm_ue_project_t *p, plugin_t *plugin) {
    yyjson_val *root = yyjson_doc_get_root(plugin->json);
    yyjson_val *enabled = yyjson_obj_get(root, "EnabledByDefault");
    if (!root) {
        warn(p,
             cbm_arena_sprintf(&p->arena, "The descriptor of plugin %s cannot be read: %s", plugin->name, plugin->dir));
    }
    plugin->enabled_by_default = yyjson_is_bool(enabled) ? yyjson_get_bool(enabled) : -1;
    plugin->version = yyjson_get_sint(yyjson_obj_get(root, "Version"));
    plugin->extension = yyjson_get_bool(yyjson_obj_get(root, "bIsPluginExtension"));
    plugin->win64 = !yyjson_get_bool(yyjson_obj_get(root, "HasExplicitPlatforms")) ||
                    list_has(json_list(root, "SupportedTargetPlatforms", NULL), "Win64");
    plugin->ref_count = read_refs(&p->arena, root, &plugin->refs);
    yyjson_doc_free(plugin->json);
    plugin->json = NULL;
}

/* ---- where a plugin belongs ---- */

/* True if `path` is below base/<folder>, also with extension folders in between: Platforms/X, Restricted/X. */
static bool in_plugin_folder(const char *path, const char *base, const char *folder) {
    const char *rest = below(path, base);
    const char *name;
    size_t len;
    while (rest && cut_component(&rest, &name, &len)) {
        if (same_text(name, len, folder)) {
            return strchr(rest, '/') != NULL;
        }
        if ((!same_text(name, len, "Platforms") && !same_text(name, len, "Restricted")) ||
            !cut_component(&rest, &name, &len)) {
            return false;
        }
    }
    return false;
}

static origin_t plugin_origin(const cbm_ue_project_t *p, const char *path) {
    if (in_plugin_folder(path, p->dir, "Mods")) {
        return ORIGIN_MOD;
    }
    for (size_t i = 0; i < p->plugin_dir_count; i++) {
        if (below(path, p->plugin_dirs[i])) {
            return ORIGIN_EXTERNAL;
        }
    }
    if (in_plugin_folder(path, p->dir, "Plugins")) {
        return ORIGIN_PROJECT;
    }
    return p->engine && in_plugin_folder(path, p->engine, "Plugins") ? ORIGIN_ENGINE : ORIGIN_OTHER;
}

/* A descriptor outside every Plugins folder is no plugin for UnrealBuildTool: the module next to it is an ordinary one
 * (Engine/Source/Developer/UnsavedAssetsTracker). */
static bool under_plugins_component(const char *path) {
    const char *name;
    size_t len;
    while (cut_component(&path, &name, &len)) {
        if (same_text(name, len, "Plugins") || same_text(name, len, "Mods")) {
            return true;
        }
    }
    return false;
}

static plugin_t *enclosing_plugin(const cbm_ue_project_t *p, const char *path) {
    char *dir = strdup(path);
    plugin_t *plugin = NULL;
    for (char *slash; dir && !plugin && (slash = strrchr(dir, '/')) != NULL;) {
        *slash = '\0';
        plugin = cbm_ht_get(p->plugin_by_dir, dir);
    }
    free(dir);
    return plugin;
}

static bool has_child(const cbm_ue_tree_t *tree, const char *dir, size_t first, const char *name) {
    for (size_t i = first; i < tree->dir_count; i++) {
        const char *rest = below(tree->dirs[i], dir);
        if (!rest) {
            return false;
        }
        if (_stricmp(rest, name) == 0) {
            return true;
        }
    }
    return false;
}

/* The Engine folder closest to the root; one that has the project beside it wins. */
static const char *find_engine(cbm_ue_project_t *p) {
    const cbm_ue_tree_t *tree = p->tree;
    const char *best = NULL;
    size_t best_depth = SIZE_MAX;
    bool best_beside = false;
    if (_stricmp(base_name(tree->root), "Engine") == 0 && has_child(tree, "", 0, "Plugins")) {
        return tree->root;
    }
    for (size_t i = 0; i < tree->dir_count; i++) {
        const char *dir = tree->dirs[i];
        if (_stricmp(base_name(dir), "Engine") != 0) {
            continue;
        }
        const char *path = cbm_arena_sprintf(&p->arena, "%s/%s", tree->root, dir);
        bool beside = path && below(p->dir, parent_dir(&p->arena, path));
        bool closer = beside > best_beside || (beside == best_beside && depth_of(dir) < best_depth);
        if (path && closer && has_child(tree, dir, i + 1, "Plugins") && has_child(tree, dir, i + 1, "Config")) {
            best = path;
            best_depth = depth_of(dir);
            best_beside = beside;
        }
    }
    return best;
}

/* ---- the plugin set ---- */

static void collect_plugins(cbm_ue_project_t *p) {
    const cbm_ue_tree_t *tree = p->tree;
    p->plugins = cbm_arena_calloc(&p->arena, (tree->descriptor_count + 1) * sizeof(*p->plugins));
    for (size_t i = 0; p->plugins && i < tree->descriptor_count; i++) {
        const char *path = tree->descriptors[i];
        if (!ends_with(path, ".uplugin")) {
            continue;
        }
        origin_t origin = plugin_origin(p, path);
        if (origin == ORIGIN_OTHER && !under_plugins_component(path)) {
            continue;
        }
        const char *name = base_name(path);
        name = cbm_arena_strndup(&p->arena, name, strlen(name) - strlen(".uplugin"));
        if (name) {
            plugin_t *plugin = &p->plugins[p->plugin_count++];
            plugin->name = name;
            plugin->origin = origin;
            plugin->dir = parent_dir(&p->arena, path);
            cbm_ht_set(p->plugin_by_dir, plugin->dir, plugin);
        }
    }
}

/* UnrealBuildTool does not look for plugins inside a plugin. */
static void drop_nested_plugins(cbm_ue_project_t *p) {
    size_t kept = 0;
    for (size_t i = 0; i < p->plugin_count; i++) {
        if (!enclosing_plugin(p, p->plugins[i].dir)) {
            p->plugins[kept++] = p->plugins[i];
        }
    }
    p->plugin_count = kept;
    cbm_ht_clear(p->plugin_by_dir);
    for (size_t i = 0; i < kept; i++) {
        cbm_ht_set(p->plugin_by_dir, p->plugins[i].dir, &p->plugins[i]);
    }
}

static void register_plugin(cbm_ue_project_t *p, plugin_t *plugin) {
    const char *key = lower(&p->arena, plugin->name, strlen(plugin->name));
    plugin_t *old = cbm_ht_get(p->plugin_by_name, key);
    bool wins =
        !old || plugin->origin > old->origin || (plugin->origin == old->origin && plugin->version > old->version);
    if (wins) {
        plugin->next = old;
        cbm_ht_set(p->plugin_by_name, key, plugin);
    } else {
        plugin->next = old->next;
        old->next = plugin;
    }
}

static plugin_t *find_plugin(cbm_ue_project_t *p, const char *name, size_t len) {
    return cbm_ht_get(p->plugin_by_name, lower(&p->arena, name, len));
}

/* RigLogic_IOS.uplugin extends RigLogic.uplugin. */
static void attach_extension(cbm_ue_project_t *p, plugin_t *extension) {
    const char *underscore = strrchr(extension->name, '_');
    plugin_t *parent = underscore ? find_plugin(p, extension->name, (size_t)(underscore - extension->name)) : NULL;
    if (parent) {
        extension->next = parent->extensions;
        parent->extensions = extension;
    }
}

static void enable_plugin(cbm_ue_project_t *p, const plugin_ref_t *ref, const char *by) {
    if (!ref->enabled || !ref->applies) {
        return;
    }
    plugin_t *plugin = find_plugin(p, ref->name, strlen(ref->name));
    for (plugin_t *other = plugin; ref->version >= 0 && other; other = other->next) {
        if (other->version == ref->version) {
            plugin = other;
            break;
        }
    }
    if (!plugin && !ref->optional && p->engine) {
        warn(p, cbm_arena_sprintf(&p->arena, "Plugin %s, wanted by %s, was not found.", ref->name, by));
    }
    if (!plugin || plugin->enabled) {
        return;
    }
    plugin->enabled = true;
    for (size_t i = 0; i < plugin->ref_count; i++) {
        enable_plugin(p, &plugin->refs[i], plugin->name);
    }
    for (plugin_t *extension = plugin->extensions; extension; extension = extension->next) {
        extension->enabled = true;
        for (size_t i = 0; i < extension->ref_count; i++) {
            enable_plugin(p, &extension->refs[i], extension->name);
        }
    }
}

static void enable_by_name(cbm_ue_project_t *p, const char *name, const char *by) {
    plugin_ref_t ref = {.name = name, .version = -1, .enabled = true, .optional = true, .applies = true};
    enable_plugin(p, &ref, by);
}

/* True the first time a plugin is named: later mentions do not count. */
static bool decide(cbm_ue_project_t *p, const char *name) {
    const char *key = lower(&p->arena, name, strlen(name));
    if (cbm_ht_has(p->decided, key)) {
        return false;
    }
    cbm_ht_set(p->decided, key, p);
    return true;
}

static void enable_defaults(cbm_ue_project_t *p) {
    for (size_t i = 0; i < p->plugin_count; i++) {
        const plugin_t *plugin = &p->plugins[i];
        bool by_default = plugin->origin == ORIGIN_ENGINE ? plugin->enabled_by_default == 1 && p->engine_defaults
                                                          : plugin->enabled_by_default != 0;
        if (plugin->origin != ORIGIN_OTHER && !plugin->extension && by_default && plugin->win64 &&
            find_plugin(p, plugin->name, strlen(plugin->name)) == plugin && decide(p, plugin->name)) {
            enable_by_name(p, plugin->name, "default");
        }
    }
}

/* The project's own plugins that say "not by default" and that nobody has switched off. A game enables these in ways no
 * descriptor shows: Lyra's target rules pick its game features with code. */
static void enable_own_plugins(cbm_ue_project_t *p) {
    for (size_t i = 0; i < p->plugin_count; i++) {
        const plugin_t *plugin = &p->plugins[i];
        if (plugin->origin > ORIGIN_ENGINE && !plugin->extension && decide(p, plugin->name)) {
            enable_by_name(p, plugin->name, "the project");
        }
    }
}

/* ---- C# text: *.Target.cs, *.Build.cs ---- */

typedef enum { TOKEN_END = 0, TOKEN_NAME, TOKEN_STRING, TOKEN_CHAR } token_kind_t;

typedef struct {
    const char *at;
    token_kind_t kind;
    const char *text; /* a string without its quotes, escapes left as they are */
    size_t len;
} lexer_t;

static bool is_name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || (c & 0x80);
}

static const char *skip_blank(const char *s) {
    for (;;) {
        if (*s == '/' && s[1] == '/') {
            s += strcspn(s, "\n");
        } else if (*s == '/' && s[1] == '*') {
            const char *end = strstr(s + 2, "*/");
            s = end ? end + 2 : s + strlen(s);
        } else if (*s && (unsigned char)*s <= ' ') {
            s++;
        } else {
            return s;
        }
    }
}

static const char *string_end(const char *s, char quote, bool verbatim) {
    while (*s && *s != quote && (verbatim || *s != '\n')) {
        s += *s == '\\' && !verbatim && s[1] ? 2 : 1;
    }
    return s;
}

static bool next_token(lexer_t *lexer) {
    const char *s = skip_blank(lexer->at);
    bool verbatim = false;
    while ((*s == '@' || *s == '$') && (s[1] == '"' || s[1] == '@' || s[1] == '$')) {
        verbatim |= *s++ == '@';
    }
    lexer->text = s;
    if (!*s) {
        lexer->kind = TOKEN_END;
    } else if (*s == '"' || *s == '\'') {
        const char *end = string_end(s + 1, *s, verbatim);
        lexer->kind = *s == '"' ? TOKEN_STRING : TOKEN_CHAR;
        lexer->text = s + 1;
        lexer->len = (size_t)(end - s - 1);
        s = *end == *s ? end + 1 : end;
    } else if (is_name_char(*s)) {
        lexer->kind = TOKEN_NAME;
        while (is_name_char(*s)) {
            s++;
        }
        lexer->len = (size_t)(s - lexer->text);
    } else {
        lexer->kind = TOKEN_CHAR;
        lexer->len = 1;
        s++;
    }
    lexer->at = s;
    return lexer->kind != TOKEN_END;
}

static bool token_is(const lexer_t *lexer, const char *text) {
    return lexer->kind != TOKEN_STRING && strlen(text) == lexer->len && memcmp(lexer->text, text, lexer->len) == 0;
}

enum { MAX_BLOCKS = 32 };

typedef struct {
    bool conditional[MAX_BLOCKS]; /* per open block: it only runs sometimes */
    int depth;
    bool statement_starts; /* with the next token */
    bool statement_conditional;
} target_scan_t;

static bool in_conditional_block(const target_scan_t *scan) {
    return scan->depth > MAX_BLOCKS || (scan->depth > 0 && scan->conditional[scan->depth - 1]);
}

static void track_statement(target_scan_t *scan, const lexer_t *lexer) {
    static const char *const sometimes[] = {"if",     "else", "for", "foreach", "while",
                                            "switch", "case", "try", "catch",   NULL};
    if (scan->statement_starts) {
        scan->statement_starts = scan->statement_conditional = false;
        for (size_t i = 0; sometimes[i]; i++) {
            scan->statement_conditional |= token_is(lexer, sometimes[i]);
        }
    }
    if (token_is(lexer, "{")) {
        bool conditional = in_conditional_block(scan) || scan->statement_conditional;
        if (scan->depth < MAX_BLOCKS) {
            scan->conditional[scan->depth] = conditional;
        }
        scan->depth++;
    } else if (token_is(lexer, "}")) {
        scan->depth -= scan->depth > 0;
    } else if (!token_is(lexer, ";")) {
        return;
    }
    scan->statement_starts = true;
}

/* After EnablePlugins or DisablePlugins: the strings of an Add, AddRange or assignment. */
static void read_plugin_names(cbm_ue_project_t *p, lexer_t *lexer, bool enable, const char *target) {
    bool adds = false;
    while (next_token(lexer) && !token_is(lexer, ";")) {
        adds |= token_is(lexer, "=") || token_is(lexer, "Add") || token_is(lexer, "AddRange");
        if (!adds || lexer->kind != TOKEN_STRING) {
            continue;
        }
        const char *name = cbm_arena_strndup(&p->arena, lexer->text, lexer->len);
        if (name && decide(p, name) && enable) {
            enable_by_name(p, name, target);
        }
    }
}

/* A target rule is a program. What it enables under a condition counts; what it disables counts only without one, and
 * only in the rules of the editor. */
static void scan_target(cbm_ue_project_t *p, const char *path, const char *text, bool enable) {
    lexer_t lexer = {.at = text};
    target_scan_t scan = {.statement_starts = true};
    bool editor = strstr(text, "TargetType.Editor") != NULL;
    while (next_token(&lexer)) {
        track_statement(&scan, &lexer);
        bool certain = editor && !scan.statement_conditional && !in_conditional_block(&scan);
        if (enable && (token_is(&lexer, "EnablePlugins") || token_is(&lexer, "OptionalPlugins"))) {
            read_plugin_names(p, &lexer, true, base_name(path));
            scan.statement_starts = true;
        } else if (!enable && certain && token_is(&lexer, "DisablePlugins")) {
            read_plugin_names(p, &lexer, false, base_name(path));
            scan.statement_starts = true;
        } else if (!enable && certain && token_is(&lexer, "bAllowEnginePluginsEnabledByDefault") &&
                   next_token(&lexer) && token_is(&lexer, "=") && next_token(&lexer) && token_is(&lexer, "false")) {
            p->engine_defaults = false;
        }
    }
}

static void apply_targets(cbm_ue_project_t *p) {
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < p->tree->descriptor_count; i++) {
            const char *path = p->tree->descriptors[i];
            if (!below(path, p->dir) || !ends_with(path, ".Target.cs") || enclosing_plugin(p, path)) {
                continue;
            }
            size_t len = 0;
            char *text = read_file(path, &len);
            if (text) {
                scan_target(p, path, text, pass == 0);
            }
            free(text);
        }
    }
}

/* The order of UEBuildTarget.SetupPlugins: targets, project, defaults. */
static void enable_plugins(cbm_ue_project_t *p) {
    yyjson_val *root = yyjson_doc_get_root(p->json);
    p->engine_defaults = !yyjson_get_bool(yyjson_obj_get(root, "DisableEnginePluginsByDefault"));
    apply_targets(p);
    plugin_ref_t *refs;
    size_t count = read_refs(&p->arena, root, &refs);
    for (size_t i = 0; i < count; i++) {
        if (decide(p, refs[i].name)) {
            enable_plugin(p, &refs[i], base_name(p->path));
        }
    }
    enable_defaults(p);
    enable_own_plugins(p);
}

static void find_plugins(cbm_ue_project_t *p) {
    collect_plugins(p);
    drop_nested_plugins(p);
    read_all(p, p->plugin_count, load_plugin);
    for (size_t i = 0; i < p->plugin_count; i++) {
        plugin_t *plugin = &p->plugins[i];
        parse_plugin(p, plugin);
        if (plugin->origin != ORIGIN_OTHER && !plugin->extension) {
            register_plugin(p, plugin);
        }
    }
    for (size_t i = 0; i < p->plugin_count; i++) {
        if (p->plugins[i].origin != ORIGIN_OTHER && p->plugins[i].extension) {
            attach_extension(p, &p->plugins[i]);
        }
    }
    enable_plugins(p);
}

/* ---- modules and third-party folders ---- */

static void add_folder(cbm_ue_project_t *p, size_t dir, bool for_tools) {
    folder_t *folder = &p->folders[p->folder_count++];
    const char *path = p->tree->dirs[dir];
    const char *name = base_name(path);
    folder->path = path;
    folder->for_tools = for_tools;
    folder->first_dir = dir;
    folder->end_dir = dir + 1;
    while (folder->end_dir < p->tree->dir_count && below(p->tree->dirs[folder->end_dir], path)) {
        folder->end_dir++;
    }
    const char *key = lower(&p->arena, name, strlen(name));
    folder->same_name = (size_t)(uintptr_t)cbm_ht_get(p->folder_by_name, key);
    cbm_ht_set(p->folder_by_name, key, (void *)(uintptr_t)p->folder_count);
}

static void collect_folders(cbm_ue_project_t *p) {
    const cbm_ue_tree_t *tree = p->tree;
    p->folders = cbm_arena_calloc(&p->arena, (tree->dir_count + 1) * sizeof(*p->folders));
    for (size_t i = 0; p->folders && i < tree->dir_count;) {
        const char *third_party = tree->dirs[i++];
        const char *name = base_name(third_party);
        if (!cbm_is_third_party_name(name, strlen(name))) {
            continue;
        }
        const char *path = cbm_arena_sprintf(&p->arena, "%s/%s", tree->root, third_party);
        const char *in_engine = p->engine && path ? below(path, p->engine) : NULL;
        bool for_tools = in_engine && below(in_engine, "Extras");
        while (i < tree->dir_count && below(tree->dirs[i], third_party)) {
            add_folder(p, i, for_tools);
            i = p->folders[p->folder_count - 1].end_dir;
        }
    }
}

/* The library a file belongs to: index + 1, or 0. */
static size_t enclosing_folder(const cbm_ue_project_t *p, const char *path) {
    const char *rest = below(path, p->tree->root);
    const char *at = rest ? rest : "";
    const char *name;
    size_t len;
    bool found = false;
    while (!found && cut_component(&at, &name, &len)) {
        found = cbm_is_third_party_name(name, len);
    }
    if (!found || !cut_component(&at, &name, &len)) {
        return 0;
    }
    size_t want = (size_t)(name + len - rest);
    for (size_t i = 0; i < p->folder_count; i++) {
        if (strlen(p->folders[i].path) == want && memcmp(p->folders[i].path, rest, want) == 0) {
            return i + 1;
        }
    }
    return 0;
}

static bool in_unused_plugin(const module_t *module) {
    return module->plugin && !module->plugin->enabled && !module->plugin->needed;
}

static void load_module(cbm_ue_project_t *p, size_t i) {
    size_t len = 0;
    if (!in_unused_plugin(&p->modules[i])) {
        p->modules[i].text = read_file(p->modules[i].path, &len);
    }
}

static void make_live(cbm_ue_project_t *p, module_t *module) {
    if (module->live) {
        return;
    }
    module->live = true;
    p->queue[p->queue_count++] = module;
    if (module->folder) {
        p->folders[module->folder - 1].live_modules++;
    }
}

static void add_module(cbm_ue_project_t *p, const char *path) {
    plugin_t *plugin = enclosing_plugin(p, path);
    bool foreign = plugin ? plugin->origin == ORIGIN_OTHER : !p->tree->third_party && !below(path, p->dir);
    if (foreign) {
        return;
    }
    module_t *module = &p->modules[p->module_count++];
    const char *name = base_name(path);
    module->path = path;
    module->plugin = plugin;
    module->dir = parent_dir(&p->arena, path);
    module->name = lower(&p->arena, name, strlen(name) - strlen(".Build.cs"));
    module->folder = enclosing_folder(p, path);
    if (module->folder) {
        p->folders[module->folder - 1].modules++;
    }
    if (module->folder || in_unused_plugin(module)) {
        module->same_name = cbm_ht_get(p->module_by_name, module->name);
        cbm_ht_set(p->module_by_name, module->name, module);
    }
}

static bool collect_modules(cbm_ue_project_t *p) {
    const cbm_ue_tree_t *tree = p->tree;
    p->modules = cbm_arena_calloc(&p->arena, (tree->descriptor_count + 1) * sizeof(*p->modules));
    p->queue = cbm_arena_calloc(&p->arena, (tree->descriptor_count + 1) * sizeof(*p->queue));
    if (!p->modules || !p->queue) {
        return false;
    }
    for (size_t i = 0; i < tree->descriptor_count; i++) {
        if (ends_with(tree->descriptors[i], ".Build.cs")) {
            add_module(p, tree->descriptors[i]);
        }
    }
    read_all(p, p->module_count, load_module);
    return true;
}

/* ---- who refers to what ---- */

/* Only the project and its plugins bring in other plugins; the programs of the engine name many that they do not. */
static void use_module_named(cbm_ue_project_t *p, const module_t *from, const char *name) {
    bool brings_plugins = from->plugin || below(from->path, p->dir);
    for (module_t *module = cbm_ht_get(p->module_by_name, name); module; module = module->same_name) {
        if (in_unused_plugin(module)) {
            if (!brings_plugins) {
                continue;
            }
            module->plugin->needed = true;
        }
        make_live(p, module);
    }
}

/* A module of a platform extension comes with its base: zlib_PS5 with zlib. */
static void use_extensions(cbm_ue_project_t *p) {
    for (size_t i = 0; i < p->module_count; i++) {
        module_t *module = &p->modules[i];
        const char *underscore = strrchr(module->name, '_');
        if (module->folder && !module->live && underscore && !in_unused_plugin(module)) {
            const char *base_key = lower(&p->arena, module->name, (size_t)(underscore - module->name));
            const module_t *base = cbm_ht_get(p->module_by_name, base_key);
            if (base && base->live) {
                make_live(p, module);
            }
        }
    }
}

/* For a path into a third-party folder instead of the name of a module. */
static void use_folder_named(cbm_ue_project_t *p, const char *name) {
    size_t i = (size_t)(uintptr_t)cbm_ht_get(p->folder_by_name, name);
    for (; i; i = p->folders[i - 1].same_name) {
        for (size_t m = 0; m < p->module_count; m++) {
            if (p->modules[m].folder == i && !in_unused_plugin(&p->modules[m])) {
                make_live(p, &p->modules[m]);
            }
        }
    }
}

/* Returns whether the text ends in a third-party folder, as in Path.Combine("ThirdParty", "Boost"). */
static bool use_text(cbm_ue_project_t *p, const module_t *from, const char *text, size_t len, bool after_third_party) {
    char name[256];
    size_t n = 0;
    bool path = false;
    bool third_party = after_third_party;
    for (size_t i = 0; i <= len; i++) {
        bool slash = i < len && (text[i] == '/' || text[i] == '\\');
        if (i < len && !slash) {
            name[n] = lower_char(text[i]);
            n += n < sizeof(name) - 1;
            continue;
        }
        path |= slash;
        if (!n) {
            continue;
        }
        name[n] = '\0';
        if (!path) {
            use_module_named(p, from, name);
        }
        if (third_party) {
            use_folder_named(p, name);
        }
        third_party = cbm_is_third_party_name(name, n);
        n = 0;
    }
    return third_party;
}

/* Every string of a *.Build.cs that names a module or a third-party folder is a reference: it may stand in any of the
 * *ModuleNames lists, in a helper or in a condition. */
static void scan_module(cbm_ue_project_t *p, module_t *module) {
    if (!module->text) {
        load_module(p, (size_t)(module - p->modules));
    }
    lexer_t lexer = {.at = module->text ? module->text : ""};
    bool after_third_party = false;
    bool in_class_head = false, base_follows = false;
    while (next_token(&lexer)) {
        if (lexer.kind == TOKEN_STRING) {
            after_third_party = use_text(p, module, lexer.text, lexer.len, after_third_party);
        } else if (token_is(&lexer, ";") || token_is(&lexer, "{")) {
            after_third_party = in_class_head = base_follows = false;
        } else if (token_is(&lexer, "UEThirdPartySourceDirectory")) {
            after_third_party = true;
        } else if (token_is(&lexer, "AddVcPackage")) {
            use_folder_named(p, "vcpkg");
        } else if (token_is(&lexer, "class")) {
            in_class_head = true;
        } else if (token_is(&lexer, ":")) {
            base_follows = in_class_head;
        } else if (base_follows && lexer.kind == TOKEN_NAME) {
            use_text(p, module, lexer.text, lexer.len, false);
            base_follows = false;
        }
    }
}

static void find_used_modules(cbm_ue_project_t *p) {
    for (size_t i = 0; i < p->module_count; i++) {
        if (!p->modules[i].folder && !in_unused_plugin(&p->modules[i])) {
            make_live(p, &p->modules[i]);
        }
    }
    for (size_t done = 0; done < p->queue_count;) {
        scan_module(p, p->queue[done++]);
        if (done == p->queue_count) {
            use_extensions(p);
        }
    }
}

/* ---- versions of one library side by side: FreeType2-2.6, FreeType2-2.14.1 ---- */

static bool is_version_char(char c) {
    return (c >= '0' && c <= '9') || c == '.' || c == '_';
}

/* The version at the end of a folder name, "" if there is none. x64 or VS2015 are no versions. */
static const char *version_of(const char *name) {
    const char *end = name + strlen(name);
    const char *at = end;
    while (at > name && is_version_char(at[-1])) {
        at--;
    }
    while (at < end && (*at == '.' || *at == '_')) {
        at++;
    }
    bool dotted = strpbrk(at, "._") != NULL;
    return at < end && (dotted || at == name || strchr("-_vV", at[-1])) ? at : end;
}

static bool is_other_version(const char *a, const char *b) {
    const char *name_a = base_name(a), *name_b = base_name(b);
    const char *version_a = version_of(name_a), *version_b = version_of(name_b);
    return *version_b && version_a - a == version_b - b && memcmp(a, b, (size_t)(version_a - a)) == 0 &&
           strcmp(version_a, version_b) != 0;
}

static bool string_mentions(const char *text, size_t len, const char *version) {
    size_t n = strlen(version);
    for (size_t i = 0; i + n <= len; i++) {
        bool starts = i == 0 || !is_version_char(text[i - 1]) || text[i - 1] == '_';
        bool ends = i + n == len || !is_version_char(text[i + n]) ||
                    (text[i + n] == '.' && (i + n + 1 == len || !is_version_char(text[i + n + 1])));
        if (starts && ends && memcmp(text + i, version, n) == 0) {
            return true;
        }
    }
    return false;
}

static bool folder_mentions(const cbm_ue_project_t *p, size_t folder, const char *version) {
    for (size_t i = 0; i < p->module_count; i++) {
        if (p->modules[i].folder != folder || !p->modules[i].live || !p->modules[i].text) {
            continue;
        }
        lexer_t lexer = {.at = p->modules[i].text};
        while (next_token(&lexer)) {
            if (lexer.kind == TOKEN_STRING && string_mentions(lexer.text, lexer.len, version)) {
                return true;
            }
        }
    }
    return false;
}

/* A version no *.Build.cs of the library mentions is unused, if one of its other versions is mentioned. */
static bool is_unused_version(const cbm_ue_project_t *p, size_t folder, const char *dir) {
    const folder_t *f = &p->folders[folder - 1];
    const char *version = version_of(base_name(dir));
    if (!*version || folder_mentions(p, folder, version)) {
        return false;
    }
    for (size_t i = f->first_dir + 1; i < f->end_dir; i++) {
        const char *other = p->tree->dirs[i];
        if (is_other_version(dir, other) && folder_mentions(p, folder, version_of(base_name(other)))) {
            return true;
        }
    }
    return false;
}

/* ---- third party: the unused folders ---- */

/* The folder of a module nobody uses, with no used one in it or around it. */
static bool is_unused_module_dir(const cbm_ue_project_t *p, size_t folder, const char *dir) {
    bool here = false;
    for (size_t i = 0; i < p->module_count; i++) {
        const module_t *module = &p->modules[i];
        if (module->folder != folder) {
            continue;
        }
        const char *module_dir = below(module->dir, p->tree->root);
        bool same = strcmp(module_dir, dir) == 0;
        if (module->live && (same || below(module_dir, dir) || below(dir, module_dir))) {
            return false;
        }
        here |= same;
    }
    return here;
}

/* A library without any *.Build.cs is used by paths in #include, which nobody reads here: it stays. */
static void sort_folder(const cbm_ue_project_t *p, size_t folder, cbm_ue_usage_t *out) {
    enum { MODULE_DEPTH = 3 };
    const folder_t *f = &p->folders[folder - 1];
    bool used = f->modules ? f->live_modules > 0 : !f->for_tools;
    if (!used) {
        out->unused_third_party[out->unused_third_party_count++] = f->path;
    }
    size_t max_depth = depth_of(f->path) + MODULE_DEPTH;
    for (size_t i = f->first_dir + 1; f->live_modules && i < f->end_dir;) {
        const char *dir = p->tree->dirs[i++];
        if (depth_of(dir) > max_depth ||
            (!is_unused_module_dir(p, folder, dir) && !is_unused_version(p, folder, dir))) {
            continue;
        }
        out->unused_third_party[out->unused_third_party_count++] = dir;
        while (i < f->end_dir && below(p->tree->dirs[i], dir)) {
            i++;
        }
    }
}

static bool report_third_party(cbm_ue_project_t *p, cbm_ue_usage_t *out) {
    out->unused_third_party = cbm_arena_alloc(&p->arena, (p->tree->dir_count + 1) * sizeof(char *));
    for (size_t i = 1; out->unused_third_party && i <= p->folder_count; i++) {
        sort_folder(p, i, out);
    }
    return out->unused_third_party != NULL;
}

/* ---- API ---- */

static const char *full_path(CBMArena *arena, const char *path) {
    wchar_t *wide = cbm_utf8_to_wide(path);
    DWORD need = wide ? GetFullPathNameW(wide, 0, NULL, NULL) : 0;
    wchar_t *full = need ? malloc(need * sizeof(*full)) : NULL;
    char *utf8 = full && GetFullPathNameW(wide, need, full, NULL) ? cbm_wide_to_utf8(full) : NULL;
    size_t len = utf8 ? strlen(utf8) : 0;
    for (size_t i = 0; i < len; i++) {
        utf8[i] = utf8[i] == '\\' ? '/' : utf8[i];
    }
    while (len > 1 && utf8[len - 1] == '/') {
        len--;
    }
    const char *result = utf8 ? cbm_arena_strndup(arena, utf8, len) : NULL;
    free(wide);
    free(full);
    free(utf8);
    return result;
}

static void read_plugin_dirs(cbm_ue_project_t *p) {
    yyjson_val *list = json_list(yyjson_doc_get_root(p->json), "AdditionalPluginDirectories", NULL);
    p->plugin_dirs = cbm_arena_alloc(&p->arena, (yyjson_arr_size(list) + 1) * sizeof(char *));
    size_t i, count;
    yyjson_val *item;
    yyjson_arr_foreach(list, i, count, item) {
        const char *dir = yyjson_get_str(item);
        if (dir && dir[0] != '/' && dir[0] != '\\' && !(dir[0] && dir[1] == ':')) {
            dir = cbm_arena_sprintf(&p->arena, "%s/%s", p->dir, dir);
        }
        dir = dir ? full_path(&p->arena, dir) : NULL;
        if (dir && p->plugin_dirs) {
            p->plugin_dirs[p->plugin_dir_count++] = dir;
        }
    }
}

cbm_ue_project_t *cbm_ue_project_open(const char *uproject) {
    cbm_ue_project_t *p = calloc(1, sizeof(*p));
    if (!p) {
        return NULL;
    }
    cbm_arena_init(&p->arena);
    p->path = full_path(&p->arena, uproject);
    p->json = p->path ? read_json(p->path) : NULL;
    p->plugin_by_name = cbm_ht_create(2048);
    p->plugin_by_dir = cbm_ht_create(2048);
    p->decided = cbm_ht_create(1024);
    p->module_by_name = cbm_ht_create(512);
    p->folder_by_name = cbm_ht_create(512);
    if (!yyjson_is_obj(yyjson_doc_get_root(p->json)) || !p->plugin_by_name || !p->plugin_by_dir || !p->decided ||
        !p->module_by_name || !p->folder_by_name) {
        cbm_ue_project_free(p);
        return NULL;
    }
    p->dir = parent_dir(&p->arena, p->path);
    read_plugin_dirs(p);
    return p;
}

void cbm_ue_project_free(cbm_ue_project_t *p) {
    if (!p) {
        return;
    }
    yyjson_doc_free(p->json);
    cbm_ht_free(p->plugin_by_name);
    cbm_ht_free(p->plugin_by_dir);
    cbm_ht_free(p->decided);
    cbm_ht_free(p->module_by_name);
    cbm_ht_free(p->folder_by_name);
    for (size_t i = 0; i < p->module_count; i++) {
        free(p->modules[i].text);
    }
    free(p->warnings);
    cbm_arena_destroy(&p->arena);
    free(p);
}

const char *cbm_ue_project_dir(const cbm_ue_project_t *p) {
    return p->dir;
}

size_t cbm_ue_project_plugin_dirs(const cbm_ue_project_t *p, const char *const **dirs) {
    *dirs = p->plugin_dirs;
    return p->plugin_dir_count;
}

static int compare_names(const void *a, const void *b) {
    return _stricmp(*(const char *const *)a, *(const char *const *)b);
}

static bool report_plugins(cbm_ue_project_t *p, cbm_ue_usage_t *out) {
    size_t size = (p->plugin_count + 1) * sizeof(char *);
    out->plugins = cbm_arena_alloc(&p->arena, size);
    out->unused_plugins = cbm_arena_alloc(&p->arena, size);
    if (!out->plugins || !out->unused_plugins) {
        return false;
    }
    for (size_t i = 0; i < p->plugin_count; i++) {
        const plugin_t *plugin = &p->plugins[i];
        const char *dir = below(plugin->dir, p->tree->root);
        if (plugin->enabled && !plugin->extension) {
            out->plugins[out->plugin_count++] = plugin->name;
        } else if (!plugin->enabled && !plugin->needed && dir) {
            out->unused_plugins[out->unused_plugin_count++] = dir;
        }
    }
    qsort(out->plugins, out->plugin_count, sizeof(char *), compare_names);
    return true;
}

bool cbm_ue_project_usage(cbm_ue_project_t *p, const cbm_ue_tree_t *tree, cbm_ue_usage_t *out) {
    memset(out, 0, sizeof(*out));
    p->tree = tree;
    p->engine = find_engine(p);
    find_plugins(p);
    if (tree->third_party) {
        collect_folders(p);
    }
    if (!p->plugins || (tree->third_party && !p->folders) || !collect_modules(p)) {
        return false;
    }
    find_used_modules(p);
    if (!report_plugins(p, out) || !report_third_party(p, out)) {
        return false;
    }
    out->warnings = p->warnings ? p->warnings : "";
    return true;
}
